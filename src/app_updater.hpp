#pragma once
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifndef LIQUID_NOTCH_VERSION
#define LIQUID_NOTCH_VERSION "1.0.0"
#endif

#ifndef LIQUID_NOTCH_GITHUB_REPO
#define LIQUID_NOTCH_GITHUB_REPO ""
#endif

constexpr UINT kMsgUpdateStatus         = WM_APP + 3;
constexpr UINT kMsgUpdateReadyToRestart = WM_APP + 4;

enum class UpdateState {
    Idle,
    Checking,
    UpToDate,
    Available,
    Downloading,
    Verifying,
    Installing,
    Restarting,
    Error
};

struct UpdateInfo {
    UpdateState state = UpdateState::Idle;
    bool triggered_manually = false;
    std::wstring current_version;
    std::wstring latest_version;
    std::wstring release_url;
    std::wstring status_text;
    float progress = 0.0f; // 0..1 while downloading
};

class AppUpdater {
public:
    ~AppUpdater() { stop(); }

    static std::wstring current_version_wide() {
        return ascii_to_wide(LIQUID_NOTCH_VERSION);
    }

    static std::wstring current_exe_path() {
        wchar_t buf[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(_countof(buf)));
        if (len == 0 || len >= _countof(buf)) return {};
        return std::wstring(buf, len);
    }

    // Must be called at the very start of wWinMain before creating windows/tray icon
    static void handle_startup_cleanup() {
        const std::wstring exe = current_exe_path();
        if (exe.empty()) return;

        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        if (argv) {
            for (int i = 1; i + 1 < argc; ++i) {
                if (std::wcscmp(argv[i], L"--cleanup-old") == 0) {
                    const DWORD old_pid = static_cast<DWORD>(std::wcstoul(argv[i + 1], nullptr, 10));
                    if (old_pid != 0 && old_pid != GetCurrentProcessId()) {
                        HANDLE hProc = OpenProcess(SYNCHRONIZE, FALSE, old_pid);
                        if (hProc) {
                            WaitForSingleObject(hProc, 8000);
                            CloseHandle(hProc);
                        }
                    }
                    break;
                }
            }
            LocalFree(argv);
        }

        // Retry cleanup of .old / stale .new files in case Windows Defender holds a brief handle
        const std::wstring old_path = exe + L".old";
        const std::wstring new_path = exe + L".new";
        for (int attempt = 0; attempt < 20; ++attempt) {
            const BOOL del_old = DeleteFileW(old_path.c_str());
            const DWORD err_old = GetLastError();
            DeleteFileW(new_path.c_str());
            if (del_old || err_old == ERROR_FILE_NOT_FOUND || err_old == ERROR_PATH_NOT_FOUND) {
                break;
            }
            Sleep(100);
        }
    }

    void start(HWND notify_hwnd) {
        m_hwnd = notify_hwnd;
        {
            std::lock_guard lock(m_info_mtx);
            m_info.current_version = current_version_wide();
        }
        m_running = true;
        m_thread = std::thread([this] { worker_loop(); });
    }

    void stop() {
        m_running = false;
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
    }

    void check_for_updates(bool manual) {
        {
            std::lock_guard lock(m_cmd_mtx);
            if (m_active_install) return;
            m_pending_cmd = manual ? Command::CheckManual : Command::CheckSilent;
        }
        m_cv.notify_one();
    }

    void start_install() {
        {
            std::lock_guard lock(m_cmd_mtx);
            if (m_active_install) return;
            m_pending_cmd = Command::Install;
        }
        m_cv.notify_one();
    }

    UpdateInfo snapshot() const {
        std::lock_guard lock(m_info_mtx);
        return m_info;
    }

private:
    enum class Command { None, CheckSilent, CheckManual, Install };

    struct SemVer {
        int major = 0;
        int minor = 0;
        int patch = 0;
        bool valid = false;
    };

    struct ReleaseAssetInfo {
        std::wstring tag_name;
        std::wstring html_url;
        std::wstring exe_url;
        std::wstring sums_url;
    };

