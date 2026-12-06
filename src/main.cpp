#include "app_settings.hpp"
#include "app_updater.hpp"
#include "audio_beat_watcher.hpp"
#include "fullscreen_watcher.hpp"
#include "lyrics_watcher.hpp"
#include "media_watcher.hpp"
#include "notch_compositor.hpp"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>

namespace {
constexpr UINT_PTR kTimerAnim          = 1;
constexpr UINT_PTR kTimerIdleHouse     = 2;
constexpr UINT_PTR kTimerCursor        = 3;
constexpr UINT_PTR kTimerUpdateInitial = 4; // First silent update check 5s after launch
constexpr UINT_PTR kTimerUpdateRepeat  = 5; // Periodic check every 6 hours

constexpr UINT kMsgTrayIcon            = WM_APP + 10;
constexpr UINT kTrayIconId             = 1;
constexpr int  kHotkeyScreenshot       = 101;

constexpr UINT kCmdTraySettings        = 2001;
constexpr UINT kCmdTrayCheckUpdates    = 2002;
constexpr UINT kCmdTrayStartup         = 2003;
constexpr UINT kCmdTrayFreeze          = 2004;
constexpr UINT kCmdTrayExit            = 2005;

struct AppContext {
    NotchCompositor compositor;
    MediaWatcher media;
    LyricsWatcher lyrics;
    AudioBeatWatcher audio_beat;
    AppUpdater updater;
    NotchSettings settings;

    NOTIFYICONDATAW tray_nid{};
    HICON tray_icon = nullptr;

    float dpi_scale = 1.0f;
    int win_x = 0;
    int win_y = 0;
    bool hovered = false;
    bool settings_pinned = false;
    bool update_pinned = false;
    std::wstring prompted_update_ver;
    bool prev_lbtn_down = false;
    bool click_through = true;
    DragTarget active_drag = DragTarget::None;
    int anim_rate = 0; // 0 = idle, 1 = 60Hz, 2 = 120Hz

    std::chrono::steady_clock::time_point last_tick = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_preview_ripple{};
    std::chrono::steady_clock::time_point pin_grace_until{};
};

HICON create_notch_tray_icon() {
    constexpr int kSz = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size        = sizeof(bi);
    bi.bV5Width       = kSz;
    bi.bV5Height      = -kSz;
    bi.bV5Planes      = 1;
    bi.bV5BitCount    = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask     = 0x00FF0000;
    bi.bV5GreenMask   = 0x0000FF00;
    bi.bV5BlueMask    = 0x000000FF;
    bi.bV5AlphaMask   = 0xFF000000;

    uint32_t* pixels = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP color_bmp = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!color_bmp || !pixels) return LoadIconW(nullptr, IDI_APPLICATION);

    for (int y = 0; y < kSz; ++y) {
        for (int x = 0; x < kSz; ++x) {
            const float px = static_cast<float>(x) + 0.5f - 16.0f;
            const float py = static_cast<float>(y) + 0.5f - 16.0f;
            const float qx = std::max(std::fabs(px) - 7.0f, 0.0f);
            const float qy = std::max(std::fabs(py) - 0.0f, 0.0f);
            const float d  = std::sqrt(qx * qx + qy * qy) - 7.0f;

            uint32_t col = 0;
            if (d <= 1.0f) {
                const float alpha = std::clamp(0.5f - d, 0.0f, 1.0f);
                const float rim   = std::clamp(1.0f - std::fabs(d + 0.9f) / 1.5f, 0.0f, 1.0f);
                const float eyes  = (std::hypot(px + 3.6f, py) < 2.1f || std::hypot(px - 3.6f, py) < 2.1f) ? 1.0f : 0.0f;

                const float r = std::clamp(0.08f + rim * 0.45f + eyes * 0.92f, 0.0f, 1.0f);
                const float g = std::clamp(0.11f + rim * 0.78f + eyes * 0.95f, 0.0f, 1.0f);
                const float b = std::clamp(0.18f + rim * 0.88f + eyes * 0.98f, 0.0f, 1.0f);

                const uint32_t A = static_cast<uint32_t>(alpha * 255.0f);
                const uint32_t R = static_cast<uint32_t>(r * 255.0f);
                const uint32_t G = static_cast<uint32_t>(g * 255.0f);
                const uint32_t B = static_cast<uint32_t>(b * 255.0f);
                col = (A << 24) | (R << 16) | (G << 8) | B;
            }
            pixels[y * kSz + x] = col;
        }
    }

