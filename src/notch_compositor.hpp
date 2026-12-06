#pragma once
#include "app_settings.hpp"
#include "app_updater.hpp"
#include "audio_beat_watcher.hpp"
#include "desktop_capture.hpp"
#include "lyrics_watcher.hpp"
#include "media_watcher.hpp"
#include "spring.hpp"

#include <windows.h>
#include <unknwn.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>
#include <wincodec.h>
#include <winrt/base.h>

#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

enum class NotchState { Compact, Expanded, Hidden };
enum class DragTarget { None, MediaSlider, BassSlider, BassFreqSlider, GlassSlider };

class NotchCompositor {
public:
    static constexpr float kCanvasWidthDip  = 680.0f;
    static constexpr float kCanvasHeightDip = 252.0f;

    void initialize(HWND hwnd, float dpi_scale, int win_x, int win_y, int win_w, int win_h);
    void set_state(NotchState state);
    void set_media_info(const MediaInfo& info);
    void set_lyrics(const LyricsData& lyrics);
    void set_cursor_dip(float x, float y, bool inside_canvas);
    void set_eye_gaze_dip(float lx, float ly);

    // User settings & live preview controls
    void set_settings(const NotchSettings& settings);
    const NotchSettings& settings() const noexcept { return m_settings; }
    void set_settings_open(bool open);
    bool is_settings_open() const noexcept { return m_settings_open; }
    void trigger_preview_ripple(float strength = 0.85f);

    // In-notch auto-update notification banner
    void set_update_info(const UpdateInfo& info);
    const UpdateInfo& update_info() const noexcept { return m_update; }
    void set_update_banner_open(bool open);
    bool is_update_banner_open() const noexcept { return m_update_banner_open; }

    // Ctrl+Shift+P toggles frozen screenshot-visible mode vs. continuous real-time refraction
    void toggle_screenshot_mode(HWND hwnd);
    bool is_screenshot_frozen() const noexcept { return m_screenshot_freeze; }

    // Returns: 0 = idle, 1 = 60Hz active playback, 2 = 120Hz spring morph / scroll
    int update(float dt, const AudioBeatSnapshot& beat, bool force_render = false);

    bool hit_test_dip(float x, float y) const noexcept;
    MediaCommand click_button_dip(float x, float y) const noexcept;

    // Unified slider hit-testing (media scrubber + settings sliders)
    DragTarget hit_test_drag_dip(float x, float y) const noexcept;
    double slider_x_to_seconds(float x) const noexcept;
    float settings_slider_x_to_unit(DragTarget target, float x) const noexcept;
    void set_scrub_preview(bool active, float fraction);
    void commit_seek(double seek_sec, bool start_playing = false);

    // Settings & Update buttons
    bool hit_test_gear_dip(float x, float y) const noexcept;
    bool hit_test_startup_toggle_dip(float x, float y) const noexcept;
    bool hit_test_check_updates_dip(float x, float y) const noexcept;
    bool hit_test_update_accept_dip(float x, float y) const noexcept;
    bool hit_test_update_later_dip(float x, float y) const noexcept;

    // Scrollable & click-to-seek lyrics pane
    bool hit_test_lyrics_pane_dip(float x, float y) const noexcept;
    void scroll_lyrics(float wheel_steps);
    std::optional<double> click_lyric_dip(float x, float y) noexcept;

private:
    struct BeatRipple {
        float age = 2.0f;
        float strength = 0.0f;
    };

    struct MeasuredLyric {
        double time_sec = 0.0;
        std::wstring text;
        float y_top = 0.0f;
        float height = 18.0f;
    };

    void create_device_and_swapchain(HWND hwnd, int win_x, int win_y, int win_w, int win_h);
    void create_shaders_and_buffers();
    void create_d2d_resources();
    void create_text_formats();
    void update_targets();
    void decode_album_art(const std::vector<uint8_t>& bytes);
    void rebuild_lyric_layouts();
    bool step_backdrop_capture();

    bool has_media_layout() const noexcept;
    bool waves_enabled() const noexcept;
    float measure_compact_title_width(const std::wstring& title) const;
    D2D1_RECT_F slider_bounds_dip() const noexcept;
    D2D1_RECT_F lyrics_pane_bounds_dip() const noexcept;
    D2D1_RECT_F media_button_rect_dip(int index) const noexcept;
    D2D1_RECT_F gear_button_rect_dip() const noexcept;
    D2D1_RECT_F settings_slider_rect_dip(int row) const noexcept; // 0 = intensity, 1 = frequency, 2 = glass
    D2D1_RECT_F startup_row_rect_dip() const noexcept;
    D2D1_RECT_F check_updates_btn_rect_dip() const noexcept;
    D2D1_RECT_F update_accept_btn_rect_dip() const noexcept;
    D2D1_RECT_F update_later_btn_rect_dip() const noexcept;
    double live_position_seconds() const noexcept;
    int active_lyric_index() const noexcept;
    int hovered_lyric_index() const noexcept;

    void render_frame();
    void render_compact_surface();
    void render_liquid_glass_passes();
    void render_ui_overlay();
    void render_settings_panel(ID2D1DeviceContext* dc, float left, float top, float w, float h, float alpha);
    void render_update_banner(ID2D1DeviceContext* dc, float left, float top, float w, float h, float alpha);
    void draw_gear_button(ID2D1DeviceContext* dc, float alpha);
    void draw_text_shadowed(
        ID2D1DeviceContext* dc,
        const std::wstring& text,
        IDWriteTextFormat* fmt,
        float x, float y, float max_w, float max_h,
        ID2D1Brush* fg_brush,
        ID2D1Brush* shadow_brush);

