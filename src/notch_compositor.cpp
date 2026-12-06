#include "notch_compositor.hpp"
#include "liquid_glass_shaders.hpp"

#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>

using namespace winrt;

namespace {
constexpr float kTwoPi = 6.2831853f;
constexpr float kLeftPaneWidthDip = 312.0f;
constexpr float kLyricWrapWidthDip = 250.0f;

struct alignas(16) BlurConstants {
    float dir_x, dir_y, scale, pad;
};

struct alignas(16) GlassConstants {
    float canvas_w, canvas_h, dpi_scale, time_sec;
    float crop_off_x, crop_off_y, crop_w, crop_h;
    float notch_cx, notch_top, notch_hw, notch_h;
    float ear_r, bot_r, expand_t, beat_glow;
    float morph_t, compact_alpha, wave_intensity, glass_transparency;
    float ripples[6][4];
};

bool pt_in_rect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

bool is_update_busy(UpdateState st) noexcept {
    return st == UpdateState::Downloading ||
           st == UpdateState::Verifying ||
           st == UpdateState::Installing ||
           st == UpdateState::Restarting;
}

com_ptr<ID3DBlob> compile_hlsl(const char* entry, const char* target) {
    com_ptr<ID3DBlob> code, errs;
    HRESULT hr = D3DCompile(
        kLiquidGlassHLSL, std::strlen(kLiquidGlassHLSL),
        "LiquidGlass.hlsl", nullptr, nullptr,
        entry, target,
        D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
        code.put(), errs.put());
    if (FAILED(hr)) {
        if (errs) OutputDebugStringA(static_cast<const char*>(errs->GetBufferPointer()));
        check_hresult(hr);
    }
    return code;
}
} // namespace

void NotchCompositor::initialize(HWND hwnd, float dpi_scale, int win_x, int win_y, int win_w, int win_h) {
    m_hwnd = hwnd;
    m_dpi_scale = dpi_scale;
    m_win_w = win_w;
    m_win_h = win_h;

    m_update.current_version = AppUpdater::current_version_wide();

    m_width.snap(104.0f);
    m_height.snap(24.0f);
    m_ear_r.snap(8.5f);
    m_bot_r.snap(12.0f);
    m_offset_y.snap(0.0f);
    m_expand_t.snap(0.0f);
    m_media_morph.snap(0.0f);
    m_disc_z.snap(0.0f);
    m_startup_knob.snap(m_settings.start_with_windows ? 100.0f : 0.0f);
    m_lyrics_scroll_y.snap(0.0f);
    m_eye_look_x.snap(0.0f);
    m_eye_look_y.snap(0.0f);

    m_width.stiffness        = 300.0f; m_width.damping        = 29.0f;
    m_height.stiffness       = 300.0f; m_height.damping       = 29.0f;
    m_ear_r.stiffness        = 300.0f; m_ear_r.damping        = 29.0f;
    m_bot_r.stiffness        = 300.0f; m_bot_r.damping        = 29.0f;
    m_expand_t.stiffness     = 270.0f; m_expand_t.damping     = 30.0f;
    m_media_morph.stiffness  = 145.0f; m_media_morph.damping  = 23.0f;
    m_startup_knob.stiffness = 320.0f; m_startup_knob.damping = 26.0f;

    m_disc_z.stiffness = 260.0f;
    m_disc_z.damping   = 14.0f;

    m_lyrics_scroll_y.stiffness = 170.0f;
    m_lyrics_scroll_y.damping   = 26.0f;

    m_eye_look_x.stiffness = 125.0f; m_eye_look_x.damping = 22.5f;
    m_eye_look_y.stiffness = 125.0f; m_eye_look_y.damping = 22.5f;

    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(m_wic_factory.put()));

    create_device_and_swapchain(hwnd, win_x, win_y, win_w, win_h);
    create_shaders_and_buffers();
    create_d2d_resources();
    create_text_formats();

    m_capture.acquire_if_dirty(m_d3d_ctx.get());
    render_frame();
}

void NotchCompositor::create_device_and_swapchain(HWND hwnd, int win_x, int win_y, int win_w, int win_h) {
    HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY);
    com_ptr<IDXGIAdapter1> adapter;
    com_ptr<IDXGIOutput1> output;
    RECT mon_rect{};
    const bool found_output = DesktopCapture::find_adapter_for_monitor(mon, adapter, output, mon_rect);

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };

    check_hresult(D3D11CreateDevice(
        found_output ? adapter.get() : nullptr,
        found_output ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
        nullptr, flags, levels, _countof(levels), D3D11_SDK_VERSION,
        m_d3d_device.put(), nullptr, m_d3d_ctx.put()));

    auto dxgi_device = m_d3d_device.as<IDXGIDevice>();
    com_ptr<IDXGIAdapter> dxgi_adapter;
    check_hresult(dxgi_device->GetAdapter(dxgi_adapter.put()));
    com_ptr<IDXGIFactory2> dxgi_factory;
    check_hresult(dxgi_adapter->GetParent(IID_PPV_ARGS(dxgi_factory.put())));

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = static_cast<UINT>(win_w);
    scd.Height = static_cast<UINT>(win_h);
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    scd.BufferCount = 2;
    scd.SampleDesc = { 1, 0 };
    scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;

    check_hresult(dxgi_factory->CreateSwapChainForComposition(
        m_d3d_device.get(), &scd, nullptr, m_swapchain.put()));

    com_ptr<ID3D11Texture2D> backbuf;
    check_hresult(m_swapchain->GetBuffer(0, IID_PPV_ARGS(backbuf.put())));
    check_hresult(m_d3d_device->CreateRenderTargetView(backbuf.get(), nullptr, m_backbuf_rtv.put()));

    check_hresult(DCompositionCreateDevice(dxgi_device.get(), IID_PPV_ARGS(m_dcomp_device.put())));
    check_hresult(m_dcomp_device->CreateTargetForHwnd(hwnd, TRUE, m_dcomp_target.put()));
    check_hresult(m_dcomp_device->CreateVisual(m_dcomp_visual.put()));
    check_hresult(m_dcomp_visual->SetContent(m_swapchain.get()));
    check_hresult(m_dcomp_target->SetRoot(m_dcomp_visual.get()));
    check_hresult(m_dcomp_device->Commit());

    if (found_output) {
        m_capture.initialize(m_d3d_device.get(), output.get(), mon_rect, win_x, win_y, win_w, win_h, 56);
    }

    const UINT bw = std::max<UINT>(16, static_cast<UINT>(m_capture.crop_width() / 2));
    const UINT bh = std::max<UINT>(16, static_cast<UINT>(m_capture.crop_height() / 2));
    D3D11_TEXTURE2D_DESC btd{};
    btd.Width = bw;
    btd.Height = bh;
    btd.MipLevels = 1;
    btd.ArraySize = 1;
    btd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    btd.SampleDesc = { 1, 0 };
    btd.Usage = D3D11_USAGE_DEFAULT;
    btd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    check_hresult(m_d3d_device->CreateTexture2D(&btd, nullptr, m_blur_temp_tex.put()));
    check_hresult(m_d3d_device->CreateRenderTargetView(m_blur_temp_tex.get(), nullptr, m_blur_temp_rtv.put()));
    check_hresult(m_d3d_device->CreateShaderResourceView(m_blur_temp_tex.get(), nullptr, m_blur_temp_srv.put()));

    check_hresult(m_d3d_device->CreateTexture2D(&btd, nullptr, m_blur_tex.put()));
    check_hresult(m_d3d_device->CreateRenderTargetView(m_blur_tex.get(), nullptr, m_blur_rtv.put()));
    check_hresult(m_d3d_device->CreateShaderResourceView(m_blur_tex.get(), nullptr, m_blur_srv.put()));
}

void NotchCompositor::create_shaders_and_buffers() {
    auto vs_blob    = compile_hlsl("VSMain",  "vs_5_0");
    auto blur_blob  = compile_hlsl("PSBlur",  "ps_5_0");
    auto glass_blob = compile_hlsl("PSGlass", "ps_5_0");

    check_hresult(m_d3d_device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, m_vs.put()));
    check_hresult(m_d3d_device->CreatePixelShader(blur_blob->GetBufferPointer(), blur_blob->GetBufferSize(), nullptr, m_ps_blur.put()));
    check_hresult(m_d3d_device->CreatePixelShader(glass_blob->GetBufferPointer(), glass_blob->GetBufferSize(), nullptr, m_ps_glass.put()));

    D3D11_BUFFER_DESC cbd{};
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    cbd.ByteWidth = sizeof(BlurConstants);
    check_hresult(m_d3d_device->CreateBuffer(&cbd, nullptr, m_cb_blur.put()));

    cbd.ByteWidth = sizeof(GlassConstants);
    check_hresult(m_d3d_device->CreateBuffer(&cbd, nullptr, m_cb_glass.put()));

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    check_hresult(m_d3d_device->CreateSamplerState(&sd, m_sampler_linear.put()));

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    check_hresult(m_d3d_device->CreateBlendState(&bd, m_blend_none.put()));
}

void NotchCompositor::create_d2d_resources() {
    D2D1_FACTORY_OPTIONS opts{};
    check_hresult(D2D1CreateFactory(
        D2D1_FACTORY_TYPE_SINGLE_THREADED,
        __uuidof(ID2D1Factory1), &opts, m_d2d_factory.put_void()));

    auto dxgi_device = m_d3d_device.as<IDXGIDevice>();
    check_hresult(m_d2d_factory->CreateDevice(dxgi_device.get(), m_d2d_device.put()));
    check_hresult(m_d2d_device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, m_d2d_ctx.put()));

    com_ptr<IDXGISurface> backbuf_surf;
    check_hresult(m_swapchain->GetBuffer(0, IID_PPV_ARGS(backbuf_surf.put())));

    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f * m_dpi_scale,
        96.0f * m_dpi_scale);
    check_hresult(m_d2d_ctx->CreateBitmapFromDxgiSurface(backbuf_surf.get(), &bp, m_d2d_target.put()));
    m_d2d_ctx->SetTarget(m_d2d_target.get());
    m_d2d_ctx->SetDpi(96.0f * m_dpi_scale, 96.0f * m_dpi_scale);

    D3D11_TEXTURE2D_DESC ctd{};
    ctd.Width = static_cast<UINT>(m_win_w);
    ctd.Height = static_cast<UINT>(m_win_h);
    ctd.MipLevels = 1;
    ctd.ArraySize = 1;
    ctd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    ctd.SampleDesc = { 1, 0 };
    ctd.Usage = D3D11_USAGE_DEFAULT;
    ctd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;

    check_hresult(m_d3d_device->CreateTexture2D(&ctd, nullptr, m_compact_tex.put()));
    check_hresult(m_d3d_device->CreateShaderResourceView(m_compact_tex.get(), nullptr, m_compact_srv.put()));

    auto compact_surf = m_compact_tex.as<IDXGISurface>();
    check_hresult(m_d2d_ctx->CreateBitmapFromDxgiSurface(compact_surf.get(), &bp, m_d2d_compact_target.put()));
}

