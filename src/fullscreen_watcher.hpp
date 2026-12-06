#pragma once
#include <windows.h>
#include <shellapi.h>

inline bool is_fullscreen_active(HWND self_hwnd) noexcept {
    QUERY_USER_NOTIFICATION_STATE state{};
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        if (state == QUNS_BUSY ||
            state == QUNS_RUNNING_D3D_FULL_SCREEN ||
            state == QUNS_PRESENTATION_MODE) {
            return true;
        }
    }

    // Fallback for borderless fullscreen browsers/video players
    HWND fg = GetForegroundWindow();
    if (!fg || fg == self_hwnd || fg == GetDesktopWindow() || fg == GetShellWindow()) {
        return false;
    }

    HMONITOR mon = MonitorFromWindow(self_hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{ sizeof(mi) };
    RECT fg_rect{};
    if (GetMonitorInfoW(mon, &mi) && GetWindowRect(fg, &fg_rect)) {
        return fg_rect.left <= mi.rcMonitor.left &&
               fg_rect.top <= mi.rcMonitor.top &&
               fg_rect.right >= mi.rcMonitor.right &&
               fg_rect.bottom >= mi.rcMonitor.bottom;
    }
    return false;
}