    HWND m_hwnd = nullptr;
    float m_dpi_scale = 1.0f;
    int m_win_w = 1;
    int m_win_h = 1;
    NotchState m_state = NotchState::Compact;
    MediaInfo m_media{};
    LyricsData m_lyrics{};
    NotchSettings m_settings{};
    UpdateInfo m_update{};
    bool m_settings_open = false;
    bool m_update_banner_open = false;

    // Direct3D 11 + DirectComposition
    winrt::com_ptr<ID3D11Device> m_d3d_device;
    winrt::com_ptr<ID3D11DeviceContext> m_d3d_ctx;
    winrt::com_ptr<IDXGISwapChain1> m_swapchain;
    winrt::com_ptr<ID3D11RenderTargetView> m_backbuf_rtv;
    winrt::com_ptr<IDCompositionDevice> m_dcomp_device;
    winrt::com_ptr<IDCompositionTarget> m_dcomp_target;
    winrt::com_ptr<IDCompositionVisual> m_dcomp_visual;

    // Desktop capture & blur targets
    DesktopCapture m_capture;
    bool m_screenshot_freeze = false;

    winrt::com_ptr<ID3D11Texture2D> m_blur_temp_tex;
    winrt::com_ptr<ID3D11RenderTargetView> m_blur_temp_rtv;
    winrt::com_ptr<ID3D11ShaderResourceView> m_blur_temp_srv;
    winrt::com_ptr<ID3D11Texture2D> m_blur_tex;
    winrt::com_ptr<ID3D11RenderTargetView> m_blur_rtv;
    winrt::com_ptr<ID3D11ShaderResourceView> m_blur_srv;

    // HLSL shaders & buffers
    winrt::com_ptr<ID3D11VertexShader> m_vs;
    winrt::com_ptr<ID3D11PixelShader> m_ps_blur;
    winrt::com_ptr<ID3D11PixelShader> m_ps_glass;
    winrt::com_ptr<ID3D11Buffer> m_cb_blur;
    winrt::com_ptr<ID3D11Buffer> m_cb_glass;
    winrt::com_ptr<ID3D11SamplerState> m_sampler_linear;
    winrt::com_ptr<ID3D11BlendState> m_blend_none;

    // Direct2D / DirectWrite / WIC
    winrt::com_ptr<ID2D1Factory1> m_d2d_factory;
    winrt::com_ptr<ID2D1Device> m_d2d_device;
    winrt::com_ptr<ID2D1DeviceContext> m_d2d_ctx;
    winrt::com_ptr<ID2D1Bitmap1> m_d2d_target;
    winrt::com_ptr<ID3D11Texture2D> m_compact_tex;
    winrt::com_ptr<ID3D11ShaderResourceView> m_compact_srv;
    winrt::com_ptr<ID2D1Bitmap1> m_d2d_compact_target;
    winrt::com_ptr<IDWriteFactory> m_dwrite_factory;
    winrt::com_ptr<IDWriteTextFormat> m_font_compact;
    winrt::com_ptr<IDWriteTextFormat> m_font_title;
    winrt::com_ptr<IDWriteTextFormat> m_font_sub;
    winrt::com_ptr<IDWriteTextFormat> m_font_value;
    winrt::com_ptr<IDWriteTextFormat> m_font_btn;
    winrt::com_ptr<IDWriteTextFormat> m_font_lyric;
    winrt::com_ptr<IDWriteTextFormat> m_font_lyric_active;
    winrt::com_ptr<IWICImagingFactory> m_wic_factory;
    winrt::com_ptr<IWICFormatConverter> m_album_wic;
    winrt::com_ptr<ID2D1Bitmap> m_album_bitmap;
    uint64_t m_loaded_thumb_id = 0;

    // Spring-driven flush notch geometry (DIPs)
    SpringFloat m_width;
    SpringFloat m_height;
    SpringFloat m_ear_r;
    SpringFloat m_bot_r;
    SpringFloat m_offset_y;
    SpringFloat m_expand_t;
    SpringFloat m_media_morph;
    SpringFloat m_disc_z;
    SpringFloat m_startup_knob;
    std::wstring m_display_title;
    bool m_was_playing_compact = false;

    // Lyrics scrolling & measured layouts
    std::vector<MeasuredLyric> m_measured_lyrics;
    float m_lyrics_content_h = 0.0f;
    SpringFloat m_lyrics_scroll_y;
    std::chrono::steady_clock::time_point m_lyrics_manual_until{};

    // Idle blinking & cursor-tracking eyes (stored in 0.1-DIP units)
    SpringFloat m_eye_look_x;
    SpringFloat m_eye_look_y;
    float m_blink_timer = 3.2f;
    float m_blink_progress = 0.0f;
    bool m_is_blinking = false;

    // Audio beat, wave & vinyl rotation
    uint32_t m_last_beat_count = 0;
    float m_audio_level = 0.0f;
    float m_bass_level = 0.0f;
    float m_beat_glow = 0.0f;
    float m_wave_phase = 0.0f;
    float m_disc_angle_deg = 0.0f;
    float m_time_sec = 0.0f;
    std::array<BeatRipple, 6> m_ripples{};
    size_t m_next_ripple = 0;

    // Pointer & scrubber state
    float m_cursor_x = 0.0f;
    float m_cursor_y = 0.0f;
    bool m_cursor_inside = false;
    bool m_scrubbing = false;
    float m_scrub_fraction = 0.0f;
    bool m_seek_lock_active = false;
    bool m_seek_lock_playing = false;
    std::chrono::steady_clock::time_point m_seek_lock_until{};
    bool m_needs_redraw = true;
};