void NotchCompositor::create_text_formats() {
    check_hresult(DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED,
        __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(m_dwrite_factory.put())));

    auto make_single_line = [&](float size, DWRITE_FONT_WEIGHT weight, com_ptr<IDWriteTextFormat>& out) {
        check_hresult(m_dwrite_factory->CreateTextFormat(
            L"Segoe UI", nullptr, weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            size, L"en-us", out.put()));
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

        com_ptr<IDWriteInlineObject> ellipsis;
        if (SUCCEEDED(m_dwrite_factory->CreateEllipsisTrimmingSign(out.get(), ellipsis.put()))) {
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            out->SetTrimming(&trim, ellipsis.get());
        }
    };

    auto make_lyric_fmt = [&](float size, DWRITE_FONT_WEIGHT weight, com_ptr<IDWriteTextFormat>& out) {
        check_hresult(m_dwrite_factory->CreateTextFormat(
            L"Segoe UI", nullptr, weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            size, L"en-us", out.put()));
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    };

    make_single_line(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, m_font_compact);
    m_font_compact->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

    make_single_line(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, m_font_title);
    make_single_line(11.0f, DWRITE_FONT_WEIGHT_NORMAL,    m_font_sub);

    make_single_line(11.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, m_font_value);
    m_font_value->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);

    make_single_line(11.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, m_font_btn);
    m_font_btn->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

    make_lyric_fmt(13.0f,   DWRITE_FONT_WEIGHT_MEDIUM,    m_font_lyric);
    make_lyric_fmt(14.5f,   DWRITE_FONT_WEIGHT_BOLD,      m_font_lyric_active);
}

bool NotchCompositor::has_media_layout() const noexcept {
    return m_media.has_session && !m_media.title.empty();
}

bool NotchCompositor::waves_enabled() const noexcept {
    return m_settings.bass_intensity > 0.01f && m_settings.bass_frequency > 0.005f;
}

float NotchCompositor::measure_compact_title_width(const std::wstring& title) const {
    if (title.empty() || !m_dwrite_factory || !m_font_compact) return 0.0f;
    com_ptr<IDWriteTextLayout> layout;
    if (FAILED(m_dwrite_factory->CreateTextLayout(
            title.c_str(), static_cast<UINT32>(title.size()),
            m_font_compact.get(), 500.0f, 24.0f, layout.put()))) {
        return 120.0f;
    }
    DWRITE_TEXT_METRICS tm{};
    if (FAILED(layout->GetMetrics(&tm))) return 120.0f;
    return tm.widthIncludingTrailingWhitespace;
}

void NotchCompositor::update_targets() {
    switch (m_state) {
    case NotchState::Compact: {
        const bool show_playing = has_media_layout() && m_media.is_playing;
        if (show_playing) {
            const float text_w = measure_compact_title_width(m_media.title);
            m_width.target = std::clamp(text_w + 36.0f, 104.0f, 340.0f);
        } else {
            m_width.target = 104.0f;
        }
        m_height.target   = 24.0f;
        m_ear_r.target    = 8.5f;
        m_bot_r.target    = 12.0f;
        m_offset_y.target = 0.0f;
        m_expand_t.target = 0.0f;
        break;
    }
    case NotchState::Expanded: {
        if (m_update_banner_open) {
            m_width.target  = 432.0f;
            m_height.target = 118.0f;
            m_ear_r.target  = 14.0f;
            m_bot_r.target  = 26.0f;
        } else if (m_settings_open) {
            m_width.target  = 436.0f;
            m_height.target = 224.0f;
            m_ear_r.target  = 15.0f;
            m_bot_r.target  = 28.0f;
        } else if (has_media_layout()) {
            m_width.target  = 616.0f;
            m_height.target = 148.0f;
            m_ear_r.target  = 15.0f;
            m_bot_r.target  = 28.0f;
        } else {
            m_width.target  = 348.0f;
            m_height.target = 112.0f;
            m_ear_r.target  = 13.0f;
            m_bot_r.target  = 24.0f;
        }
        m_offset_y.target = 0.0f;
        m_expand_t.target = 1.0f;
        break;
    }
    case NotchState::Hidden: {
        m_width.target    = 96.0f;
        m_height.target   = 18.0f;
        m_ear_r.target    = 6.0f;
        m_bot_r.target    = 9.0f;
        m_offset_y.target = -30.0f;
        m_expand_t.target = 0.0f;
        break;
    }
    }
    m_needs_redraw = true;
}

void NotchCompositor::decode_album_art(const std::vector<uint8_t>& bytes) {
    m_album_wic = nullptr;
    m_album_bitmap = nullptr;
    if (bytes.empty() || !m_wic_factory) return;

    com_ptr<IWICStream> stream;
    if (FAILED(m_wic_factory->CreateStream(stream.put()))) return;
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(bytes.data()), static_cast<DWORD>(bytes.size())))) return;

    com_ptr<IWICBitmapDecoder> decoder;
    if (FAILED(m_wic_factory->CreateDecoderFromStream(
            stream.get(), nullptr, WICDecodeMetadataCacheOnLoad, decoder.put()))) return;

    com_ptr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, frame.put()))) return;

    com_ptr<IWICFormatConverter> converter;
    if (FAILED(m_wic_factory->CreateFormatConverter(converter.put()))) return;
    if (FAILED(converter->Initialize(
            frame.get(), GUID_WICPixelFormat32bppPBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeMedianCut))) return;

    m_album_wic = converter;
}

void NotchCompositor::rebuild_lyric_layouts() {
    m_measured_lyrics.clear();
    m_lyrics_content_h = 0.0f;
    m_lyrics_scroll_y.snap(0.0f);
    m_lyrics_manual_until = {};

    if (!m_dwrite_factory || !m_font_lyric_active || m_lyrics.lines.empty()) return;

    float y = 26.0f;
    m_measured_lyrics.reserve(m_lyrics.lines.size());

    for (const auto& line : m_lyrics.lines) {
        float h = 20.0f;
        com_ptr<IDWriteTextLayout> layout;
        if (SUCCEEDED(m_dwrite_factory->CreateTextLayout(
                line.text.c_str(), static_cast<UINT32>(line.text.size()),
                m_font_lyric_active.get(), kLyricWrapWidthDip, 120.0f, layout.put()))) {
            DWRITE_TEXT_METRICS tm{};
            if (SUCCEEDED(layout->GetMetrics(&tm))) {
                h = std::max(19.0f, std::ceil(tm.height));
            }
        }
        m_measured_lyrics.push_back({ line.time_sec, line.text, y, h });
        y += h + 10.0f;
    }
    m_lyrics_content_h = y + 36.0f;
}

void NotchCompositor::set_state(NotchState state) {
    if (m_state == state) return;
    m_state = state;
    if (state != NotchState::Expanded) {
        m_settings_open = false;
        m_update_banner_open = false;
    }
    update_targets();
}

void NotchCompositor::set_settings(const NotchSettings& settings) {
    m_settings = settings;
    m_settings.bass_intensity     = std::clamp(m_settings.bass_intensity, 0.0f, 2.0f);
    m_settings.bass_frequency     = std::clamp(m_settings.bass_frequency, 0.0f, 1.0f);
    m_settings.glass_transparency = std::clamp(m_settings.glass_transparency, 0.0f, 1.0f);
    m_startup_knob.target         = m_settings.start_with_windows ? 100.0f : 0.0f;

    // Immediately silence any in-flight waves if Bass Wave Frequency or Intensity is turned to 0%
    if (!waves_enabled()) {
        for (auto& r : m_ripples) {
            r.age = 2.0f;
            r.strength = 0.0f;
        }
        m_beat_glow = 0.0f;
    }

    m_needs_redraw = true;
}

void NotchCompositor::set_settings_open(bool open) {
    if (open) m_update_banner_open = false;
    if (m_settings_open == open) {
        update_targets();
        return;
    }
    m_settings_open = open;
    update_targets();
}

void NotchCompositor::set_update_info(const UpdateInfo& info) {
    m_update = info;
    m_needs_redraw = true;
}

void NotchCompositor::set_update_banner_open(bool open) {
    if (open) m_settings_open = false;
    if (m_update_banner_open == open) {
        update_targets();
        return;
    }
    m_update_banner_open = open;
    update_targets();
}

void NotchCompositor::trigger_preview_ripple(float strength) {
    if (!waves_enabled()) return;
    const float str = std::clamp(strength, 0.45f, 1.0f);
    m_ripples[m_next_ripple] = { 0.0f, str };
    m_next_ripple = (m_next_ripple + 1) % m_ripples.size();
    m_beat_glow = std::max(m_beat_glow, str * 0.85f);
    m_needs_redraw = true;
}

void NotchCompositor::set_media_info(const MediaInfo& info) {
    const bool same_track =
        info.has_session && m_media.has_session &&
        info.title == m_media.title && info.artist == m_media.artist;

    const double prev_live_pos = live_position_seconds();
    const double prev_pos      = m_media.position_sec;
    const auto   prev_sync     = m_media.position_sync;

    m_media = info;

    if (!same_track) {
        m_seek_lock_active = false;
    } else if (m_seek_lock_active) {
        const auto now = std::chrono::steady_clock::now();
        const bool caught_up = std::fabs(info.position_sec - prev_live_pos) < 2.5;
        if (caught_up || now >= m_seek_lock_until) {
            m_seek_lock_active = false;
        } else {
            m_media.position_sec  = prev_pos;
            m_media.position_sync = prev_sync;
            if (m_seek_lock_playing) m_media.is_playing = true;
        }
    }

    if (m_media.thumbnail_id != m_loaded_thumb_id) {
        m_loaded_thumb_id = m_media.thumbnail_id;
        decode_album_art(m_media.thumbnail_bytes);
    }

    const bool title_changed = !m_media.title.empty() && m_media.title != m_display_title;
    if (!m_media.title.empty()) {
        m_display_title = m_media.title;
    }
    if (title_changed && m_media.is_playing && m_state == NotchState::Compact && waves_enabled()) {
        m_ripples[m_next_ripple] = { 0.0f, 0.50f };
        m_next_ripple = (m_next_ripple + 1) % m_ripples.size();
    }

    update_targets();
}

void NotchCompositor::set_lyrics(const LyricsData& lyrics) {
    m_lyrics = lyrics;
    rebuild_lyric_layouts();
    m_needs_redraw = true;
}

void NotchCompositor::set_cursor_dip(float x, float y, bool inside_canvas) {
    const bool changed =
        (m_cursor_inside != inside_canvas) ||
        (inside_canvas && (std::fabs(m_cursor_x - x) > 0.25f || std::fabs(m_cursor_y - y) > 0.25f));

    m_cursor_x = x;
    m_cursor_y = y;
    m_cursor_inside = inside_canvas;
    if (changed) {
        m_needs_redraw = true;
    }
}

