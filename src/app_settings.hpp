#pragma once
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <string>

struct NotchSettings {
    float bass_intensity = 1.0f;     // 0.0 (0%) to 2.0 (200%)
    float bass_frequency = 0.25f;    // 0.0 (Off: zero waves) -> 0.01 (rarest drops) -> 1.0 (every punchy beat)
    float glass_transparency = 1.0f; // 0.0 (solid dark + edge glass hint) to 1.0 (full liquid glass)
    bool  start_with_windows = false;
};

namespace AppSettingsStore {

inline constexpr const wchar_t* kSettingsSubKey  = L"Software\\LiquidNotch";
inline constexpr const wchar_t* kRunSubKey       = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr const wchar_t* kRunValueName    = L"LiquidNotch";
inline constexpr DWORD          kSettingsVersion = 2;

inline std::wstring current_exe_command() {
    wchar_t path[MAX_PATH * 4]{};
    DWORD len = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(_countof(path)));
    if (len == 0 || len >= _countof(path)) return {};
    return std::wstring(L"\"") + path + L"\"";
}

inline bool is_startup_enabled() noexcept {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunSubKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    const LSTATUS st = RegQueryValueExW(key, kRunValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(key);
    return st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && size > sizeof(wchar_t);
}

inline bool set_startup_enabled(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER, kRunSubKey, 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }

    bool ok = false;
    if (enable) {
        const std::wstring cmd = current_exe_command();
        if (!cmd.empty()) {
            const DWORD bytes = static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t));
            ok = (RegSetValueExW(
                key, kRunValueName, 0, REG_SZ,
                reinterpret_cast<const BYTE*>(cmd.c_str()), bytes) == ERROR_SUCCESS);
        }
    } else {
        const LSTATUS st = RegDeleteValueW(key, kRunValueName);
        ok = (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND);
    }

    RegCloseKey(key);
    return ok;
}

inline NotchSettings load() {
    NotchSettings s{};
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsSubKey, 0, KEY_QUERY_VALUE, &key) == ERROR_SUCCESS) {
        DWORD val = 0;
        DWORD sz = sizeof(val);
        if (RegQueryValueExW(key, L"BassIntensityPct", nullptr, nullptr, reinterpret_cast<BYTE*>(&val), &sz) == ERROR_SUCCESS) {
            s.bass_intensity = std::clamp(static_cast<float>(val) / 100.0f, 0.0f, 2.0f);
        }
        sz = sizeof(val);
        if (RegQueryValueExW(key, L"BassFrequencyPct", nullptr, nullptr, reinterpret_cast<BYTE*>(&val), &sz) == ERROR_SUCCESS) {
            s.bass_frequency = std::clamp(static_cast<float>(val) / 100.0f, 0.0f, 1.0f);
        }
        sz = sizeof(val);
        if (RegQueryValueExW(key, L"GlassTransparencyPct", nullptr, nullptr, reinterpret_cast<BYTE*>(&val), &sz) == ERROR_SUCCESS) {
            s.glass_transparency = std::clamp(static_cast<float>(val) / 100.0f, 0.0f, 1.0f);
        }
        RegCloseKey(key);
    }
    s.start_with_windows = is_startup_enabled();
    return s;
}

inline void save_sliders(const NotchSettings& s) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(
            HKEY_CURRENT_USER, kSettingsSubKey, 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }

    const DWORD ver       = kSettingsVersion;
    const DWORD bass_pct  = static_cast<DWORD>(std::lround(std::clamp(s.bass_intensity, 0.0f, 2.0f) * 100.0f));
    const DWORD freq_pct  = static_cast<DWORD>(std::lround(std::clamp(s.bass_frequency, 0.0f, 1.0f) * 100.0f));
    const DWORD glass_pct = static_cast<DWORD>(std::lround(std::clamp(s.glass_transparency, 0.0f, 1.0f) * 100.0f));

    RegSetValueExW(key, L"SettingsVersion",      0, REG_DWORD, reinterpret_cast<const BYTE*>(&ver),       sizeof(ver));
    RegSetValueExW(key, L"BassIntensityPct",     0, REG_DWORD, reinterpret_cast<const BYTE*>(&bass_pct),  sizeof(bass_pct));
    RegSetValueExW(key, L"BassFrequencyPct",     0, REG_DWORD, reinterpret_cast<const BYTE*>(&freq_pct),  sizeof(freq_pct));
    RegSetValueExW(key, L"GlassTransparencyPct", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&glass_pct), sizeof(glass_pct));
    RegCloseKey(key);
}

} // namespace AppSettingsStore