    HBITMAP mask_bmp = CreateBitmap(kSz, kSz, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon    = TRUE;
    ii.hbmMask  = mask_bmp;
    ii.hbmColor = color_bmp;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(color_bmp);
    DeleteObject(mask_bmp);
    return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}

void set_click_through(HWND hwnd, AppContext* ctx, bool enabled) {
    if (ctx->click_through == enabled) return;
    ctx->click_through = enabled;

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (enabled) {
        ex |= (WS_EX_LAYERED | WS_EX_TRANSPARENT);
    } else {
        ex &= ~(WS_EX_LAYERED | WS_EX_TRANSPARENT);
    }
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    SetWindowPos(
        hwnd, nullptr, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

void set_anim_rate(HWND hwnd, AppContext* ctx, int desired_rate) {
    if (ctx->anim_rate == desired_rate) return;
    ctx->anim_rate = desired_rate;
    if (desired_rate == 0) {
        KillTimer(hwnd, kTimerAnim);
    } else {
        ctx->last_tick = std::chrono::steady_clock::now();
        SetTimer(hwnd, kTimerAnim, desired_rate == 2 ? 8 : 16, nullptr);
    }
}

void open_pinned_settings(HWND hwnd, AppContext* ctx) {
    ctx->update_pinned = false;
    ctx->settings_pinned = true;
    ctx->hovered = true;
    ctx->pin_grace_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(350);
    ctx->compositor.set_update_banner_open(false);
    ctx->compositor.set_settings_open(true);
    ctx->compositor.set_state(NotchState::Expanded);
    set_anim_rate(hwnd, ctx, 2);
}

void open_pinned_update_banner(HWND hwnd, AppContext* ctx) {
    ctx->settings_pinned = false;
    ctx->update_pinned = true;
    ctx->hovered = true;
    ctx->compositor.set_settings_open(false);
    ctx->compositor.set_update_banner_open(true);
    ctx->compositor.set_state(NotchState::Expanded);
    set_anim_rate(hwnd, ctx, 2);
}

void apply_settings_slider(HWND hwnd, AppContext* ctx, DragTarget target, float x_dip, bool allow_ripple) {
    const float u = ctx->compositor.settings_slider_x_to_unit(target, x_dip);
    if (target == DragTarget::BassSlider) {
        ctx->settings.bass_intensity = u * 2.0f;
        ctx->compositor.set_settings(ctx->settings);
        if (allow_ripple) {
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - ctx->last_preview_ripple).count() >= 300) {
                ctx->last_preview_ripple = now;
                ctx->compositor.trigger_preview_ripple(0.85f);
            }
        }
    } else if (target == DragTarget::BassFreqSlider) {
        ctx->settings.bass_frequency = u;
        ctx->audio_beat.set_frequency(u);
        ctx->compositor.set_settings(ctx->settings);
    } else if (target == DragTarget::GlassSlider) {
        ctx->settings.glass_transparency = u;
        ctx->compositor.set_settings(ctx->settings);
    }
    set_anim_rate(hwnd, ctx, 2);
}

void toggle_windows_startup(HWND hwnd, AppContext* ctx) {
    const bool desired = !ctx->settings.start_with_windows;
    if (AppSettingsStore::set_startup_enabled(desired)) {
        ctx->settings.start_with_windows = desired;
        ctx->compositor.set_settings(ctx->settings);
        set_anim_rate(hwnd, ctx, 2);
    }
}

void show_tray_menu(HWND hwnd, AppContext* ctx) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const UpdateInfo upd = ctx->updater.snapshot();
    const std::wstring upd_label = (upd.state == UpdateState::Available && !upd.latest_version.empty())
        ? (L"Update Available (v" + upd.latest_version + L")...")
        : L"Check for Updates...";