void NotchCompositor::set_eye_gaze_dip(float lx, float ly) {
    const float dx = lx - (kCanvasWidthDip * 0.5f);
    const float dy = ly - 12.0f;

    m_eye_look_x.target = std::tanh(dx / 380.0f) * 90.0f;
    m_eye_look_y.target = (dy > 0.0f) ? (std::tanh(dy / 320.0f) * 30.0f) : 0.0f;
}

void NotchCompositor::toggle_screenshot_mode(HWND hwnd) {
    m_screenshot_freeze = !m_screenshot_freeze;
    if (m_screenshot_freeze) {
        m_capture.acquire_if_dirty(m_d3d_ctx.get());
        m_capture.set_paused(true);
        SetWindowDisplayAffinity(hwnd, WDA_NONE);
    } else {
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
        m_capture.set_paused(false);
    }
    m_needs_redraw = true;
}

bool NotchCompositor::step_backdrop_capture() {
    return m_capture.acquire_if_dirty(m_d3d_ctx.get());
}

D2D1_RECT_F NotchCompositor::slider_bounds_dip() const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float pane_right = has_media_layout()
        ? (left + kLeftPaneWidthDip - 14.0f)
        : (left + m_width.value - 22.0f);
    const float x0 = left + 88.0f;
    const float cy = m_offset_y.value + 76.0f;
    return D2D1::RectF(x0, cy - 11.0f, pane_right, cy + 11.0f);
}

D2D1_RECT_F NotchCompositor::lyrics_pane_bounds_dip() const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    return D2D1::RectF(
        left + kLeftPaneWidthDip + 10.0f,
        m_offset_y.value + 12.0f,
        left + m_width.value - 36.0f,
        m_offset_y.value + m_height.value - 12.0f);
}

D2D1_RECT_F NotchCompositor::media_button_rect_dip(int index) const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float panel_cx = has_media_layout()
        ? (left + 88.0f + (kLeftPaneWidthDip - 102.0f) * 0.5f)
        : (left + m_width.value * 0.5f);
    const float cx = panel_cx + (index - 1) * 42.0f;
    const float cy = m_offset_y.value + m_height.value - 32.0f;
    const float r  = (index == 1) ? 15.0f : 12.5f;
    return D2D1::RectF(cx - r, cy - r, cx + r, cy + r);
}

D2D1_RECT_F NotchCompositor::gear_button_rect_dip() const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float cx = left + m_width.value - 20.0f;
    const float cy = m_offset_y.value + 20.0f;
    constexpr float r = 12.5f;
    return D2D1::RectF(cx - r, cy - r, cx + r, cy + r);
}

D2D1_RECT_F NotchCompositor::settings_slider_rect_dip(int row) const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float x0 = left + 26.0f;
    const float x1 = left + m_width.value - 26.0f;
    const float cy = m_offset_y.value + 58.0f + static_cast<float>(row) * 38.0f;
    return D2D1::RectF(x0, cy - 11.0f, x1, cy + 11.0f);
}

D2D1_RECT_F NotchCompositor::startup_row_rect_dip() const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    return D2D1::RectF(
        left + 20.0f,
        m_offset_y.value + 151.0f,
        left + m_width.value - 20.0f,
        m_offset_y.value + 179.0f);
}

D2D1_RECT_F NotchCompositor::check_updates_btn_rect_dip() const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    return D2D1::RectF(
        left + m_width.value - 154.0f,
        m_offset_y.value + 185.0f,
        left + m_width.value - 24.0f,
        m_offset_y.value + 211.0f);
}

D2D1_RECT_F NotchCompositor::update_accept_btn_rect_dip() const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float mid  = left + m_width.value * 0.5f;
    return D2D1::RectF(left + 26.0f, m_offset_y.value + 72.0f, mid - 6.0f, m_offset_y.value + 101.0f);
}

D2D1_RECT_F NotchCompositor::update_later_btn_rect_dip() const noexcept {
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float mid  = left + m_width.value * 0.5f;
    return D2D1::RectF(mid + 6.0f, m_offset_y.value + 72.0f, left + m_width.value - 26.0f, m_offset_y.value + 101.0f);
}

double NotchCompositor::live_position_seconds() const noexcept {
    if (!m_media.has_session || m_media.duration_sec <= 0.0) return 0.0;
    double pos = m_media.position_sec;
    if (m_media.is_playing) {
        const double extra = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - m_media.position_sync).count();
        pos += std::max(0.0, extra);
    }
    return std::clamp(pos, 0.0, m_media.duration_sec);
}

int NotchCompositor::active_lyric_index() const noexcept {
    if (!m_lyrics.is_synced || m_measured_lyrics.empty()) return -1;
    const double pos = m_scrubbing
        ? (m_scrub_fraction * m_media.duration_sec)
        : live_position_seconds();

    int active = -1;
    for (int i = static_cast<int>(m_measured_lyrics.size()) - 1; i >= 0; --i) {
        if (pos + 0.12 >= m_measured_lyrics[static_cast<size_t>(i)].time_sec) {
            active = i;
            break;
        }
    }
    return active;
}