    static std::wstring ascii_to_wide(const char* s) {
        if (!s) return {};
        std::wstring out;
        while (*s) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*s++)));
        return out;
    }

    static std::wstring utf8_to_wide(const std::string& s) {
        if (s.empty()) return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (len <= 0) return {};
        std::wstring out(static_cast<size_t>(len), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
        return out;
    }

    static std::string to_lower_ascii(std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    static SemVer parse_semver(const std::wstring& raw) {
        size_t i = 0;
        while (i < raw.size() && (raw[i] == L'v' || raw[i] == L'V' || std::iswspace(raw[i]))) ++i;

        int parts[3] = { 0, 0, 0 };
        int part_idx = 0;
        bool any_digit = false;

        while (i < raw.size() && part_idx < 3) {
            if (raw[i] >= L'0' && raw[i] <= L'9') {
                any_digit = true;
                parts[part_idx] = parts[part_idx] * 10 + static_cast<int>(raw[i] - L'0');
                ++i;
            } else if (raw[i] == L'.') {
                ++part_idx;
                ++i;
            } else {
                break;
            }
        }
        return { parts[0], parts[1], parts[2], any_digit };
    }

    static bool is_newer_version(const std::wstring& candidate, const std::wstring& current) {
        const SemVer a = parse_semver(candidate);
        const SemVer b = parse_semver(current);
        if (!a.valid || !b.valid) return false;
        if (a.major != b.major) return a.major > b.major;
        if (a.minor != b.minor) return a.minor > b.minor;
        return a.patch > b.patch;
    }

    static std::wstring strip_leading_v(const std::wstring& tag) {
        if (!tag.empty() && (tag[0] == L'v' || tag[0] == L'V')) return tag.substr(1);
        return tag;
    }

    static std::optional<size_t> find_top_level_json_value(const std::string& obj, const std::string& target_key) {
        bool in_str = false, esc = false;
        int depth = 0;

        for (size_t i = 0; i < obj.size(); ++i) {
            const char c = obj[i];
            if (in_str) {
                if (esc) esc = false;
                else if (c == '\\') esc = true;
                else if (c == '"') in_str = false;
                continue;
            }

            if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                --depth;
            } else if (c == '"') {
                if (depth == 1) {
                    const size_t key_start = i + 1;
                    size_t j = key_start;
                    bool k_esc = false;
                    while (j < obj.size()) {
                        if (k_esc) k_esc = false;
                        else if (obj[j] == '\\') k_esc = true;
                        else if (obj[j] == '"') break;
                        ++j;
                    }
                    if (j >= obj.size()) return std::nullopt;
                    const std::string key = obj.substr(key_start, j - key_start);
                    size_t k = j + 1;
                    while (k < obj.size() && std::isspace(static_cast<unsigned char>(obj[k]))) ++k;
                    if (k < obj.size() && obj[k] == ':') {
                        ++k;
                        while (k < obj.size() && std::isspace(static_cast<unsigned char>(obj[k]))) ++k;
                        if (key == target_key) {
                            return k;
                        }
                        i = k - 1;
                        continue;
                    }
                    i = j;
                } else {
                    in_str = true;
                }
            }
        }
        return std::nullopt;
    }

    static std::optional<std::string> extract_json_string_at(const std::string& obj, size_t val_pos) {
        if (val_pos >= obj.size() || obj[val_pos] != '"') return std::nullopt;
        size_t pos = val_pos + 1;
        std::string out;
        while (pos < obj.size()) {
            const char c = obj[pos++];
            if (c == '"') return out;
            if (c == '\\' && pos < obj.size()) {
                const char e = obj[pos++];
                switch (e) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return std::nullopt;
    }

    static std::optional<std::string> extract_top_level_string(const std::string& obj, const std::string& key) {
        auto pos = find_top_level_json_value(obj, key);
        if (!pos) return std::nullopt;
        return extract_json_string_at(obj, *pos);
    }

    static bool extract_top_level_bool(const std::string& obj, const std::string& key) {
        auto pos = find_top_level_json_value(obj, key);
        if (!pos) return false;
        return obj.compare(*pos, 4, "true") == 0;
    }

    static std::vector<std::string> extract_top_level_object_array(const std::string& obj, const std::string& key) {
        std::vector<std::string> items;
        auto pos = find_top_level_json_value(obj, key);
        if (!pos || *pos >= obj.size() || obj[*pos] != '[') return items;

        bool in_str = false, esc = false;
        int arr_depth = 0;
        int obj_depth = 0;
        size_t item_start = std::string::npos;

        for (size_t i = *pos; i < obj.size(); ++i) {
            const char c = obj[i];
            if (in_str) {
                if (esc) esc = false;
                else if (c == '\\') esc = true;
                else if (c == '"') in_str = false;
                continue;
            }
            if (c == '"') { in_str = true; continue; }
            if (c == '[') {
                ++arr_depth;
            } else if (c == ']') {
                --arr_depth;
                if (arr_depth == 0) break;
            } else if (c == '{') {
                if (arr_depth == 1 && obj_depth == 0) item_start = i;
                ++obj_depth;
            } else if (c == '}') {
                --obj_depth;
                if (arr_depth == 1 && obj_depth == 0 && item_start != std::string::npos) {
                    items.push_back(obj.substr(item_start, i - item_start + 1));
                    item_start = std::string::npos;
                }
            }
        }
        return items;
    }

    static std::optional<std::string> parse_sha256_for_filename(const std::string& sums_txt, const std::string& target_file) {
        const std::string want = to_lower_ascii(target_file);
        size_t pos = 0;
        while (pos <= sums_txt.size()) {
            size_t nl = sums_txt.find('\n', pos);
            std::string line = (nl == std::string::npos) ? sums_txt.substr(pos) : sums_txt.substr(pos, nl - pos);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
            size_t lead = 0;
            while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t')) ++lead;
            line = line.substr(lead);

            if (line.size() > 65) {
                std::string hex = line.substr(0, 64);
                bool all_hex = true;
                for (char c : hex) {
                    if (!std::isxdigit(static_cast<unsigned char>(c))) { all_hex = false; break; }
                }
                if (all_hex) {
                    size_t fn_pos = 64;
                    while (fn_pos < line.size() && (line[fn_pos] == ' ' || line[fn_pos] == '\t' || line[fn_pos] == '*')) {
                        ++fn_pos;
                    }
                    const std::string fname = to_lower_ascii(line.substr(fn_pos));
                    if (fname == want) {
                        return to_lower_ascii(hex);
                    }
                }
            }

            if (nl == std::string::npos) break;
            pos = nl + 1;
        }
        return std::nullopt;
    }

    struct HttpTextResponse {
        bool ok = false;
        DWORD status = 0;
        std::string body;
        std::wstring etag;
    };

    static bool crack_https_url(const std::wstring& url, std::wstring& host, INTERNET_PORT& port, std::wstring& path) {
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t host_buf[512]{};
        wchar_t path_buf[2048]{};
        uc.lpszHostName     = host_buf;
        uc.dwHostNameLength = static_cast<DWORD>(_countof(host_buf));
        uc.lpszUrlPath      = path_buf;
        uc.dwUrlPathLength  = static_cast<DWORD>(_countof(path_buf));

        if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) return false;
        if (uc.nScheme != INTERNET_SCHEME_HTTPS) return false;

        host.assign(uc.lpszHostName, uc.dwHostNameLength);
        path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
        port = uc.nPort;
        return !host.empty() && !path.empty();
    }

    HttpTextResponse http_get_text(const std::wstring& url, const std::wstring& extra_headers, size_t max_bytes = 512 * 1024) {
        HttpTextResponse res{};
        std::wstring host, path;
        INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
        if (!crack_https_url(url, host, port, path)) return res;

        const std::wstring ua = L"LiquidNotch/" + current_version_wide();
        HINTERNET hSession = WinHttpOpen(
            ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return res;

        WinHttpSetTimeouts(hSession, 6000, 6000, 8000, 12000);

        HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), port, 0);
        if (!hConnect) {
            WinHttpCloseHandle(hSession);
            return res;
        }

        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect, L"GET", path.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return res;
        }

        DWORD redir_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redir_policy, sizeof(redir_policy));

        LPCWSTR hdr_ptr = extra_headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : extra_headers.c_str();
        DWORD hdr_len = extra_headers.empty() ? 0 : static_cast<DWORD>(extra_headers.size());

        if (WinHttpSendRequest(hRequest, hdr_ptr, hdr_len, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr))
        {
            DWORD st_sz = sizeof(res.status);
            WinHttpQueryHeaders(
                hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &res.status, &st_sz, WINHTTP_NO_HEADER_INDEX);

            wchar_t etag_buf[256]{};
            DWORD etag_sz = sizeof(etag_buf);
            if (WinHttpQueryHeaders(
                    hRequest, WINHTTP_QUERY_ETAG, WINHTTP_HEADER_NAME_BY_INDEX,
                    etag_buf, &etag_sz, WINHTTP_NO_HEADER_INDEX)) {
                res.etag.assign(etag_buf);
            }

            if (res.status == 200) {
                DWORD avail = 0;
                while (m_running && WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                    if (res.body.size() >= max_bytes) break;
                    const DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, max_bytes - res.body.size()));
                    const size_t old_sz = res.body.size();
                    res.body.resize(old_sz + to_read);
                    DWORD read = 0;
                    if (!WinHttpReadData(hRequest, res.body.data() + old_sz, to_read, &read) || read == 0) {
                        res.body.resize(old_sz);
                        break;
                    }
                    res.body.resize(old_sz + read);
                }
            }
            res.ok = true;
        }

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return res;
    }

    bool download_and_hash_exe(
        const std::wstring& url,
        const std::wstring& dest_path,
        std::string& out_sha256_hex,
        std::wstring& out_err)
    {
        out_sha256_hex.clear();
        std::wstring host, path;
        INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
        if (!crack_https_url(url, host, port, path)) {
            out_err = L"Invalid download URL";
            return false;
        }

        HANDLE hFile = CreateFileW(
            dest_path.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE) {
            out_err = (GetLastError() == ERROR_ACCESS_DENIED)
                ? L"ACCESS_DENIED"
                : L"Cannot write update file";
            return false;
        }

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        DWORD hash_obj_len = 0, hash_len = 0, cb_data = 0;
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) ||
            !BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hash_obj_len), sizeof(DWORD), &cb_data, 0)) ||
            !BCRYPT_SUCCESS(BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hash_len), sizeof(DWORD), &cb_data, 0))) {
            CloseHandle(hFile);
            DeleteFileW(dest_path.c_str());
            if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
            out_err = L"SHA-256 provider unavailable";
            return false;
        }

        std::vector<UCHAR> hash_obj(hash_obj_len);
        std::vector<UCHAR> hash_val(hash_len);
        if (!BCRYPT_SUCCESS(BCryptCreateHash(hAlg, &hHash, hash_obj.data(), hash_obj_len, nullptr, 0, 0))) {
            CloseHandle(hFile);
            DeleteFileW(dest_path.c_str());
            BCryptCloseAlgorithmProvider(hAlg, 0);
            out_err = L"Failed to initialize SHA-256";
            return false;
        }

        const std::wstring ua = L"LiquidNotch/" + current_version_wide();
        HINTERNET hSession = WinHttpOpen(
            ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        HINTERNET hConnect = hSession ? WinHttpConnect(hSession, host.c_str(), port, 0) : nullptr;
        HINTERNET hRequest = hConnect ? WinHttpOpenRequest(
            hConnect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;

        bool success = false;
        if (hRequest) {
            WinHttpSetTimeouts(hSession, 8000, 8000, 10000, 30000);
            DWORD redir_policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
            WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redir_policy, sizeof(redir_policy));

            if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hRequest, nullptr))
            {
                DWORD status = 0, st_sz = sizeof(status);
                WinHttpQueryHeaders(
                    hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &st_sz, WINHTTP_NO_HEADER_INDEX);

                uint64_t total_bytes = 0;
                wchar_t cl_buf[64]{};
                DWORD cl_sz = sizeof(cl_buf);
                if (WinHttpQueryHeaders(
                        hRequest, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                        cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
                    total_bytes = std::wcstoull(cl_buf, nullptr, 10);
                }

                if (status == 200) {
                    std::vector<uint8_t> buf(32768);
                    uint64_t downloaded = 0;
                    bool header_ok = false;
                    bool io_ok = true;
                    auto last_ui_post = std::chrono::steady_clock::now();

                    constexpr uint64_t kMaxExeBytes = 50ull * 1024ull * 1024ull;
                    while (m_running) {
                        DWORD avail = 0;
                        if (!WinHttpQueryDataAvailable(hRequest, &avail)) { io_ok = false; break; }
                        if (avail == 0) break;

                        DWORD to_read = static_cast<DWORD>(std::min<size_t>(avail, buf.size()));
                        DWORD read = 0;
                        if (!WinHttpReadData(hRequest, buf.data(), to_read, &read)) { io_ok = false; break; }
                        if (read == 0) break;

                        if (downloaded == 0) {
                            header_ok = (read >= 2 && buf[0] == 'M' && buf[1] == 'Z');
                            if (!header_ok) { io_ok = false; out_err = L"Invalid executable payload"; break; }
                        }

                        if (downloaded + read > kMaxExeBytes) {
                            io_ok = false;
                            out_err = L"Update file too large";
                            break;
                        }

                        DWORD written = 0;
                        if (!WriteFile(hFile, buf.data(), read, &written, nullptr) || written != read) {
                            io_ok = false;
                            out_err = L"Disk write failed";
                            break;
                        }

                        if (!BCRYPT_SUCCESS(BCryptHashData(hHash, buf.data(), read, 0))) {
                            io_ok = false;
                            out_err = L"SHA-256 hashing failed";
                            break;
                        }

                        downloaded += read;

                        const auto now = std::chrono::steady_clock::now();
                        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_ui_post).count() >= 60) {
                            last_ui_post = now;
                            const float pct = (total_bytes > 0)
                                ? std::clamp(static_cast<float>(downloaded) / static_cast<float>(total_bytes), 0.0f, 0.99f)
                                : 0.5f;
                            wchar_t txt[64]{};
                            if (total_bytes > 0) {
                                swprintf_s(txt, L"Downloading v%s... %d%%",
                                    m_cached_release.tag_name.c_str(),
                                    static_cast<int>(pct * 100.0f));
                            } else {
                                swprintf_s(txt, L"Downloading v%s...", m_cached_release.tag_name.c_str());
                            }
                            publish_state(UpdateState::Downloading, txt, pct, true);
                        }
                    }

                    if (io_ok && m_running && header_ok && downloaded >= 64 * 1024) {
                        if (BCRYPT_SUCCESS(BCryptFinishHash(hHash, hash_val.data(), hash_len, 0))) {
                            static constexpr char kHex[] = "0123456789abcdef";
                            out_sha256_hex.reserve(hash_len * 2);
                            for (UCHAR b : hash_val) {
                                out_sha256_hex.push_back(kHex[(b >> 4) & 0xF]);
                                out_sha256_hex.push_back(kHex[b & 0xF]);
                            }
                            success = true;
                        } else {
                            out_err = L"SHA-256 finalize failed";
                        }
                    } else if (out_err.empty()) {
                        out_err = L"Download interrupted";
                    }
                } else {
                    out_err = L"Download HTTP error " + std::to_wstring(status);
                }
            } else {
                out_err = L"Network error during download";
            }
        } else {
            out_err = L"Could not connect to GitHub";
        }

        if (hRequest) WinHttpCloseHandle(hRequest);
        if (hConnect) WinHttpCloseHandle(hConnect);
        if (hSession) WinHttpCloseHandle(hSession);
        BCryptDestroyHash(hHash);
        BCryptCloseAlgorithmProvider(hAlg, 0);
        CloseHandle(hFile);

        if (!success) {
            DeleteFileW(dest_path.c_str());
        }
        return success;
    }

    void publish_state(UpdateState st, const std::wstring& status_text, float progress, bool manual) {
        {
            std::lock_guard lock(m_info_mtx);
            m_info.state              = st;
            m_info.triggered_manually = manual;
            m_info.current_version    = current_version_wide();
            m_info.latest_version     = m_cached_release.tag_name;
            m_info.release_url        = m_cached_release.html_url;
            m_info.status_text        = status_text;
            m_info.progress           = progress;
        }
        if (m_hwnd) PostMessageW(m_hwnd, kMsgUpdateStatus, 0, 0);
    }

    void perform_check(bool manual) {
        const std::string repo(LIQUID_NOTCH_GITHUB_REPO);
        if (repo.empty() || repo.find("YOUR_GITHUB_USERNAME") != std::string::npos) {
            if (manual) {
                publish_state(UpdateState::Error, L"Not linked to GitHub yet", 0.0f, true);
            }
            return;
        }

        if (manual) {
            publish_state(UpdateState::Checking, L"Checking GitHub Releases...", 0.0f, true);
        }

        const std::wstring url = L"https://api.github.com/repos/" + ascii_to_wide(repo.c_str()) + L"/releases/latest";
        std::wstring headers =
            L"Accept: application/vnd.github+json\r\n"
            L"X-GitHub-Api-Version: 2022-11-28\r\n";
        if (!manual && !m_etag.empty()) {
            headers += L"If-None-Match: " + m_etag + L"\r\n";
        }

        const HttpTextResponse res = http_get_text(url, headers);
        if (!res.ok) {
            if (manual) publish_state(UpdateState::Error, L"Could not reach GitHub", 0.0f, true);
            return;
        }

        if (res.status == 304) {
            if (!m_cached_release.tag_name.empty() && is_newer_version(m_cached_release.tag_name, current_version_wide())) {
                publish_state(UpdateState::Available, L"Ready to update", 0.0f, manual);
            } else if (manual) {
                publish_state(UpdateState::UpToDate, L"You're on the latest version", 0.0f, true);
            }
            return;
        }

        if (res.status != 200) {
            if (manual) {
                const std::wstring msg = (res.status == 404)
                    ? L"No published releases found"
                    : (L"GitHub API error (" + std::to_wstring(res.status) + L")");
                publish_state(UpdateState::Error, msg, 0.0f, true);
            }
            return;
        }

        if (!res.etag.empty()) m_etag = res.etag;

        if (extract_top_level_bool(res.body, "draft") || extract_top_level_bool(res.body, "prerelease")) {
            if (manual) publish_state(UpdateState::UpToDate, L"You're on the latest version", 0.0f, true);
            return;
        }

        auto tag_raw  = extract_top_level_string(res.body, "tag_name");
        auto html_raw = extract_top_level_string(res.body, "html_url");
        if (!tag_raw) {
            if (manual) publish_state(UpdateState::Error, L"Malformed release metadata", 0.0f, true);
            return;
        }

        ReleaseAssetInfo rel{};
        rel.tag_name = strip_leading_v(utf8_to_wide(*tag_raw));
        rel.html_url = html_raw ? utf8_to_wide(*html_raw) : (L"https://github.com/" + ascii_to_wide(repo.c_str()) + L"/releases/latest");

        const auto assets = extract_top_level_object_array(res.body, "assets");
        for (const auto& a : assets) {
            auto name = extract_top_level_string(a, "name");
            auto dl   = extract_top_level_string(a, "browser_download_url");
            if (!name || !dl) continue;

            const std::string lower_name = to_lower_ascii(*name);
            if (lower_name == "liquidnotch.exe") {
                rel.exe_url = utf8_to_wide(*dl);
            } else if (lower_name == "sha256sums.txt") {
                rel.sums_url = utf8_to_wide(*dl);
            }
        }

        m_cached_release = rel;

        if (is_newer_version(rel.tag_name, current_version_wide())) {
            if (rel.exe_url.empty() || rel.sums_url.empty()) {
                if (manual) publish_state(UpdateState::Error, L"Release assets incomplete", 0.0f, true);
                return;
            }
            publish_state(UpdateState::Available, L"SHA-256 verified \u2022 Settings preserved", 0.0f, manual);
        } else if (manual) {
            publish_state(UpdateState::UpToDate, L"You're on the latest version", 0.0f, true);
        }
    }

    void perform_install() {
        if (m_cached_release.exe_url.empty() || m_cached_release.sums_url.empty()) {
            publish_state(UpdateState::Error, L"No update metadata available", 0.0f, true);
            return;
        }

        const std::wstring exe_path = current_exe_path();
        if (exe_path.empty()) {
            publish_state(UpdateState::Error, L"Could not resolve app path", 0.0f, true);
            return;
        }

        const std::wstring new_path = exe_path + L".new";
        const std::wstring old_path = exe_path + L".old";

        publish_state(UpdateState::Downloading, L"Fetching SHA-256 checksums...", 0.02f, true);
        const HttpTextResponse sums_res = http_get_text(m_cached_release.sums_url, L"", 64 * 1024);
        if (!sums_res.ok || sums_res.status != 200) {
            publish_state(UpdateState::Error, L"Failed to fetch SHA256SUMS.txt", 0.0f, true);
            return;
        }

        auto expected_sha = parse_sha256_for_filename(sums_res.body, "LiquidNotch.exe");
        if (!expected_sha) {
            publish_state(UpdateState::Error, L"Checksum missing for LiquidNotch.exe", 0.0f, true);
            return;
        }

        std::string computed_sha;
        std::wstring dl_err;
        if (!download_and_hash_exe(m_cached_release.exe_url, new_path, computed_sha, dl_err)) {
            if (dl_err == L"ACCESS_DENIED") {
                if (!m_cached_release.html_url.empty()) {
                    ShellExecuteW(nullptr, L"open", m_cached_release.html_url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                publish_state(UpdateState::Error, L"Read-only folder \u2014 opened GitHub release", 0.0f, true);
            } else {
                publish_state(UpdateState::Error, dl_err, 0.0f, true);
            }
            return;
        }

        publish_state(UpdateState::Verifying, L"Verifying SHA-256 signature...", 0.99f, true);
        if (computed_sha != *expected_sha) {
            DeleteFileW(new_path.c_str());
            publish_state(UpdateState::Error, L"SHA-256 mismatch \u2014 update aborted", 0.0f, true);
            return;
        }

        publish_state(UpdateState::Installing, L"Installing & restarting...", 1.0f, true);
        DeleteFileW(old_path.c_str());

        if (!MoveFileExW(exe_path.c_str(), old_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            const DWORD err = GetLastError();
            DeleteFileW(new_path.c_str());
            if (err == ERROR_ACCESS_DENIED && !m_cached_release.html_url.empty()) {
                ShellExecuteW(nullptr, L"open", m_cached_release.html_url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                publish_state(UpdateState::Error, L"Read-only folder \u2014 opened GitHub release", 0.0f, true);
            } else {
                publish_state(UpdateState::Error, L"Could not replace running binary", 0.0f, true);
            }
            return;
        }

        if (!MoveFileExW(new_path.c_str(), exe_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            MoveFileExW(old_path.c_str(), exe_path.c_str(), MOVEFILE_REPLACE_EXISTING);
            DeleteFileW(new_path.c_str());
            publish_state(UpdateState::Error, L"Failed to swap new executable", 0.0f, true);
            return;
        }

        std::wstring cmdline = L"\"" + exe_path + L"\" --cleanup-old " + std::to_wstring(GetCurrentProcessId());
        std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
        cmd_buf.push_back(L'\0');

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};

        if (!CreateProcessW(
                exe_path.c_str(), cmd_buf.data(),
                nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            MoveFileExW(exe_path.c_str(), new_path.c_str(), MOVEFILE_REPLACE_EXISTING);
            MoveFileExW(old_path.c_str(), exe_path.c_str(), MOVEFILE_REPLACE_EXISTING);
            DeleteFileW(new_path.c_str());
            publish_state(UpdateState::Error, L"Failed to launch updated app", 0.0f, true);
            return;
        }

        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);

        publish_state(UpdateState::Restarting, L"Restarting Liquid Notch...", 1.0f, true);
        if (m_hwnd) PostMessageW(m_hwnd, kMsgUpdateReadyToRestart, 0, 0);
    }

    void worker_loop() {
        while (m_running) {
            Command cmd = Command::None;
            {
                std::unique_lock lock(m_cmd_mtx);
                m_cv.wait(lock, [this] { return !m_running || m_pending_cmd != Command::None; });
                if (!m_running) break;
                cmd = m_pending_cmd;
                m_pending_cmd = Command::None;
                m_active_install = (cmd == Command::Install);
            }

            if (cmd == Command::CheckSilent) {
                perform_check(false);
            } else if (cmd == Command::CheckManual) {
                perform_check(true);
            } else if (cmd == Command::Install) {
                perform_install();
            }

            {
                std::lock_guard lock(m_cmd_mtx);
                m_active_install = false;
            }
        }
    }

    HWND m_hwnd = nullptr;
    std::atomic<bool> m_running{ false };
    std::thread m_thread;

    std::mutex m_cmd_mtx;
    std::condition_variable m_cv;
    Command m_pending_cmd = Command::None;
    bool m_active_install = false;

    mutable std::mutex m_info_mtx;
    UpdateInfo m_info;

    std::wstring m_etag;
    ReleaseAssetInfo m_cached_release;
};