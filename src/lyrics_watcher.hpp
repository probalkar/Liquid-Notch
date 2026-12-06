#pragma once
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

constexpr UINT kMsgLyricsUpdated = WM_APP + 2;

struct LyricLine {
    double time_sec = 0.0;
    std::wstring text;
};

enum class LyricsStatus { Idle, Loading, Ready, Instrumental, NotFound };

struct LyricsData {
    std::wstring track_key;
    LyricsStatus status = LyricsStatus::Idle;
    bool is_synced = false;
    std::vector<LyricLine> lines;
};

class LyricsWatcher {
public:
    ~LyricsWatcher() { stop(); }

    void start(HWND notify_hwnd) {
        m_hwnd = notify_hwnd;
        m_running = true;
        m_thread = std::thread([this] { worker_loop(); });
    }

    void stop() {
        m_running = false;
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
    }

    void request_track(const std::wstring& title, const std::wstring& artist, double duration_sec, bool has_session) {
        const std::wstring key = (has_session && !title.empty()) ? (title + L"||" + artist) : L"";
        {
            std::lock_guard lock(m_req_mtx);
            if (key == m_req_key) return;
            m_req_key = key;
            m_req_title = title;
            m_req_artist = artist;
            m_req_duration = duration_sec;
            m_req_dirty = true;
        }
        m_cv.notify_one();
    }

    LyricsData snapshot() const {
        std::lock_guard lock(m_data_mtx);
        return m_data;
    }

private:
    static std::string wide_to_utf8(const std::wstring& ws) {
        if (ws.empty()) return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
        if (len <= 0) return {};
        std::string out(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), len, nullptr, nullptr);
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