int NotchCompositor::hovered_lyric_index() const noexcept {
    if (m_state != NotchState::Expanded || m_settings_open || m_update_banner_open ||
        !has_media_layout() || !m_cursor_inside || m_measured_lyrics.empty()) {
        return -1;
    }
    const D2D1_RECT_F pane = lyrics_pane_bounds_dip();
    if (!pt_in_rect(m_cursor_x, m_cursor_y, pane)) return -1;

    const float content_y = (m_cursor_y - pane.top) + m_lyrics_scroll_y.value;
    for (size_t i = 0; i < m_measured_lyrics.size(); ++i) {
        const auto& line = m_measured_lyrics[i];
        if (content_y >= line.y_top - 4.0f && content_y <= line.y_top + line.height + 4.0f) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void NotchCompositor::set_scrub_preview(bool active, float fraction) {
    m_scrubbing = active;
    m_scrub_fraction = std::clamp(fraction, 0.0f, 1.0f);
    m_needs_redraw = true;
}

void NotchCompositor::commit_seek(double seek_sec, bool start_playing) {
    m_scrubbing = false;
    if (m_media.has_session && m_media.duration_sec > 0.0) {
        m_media.position_sec  = std::clamp(seek_sec, 0.0, m_media.duration_sec);
        m_media.position_sync = std::chrono::steady_clock::now();
        if (start_playing) m_media.is_playing = true;
        m_seek_lock_active    = true;
        m_seek_lock_playing   = start_playing;
        m_seek_lock_until     = m_media.position_sync + std::chrono::milliseconds(1600);
    }
    m_lyrics_manual_until = {};
    m_needs_redraw = true;
}

void NotchCompositor::scroll_lyrics(float wheel_steps) {
    if (m_settings_open || m_update_banner_open || m_measured_lyrics.empty()) return;
    const D2D1_RECT_F pane = lyrics_pane_bounds_dip();
    const float view_h = std::max(1.0f, pane.bottom - pane.top);
    const float max_scroll = std::max(0.0f, m_lyrics_content_h - view_h);

    m_lyrics_scroll_y.target = std::clamp(m_lyrics_scroll_y.target - wheel_steps * 34.0f, 0.0f, max_scroll);
    m_lyrics_manual_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
    m_needs_redraw = true;
}

std::optional<double> NotchCompositor::click_lyric_dip(float x, float y) noexcept {
    if (m_settings_open || m_update_banner_open || !m_lyrics.is_synced ||
        m_state != NotchState::Expanded || !has_media_layout()) {
        return std::nullopt;
    }
    m_cursor_x = x;
    m_cursor_y = y;
    m_cursor_inside = true;
    const int idx = hovered_lyric_index();
    if (idx < 0 || idx >= static_cast<int>(m_measured_lyrics.size())) return std::nullopt;

    m_lyrics_manual_until = {};
    return m_measured_lyrics[static_cast<size_t>(idx)].time_sec;
}

int NotchCompositor::update(float dt, const AudioBeatSnapshot& beat, bool force_render) {
    if (dt > 0.05f) dt = 0.05f;
    m_time_sec += dt;

    m_width.step(dt);
    m_height.step(dt);
    m_ear_r.step(dt);
    m_bot_r.step(dt);
    m_offset_y.step(dt);
    m_expand_t.step(dt);
    m_startup_knob.step(dt);

    const bool playing_compact = has_media_layout() && m_media.is_playing;
    if (playing_compact != m_was_playing_compact) {
        m_was_playing_compact = playing_compact;
        m_media_morph.target = playing_compact ? 100.0f : 0.0f;
        if (m_state == NotchState::Compact && waves_enabled()) {
            m_ripples[m_next_ripple] = { 0.0f, 0.58f };
            m_next_ripple = (m_next_ripple + 1) % m_ripples.size();
            m_beat_glow = std::max(m_beat_glow, 0.45f);
        }
    }
    m_media_morph.step(dt);

    if (m_lyrics.is_synced && !m_measured_lyrics.empty()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= m_lyrics_manual_until) {
            const int active = active_lyric_index();
            if (active >= 0) {
                const D2D1_RECT_F pane = lyrics_pane_bounds_dip();
                const float view_h = std::max(1.0f, pane.bottom - pane.top);
                const float max_scroll = std::max(0.0f, m_lyrics_content_h - view_h);
                const auto& line = m_measured_lyrics[static_cast<size_t>(active)];
                const float desired = (line.y_top + line.height * 0.5f) - view_h * 0.44f;
                m_lyrics_scroll_y.target = std::clamp(desired, 0.0f, max_scroll);
            }
        }
    }
    m_lyrics_scroll_y.step(dt);

    m_audio_level = m_audio_level * 0.78f + beat.level * 0.22f;
    m_bass_level  = m_bass_level  * 0.72f + beat.bass  * 0.28f;
    m_beat_glow   = std::max(0.0f, m_beat_glow - dt * 2.1f);

    const float exp_a = std::clamp(m_expand_t.value, 0.0f, 1.0f);
    const bool playing_visible = has_media_layout() && m_media.is_playing && m_state != NotchState::Hidden;
    if (playing_visible) {
        if (beat.beat_count != m_last_beat_count) {
            m_last_beat_count = beat.beat_count;
            if (waves_enabled()) {
                const float str = std::clamp(beat.beat_strength, 0.55f, 1.0f);
                m_ripples[m_next_ripple] = { 0.0f, str };
                m_next_ripple = (m_next_ripple + 1) % m_ripples.size();
                m_beat_glow = std::max(m_beat_glow, str);

                const float bounce_scale = std::clamp(m_settings.bass_intensity, 0.0f, 1.65f);
                m_disc_z.value    = std::clamp(m_disc_z.value - 18.0f * str * bounce_scale, -100.0f, 100.0f);
                m_disc_z.velocity = std::clamp(m_disc_z.velocity - (1100.0f + 650.0f * str) * bounce_scale, -2600.0f, 2600.0f);
            }
        }
        m_wave_phase += dt * (4.5f + m_audio_level * 5.0f);
        if (m_wave_phase > kTwoPi * 100.0f) m_wave_phase -= kTwoPi * 100.0f;
        m_disc_angle_deg = std::fmod(m_disc_angle_deg + dt * 36.0f, 360.0f);
    } else {
        m_last_beat_count = beat.beat_count;
    }

    m_disc_z.step(dt);

    const float ripple_rate = 0.85f - 0.43f * exp_a;
    bool any_ripple_active = false;
    for (auto& r : m_ripples) {
        if (r.age < 1.0f) {
            r.age += dt * ripple_rate;
            if (r.age < 1.0f) any_ripple_active = true;
        }
    }

    const bool eyes_active =
        (m_state != NotchState::Hidden) &&
        (exp_a < 0.55f) &&
        (m_media_morph.value < 65.0f);

    if (eyes_active) {
        m_eye_look_x.step(dt);
        m_eye_look_y.step(dt);

        m_blink_timer -= dt;
        if (m_blink_timer <= 0.0f && !m_is_blinking) {
            m_is_blinking = true;
            m_blink_progress = 0.0f;
        }
        if (m_is_blinking) {
            m_blink_progress += dt * 11.0f;
            if (m_blink_progress >= 2.0f) {
                m_is_blinking = false;
                m_blink_progress = 0.0f;
                m_blink_timer = 3.0f + static_cast<float>(rand() % 30) * 0.1f;
            }
        }
    } else {
        m_is_blinking = false;
    }

    const bool eyes_animating =
        eyes_active &&
        (!m_eye_look_x.is_settled() || !m_eye_look_y.is_settled() || m_is_blinking);

    const bool fast_anim =
        !m_width.is_settled() || !m_height.is_settled() ||
        !m_ear_r.is_settled() || !m_bot_r.is_settled() ||
        !m_offset_y.is_settled() || !m_expand_t.is_settled() ||
        !m_media_morph.is_settled() ||
        !m_disc_z.is_settled() ||
        !m_startup_knob.is_settled() ||
        !m_lyrics_scroll_y.is_settled() ||
        eyes_animating;

    const bool busy_update = m_update_banner_open && is_update_busy(m_update.state);
    const bool desktop_changed = step_backdrop_capture();

    if (fast_anim || playing_visible || any_ripple_active || m_scrubbing || busy_update || desktop_changed || m_needs_redraw || force_render) {
        render_frame();
        m_needs_redraw = false;
    }

    if (fast_anim) return 2;
    if (playing_visible || any_ripple_active || m_scrubbing || busy_update) return 1;
    return 0;
}

void NotchCompositor::render_frame() {
    render_compact_surface();
    render_liquid_glass_passes();
    render_ui_overlay();
    m_swapchain->Present(1, 0);
}

void NotchCompositor::render_compact_surface() {
    auto* dc = m_d2d_ctx.get();
    if (!dc || !m_d2d_compact_target) return;

    const float exp_alpha = std::clamp(m_expand_t.value, 0.0f, 1.0f);
    if (exp_alpha >= 0.55f) return;

    dc->SetTarget(m_d2d_compact_target.get());
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float top  = m_offset_y.value;
    const float w    = m_width.value;
    const float h    = m_height.value;
    const float cx   = left + w * 0.5f;
    const float cy   = top + h * 0.5f;

    const float m = std::clamp(m_media_morph.value * 0.01f, 0.0f, 1.0f);

    com_ptr<ID2D1SolidColorBrush> ink_brush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.99f, 1.00f, 0.98f), ink_brush.put());

    if (m < 0.65f) {
        const float eye_t = std::clamp(m / 0.65f, 0.0f, 1.0f);
        const float e = eye_t * eye_t * (3.0f - 2.0f * eye_t);

        const float blink_squeeze = (m < 0.15f && m_is_blinking)
            ? 1.0f - (1.0f - std::fabs(1.0f - m_blink_progress)) * 0.88f
            : 1.0f;

        const float title_w = m_display_title.empty()
            ? 44.0f
            : std::clamp(measure_compact_title_width(m_display_title), 28.0f, std::max(28.0f, w - 30.0f));

        const float look_x = (m_eye_look_x.value * 0.1f) * (1.0f - e);
        const float look_y = (m_eye_look_y.value * 0.1f) * (1.0f - e);
        const float ex = cx + look_x;
        const float ey = cy + look_y;

        const float sep = 7.5f + (std::min(title_w * 0.24f, 34.0f) - 7.5f) * e;
        const float rx  = 2.8f + (std::min(title_w * 0.22f, 18.0f) - 2.8f) * e;
        const float ry  = std::max(0.7f, (4.0f - 1.7f * e) * blink_squeeze);

        const float eye_alpha = 1.0f - std::clamp((m - 0.16f) / 0.49f, 0.0f, 1.0f);
        ink_brush->SetOpacity(0.98f * eye_alpha);

        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ex - sep, ey), rx, ry), ink_brush.get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ex + sep, ey), rx, ry), ink_brush.get());

        const float bridge = std::sin(eye_t * 3.1415926f);
        if (bridge > 0.05f) {
            ink_brush->SetOpacity(0.78f * bridge);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(ex, ey), sep * 0.65f * bridge, 2.6f * bridge), ink_brush.get());
        }
    }

    if (m > 0.16f && !m_display_title.empty()) {
        const float t = std::clamp((m - 0.16f) / 0.84f, 0.0f, 1.0f);
        const float te = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);

        const float scale_x = 0.56f + 0.44f * te;
        const float scale_y = 0.72f + 0.28f * te;
        const float text_alpha = std::clamp((m - 0.16f) / 0.56f, 0.0f, 1.0f);

        ink_brush->SetOpacity(0.98f * text_alpha);
        dc->SetTransform(D2D1::Matrix3x2F::Scale(scale_x, scale_y, D2D1::Point2F(cx, cy)));

        com_ptr<IDWriteTextLayout> layout;
        const float box_w = std::max(10.0f, w - 24.0f);
        if (SUCCEEDED(m_dwrite_factory->CreateTextLayout(
                m_display_title.c_str(), static_cast<UINT32>(m_display_title.size()),
                m_font_compact.get(), box_w, h, layout.put()))) {
            dc->DrawTextLayout(D2D1::Point2F(left + 12.0f, top), layout.get(), ink_brush.get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
        }
        dc->SetTransform(D2D1::Matrix3x2F::Identity());
    }

    dc->EndDraw();
    dc->SetTarget(nullptr);
}