    AppendMenuW(menu, MF_STRING, kCmdTraySettings, L"Settings...");
    AppendMenuW(menu, MF_STRING, kCmdTrayCheckUpdates, upd_label.c_str());
    AppendMenuW(menu, MF_STRING | (ctx->settings.start_with_windows ? MF_CHECKED : MF_UNCHECKED),
                kCmdTrayStartup, L"Start with Windows");
    AppendMenuW(menu, MF_STRING | (ctx->compositor.is_screenshot_frozen() ? MF_CHECKED : MF_UNCHECKED),
                kCmdTrayFreeze, L"Screenshot Freeze (Ctrl+Shift+P)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdTrayExit, L"Exit Liquid Notch");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    const UINT cmd = TrackPopupMenu(
        menu, TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_RETURNCMD,
        pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);

    switch (cmd) {
    case kCmdTraySettings:
        open_pinned_settings(hwnd, ctx);
        break;
    case kCmdTrayCheckUpdates:
        if (upd.state == UpdateState::Available) {
            open_pinned_update_banner(hwnd, ctx);
        } else {
            ctx->updater.check_for_updates(true);
            open_pinned_update_banner(hwnd, ctx);
        }
        break;
    case kCmdTrayStartup:
        toggle_windows_startup(hwnd, ctx);
        break;
    case kCmdTrayFreeze:
        ctx->compositor.toggle_screenshot_mode(hwnd);
        set_anim_rate(hwnd, ctx, 2);
        break;
    case kCmdTrayExit:
        DestroyWindow(hwnd);
        break;
    default:
        break;
    }
}

