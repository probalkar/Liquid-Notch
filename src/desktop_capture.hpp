#pragma once
#include <windows.h>
#include <unknwn.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <winrt/base.h>

#include <algorithm>
#include <cstdint>
#include <vector>

class DesktopCapture {
public:
    static bool find_adapter_for_monitor(
        HMONITOR target_mon,
        winrt::com_ptr<IDXGIAdapter1>& out_adapter,
        winrt::com_ptr<IDXGIOutput1>& out_output,
        RECT& out_mon_rect) noexcept
    {
        winrt::com_ptr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) return false;

        for (UINT a = 0;; ++a) {
            winrt::com_ptr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(a, adapter.put()) == DXGI_ERROR_NOT_FOUND) break;

            for (UINT o = 0;; ++o) {
                winrt::com_ptr<IDXGIOutput> output;
                if (adapter->EnumOutputs(o, output.put()) == DXGI_ERROR_NOT_FOUND) break;

                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop) {
                    if (!target_mon || desc.Monitor == target_mon) {
                        out_adapter = adapter;
                        out_output = output.try_as<IDXGIOutput1>();
                        out_mon_rect = desc.DesktopCoordinates;
                        if (out_output) return true;
                    }
                }
            }
        }
        return false;
    }

    bool initialize(
        ID3D11Device* device,
        IDXGIOutput1* output,
        RECT mon_rect,
        int win_x,
        int win_y,
        int win_w,
        int win_h,
        int pad_px = 56)
    {
        m_device = device;
        m_output.copy_from(output);
        m_mon_rect = mon_rect;

        const int mon_w = mon_rect.right - mon_rect.left;
        const int mon_h = mon_rect.bottom - mon_rect.top;
        const int rel_x = win_x - mon_rect.left;
        const int rel_y = win_y - mon_rect.top;

        m_src_left   = std::clamp(rel_x - pad_px, 0, std::max(0, mon_w - 1));
        m_src_top    = std::clamp(rel_y - pad_px, 0, std::max(0, mon_h - 1));
        m_src_right  = std::clamp(rel_x + win_w + pad_px, m_src_left + 1, mon_w);
        m_src_bottom = std::clamp(rel_y + win_h + pad_px, m_src_top + 1, mon_h);

        m_crop_w = m_src_right - m_src_left;
        m_crop_h = m_src_bottom - m_src_top;
        m_win_offset_x = static_cast<float>(rel_x - m_src_left);
        m_win_offset_y = static_cast<float>(rel_y - m_src_top);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(m_crop_w);
        td.Height = static_cast<UINT>(m_crop_h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc = { 1, 0 };
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        if (FAILED(m_device->CreateTexture2D(&td, nullptr, m_crop_tex.put()))) return false;
        if (FAILED(m_device->CreateShaderResourceView(m_crop_tex.get(), nullptr, m_crop_srv.put()))) return false;

        m_meta_buf.reserve(4096);
        return create_duplication();
    }

    // Returns true if pixels behind the notch changed and were copied onto the GPU
    bool acquire_if_dirty(ID3D11DeviceContext* ctx) {
        if (m_paused) return false;
        if (!m_dupl) {
            if (!create_duplication()) return false;
        }

        DXGI_OUTDUPL_FRAME_INFO info{};
        winrt::com_ptr<IDXGIResource> res;
        HRESULT hr = m_dupl->AcquireNextFrame(0, &info, res.put());

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            return false;
        }
        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_INVALID_CALL) {
            m_dupl = nullptr;
            return false;
        }
        if (FAILED(hr) || !res) {
            return false;
        }

        // Ignore mouse-pointer-only frames when desktop pixels did not change
        if (m_has_frame && info.LastPresentTime.QuadPart == 0) {
            m_dupl->ReleaseFrame();
            return false;
        }

        bool region_dirty = true;
        if (m_has_frame && info.TotalMetadataBufferSize > 0) {
            if (m_meta_buf.size() < info.TotalMetadataBufferSize) {
                m_meta_buf.resize(info.TotalMetadataBufferSize);
            }

            UINT move_bytes = 0;
            HRESULT hr_move = m_dupl->GetFrameMoveRects(
                static_cast<UINT>(m_meta_buf.size()),
                reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(m_meta_buf.data()),
                &move_bytes);

            bool touched = false;
            UINT total_rects = 0;

            if (SUCCEEDED(hr_move)) {
                const UINT move_count = move_bytes / sizeof(DXGI_OUTDUPL_MOVE_RECT);
                total_rects += move_count;
                const auto* moves = reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT*>(m_meta_buf.data());
                for (UINT i = 0; i < move_count; ++i) {
                    if (overlaps_crop(moves[i].DestinationRect)) {
                        touched = true;
                        break;
                    }
                }
            }

            UINT dirty_bytes = 0;
            HRESULT hr_dirty = S_OK;
            if (!touched) {
                hr_dirty = m_dupl->GetFrameDirtyRects(
                    static_cast<UINT>(m_meta_buf.size()),
                    reinterpret_cast<RECT*>(m_meta_buf.data()),
                    &dirty_bytes);
                if (SUCCEEDED(hr_dirty)) {
                    const UINT dirty_count = dirty_bytes / sizeof(RECT);
                    total_rects += dirty_count;
                    const auto* dirty = reinterpret_cast<const RECT*>(m_meta_buf.data());
                    for (UINT i = 0; i < dirty_count; ++i) {
                        if (overlaps_crop(dirty[i])) {
                            touched = true;
                            break;
                        }
                    }
                }
            }

            if (SUCCEEDED(hr_move) && SUCCEEDED(hr_dirty) && total_rects > 0 && !touched) {
                region_dirty = false;
            }
        }

        bool updated = false;
        if (region_dirty) {
            auto desktop_tex = res.try_as<ID3D11Texture2D>();
            if (desktop_tex && m_crop_tex) {
                D3D11_BOX box{};
                box.left   = static_cast<UINT>(m_src_left);
                box.top    = static_cast<UINT>(m_src_top);
                box.front  = 0;
                box.right  = static_cast<UINT>(m_src_right);
                box.bottom = static_cast<UINT>(m_src_bottom);
                box.back   = 1;

                ctx->CopySubresourceRegion(m_crop_tex.get(), 0, 0, 0, 0, desktop_tex.get(), 0, &box);
                m_has_frame = true;
                updated = true;
            }
        }

        m_dupl->ReleaseFrame();
        return updated;
    }

    void set_paused(bool paused) noexcept { m_paused = paused; }
    bool is_paused() const noexcept { return m_paused; }
    bool has_frame() const noexcept { return m_has_frame; }

    ID3D11ShaderResourceView* srv() const noexcept { return m_crop_srv.get(); }
    int crop_width() const noexcept { return m_crop_w; }
    int crop_height() const noexcept { return m_crop_h; }
    float win_offset_x() const noexcept { return m_win_offset_x; }
    float win_offset_y() const noexcept { return m_win_offset_y; }

private:
    bool overlaps_crop(const RECT& r) const noexcept {
        return r.left < m_src_right && r.right > m_src_left &&
               r.top < m_src_bottom && r.bottom > m_src_top;
    }

    bool create_duplication() noexcept {
        m_dupl = nullptr;
        if (!m_device || !m_output) return false;
        return SUCCEEDED(m_output->DuplicateOutput(m_device, m_dupl.put()));
    }

    ID3D11Device* m_device = nullptr;
    winrt::com_ptr<IDXGIOutput1> m_output;
    winrt::com_ptr<IDXGIOutputDuplication> m_dupl;
    RECT m_mon_rect{};

    int m_src_left = 0, m_src_top = 0, m_src_right = 1, m_src_bottom = 1;
    int m_crop_w = 1, m_crop_h = 1;
    float m_win_offset_x = 0.0f;
    float m_win_offset_y = 0.0f;
    bool m_has_frame = false;
    bool m_paused = false;

    std::vector<uint8_t> m_meta_buf;
    winrt::com_ptr<ID3D11Texture2D> m_crop_tex;
    winrt::com_ptr<ID3D11ShaderResourceView> m_crop_srv;
};