void NotchCompositor::render_liquid_glass_passes() {
    m_d3d_ctx->ClearState();
    m_d3d_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    m_d3d_ctx->VSSetShader(m_vs.get(), nullptr, 0);

    ID3D11SamplerState* samplers[] = { m_sampler_linear.get() };
    m_d3d_ctx->PSSetSamplers(0, 1, samplers);
    m_d3d_ctx->OMSetBlendState(m_blend_none.get(), nullptr, 0xFFFFFFFF);

    if (m_capture.srv()) {
        D3D11_TEXTURE2D_DESC btd{};
        m_blur_tex->GetDesc(&btd);
        D3D11_VIEWPORT vp_blur{ 0.0f, 0.0f, static_cast<float>(btd.Width), static_cast<float>(btd.Height), 0.0f, 1.0f };
        m_d3d_ctx->RSSetViewports(1, &vp_blur);
        m_d3d_ctx->PSSetShader(m_ps_blur.get(), nullptr, 0);

        auto draw_blur = [&](ID3D11ShaderResourceView* src, ID3D11RenderTargetView* dst, float dx, float dy) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(m_d3d_ctx->Map(m_cb_blur.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                auto* cb = static_cast<BlurConstants*>(mapped.pData);
                cb->dir_x = dx;
                cb->dir_y = dy;
                cb->scale = 1.65f;
                cb->pad   = 0.0f;
                m_d3d_ctx->Unmap(m_cb_blur.get(), 0);
            }
            ID3D11Buffer* cbs[] = { m_cb_blur.get() };
            m_d3d_ctx->PSSetConstantBuffers(0, 1, cbs);
            m_d3d_ctx->OMSetRenderTargets(1, &dst, nullptr);
            m_d3d_ctx->PSSetShaderResources(0, 1, &src);
            m_d3d_ctx->Draw(3, 0);
            ID3D11ShaderResourceView* null_srv[1] = { nullptr };
            m_d3d_ctx->PSSetShaderResources(0, 1, null_srv);
        };

        draw_blur(m_capture.srv(), m_blur_temp_rtv.get(), 1.0f / static_cast<float>(btd.Width), 0.0f);
        draw_blur(m_blur_temp_srv.get(), m_blur_rtv.get(), 0.0f, 1.0f / static_cast<float>(btd.Height));
    }

    const float clear_col[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    ID3D11RenderTargetView* rtv = m_backbuf_rtv.get();
    m_d3d_ctx->OMSetRenderTargets(1, &rtv, nullptr);
    m_d3d_ctx->ClearRenderTargetView(rtv, clear_col);

    D3D11_VIEWPORT vp_main{ 0.0f, 0.0f, static_cast<float>(m_win_w), static_cast<float>(m_win_h), 0.0f, 1.0f };
    m_d3d_ctx->RSSetViewports(1, &vp_main);
    m_d3d_ctx->PSSetShader(m_ps_glass.get(), nullptr, 0);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(m_d3d_ctx->Map(m_cb_glass.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        auto* cb = static_cast<GlassConstants*>(mapped.pData);
        const float s = m_dpi_scale;
        const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
        const float exp_a = std::clamp(m_expand_t.value, 0.0f, 1.0f);

        cb->canvas_w           = static_cast<float>(m_win_w);
        cb->canvas_h           = static_cast<float>(m_win_h);
        cb->dpi_scale          = s;
        cb->time_sec           = m_time_sec;
        cb->crop_off_x         = m_capture.win_offset_x();
        cb->crop_off_y         = m_capture.win_offset_y();
        cb->crop_w             = static_cast<float>(m_capture.crop_width());
        cb->crop_h             = static_cast<float>(m_capture.crop_height());
        cb->notch_cx           = kCanvasWidthDip * 0.5f * s;
        cb->notch_top          = m_offset_y.value * s;
        cb->notch_hw           = m_width.value * 0.5f * s;
        cb->notch_h            = m_height.value * s;
        cb->ear_r              = m_ear_r.value * s;
        cb->bot_r              = m_bot_r.value * s;
        cb->expand_t           = exp_a;
        cb->beat_glow          = waves_enabled() ? m_beat_glow : 0.0f;
        cb->morph_t            = std::clamp(m_media_morph.value * 0.01f, 0.0f, 1.0f);
        cb->compact_alpha      = (exp_a < 0.45f) ? (1.0f - exp_a / 0.45f) : 0.0f;
        cb->wave_intensity     = waves_enabled() ? std::clamp(m_settings.bass_intensity, 0.0f, 2.0f) : 0.0f;
        cb->glass_transparency = std::clamp(m_settings.glass_transparency, 0.0f, 1.0f);

        const bool center_origin = m_settings_open || m_update_banner_open || !has_media_layout();
        const float compact_x  = kCanvasWidthDip * 0.5f;
        const float compact_y  = m_offset_y.value + m_height.value * 0.5f;
        const float expanded_x = center_origin ? (kCanvasWidthDip * 0.5f) : (left + 46.0f);
        const float expanded_y = center_origin ? (m_offset_y.value + m_height.value * 0.5f) : (m_offset_y.value + 68.0f);

        const float orig_x = (compact_x + (expanded_x - compact_x) * exp_a) * s;
        const float orig_y = (compact_y + (expanded_y - compact_y) * exp_a) * s;
        for (size_t i = 0; i < m_ripples.size(); ++i) {
            cb->ripples[i][0] = orig_x;
            cb->ripples[i][1] = orig_y;
            cb->ripples[i][2] = m_ripples[i].age;
            cb->ripples[i][3] = m_ripples[i].strength;
        }
        m_d3d_ctx->Unmap(m_cb_glass.get(), 0);
    }

    ID3D11Buffer* cbs[] = { m_cb_glass.get() };
    m_d3d_ctx->PSSetConstantBuffers(0, 1, cbs);

    ID3D11ShaderResourceView* srvs[3] = { m_capture.srv(), m_blur_srv.get(), m_compact_srv.get() };
    m_d3d_ctx->PSSetShaderResources(0, 3, srvs);
    m_d3d_ctx->Draw(3, 0);

    ID3D11ShaderResourceView* null_srvs[3] = { nullptr, nullptr, nullptr };
    m_d3d_ctx->PSSetShaderResources(0, 3, null_srvs);
    m_d3d_ctx->OMSetRenderTargets(0, nullptr, nullptr);
}

void NotchCompositor::draw_text_shadowed(
    ID2D1DeviceContext* dc,
    const std::wstring& text,
    IDWriteTextFormat* fmt,
    float x, float y, float max_w, float max_h,
    ID2D1Brush* fg_brush,
    ID2D1Brush* shadow_brush)
{
    if (text.empty() || max_w <= 2.0f) return;
    com_ptr<IDWriteTextLayout> layout;
    if (FAILED(m_dwrite_factory->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()),
            fmt, max_w, max_h, layout.put()))) {
        return;
    }
    dc->DrawTextLayout(D2D1::Point2F(x, y + 0.9f), layout.get(), shadow_brush, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    dc->DrawTextLayout(D2D1::Point2F(x, y),        layout.get(), fg_brush,     D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

void NotchCompositor::draw_gear_button(ID2D1DeviceContext* dc, float alpha) {
    const D2D1_RECT_F gr = gear_button_rect_dip();
    const float cx = (gr.left + gr.right) * 0.5f;
    const float cy = (gr.top + gr.bottom) * 0.5f;
    const float r  = (gr.right - gr.left) * 0.5f;
    const bool hovered = m_cursor_inside && pt_in_rect(m_cursor_x, m_cursor_y, gr);

    com_ptr<ID2D1SolidColorBrush> bg, fg;
    dc->CreateSolidColorBrush(
        m_settings_open
            ? D2D1::ColorF(0.45f, 0.86f, 1.00f, (hovered ? 0.36f : 0.24f) * alpha)
            : D2D1::ColorF(1.00f, 1.00f, 1.00f, (hovered ? 0.22f : 0.08f) * alpha),
        bg.put());
    dc->CreateSolidColorBrush(
        D2D1::ColorF(0.95f, 0.98f, 1.00f, (hovered || m_settings_open ? 0.96f : 0.72f) * alpha),
        fg.put());

    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), bg.get());

    if (m_settings_open) {
        com_ptr<ID2D1StrokeStyle> rc;
        m_d2d_factory->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, rc.put());
        dc->DrawLine(D2D1::Point2F(cx - 3.8f, cy - 3.8f), D2D1::Point2F(cx + 3.8f, cy + 3.8f), fg.get(), 1.7f, rc.get());
        dc->DrawLine(D2D1::Point2F(cx + 3.8f, cy - 3.8f), D2D1::Point2F(cx - 3.8f, cy + 3.8f), fg.get(), 1.7f, rc.get());
    } else {
        com_ptr<ID2D1PathGeometry> gear_path;
        if (SUCCEEDED(m_d2d_factory->CreatePathGeometry(gear_path.put()))) {
            com_ptr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(gear_path->Open(sink.put()))) {
                sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);

                constexpr int kTeeth = 8;
                constexpr float r_root  = 4.45f;
                constexpr float r_outer = 6.35f;
                constexpr float r_hole  = 2.15f;
                constexpr float root_hw = 0.235f;
                constexpr float tip_hw  = 0.135f;

                auto polar = [&](float ang, float rad) {
                    return D2D1::Point2F(cx + std::cos(ang) * rad, cy + std::sin(ang) * rad);
                };

                for (int i = 0; i < kTeeth; ++i) {
                    const float base = static_cast<float>(i) * (kTwoPi / static_cast<float>(kTeeth));
                    const D2D1_POINT_2F p0 = polar(base - root_hw, r_root);
                    const D2D1_POINT_2F p1 = polar(base - tip_hw,  r_outer);
                    const D2D1_POINT_2F p2 = polar(base + tip_hw,  r_outer);
                    const D2D1_POINT_2F p3 = polar(base + root_hw, r_root);

                    if (i == 0) sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
                    else        sink->AddLine(p0);
                    sink->AddLine(p1);
                    sink->AddLine(p2);
                    sink->AddLine(p3);
                }
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);

                sink->BeginFigure(D2D1::Point2F(cx + r_hole, cy), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx - r_hole, cy),
                    D2D1::SizeF(r_hole, r_hole),
                    0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->AddArc(D2D1::ArcSegment(
                    D2D1::Point2F(cx + r_hole, cy),
                    D2D1::SizeF(r_hole, r_hole),
                    0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);

                if (SUCCEEDED(sink->Close())) {
                    dc->FillGeometry(gear_path.get(), fg.get());
                }
            }
        }

        if (m_update.state == UpdateState::Available) {
            com_ptr<ID2D1SolidColorBrush> dot;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.38f, 0.90f, 1.00f, 0.98f * alpha), dot.put());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + 6.5f, cy - 6.5f), 3.1f, 3.1f), dot.get());
        }
    }
}

void NotchCompositor::render_update_banner(ID2D1DeviceContext* dc, float left, float top, float w, float /*h*/, float a) {
    com_ptr<ID2D1SolidColorBrush> white_brush, muted_brush, shadow_brush, badge_bg, later_bg, later_hot, rail_brush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.99f, 1.00f, 0.98f * a), white_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.84f, 0.90f, 0.98f, 0.84f * a), muted_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.00f, 0.00f, 0.00f, 0.65f * a), shadow_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.38f, 0.86f, 1.00f, 0.22f * a), badge_bg.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.11f * a), later_bg.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.22f * a), later_hot.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.20f * a), rail_brush.put());

    const float icx = left + 40.0f;
    const float icy = top + 36.0f;
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(icx, icy), 14.0f, 14.0f), badge_bg.get());
    com_ptr<ID2D1StrokeStyle> round_cap;
    m_d2d_factory->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
        nullptr, 0, round_cap.put());
    dc->DrawLine(D2D1::Point2F(icx, icy - 5.5f), D2D1::Point2F(icx, icy + 4.5f), white_brush.get(), 1.9f, round_cap.get());
    dc->DrawLine(D2D1::Point2F(icx - 4.0f, icy + 1.0f), D2D1::Point2F(icx, icy + 5.2f), white_brush.get(), 1.9f, round_cap.get());
    dc->DrawLine(D2D1::Point2F(icx + 4.0f, icy + 1.0f), D2D1::Point2F(icx, icy + 5.2f), white_brush.get(), 1.9f, round_cap.get());

    std::wstring heading;
    std::wstring sub = m_update.status_text;
    const bool busy = is_update_busy(m_update.state);

    if (m_update.state == UpdateState::Available) {
        heading = L"Update Available  \u2014  v" + m_update.latest_version;
        sub = L"Current v" + m_update.current_version + L"  \u2022  SHA-256 verified  \u2022  Settings kept";
    } else if (m_update.state == UpdateState::Error) {
        heading = L"Update Could Not Complete";
        if (sub.empty()) sub = L"Please try again later";
    } else if (m_update.state == UpdateState::UpToDate) {
        heading = L"Liquid Notch is Up to Date";
        sub = L"Running v" + m_update.current_version;
    } else if (busy) {
        heading = L"Updating to v" + m_update.latest_version;
    } else {
        heading = L"Checking for Updates...";
    }

    draw_text_shadowed(dc, heading, m_font_title.get(), left + 64.0f, top + 16.0f, w - 88.0f, 22.0f, white_brush.get(), shadow_brush.get());
    draw_text_shadowed(dc, sub,     m_font_sub.get(),   left + 64.0f, top + 38.0f, w - 88.0f, 18.0f, muted_brush.get(), shadow_brush.get());

    if (busy) {
        const float x0 = left + 26.0f;
        const float x1 = left + w - 26.0f;
        const float cy = top + 86.0f;
        dc->DrawLine(D2D1::Point2F(x0, cy), D2D1::Point2F(x1, cy), rail_brush.get(), 6.0f, round_cap.get());

        const float frac = std::clamp(m_update.progress, 0.04f, 1.0f);
        const float fill_x = x0 + (x1 - x0) * frac;

        D2D1_GRADIENT_STOP stops[3] = {
            { 0.0f, D2D1::ColorF(0.36f, 0.86f, 1.00f, 0.96f * a) },
            { 0.6f, D2D1::ColorF(0.94f, 0.98f, 1.00f, 0.98f * a) },
            { 1.0f, D2D1::ColorF(1.00f, 0.62f, 0.56f, 0.96f * a) }
        };
        com_ptr<ID2D1GradientStopCollection> sc;
        dc->CreateGradientStopCollection(stops, 3, sc.put());
        com_ptr<ID2D1LinearGradientBrush> bar_grad;
        dc->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(x0, cy), D2D1::Point2F(x1, cy)),
            sc.get(), bar_grad.put());
        dc->DrawLine(D2D1::Point2F(x0, cy), D2D1::Point2F(fill_x, cy), bar_grad.get(), 6.2f, round_cap.get());
    } else {
        const D2D1_RECT_F acc = update_accept_btn_rect_dip();
        const D2D1_RECT_F lat = update_later_btn_rect_dip();
        const bool acc_hot = m_cursor_inside && pt_in_rect(m_cursor_x, m_cursor_y, acc);
        const bool lat_hot = m_cursor_inside && pt_in_rect(m_cursor_x, m_cursor_y, lat);

        if (m_update.state == UpdateState::Available || m_update.state == UpdateState::Error) {
            D2D1_GRADIENT_STOP bstops[2] = {
                { 0.0f, D2D1::ColorF(0.30f, 0.78f, 1.00f, (acc_hot ? 0.66f : 0.48f) * a) },
                { 1.0f, D2D1::ColorF(0.58f, 0.66f, 1.00f, (acc_hot ? 0.66f : 0.48f) * a) }
            };
            com_ptr<ID2D1GradientStopCollection> sc;
            dc->CreateGradientStopCollection(bstops, 2, sc.put());
            com_ptr<ID2D1LinearGradientBrush> btn_grad;
            dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(acc.left, acc.top), D2D1::Point2F(acc.right, acc.bottom)),
                sc.get(), btn_grad.put());

            dc->FillRoundedRectangle(D2D1::RoundedRect(acc, 10.0f, 10.0f), btn_grad.get());
            const std::wstring lbl = (m_update.state == UpdateState::Error) ? L"Retry Update" : L"Update Now";
            draw_text_shadowed(dc, lbl, m_font_btn.get(),
                acc.left, acc.top, acc.right - acc.left, acc.bottom - acc.top,
                white_brush.get(), shadow_brush.get());
        }

        dc->FillRoundedRectangle(D2D1::RoundedRect(lat, 10.0f, 10.0f), lat_hot ? later_hot.get() : later_bg.get());
        const std::wstring later_lbl = (m_update.state == UpdateState::Available) ? L"Later" : L"Close";
        draw_text_shadowed(dc, later_lbl, m_font_btn.get(),
            lat.left, lat.top, lat.right - lat.left, lat.bottom - lat.top,
            white_brush.get(), shadow_brush.get());
    }
}