    static std::wstring url_encode(const std::wstring& input) {
        const std::string utf8 = wide_to_utf8(input);
        static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
        std::wstring out;
        out.reserve(utf8.size() * 2);
        for (unsigned char c : utf8) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
                out.push_back(static_cast<wchar_t>(c));
            } else if (c == ' ') {
                out.append(L"%20");
            } else {
                out.push_back(L'%');
                out.push_back(kHex[(c >> 4) & 0xF]);
                out.push_back(kHex[c & 0xF]);
            }
        }
        return out;
    }

    static std::wstring trim_ws(const std::wstring& s) {
        size_t a = 0;
        while (a < s.size() && std::iswspace(s[a])) ++a;
        size_t b = s.size();
        while (b > a && std::iswspace(s[b - 1])) --b;
        return s.substr(a, b - a);
    }

    // Strips YouTube Music noise like "(feat. ...)", "[From ...]", " - Official Video"
    static std::wstring clean_title(const std::wstring& raw) {
        std::wstring out;
        int paren = 0, brack = 0;
        for (wchar_t ch : raw) {
            if (ch == L'(') { ++paren; continue; }
            if (ch == L')') { if (paren > 0) --paren; continue; }
            if (ch == L'[') { ++brack; continue; }
            if (ch == L']') { if (brack > 0) --brack; continue; }
            if (paren == 0 && brack == 0) out.push_back(ch);
        }
        auto dash = out.find(L" - ");
        if (dash != std::wstring::npos && dash > 2) out = out.substr(0, dash);
        return trim_ws(out);
    }

    static std::wstring primary_artist(const std::wstring& raw) {
        std::wstring s = raw;
        const wchar_t* seps[] = { L",", L" & ", L" and ", L" feat", L" ft.", L" x ", L" - Topic" };
        for (const wchar_t* sep : seps) {
            auto pos = s.find(sep);
            if (pos != std::wstring::npos && pos > 0) s = s.substr(0, pos);
        }
        return trim_ws(s);
    }

    static void append_utf8_codepoint(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0x10FFFF) {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    static bool parse_hex4(const std::string& s, size_t pos, uint32_t& out) {
        if (pos + 4 > s.size()) return false;
        uint32_t val = 0;
        for (size_t i = 0; i < 4; ++i) {
            char c = s[pos + i];
            val <<= 4;
            if (c >= '0' && c <= '9')      val |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') val |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') val |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = val;
        return true;
    }

    static std::optional<std::wstring> extract_json_string(const std::string& obj, const std::string& key) {
        const std::string needle = "\"" + key + "\"";
        size_t pos = obj.find(needle);
        if (pos == std::string::npos) return std::nullopt;
        pos = obj.find(':', pos + needle.size());
        if (pos == std::string::npos) return std::nullopt;
        ++pos;
        while (pos < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos]))) ++pos;
        if (pos >= obj.size() || obj[pos] != '"') return std::nullopt;
        ++pos;

        std::string utf8;
        while (pos < obj.size()) {
            char c = obj[pos++];
            if (c == '"') break;
            if (c == '\\' && pos < obj.size()) {
                char e = obj[pos++];
                switch (e) {
                case '"':  utf8.push_back('"'); break;
                case '\\': utf8.push_back('\\'); break;
                case '/':  utf8.push_back('/'); break;
                case 'n':  utf8.push_back('\n'); break;
                case 'r':  utf8.push_back('\r'); break;
                case 't':  utf8.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (parse_hex4(obj, pos, cp)) {
                        pos += 4;
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= obj.size() &&
                            obj[pos] == '\\' && obj[pos + 1] == 'u') {
                            uint32_t low = 0;
                            if (parse_hex4(obj, pos + 2, low) && low >= 0xDC00 && low <= 0xDFFF) {
                                pos += 6;
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                        append_utf8_codepoint(utf8, cp);
                    }
                    break;
                }
                default: utf8.push_back(e); break;
                }
            } else {
                utf8.push_back(c);
            }
        }
        return utf8_to_wide(utf8);
    }

    static bool extract_json_bool(const std::string& obj, const std::string& key) {
        const std::string needle = "\"" + key + "\"";
        size_t pos = obj.find(needle);
        if (pos == std::string::npos) return false;
        pos = obj.find(':', pos + needle.size());
        if (pos == std::string::npos) return false;
        ++pos;
        while (pos < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos]))) ++pos;
        return obj.compare(pos, 4, "true") == 0;
    }

    static double extract_json_number(const std::string& obj, const std::string& key) {
        const std::string needle = "\"" + key + "\"";
        size_t pos = obj.find(needle);
        if (pos == std::string::npos) return -1.0;
        pos = obj.find(':', pos + needle.size());
        if (pos == std::string::npos) return -1.0;
        ++pos;
        while (pos < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos]))) ++pos;
        try {
            return std::stod(obj.substr(pos));
        } catch (...) {
            return -1.0;
        }
    }

    static std::vector<std::string> split_json_array_objects(const std::string& json) {
        std::vector<std::string> objs;
        bool in_str = false, esc = false;
        int depth = 0;
        size_t start = std::string::npos;

        for (size_t i = 0; i < json.size(); ++i) {
            char c = json[i];
            if (in_str) {
                if (esc) { esc = false; }
                else if (c == '\\') { esc = true; }
                else if (c == '"') { in_str = false; }
                continue;
            }
            if (c == '"') { in_str = true; continue; }
            if (c == '{') {
                if (depth == 0) start = i;
                ++depth;
            } else if (c == '}') {
                --depth;
                if (depth == 0 && start != std::string::npos) {
                    objs.push_back(json.substr(start, i - start + 1));
                    start = std::string::npos;
                }
            }
        }
        return objs;
    }

    static std::vector<LyricLine> parse_synced_lrc(const std::wstring& lrc) {
        std::vector<LyricLine> lines;
        size_t pos = 0;
        while (pos <= lrc.size()) {
            size_t nl = lrc.find(L'\n', pos);
            std::wstring raw_line = (nl == std::wstring::npos) ? lrc.substr(pos) : lrc.substr(pos, nl - pos);
            if (!raw_line.empty() && raw_line.back() == L'\r') raw_line.pop_back();

            std::vector<double> times;
            size_t idx = 0;
            while (idx < raw_line.size() && raw_line[idx] == L'[') {
                size_t close = raw_line.find(L']', idx + 1);
                if (close == std::wstring::npos) break;
                std::wstring tag = raw_line.substr(idx + 1, close - idx - 1);
                size_t colon = tag.find(L':');
                if (colon != std::wstring::npos) {
                    try {
                        int mins = std::stoi(tag.substr(0, colon));
                        double secs = std::stod(tag.substr(colon + 1));
                        if (mins >= 0 && secs >= 0.0) {
                            times.push_back(mins * 60.0 + secs);
                        }
                    } catch (...) {}
                }
                idx = close + 1;
            }

            std::wstring text = trim_ws(raw_line.substr(idx));
            if (!times.empty() && !text.empty()) {
                for (double t : times) lines.push_back({ t, text });
            }

            if (nl == std::wstring::npos) break;
            pos = nl + 1;
        }

        std::stable_sort(lines.begin(), lines.end(), [](const LyricLine& a, const LyricLine& b) {
            return a.time_sec < b.time_sec;
        });
        return lines;
    }

    static std::vector<LyricLine> parse_plain_lyrics(const std::wstring& plain) {
        std::vector<LyricLine> lines;
        size_t pos = 0;
        while (pos <= plain.size()) {
            size_t nl = plain.find(L'\n', pos);
            std::wstring raw_line = (nl == std::wstring::npos) ? plain.substr(pos) : plain.substr(pos, nl - pos);
            std::wstring text = trim_ws(raw_line);
            if (!text.empty()) lines.push_back({ -1.0, text });
            if (nl == std::wstring::npos) break;
            pos = nl + 1;
        }
        return lines;
    }

    static bool http_get_lrclib(const std::wstring& path_and_query, std::string& out_body, DWORD& out_status) {
        out_body.clear();
        out_status = 0;

        HINTERNET hSession = WinHttpOpen(
            L"LiquidNotch/1.0 (https://github.com/local/liquid-notch)",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return false;

        WinHttpSetTimeouts(hSession, 4000, 4000, 4000, 6000);

        HINTERNET hConnect = WinHttpConnect(hSession, L"lrclib.net", INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (!hConnect) {
            WinHttpCloseHandle(hSession);
            return false;
        }

        HINTERNET hRequest = WinHttpOpenRequest(
            hConnect, L"GET", path_and_query.c_str(),
            nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
            WINHTTP_FLAG_SECURE);
        if (!hRequest) {
            WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }

        bool ok = false;
        if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr))
        {
            DWORD status_size = sizeof(out_status);
            WinHttpQueryHeaders(
                hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                WINHTTP_HEADER_NAME_BY_INDEX, &out_status, &status_size, WINHTTP_NO_HEADER_INDEX);

            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0) {
                if (out_body.size() > 512 * 1024) break;
                size_t old_sz = out_body.size();
                out_body.resize(old_sz + avail);
                DWORD read = 0;
                if (!WinHttpReadData(hRequest, out_body.data() + old_sz, avail, &read)) break;
                out_body.resize(old_sz + read);
            }
            ok = true;
        }

        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return ok;
    }

    static LyricsData parse_record_object(const std::wstring& key, const std::string& obj) {
        LyricsData res{};
        res.track_key = key;

        if (auto synced = extract_json_string(obj, "syncedLyrics"); synced && !synced->empty()) {
            res.lines = parse_synced_lrc(*synced);
            if (!res.lines.empty()) {
                res.status = LyricsStatus::Ready;
                res.is_synced = true;
                return res;
            }
        }
        if (extract_json_bool(obj, "instrumental")) {
            res.status = LyricsStatus::Instrumental;
            return res;
        }
        if (auto plain = extract_json_string(obj, "plainLyrics"); plain && !plain->empty()) {
            res.lines = parse_plain_lyrics(*plain);
            if (!res.lines.empty()) {
                res.status = LyricsStatus::Ready;
                res.is_synced = false;
                return res;
            }
        }
        res.status = LyricsStatus::NotFound;
        return res;
    }

    static LyricsData pick_best_from_search(const std::wstring& key, const std::string& body, double target_dur) {
        const auto objs = split_json_array_objects(body);
        LyricsData best{};
        best.track_key = key;
        best.status = LyricsStatus::NotFound;
        double best_score = -1e9;

        for (const auto& obj : objs) {
            LyricsData cand = parse_record_object(key, obj);
            if (cand.status == LyricsStatus::NotFound) continue;

            double score = 0.0;
            if (cand.is_synced) score += 100.0;
            else if (cand.status == LyricsStatus::Ready) score += 20.0;
            else if (cand.status == LyricsStatus::Instrumental) score += 10.0;

            const double dur = extract_json_number(obj, "duration");
            if (target_dur > 1.0 && dur > 1.0) {
                score -= std::fabs(dur - target_dur) * 2.0;
            }

            if (score > best_score) {
                best_score = score;
                best = std::move(cand);
            }
        }
        return best;
    }

    LyricsData fetch_for_track(
        const std::wstring& key,
        const std::wstring& title,
        const std::wstring& artist,
        double duration_sec)
    {
        std::string body;
        DWORD status = 0;

        // 1. Exact /api/get match
        if (!artist.empty() && duration_sec > 1.0) {
            const std::wstring path =
                L"/api/get?track_name=" + url_encode(title) +
                L"&artist_name=" + url_encode(artist) +
                L"&duration=" + std::to_wstring(static_cast<int>(std::llround(duration_sec)));
            if (http_get_lrclib(path, body, status) && status == 200) {
                LyricsData exact = parse_record_object(key, body);
                if (exact.is_synced || exact.status == LyricsStatus::Instrumental) return exact;
            }
        }

        // 2. Cleaned-title /api/search fallback (handles YouTube Music suffixes & multi-artist strings)
        const std::wstring c_title  = clean_title(title);
        const std::wstring c_artist = primary_artist(artist);
        if (!c_title.empty()) {
            std::wstring path = L"/api/search?track_name=" + url_encode(c_title);
            if (!c_artist.empty()) path += L"&artist_name=" + url_encode(c_artist);

            if (http_get_lrclib(path, body, status) && status == 200) {
                LyricsData found = pick_best_from_search(key, body, duration_sec);
                if (found.status != LyricsStatus::NotFound) return found;
            }

            // 3. Broad keyword fallback
            const std::wstring q = c_artist.empty() ? c_title : (c_title + L" " + c_artist);
            if (http_get_lrclib(L"/api/search?q=" + url_encode(q), body, status) && status == 200) {
                LyricsData found = pick_best_from_search(key, body, duration_sec);
                if (found.status != LyricsStatus::NotFound) return found;
            }
        }

        LyricsData empty{};
        empty.track_key = key;
        empty.status = LyricsStatus::NotFound;
        return empty;
    }

    void publish(LyricsData data) {
        {
            std::lock_guard lock(m_data_mtx);
            m_data = std::move(data);
        }
        if (m_hwnd) PostMessageW(m_hwnd, kMsgLyricsUpdated, 0, 0);
    }

    void worker_loop() {
        while (m_running) {
            std::wstring key, title, artist;
            double duration = 0.0;

            {
                std::unique_lock lock(m_req_mtx);
                m_cv.wait(lock, [this] { return !m_running || m_req_dirty; });
                if (!m_running) break;
                m_req_dirty = false;
                key = m_req_key;
                title = m_req_title;
                artist = m_req_artist;
                duration = m_req_duration;
            }

            if (key.empty()) {
                publish(LyricsData{});
                continue;
            }

            // Check tiny in-memory ring buffer (0 bytes on disk)
            bool hit = false;
            for (const auto& item : m_ram_cache) {
                if (item.track_key == key) {
                    publish(item);
                    hit = true;
                    break;
                }
            }
            if (hit) continue;

            // Show "Fetching lyrics..." immediately
            LyricsData loading{};
            loading.track_key = key;
            loading.status = LyricsStatus::Loading;
            publish(loading);

            LyricsData fetched = fetch_for_track(key, title, artist, duration);

            // Drop stale response if user already skipped to another track
            {
                std::lock_guard lock(m_req_mtx);
                if (m_req_key != key) continue;
            }

            m_ram_cache.push_front(fetched);
            if (m_ram_cache.size() > 8) m_ram_cache.pop_back();
            publish(std::move(fetched));
        }
    }

    HWND m_hwnd = nullptr;
    std::atomic<bool> m_running{ false };
    std::thread m_thread;

    std::mutex m_req_mtx;
    std::condition_variable m_cv;
    std::wstring m_req_key, m_req_title, m_req_artist;
    double m_req_duration = 0.0;
    bool m_req_dirty = false;

    mutable std::mutex m_data_mtx;
    LyricsData m_data;
    std::deque<LyricsData> m_ram_cache; // Max 8 tracks in RAM, cleared on exit
};