void update_cursor_and_hover(HWND hwnd, AppContext* ctx) {
    POINT pt{};
    if (!GetCursorPos(&pt)) return;

    const float lx = static_cast<float>(pt.x - ctx->win_x) / ctx->dpi_scale;
    const float ly = static_cast<float>(pt.y - ctx->win_y) / ctx->dpi_scale;

    ctx->compositor.set_eye_gaze_dip(lx, ly);

    const bool lbtn_down    = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    const bool fresh_lclick = lbtn_down && !ctx->prev_lbtn_down;
    ctx->prev_lbtn_down     = lbtn_down;

    const bool external_drag =
        lbtn_down &&
        ctx->active_drag == DragTarget::None &&
        !ctx->hovered;

    const bool inside = !external_drag && ctx->compositor.hit_test_dip(lx, ly);

    if (inside || ctx->active_drag != DragTarget::None) {
        set_click_through(hwnd, ctx, false);
        ctx->compositor.set_cursor_dip(lx, ly, true);
        if (!ctx->hovered) {
            ctx->hovered = true;
            ctx->compositor.set_state(NotchState::Expanded);
            set_anim_rate(hwnd, ctx, 2);
        }
    } else {
        set_click_through(hwnd, ctx, true);

        if (ctx->update_pinned) {
            ctx->compositor.set_cursor_dip(0.0f, 0.0f, false);
            return;
        }

        if (ctx->settings_pinned) {
            ctx->compositor.set_cursor_dip(0.0f, 0.0f, false);
            if (fresh_lclick && std::chrono::steady_clock::now() >= ctx->pin_grace_until) {
                ctx->settings_pinned = false;
                ctx->hovered = false;
                ctx->compositor.set_state(NotchState::Compact);
                set_anim_rate(hwnd, ctx, 2);
            }
            return;
        }

        if (ctx->hovered) {
            ctx->hovered = false;
            ctx->compositor.set_cursor_dip(0.0f, 0.0f, false);
            ctx->compositor.set_state(NotchState::Compact);
            set_anim_rate(hwnd, ctx, 2);
        }
    }
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* ctx = reinterpret_cast<AppContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_MOUSEMOVE: {
        if (!ctx) break;
        const float x = GET_X_LPARAM(lp) / ctx->dpi_scale;
        const float y = GET_Y_LPARAM(lp) / ctx->dpi_scale;
        ctx->compositor.set_cursor_dip(x, y, true);

        if (ctx->active_drag == DragTarget::MediaSlider) {
            const double sec = ctx->compositor.slider_x_to_seconds(x);
            const auto snap = ctx->media.snapshot();
            const float frac = (snap.duration_sec > 0.0)
                ? static_cast<float>(sec / snap.duration_sec)
                : 0.0f;
            ctx->compositor.set_scrub_preview(true, frac);
            set_anim_rate(hwnd, ctx, 2);
        } else if (ctx->active_drag == DragTarget::BassSlider ||
                   ctx->active_drag == DragTarget::BassFreqSlider ||
                   ctx->active_drag == DragTarget::GlassSlider) {
            apply_settings_slider(hwnd, ctx, ctx->active_drag, x, true);
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!ctx) break;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        const float lx = static_cast<float>(pt.x - ctx->win_x) / ctx->dpi_scale;
        const float ly = static_cast<float>(pt.y - ctx->win_y) / ctx->dpi_scale;
        if (ctx->compositor.hit_test_lyrics_pane_dip(lx, ly)) {
            const float steps = static_cast<float>(GET_WHEEL_DELTA_WPARAM(wp)) / static_cast<float>(WHEEL_DELTA);
            ctx->compositor.scroll_lyrics(steps);
            set_anim_rate(hwnd, ctx, 2);
            return 0;
        }
        break;
    }

    case WM_LBUTTONDOWN: {
        if (!ctx) break;
        const float x = GET_X_LPARAM(lp) / ctx->dpi_scale;
        const float y = GET_Y_LPARAM(lp) / ctx->dpi_scale;

        if (ctx->compositor.hit_test_update_accept_dip(x, y)) {
            ctx->updater.start_install();
            set_anim_rate(hwnd, ctx, 2);
            return 0;
        }
        if (ctx->compositor.hit_test_update_later_dip(x, y)) {
            ctx->update_pinned = false;
            ctx->hovered = false;
            ctx->compositor.set_update_banner_open(false);
            ctx->compositor.set_state(NotchState::Compact);
            set_anim_rate(hwnd, ctx, 2);
            return 0;
        }

        if (ctx->compositor.hit_test_gear_dip(x, y)) {
            if (!ctx->compositor.is_settings_open()) {
                open_pinned_settings(hwnd, ctx);
            } else {
                ctx->settings_pinned = false;
                ctx->compositor.set_settings_open(false);
                set_anim_rate(hwnd, ctx, 2);
            }
            return 0;
        }

        if (ctx->compositor.hit_test_startup_toggle_dip(x, y)) {
            toggle_windows_startup(hwnd, ctx);
            return 0;
        }

        if (ctx->compositor.hit_test_check_updates_dip(x, y)) {
            const UpdateInfo upd = ctx->updater.snapshot();
            if (upd.state == UpdateState::Available) {
                open_pinned_update_banner(hwnd, ctx);
                ctx->updater.start_install();
            } else if (upd.state != UpdateState::Checking) {
                ctx->updater.check_for_updates(true);
            }
            set_anim_rate(hwnd, ctx, 2);
            return 0;
        }

        const DragTarget target = ctx->compositor.hit_test_drag_dip(x, y);
        if (target != DragTarget::None) {
            ctx->active_drag = target;
            SetCapture(hwnd);
            if (target == DragTarget::MediaSlider) {
                const double sec = ctx->compositor.slider_x_to_seconds(x);
                const auto snap = ctx->media.snapshot();
                const float frac = (snap.duration_sec > 0.0)
                    ? static_cast<float>(sec / snap.duration_sec)
                    : 0.0f;
                ctx->compositor.set_scrub_preview(true, frac);
                set_anim_rate(hwnd, ctx, 2);
            } else {
                apply_settings_slider(hwnd, ctx, target, x, true);
            }
            return 0;
        }

        const MediaCommand cmd = ctx->compositor.click_button_dip(x, y);
        if (cmd != MediaCommand::None) {
            ctx->media.send_command(cmd);
            return 0;
        }

        if (auto seek_sec = ctx->compositor.click_lyric_dip(x, y)) {
            ctx->compositor.commit_seek(*seek_sec, true);
            ctx->media.send_command(MediaCommand::SeekAndPlay, *seek_sec);
            set_anim_rate(hwnd, ctx, 2);
            return 0;
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (!ctx || ctx->active_drag == DragTarget::None) break;
        const float x = GET_X_LPARAM(lp) / ctx->dpi_scale;
        const DragTarget finished = ctx->active_drag;
        ctx->active_drag = DragTarget::None;
        ReleaseCapture();

        if (finished == DragTarget::MediaSlider) {
            const double seek_sec = ctx->compositor.slider_x_to_seconds(x);
            ctx->compositor.commit_seek(seek_sec, false);
            ctx->media.send_command(MediaCommand::Seek, seek_sec);
        } else {
            apply_settings_slider(hwnd, ctx, finished, x, false);
            AppSettingsStore::save_sliders(ctx->settings);
            if (finished == DragTarget::BassSlider || finished == DragTarget::BassFreqSlider) {
                // Emits a confirmation ripple only when frequency > 0% and intensity > 0%
                ctx->compositor.trigger_preview_ripple(0.90f);
            }
        }
        update_cursor_and_hover(hwnd, ctx);
        set_anim_rate(hwnd, ctx, 2);
        return 0;
    }

    case kMsgTrayIcon: {
        if (!ctx) break;
        const UINT ev = LOWORD(lp);
        if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
            show_tray_menu(hwnd, ctx);
        } else if (ev == WM_LBUTTONUP) {
            if (ctx->compositor.is_settings_open()) {
                ctx->settings_pinned = false;
                ctx->hovered = false;
                ctx->compositor.set_state(NotchState::Compact);
                set_anim_rate(hwnd, ctx, 2);
            } else {
                open_pinned_settings(hwnd, ctx);
            }
        }
        return 0;
    }

    case WM_HOTKEY: {
        if (ctx && wp == kHotkeyScreenshot) {
            ctx->compositor.toggle_screenshot_mode(hwnd);
            set_anim_rate(hwnd, ctx, 2);
        }
        return 0;
    }

    case kMsgMediaUpdated: {
        if (!ctx) break;
        const MediaInfo snap = ctx->media.snapshot();
        ctx->compositor.set_media_info(snap);
        ctx->lyrics.request_track(snap.title, snap.artist, snap.duration_sec, snap.has_session);
        set_anim_rate(hwnd, ctx, 2);
        return 0;
    }

    case kMsgLyricsUpdated: {
        if (!ctx) break;
        ctx->compositor.set_lyrics(ctx->lyrics.snapshot());
        set_anim_rate(hwnd, ctx, 2);
        return 0;
    }

    case kMsgUpdateStatus: {
        if (!ctx) break;
        const UpdateInfo info = ctx->updater.snapshot();
        ctx->compositor.set_update_info(info);

        if (info.state == UpdateState::Available &&
            !info.latest_version.empty() &&
            (info.triggered_manually || info.latest_version != ctx->prompted_update_ver) &&
            !is_fullscreen_active(hwnd))
        {
            ctx->prompted_update_ver = info.latest_version;
            open_pinned_update_banner(hwnd, ctx);
            ctx->compositor.trigger_preview_ripple(0.70f);
        }
        set_anim_rate(hwnd, ctx, 2);
        return 0;
    }

    case kMsgUpdateReadyToRestart: {
        DestroyWindow(hwnd);
        return 0;
    }

    case WM_TIMER: {
        if (!ctx) break;
        if (wp == kTimerAnim) {
            auto now = std::chrono::steady_clock::now();
            float dt = std::chrono::duration<float>(now - ctx->last_tick).count();
            ctx->last_tick = now;

            const int next_rate = ctx->compositor.update(dt, ctx->audio_beat.snapshot());
            set_anim_rate(hwnd, ctx, next_rate);
        } else if (wp == kTimerCursor) {
            update_cursor_and_hover(hwnd, ctx);
            if (ctx->anim_rate == 0) {
                const int next_rate = ctx->compositor.update(0.016f, ctx->audio_beat.snapshot());
                if (next_rate > 0) set_anim_rate(hwnd, ctx, next_rate);
            }
        } else if (wp == kTimerUpdateInitial) {
            KillTimer(hwnd, kTimerUpdateInitial);
            ctx->updater.check_for_updates(false);
        } else if (wp == kTimerUpdateRepeat) {
            ctx->updater.check_for_updates(false);
        } else if (wp == kTimerIdleHouse) {
            if (is_fullscreen_active(hwnd)) {
                ctx->hovered = false;
                ctx->settings_pinned = false;
                if (!ctx->update_pinned) {
                    set_click_through(hwnd, ctx, true);
                    ctx->compositor.set_state(NotchState::Hidden);
                    set_anim_rate(hwnd, ctx, 2);
                }
            } else if (!ctx->hovered && !ctx->settings_pinned && !ctx->update_pinned && ctx->active_drag == DragTarget::None) {
                ctx->compositor.set_state(NotchState::Compact);
            }
        }
        return 0;
    }

    case WM_DESTROY:
        UnregisterHotKey(hwnd, kHotkeyScreenshot);
        if (ctx) {
            Shell_NotifyIconW(NIM_DELETE, &ctx->tray_nid);
            if (ctx->tray_icon) DestroyIcon(ctx->tray_icon);
            ctx->media.stop();
            ctx->lyrics.stop();
            ctx->audio_beat.stop();
            ctx->updater.stop();
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
} // namespace

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, PWSTR, int) {
    AppUpdater::handle_startup_cleanup();

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    const wchar_t* kClassName = L"LiquidNotchWindowClass";
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT |
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClassName, L"LiquidNotch", WS_POPUP,
        0, 0, 100, 100,
        nullptr, nullptr, hinst, nullptr);

    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);

    const float dpi_scale = static_cast<float>(GetDpiForWindow(hwnd)) / 96.0f;
    const int win_w = static_cast<int>(std::ceil(NotchCompositor::kCanvasWidthDip * dpi_scale));
    const int win_h = static_cast<int>(std::ceil(NotchCompositor::kCanvasHeightDip * dpi_scale));
    const int screen_w = GetSystemMetrics(SM_CXSCREEN);
    const int win_x = (screen_w - win_w) / 2;
    const int win_y = 0;

    SetWindowPos(hwnd, HWND_TOPMOST, win_x, win_y, win_w, win_h, SWP_NOACTIVATE);

    auto ctx = std::make_unique<AppContext>();
    ctx->dpi_scale = dpi_scale;
    ctx->win_x = win_x;
    ctx->win_y = win_y;
    ctx->settings = AppSettingsStore::load();
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(ctx.get()));

    ctx->audio_beat.set_frequency(ctx->settings.bass_frequency);
    ctx->compositor.set_settings(ctx->settings);
    ctx->compositor.initialize(hwnd, dpi_scale, win_x, win_y, win_w, win_h);
    ctx->media.start(hwnd);
    ctx->lyrics.start(hwnd);
    ctx->audio_beat.start();
    ctx->updater.start(hwnd);

    ctx->tray_icon = create_notch_tray_icon();
    ctx->tray_nid.cbSize = sizeof(ctx->tray_nid);
    ctx->tray_nid.hWnd = hwnd;
    ctx->tray_nid.uID = kTrayIconId;
    ctx->tray_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    ctx->tray_nid.uCallbackMessage = kMsgTrayIcon;
    ctx->tray_nid.hIcon = ctx->tray_icon;
    lstrcpynW(ctx->tray_nid.szTip, L"Liquid Notch", _countof(ctx->tray_nid.szTip));
    Shell_NotifyIconW(NIM_ADD, &ctx->tray_nid);

    RegisterHotKey(hwnd, kHotkeyScreenshot, MOD_CONTROL | MOD_SHIFT, 'P');
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetTimer(hwnd, kTimerCursor, 10, nullptr);
    SetTimer(hwnd, kTimerIdleHouse, 400, nullptr);
    SetTimer(hwnd, kTimerUpdateInitial, 5000, nullptr);
    SetTimer(hwnd, kTimerUpdateRepeat, 6 * 60 * 60 * 1000, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    CoUninitialize();
    return static_cast<int>(msg.wParam);
}