void NotchCompositor::render_settings_panel(ID2D1DeviceContext* dc, float left, float top, float w, float /*h*/, float a) {
    com_ptr<ID2D1SolidColorBrush> white_brush, muted_brush, shadow_brush, rail_brush, pill_bg, pill_hot, knob_brush;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.99f, 1.00f, 0.96f * a), white_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.84f, 0.90f, 0.98f, 0.84f * a), muted_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.00f, 0.00f, 0.00f, 0.65f * a), shadow_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.22f * a), rail_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.10f * a), pill_bg.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.22f * a), pill_hot.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.99f, 0.99f, 1.00f, 0.98f * a), knob_brush.put());

    draw_text_shadowed(dc, L"Liquid Notch Settings", m_font_title.get(),
        left + 26.0f, top + 11.0f, w - 76.0f, 20.0f, white_brush.get(), shadow_brush.get());

    com_ptr<ID2D1StrokeStyle> round_cap;
    m_d2d_factory->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND),
        nullptr, 0, round_cap.put());

    auto draw_slider_row = [&](int row, const std::wstring& label, float frac, const std::wstring& val_text,
                               D2D1::ColorF c0, D2D1::ColorF c1) {
        const D2D1_RECT_F sb = settings_slider_rect_dip(row);
        const float label_y = sb.top - 14.0f;

        draw_text_shadowed(dc, label,    m_font_sub.get(),   sb.left, label_y, (sb.right - sb.left) - 68.0f, 16.0f, muted_brush.get(), shadow_brush.get());
        draw_text_shadowed(dc, val_text, m_font_value.get(), sb.right - 68.0f, label_y, 68.0f, 16.0f, white_brush.get(), shadow_brush.get());

        const float cy = (sb.top + sb.bottom) * 0.5f;
        const float clamped = std::clamp(frac, 0.0f, 1.0f);
        const float split_x = sb.left + (sb.right - sb.left) * clamped;

        dc->DrawLine(D2D1::Point2F(sb.left, cy), D2D1::Point2F(sb.right, cy), rail_brush.get(), 4.0f, round_cap.get());

        if (split_x > sb.left + 0.5f) {
            D2D1_GRADIENT_STOP stops[2] = {
                { 0.0f, D2D1::ColorF(c0.r, c0.g, c0.b, 0.95f * a) },
                { 1.0f, D2D1::ColorF(c1.r, c1.g, c1.b, 0.98f * a) }
            };
            com_ptr<ID2D1GradientStopCollection> sc;
            dc->CreateGradientStopCollection(stops, 2, sc.put());
            com_ptr<ID2D1LinearGradientBrush> fill;
            dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(sb.left, cy), D2D1::Point2F(sb.right, cy)),
                sc.get(), fill.put());
            dc->DrawLine(D2D1::Point2F(sb.left, cy), D2D1::Point2F(split_x, cy), fill.get(), 4.2f, round_cap.get());
        }

        const bool hot = m_cursor_inside && pt_in_rect(m_cursor_x, m_cursor_y, sb);
        const float r = hot ? 6.6f : 5.4f;
        com_ptr<ID2D1SolidColorBrush> glow;
        dc->CreateSolidColorBrush(D2D1::ColorF(c1.r, c1.g, c1.b, (hot ? 0.42f : 0.22f) * a), glow.put());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(split_x, cy), r + 3.0f, r + 3.0f), glow.get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(split_x, cy), r, r), knob_brush.get());
    };

    wchar_t bass_buf[16]{};
    swprintf_s(bass_buf, L"%d%%", static_cast<int>(std::lround(m_settings.bass_intensity * 100.0f)));
    draw_slider_row(0, L"Bass Wave Intensity", m_settings.bass_intensity / 2.0f, bass_buf,
        D2D1::ColorF(0.36f, 0.84f, 1.00f), D2D1::ColorF(1.00f, 0.56f, 0.44f));

    const int freq_pct = static_cast<int>(std::lround(m_settings.bass_frequency * 100.0f));
    wchar_t freq_buf[16]{};
    if (freq_pct == 0) swprintf_s(freq_buf, L"Off");
    else               swprintf_s(freq_buf, L"%d%%", freq_pct);
    draw_slider_row(1, L"Bass Wave Frequency", m_settings.bass_frequency, freq_buf,
        D2D1::ColorF(0.68f, 0.56f, 1.00f), D2D1::ColorF(0.38f, 0.90f, 1.00f));

    const int glass_pct = static_cast<int>(std::lround(m_settings.glass_transparency * 100.0f));
    wchar_t glass_buf[24]{};
    if (glass_pct == 0) swprintf_s(glass_buf, L"Solid");
    else                swprintf_s(glass_buf, L"%d%%", glass_pct);
    draw_slider_row(2, L"Liquid Glass Transparency", m_settings.glass_transparency, glass_buf,
        D2D1::ColorF(0.55f, 0.78f, 1.00f), D2D1::ColorF(0.88f, 0.96f, 1.00f));

    // Row 3: Start with Windows toggle (clean, no hover background box)
    const D2D1_RECT_F srow = startup_row_rect_dip();
    draw_text_shadowed(dc, L"Start with Windows", m_font_sub.get(),
        srow.left + 6.0f, srow.top, (srow.right - srow.left) - 62.0f, srow.bottom - srow.top,
        white_brush.get(), shadow_brush.get());

    const float t = std::clamp(m_startup_knob.value * 0.01f, 0.0f, 1.0f);
    const float sw_w = 34.0f;
    const float sw_h = 18.0f;
    const float sw_x = srow.right - sw_w - 6.0f;
    const float sw_y = (srow.top + srow.bottom - sw_h) * 0.5f;

    com_ptr<ID2D1SolidColorBrush> sw_track;
    dc->CreateSolidColorBrush(
        D2D1::ColorF(
            0.35f + 0.05f * t,
            0.38f + 0.46f * t,
            0.46f + 0.52f * t,
            (0.45f + 0.45f * t) * a),
        sw_track.put());
    dc->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(sw_x, sw_y, sw_x + sw_w, sw_y + sw_h), sw_h * 0.5f, sw_h * 0.5f),
        sw_track.get());

    const float knob_cx = sw_x + 9.0f + t * (sw_w - 18.0f);
    const float knob_cy = sw_y + sw_h * 0.5f;
    dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knob_cx, knob_cy), 6.8f, 6.8f), knob_brush.get());

    // Row 4: Version status + Check/Install Updates button
    const D2D1_RECT_F ubtn = check_updates_btn_rect_dip();
    const bool ubtn_hot = m_cursor_inside && pt_in_rect(m_cursor_x, m_cursor_y, ubtn);

    std::wstring ver_lbl = L"v" + m_update.current_version;
    if (m_update.state == UpdateState::UpToDate)      ver_lbl += L"  \u2022  Up to date";
    else if (m_update.state == UpdateState::Checking) ver_lbl += L"  \u2022  Checking...";
    else if (m_update.state == UpdateState::Error && !m_update.status_text.empty()) {
        ver_lbl = m_update.status_text;
    }

    draw_text_shadowed(dc, ver_lbl, m_font_sub.get(),
        left + 26.0f, ubtn.top, (ubtn.left - (left + 26.0f)) - 8.0f, ubtn.bottom - ubtn.top,
        muted_brush.get(), shadow_brush.get());

    const bool has_update = (m_update.state == UpdateState::Available);
    if (has_update) {
        com_ptr<ID2D1SolidColorBrush> accent;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.32f, 0.80f, 1.00f, (ubtn_hot ? 0.56f : 0.38f) * a), accent.put());
        dc->FillRoundedRectangle(D2D1::RoundedRect(ubtn, 9.0f, 9.0f), accent.get());
    } else {
        dc->FillRoundedRectangle(D2D1::RoundedRect(ubtn, 9.0f, 9.0f), ubtn_hot ? pill_hot.get() : pill_bg.get());
    }

    const std::wstring ubtn_lbl = has_update
        ? (L"Update to v" + m_update.latest_version)
        : (m_update.state == UpdateState::Checking ? L"Checking..." : L"Check Updates");

    draw_text_shadowed(dc, ubtn_lbl, m_font_btn.get(),
        ubtn.left, ubtn.top, ubtn.right - ubtn.left, ubtn.bottom - ubtn.top,
        white_brush.get(), shadow_brush.get());
}

void NotchCompositor::render_ui_overlay() {
    const float exp_alpha = std::clamp(m_expand_t.value, 0.0f, 1.0f);
    if (exp_alpha <= 0.22f) return;

    auto* dc = m_d2d_ctx.get();
    if (!dc) return;

    if (m_album_wic && !m_album_bitmap) {
        dc->CreateBitmapFromWicBitmap(m_album_wic.get(), nullptr, m_album_bitmap.put());
    }

    dc->SetTarget(m_d2d_target.get());
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());

    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    const float top  = m_offset_y.value;
    const float w    = m_width.value;
    const float h    = m_height.value;
    const float a    = std::clamp((exp_alpha - 0.22f) / 0.78f, 0.0f, 1.0f);

    if (m_update_banner_open) {
        render_update_banner(dc, left, top, w, h, a);
        dc->EndDraw();
        dc->SetTarget(nullptr);
        return;
    }

    if (m_settings_open) {
        render_settings_panel(dc, left, top, w, h, a);
        draw_gear_button(dc, a);
        dc->EndDraw();
        dc->SetTarget(nullptr);
        return;
    }

    com_ptr<ID2D1SolidColorBrush> white_brush, muted_brush, shadow_brush, btn_bg, btn_hover;
    dc->CreateSolidColorBrush(D2D1::ColorF(0.98f, 0.99f, 1.00f, 0.96f * a), white_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.84f, 0.90f, 0.98f, 0.82f * a), muted_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(0.00f, 0.00f, 0.00f, 0.65f * a), shadow_brush.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.14f * a), btn_bg.put());
    dc->CreateSolidColorBrush(D2D1::ColorF(1.00f, 1.00f, 1.00f, 0.28f * a), btn_hover.put());

    if (!has_media_layout()) {
        draw_text_shadowed(dc, L"Nothing Playing", m_font_title.get(),
            left + 26.0f, top + 28.0f, w - 72.0f, 24.0f, white_brush.get(), shadow_brush.get());
        draw_text_shadowed(dc, L"Play music to see live lyrics, or click the gear to customize", m_font_sub.get(),
            left + 26.0f, top + 56.0f, w - 52.0f, 22.0f, muted_brush.get(), shadow_brush.get());
    } else {
        // LEFT PANE: Z-Axis Bouncing Rotating Vinyl Disc + Track Info + Wavy Slider + Controls
        const float z          = std::clamp(m_disc_z.value * 0.01f, -1.0f, 1.0f);
        const float disc_scale = 1.0f + z * 0.16f;
        const float plunge     = std::clamp(-z, 0.0f, 1.0f);
        const float lift       = std::clamp( z, 0.0f, 1.0f);

        const float disc_cx = left + 46.0f;
        const float disc_cy = top + 68.0f - z * 1.4f;
        const float disc_r  = 30.0f * disc_scale;
        const float art_r   = 20.0f * disc_scale;

        const float shadow_off_y = std::max(0.8f, 3.0f + z * 3.8f);
        const float shadow_r     = disc_r + 1.0f + lift * 3.2f;
        const float shadow_alpha = std::clamp(0.46f - z * 0.16f, 0.28f, 0.62f);

        com_ptr<ID2D1SolidColorBrush> disc_shadow, vinyl_body, groove_brush, center_ring;
        dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, shadow_alpha * a), disc_shadow.put());
        dc->CreateSolidColorBrush(D2D1::ColorF(0.06f, 0.07f, 0.09f, 0.96f * a), vinyl_body.put());
        dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, (0.12f + lift * 0.08f) * a), groove_brush.put());
        dc->CreateSolidColorBrush(D2D1::ColorF(0.92f, 0.95f, 1.0f, 0.65f * a), center_ring.put());

        if (plunge > 0.04f) {
            com_ptr<ID2D1SolidColorBrush> impact_ring;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.66f, 0.93f, 1.00f, plunge * 0.44f * a), impact_ring.put());
            dc->DrawEllipse(
                D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), disc_r + 1.4f + plunge * 1.8f, disc_r + 1.4f + plunge * 1.8f),
                impact_ring.get(), 1.5f + plunge * 1.1f);
        }

        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy + shadow_off_y), shadow_r, shadow_r), disc_shadow.get());
        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), disc_r, disc_r), vinyl_body.get());

        {
            const float rad = m_disc_angle_deg * 0.0174533f;
            const float gx = std::cos(rad) * disc_r;
            const float gy = std::sin(rad) * disc_r;
            const float sheen_boost = lift * 0.16f;
            D2D1_GRADIENT_STOP vstops[3] = {
                { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (0.18f + sheen_boost) * a) },
                { 0.5f, D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.00f) },
                { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, (0.15f + sheen_boost) * a) }
            };
            com_ptr<ID2D1GradientStopCollection> sc;
            dc->CreateGradientStopCollection(vstops, 3, sc.put());
            com_ptr<ID2D1LinearGradientBrush> sheen;
            dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(disc_cx - gx, disc_cy - gy),
                    D2D1::Point2F(disc_cx + gx, disc_cy + gy)),
                sc.get(), sheen.put());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), disc_r, disc_r), sheen.get());
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), disc_r - 3.0f * disc_scale, disc_r - 3.0f * disc_scale), groove_brush.get(), 0.7f);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), disc_r - 6.5f * disc_scale, disc_r - 6.5f * disc_scale), groove_brush.get(), 0.7f);
            dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), disc_r, disc_r), groove_brush.get(), 1.0f);
        }

        if (m_album_bitmap) {
            const D2D1_SIZE_F bsz = m_album_bitmap->GetSize();
            const float min_side = std::max(1.0f, std::min(bsz.width, bsz.height));
            const float scale = (art_r * 2.0f) / min_side;

            com_ptr<ID2D1BitmapBrush> art_brush;
            dc->CreateBitmapBrush(
                m_album_bitmap.get(),
                D2D1::BitmapBrushProperties(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR),
                art_brush.put());
            art_brush->SetOpacity(a);
            art_brush->SetTransform(
                D2D1::Matrix3x2F::Translation(-bsz.width * 0.5f, -bsz.height * 0.5f) *
                D2D1::Matrix3x2F::Scale(scale, scale) *
                D2D1::Matrix3x2F::Rotation(m_disc_angle_deg) *
                D2D1::Matrix3x2F::Translation(disc_cx, disc_cy));
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), art_r, art_r), art_brush.get());
        } else {
            D2D1_GRADIENT_STOP fstops[2] = {
                { 0.0f, D2D1::ColorF(0.28f, 0.72f, 0.96f, 0.85f * a) },
                { 1.0f, D2D1::ColorF(0.86f, 0.36f, 0.62f, 0.85f * a) }
            };
            com_ptr<ID2D1GradientStopCollection> sc;
            dc->CreateGradientStopCollection(fstops, 2, sc.put());
            com_ptr<ID2D1LinearGradientBrush> fallback_art;
            dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(
                    D2D1::Point2F(disc_cx - art_r, disc_cy - art_r),
                    D2D1::Point2F(disc_cx + art_r, disc_cy + art_r)),
                sc.get(), fallback_art.put());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), art_r, art_r), fallback_art.get());
        }

        dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), 4.5f * disc_scale, 4.5f * disc_scale), vinyl_body.get());
        dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(disc_cx, disc_cy), 4.7f * disc_scale, 4.7f * disc_scale), center_ring.get(), 0.9f);

        const float text_w = kLeftPaneWidthDip - 104.0f;
        draw_text_shadowed(dc, m_media.title,  m_font_title.get(), left + 88.0f, top + 18.0f, text_w, 22.0f, white_brush.get(), shadow_brush.get());
        draw_text_shadowed(dc, m_media.artist, m_font_sub.get(),   left + 88.0f, top + 40.0f, text_w, 18.0f, muted_brush.get(), shadow_brush.get());

        // Wavy progress scrubber
        {
            const D2D1_RECT_F sb = slider_bounds_dip();
            const float x0 = sb.left;
            const float x1 = sb.right;
            const float cy = (sb.top + sb.bottom) * 0.5f;

            float frac = 0.0f;
            if (m_scrubbing) {
                frac = m_scrub_fraction;
            } else if (m_media.duration_sec > 0.0) {
                frac = static_cast<float>(live_position_seconds() / m_media.duration_sec);
            }
            frac = std::clamp(frac, 0.0f, 1.0f);
            const float split_x = x0 + (x1 - x0) * frac;

            com_ptr<ID2D1StrokeStyle> round_cap;
            m_d2d_factory->CreateStrokeStyle(
                D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                nullptr, 0, round_cap.put());

            com_ptr<ID2D1SolidColorBrush> rail_brush;
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.28f * a), rail_brush.put());
            if (split_x < x1 - 1.0f) {
                dc->DrawLine(D2D1::Point2F(split_x, cy), D2D1::Point2F(x1, cy), rail_brush.get(), 2.2f, round_cap.get());
            }

            if (split_x > x0 + 1.0f) {
                const float beat_boost = waves_enabled() ? (m_beat_glow * 1.1f * std::min(m_settings.bass_intensity, 1.5f)) : 0.0f;
                const float amp = m_media.is_playing ? (2.5f + beat_boost) : 0.0f;
                const float freq = 0.34f;
                com_ptr<ID2D1PathGeometry> wave_geom;
                if (SUCCEEDED(m_d2d_factory->CreatePathGeometry(wave_geom.put()))) {
                    com_ptr<ID2D1GeometrySink> sink;
                    if (SUCCEEDED(wave_geom->Open(sink.put()))) {
                        const float span = split_x - x0;
                        const int steps = std::max(8, static_cast<int>(span / 2.2f));
                        for (int i = 0; i <= steps; ++i) {
                            const float t = static_cast<float>(i) / steps;
                            const float px = x0 + span * t;
                            const float end_taper = std::min(1.0f, (1.0f - t) * 8.0f);
                            const float py = cy + std::sin((px - x0) * freq - m_wave_phase) * amp * end_taper;
                            if (i == 0) sink->BeginFigure(D2D1::Point2F(px, py), D2D1_FIGURE_BEGIN_HOLLOW);
                            else        sink->AddLine(D2D1::Point2F(px, py));
                        }
                        sink->EndFigure(D2D1_FIGURE_END_OPEN);
                        sink->Close();

                        D2D1_GRADIENT_STOP wstops[3] = {
                            { 0.0f, D2D1::ColorF(0.42f, 0.86f, 1.00f, 0.96f * a) },
                            { 0.6f, D2D1::ColorF(0.95f, 0.98f, 1.00f, 0.98f * a) },
                            { 1.0f, D2D1::ColorF(1.00f, 0.68f, 0.78f, 0.96f * a) }
                        };
                        com_ptr<ID2D1GradientStopCollection> sc;
                        dc->CreateGradientStopCollection(wstops, 3, sc.put());
                        com_ptr<ID2D1LinearGradientBrush> wave_grad;
                        dc->CreateLinearGradientBrush(
                            D2D1::LinearGradientBrushProperties(D2D1::Point2F(x0, cy), D2D1::Point2F(x1, cy)),
                            sc.get(), wave_grad.put());
                        dc->DrawGeometry(wave_geom.get(), wave_grad.get(), 2.4f, round_cap.get());
                    }
                }
            }

            const bool slider_hot = m_scrubbing || (m_cursor_inside && pt_in_rect(m_cursor_x, m_cursor_y, sb));
            const float thumb_r = slider_hot ? 5.2f : 3.8f;
            com_ptr<ID2D1SolidColorBrush> thumb_glow;
            dc->CreateSolidColorBrush(D2D1::ColorF(0.65f, 0.92f, 1.0f, (slider_hot ? 0.42f : 0.24f) * a), thumb_glow.put());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(split_x, cy), thumb_r + 2.5f, thumb_r + 2.5f), thumb_glow.get());
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(split_x, cy), thumb_r, thumb_r), white_brush.get());
        }

        // Prev / Play-Pause / Next buttons
        for (int i = 0; i < 3; ++i) {
            const D2D1_RECT_F br = media_button_rect_dip(i);
            const float cx = (br.left + br.right) * 0.5f;
            const float cy = (br.top + br.bottom) * 0.5f;
            const float r  = (br.right - br.left) * 0.5f;

            const bool hovered = m_cursor_inside && pt_in_rect(m_cursor_x, m_cursor_y, br);
            dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), hovered ? btn_hover.get() : btn_bg.get());

            if (i == 0) {
                dc->FillRectangle(D2D1::RectF(cx - 4.8f, cy - 4.2f, cx - 3.1f, cy + 4.2f), white_brush.get());
                dc->DrawLine(D2D1::Point2F(cx + 3.8f, cy - 4.2f), D2D1::Point2F(cx - 2.0f, cy), white_brush.get(), 1.7f);
                dc->DrawLine(D2D1::Point2F(cx + 3.8f, cy + 4.2f), D2D1::Point2F(cx - 2.0f, cy), white_brush.get(), 1.7f);
            } else if (i == 1) {
                if (m_media.is_playing) {
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx - 4.0f, cy - 5.0f, cx - 1.3f, cy + 5.0f), 1.0f, 1.0f), white_brush.get());
                    dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(cx + 1.3f, cy - 5.0f, cx + 4.0f, cy + 5.0f), 1.0f, 1.0f), white_brush.get());
                } else {
                    com_ptr<ID2D1PathGeometry> tri;
                    m_d2d_factory->CreatePathGeometry(tri.put());
                    com_ptr<ID2D1GeometrySink> sink;
                    tri->Open(sink.put());
                    sink->BeginFigure(D2D1::Point2F(cx - 3.2f, cy - 5.2f), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(D2D1::Point2F(cx + 5.2f, cy));
                    sink->AddLine(D2D1::Point2F(cx - 3.2f, cy + 5.2f));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    sink->Close();
                    dc->FillGeometry(tri.get(), white_brush.get());
                }
            } else {
                dc->FillRectangle(D2D1::RectF(cx + 3.1f, cy - 4.2f, cx + 4.8f, cy + 4.2f), white_brush.get());
                dc->DrawLine(D2D1::Point2F(cx - 3.8f, cy - 4.2f), D2D1::Point2F(cx + 2.0f, cy), white_brush.get(), 1.7f);
                dc->DrawLine(D2D1::Point2F(cx - 3.8f, cy + 4.2f), D2D1::Point2F(cx + 2.0f, cy), white_brush.get(), 1.7f);
            }
        }

        // Vertical glass divider
        {
            const float div_x = left + kLeftPaneWidthDip;
            D2D1_GRADIENT_STOP dstops[3] = {
                { 0.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f) },
                { 0.5f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.22f * a) },
                { 1.0f, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.00f) }
            };
            com_ptr<ID2D1GradientStopCollection> sc;
            dc->CreateGradientStopCollection(dstops, 3, sc.put());
            com_ptr<ID2D1LinearGradientBrush> div_brush;
            dc->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(div_x, top + 14.0f), D2D1::Point2F(div_x, top + h - 14.0f)),
                sc.get(), div_brush.put());
            dc->DrawLine(D2D1::Point2F(div_x, top + 14.0f), D2D1::Point2F(div_x, top + h - 14.0f), div_brush.get(), 1.0f);
        }

        // RIGHT PANE: Scrollbar-Free, Click-to-Seek Synced Lyrics
        const D2D1_RECT_F pane = lyrics_pane_bounds_dip();
        const float pane_w = std::max(10.0f, pane.right - pane.left);
        const float pane_h = std::max(10.0f, pane.bottom - pane.top);

        dc->PushAxisAlignedClip(pane, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

        if (m_measured_lyrics.empty()) {
            std::wstring msg = L"No lyrics found";
            if (m_lyrics.status == LyricsStatus::Loading)           msg = L"Fetching lyrics...";
            else if (m_lyrics.status == LyricsStatus::Instrumental) msg = L"Instrumental track";
            draw_text_shadowed(
                dc, msg, m_font_sub.get(),
                pane.left + 8.0f, pane.top + pane_h * 0.5f - 10.0f, pane_w - 16.0f, 20.0f,
                muted_brush.get(), shadow_brush.get());
        } else {
            const int active_idx  = active_lyric_index();
            const int hovered_idx = hovered_lyric_index();

            com_ptr<ID2D1SolidColorBrush> lyric_fg, lyric_shadow, hover_pill;
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f), lyric_fg.put());
            dc->CreateSolidColorBrush(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.55f), lyric_shadow.put());
            dc->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.12f), hover_pill.put());

            for (size_t i = 0; i < m_measured_lyrics.size(); ++i) {
                const auto& line = m_measured_lyrics[i];
                const float draw_y = pane.top + line.y_top - m_lyrics_scroll_y.value;
                if (draw_y + line.height < pane.top - 10.0f || draw_y > pane.bottom + 10.0f) {
                    continue;
                }

                const float mid_y = draw_y + line.height * 0.5f;
                const float top_fade = std::clamp((mid_y - pane.top) / 22.0f, 0.0f, 1.0f);
                const float bot_fade = std::clamp((pane.bottom - mid_y) / 24.0f, 0.0f, 1.0f);
                const float edge_fade = std::min(top_fade, bot_fade);

                const bool is_active  = (static_cast<int>(i) == active_idx);
                const bool is_hovered = m_lyrics.is_synced && (static_cast<int>(i) == hovered_idx);

                if (is_hovered) {
                    hover_pill->SetOpacity(0.13f * a * edge_fade);
                    dc->FillRoundedRectangle(
                        D2D1::RoundedRect(
                            D2D1::RectF(pane.left + 2.0f, draw_y - 3.0f, pane.right - 2.0f, draw_y + line.height + 3.0f),
                            7.0f, 7.0f),
                        hover_pill.get());
                }

                const float line_alpha = is_active ? 0.98f : (is_hovered ? 0.92f : 0.54f);
                lyric_fg->SetColor(is_active
                    ? D2D1::ColorF(0.95f, 0.99f, 1.00f, line_alpha * a * edge_fade)
                    : D2D1::ColorF(0.90f, 0.94f, 1.00f, line_alpha * a * edge_fade));
                lyric_shadow->SetOpacity(0.55f * line_alpha * a * edge_fade);

                IDWriteTextFormat* fmt = is_active ? m_font_lyric_active.get() : m_font_lyric.get();
                draw_text_shadowed(
                    dc, line.text, fmt,
                    pane.left + 8.0f, draw_y, std::min(kLyricWrapWidthDip, pane_w - 14.0f), line.height + 6.0f,
                    lyric_fg.get(), lyric_shadow.get());
            }
        }

        dc->PopAxisAlignedClip();
    }

    draw_gear_button(dc, a);

    dc->EndDraw();
    dc->SetTarget(nullptr);
}

bool NotchCompositor::hit_test_dip(float x, float y) const noexcept {
    if (m_state == NotchState::Hidden) return false;
    const float left = (kCanvasWidthDip - m_width.value) * 0.5f;
    return x >= left - m_ear_r.value * 0.5f &&
           x <= left + m_width.value + m_ear_r.value * 0.5f &&
           y >= m_offset_y.value &&
           y <= m_offset_y.value + m_height.value;
}

MediaCommand NotchCompositor::click_button_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || m_settings_open || m_update_banner_open || !has_media_layout()) {
        return MediaCommand::None;
    }
    if (pt_in_rect(x, y, media_button_rect_dip(0))) return MediaCommand::Previous;
    if (pt_in_rect(x, y, media_button_rect_dip(1))) return MediaCommand::TogglePlayPause;
    if (pt_in_rect(x, y, media_button_rect_dip(2))) return MediaCommand::Next;
    return MediaCommand::None;
}

DragTarget NotchCompositor::hit_test_drag_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || m_update_banner_open) return DragTarget::None;
    if (m_settings_open) {
        if (pt_in_rect(x, y, settings_slider_rect_dip(0))) return DragTarget::BassSlider;
        if (pt_in_rect(x, y, settings_slider_rect_dip(1))) return DragTarget::BassFreqSlider;
        if (pt_in_rect(x, y, settings_slider_rect_dip(2))) return DragTarget::GlassSlider;
        return DragTarget::None;
    }
    if (has_media_layout() && m_media.duration_sec > 0.0 && pt_in_rect(x, y, slider_bounds_dip())) {
        return DragTarget::MediaSlider;
    }
    return DragTarget::None;
}

bool NotchCompositor::hit_test_gear_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || m_update_banner_open) return false;
    D2D1_RECT_F gr = gear_button_rect_dip();
    gr.left   -= 3.0f;
    gr.top    -= 3.0f;
    gr.right  += 3.0f;
    gr.bottom += 3.0f;
    return pt_in_rect(x, y, gr);
}

bool NotchCompositor::hit_test_startup_toggle_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || !m_settings_open || m_update_banner_open) return false;
    return pt_in_rect(x, y, startup_row_rect_dip());
}

bool NotchCompositor::hit_test_check_updates_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || !m_settings_open || m_update_banner_open) return false;
    return pt_in_rect(x, y, check_updates_btn_rect_dip());
}

bool NotchCompositor::hit_test_update_accept_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || !m_update_banner_open) return false;
    if (m_update.state != UpdateState::Available && m_update.state != UpdateState::Error) return false;
    return pt_in_rect(x, y, update_accept_btn_rect_dip());
}

bool NotchCompositor::hit_test_update_later_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || !m_update_banner_open) return false;
    if (is_update_busy(m_update.state)) return false;
    return pt_in_rect(x, y, update_later_btn_rect_dip());
}

bool NotchCompositor::hit_test_lyrics_pane_dip(float x, float y) const noexcept {
    if (m_state != NotchState::Expanded || m_settings_open || m_update_banner_open || !has_media_layout()) return false;
    return pt_in_rect(x, y, lyrics_pane_bounds_dip());
}

double NotchCompositor::slider_x_to_seconds(float x) const noexcept {
    const D2D1_RECT_F sb = slider_bounds_dip();
    const float frac = std::clamp((x - sb.left) / std::max(1.0f, sb.right - sb.left), 0.0f, 1.0f);
    return frac * m_media.duration_sec;
}

float NotchCompositor::settings_slider_x_to_unit(DragTarget target, float x) const noexcept {
    int row = 2;
    if (target == DragTarget::BassSlider)          row = 0;
    else if (target == DragTarget::BassFreqSlider) row = 1;
    const D2D1_RECT_F sb = settings_slider_rect_dip(row);
    return std::clamp((x - sb.left) / std::max(1.0f, sb.right - sb.left), 0.0f, 1.0f);
}