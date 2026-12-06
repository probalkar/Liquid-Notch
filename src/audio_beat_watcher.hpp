#pragma once
#include <windows.h>
#include <unknwn.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>

struct AudioBeatSnapshot {
    float level = 0.0f;         // 0..1 overall loudness
    float bass = 0.0f;          // 0..1 sub-bass energy
    float beat_strength = 0.0f; // 0..1 strength of last bass beat
    uint32_t beat_count = 0;    // increments once per detected bass beat
};

class AudioBeatWatcher {
public:
    ~AudioBeatWatcher() { stop(); }

    void start() {
        m_running = true;
        m_thread = std::thread([this] { worker_loop(); });
    }

    void stop() {
        m_running = false;
        if (m_thread.joinable()) m_thread.join();
    }

    // 0.0 = Off (absolutely no beats/waves), 0.01 = rarest deep drops, 1.0 = frequent punchy kicks
    void set_frequency(float freq) noexcept {
        m_frequency.store(std::clamp(freq, 0.0f, 1.0f), std::memory_order_relaxed);
    }

    AudioBeatSnapshot snapshot() const noexcept {
        return {
            m_level.load(std::memory_order_relaxed),
            m_bass.load(std::memory_order_relaxed),
            m_beat_strength.load(std::memory_order_relaxed),
            m_beat_count.load(std::memory_order_relaxed)
        };
    }

private:
    static std::wstring get_device_id(IMMDevice* dev) {
        if (!dev) return {};
        LPWSTR raw = nullptr;
        if (FAILED(dev->GetId(&raw)) || !raw) return {};
        std::wstring id(raw);
        CoTaskMemFree(raw);
        return id;
    }

    static bool get_active_render_device(IMMDeviceEnumerator* enumerator, winrt::com_ptr<IMMDevice>& out_dev) {
        if (!enumerator) return false;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, out_dev.put())) && out_dev) {
            return true;
        }
        return SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, out_dev.put())) && out_dev;
    }

    void worker_loop() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);

        while (m_running) {
            run_capture_session();
            if (m_running) {
                std::this_thread::sleep_for(std::chrono::milliseconds(350));
            }
        }

        CoUninitialize();
    }

    void run_capture_session() {
        winrt::com_ptr<IMMDeviceEnumerator> enumerator;
        if (FAILED(CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                IID_PPV_ARGS(enumerator.put())))) {
            return;
        }

        winrt::com_ptr<IMMDevice> device;
        if (!get_active_render_device(enumerator.get(), device)) {
            return;
        }
        const std::wstring active_dev_id = get_device_id(device.get());

        winrt::com_ptr<IAudioClient> client;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void()))) {
            return;
        }

        WAVEFORMATEX* pwfx = nullptr;
        if (FAILED(client->GetMixFormat(&pwfx)) || !pwfx) {
            return;
        }

        const bool is_float =
            (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
            (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
        const bool is_pcm16 =
            (pwfx->wFormatTag == WAVE_FORMAT_PCM && pwfx->wBitsPerSample == 16) ||
            (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
             pwfx->wBitsPerSample == 16 &&
             reinterpret_cast<WAVEFORMATEXTENSIBLE*>(pwfx)->SubFormat == KSDATAFORMAT_SUBTYPE_PCM);

        const uint32_t channels = std::max<uint32_t>(1, pwfx->nChannels);
        const double sample_rate = static_cast<double>(std::max<DWORD>(8000, pwfx->nSamplesPerSec));

        HRESULT hr = client->Initialize(
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_LOOPBACK,
            500000, 0, pwfx, nullptr);
        CoTaskMemFree(pwfx);
        if (FAILED(hr)) return;

        winrt::com_ptr<IAudioCaptureClient> capture;
        if (FAILED(client->GetService(IID_PPV_ARGS(capture.put())))) return;
        if (FAILED(client->Start())) return;

        // Live-adjustable 2nd-order Butterworth low-pass biquad (95 Hz at 1% -> 195 Hz at 100%)
        double b0 = 0.0, b1 = 0.0, b2 = 0.0, a1 = 0.0, a2 = 0.0;
        double z1 = 0.0, z2 = 0.0;
        float applied_norm = -1.0f;

        auto update_biquad = [&](float fn) {
            constexpr double kPi = 3.14159265358979323846;
            const double cutoff_hz = 95.0 + 100.0 * static_cast<double>(std::clamp(fn, 0.0f, 1.0f));
            const double omega  = 2.0 * kPi * cutoff_hz / sample_rate;
            const double sn     = std::sin(omega);
            const double cs     = std::cos(omega);
            const double alpha  = sn / (2.0 * 0.7071067811865476);
            const double a0_inv = 1.0 / (1.0 + alpha);

            b0 = ((1.0 - cs) * 0.5) * a0_inv;
            b1 =  (1.0 - cs)        * a0_inv;
            b2 = ((1.0 - cs) * 0.5) * a0_inv;
            a1 = (-2.0 * cs)        * a0_inv;
            a2 =  (1.0 - alpha)     * a0_inv;
            applied_norm = fn;
        };

        const float init_f = m_frequency.load(std::memory_order_relaxed);
        update_biquad(init_f > 0.005f ? std::clamp((init_f - 0.01f) / 0.99f, 0.0f, 1.0f) : 0.0f);

        const uint32_t hop_frames = std::max<uint32_t>(128, static_cast<uint32_t>(sample_rate * 0.015));
        const float hop_dt = static_cast<float>(hop_frames / sample_rate);

        uint32_t hop_count = 0;
        double hop_full_sq = 0.0;
        double hop_bass_sq = 0.0;
        double hop_high_sq = 0.0;

        float prev_bass = 0.0f;
        float avg_bass  = 0.0020f;
        float avg_flux  = 0.0004f;
        float smooth_level = 0.0f;
        float smooth_bass  = 0.0f;

        float cooldown_sec   = 0.0f;
        float since_beat     = 1.0f;
        float beat_peak      = 0.0f;
        float min_since_beat = 0.0f;

        auto last_dev_check = std::chrono::steady_clock::now();

        auto evaluate_hop = [&]() {
            const float f = m_frequency.load(std::memory_order_relaxed);
            const bool enabled = (f > 0.005f);
            const float fn = enabled ? std::clamp((f - 0.01f) / 0.99f, 0.0f, 1.0f) : 0.0f;

            if (enabled && std::fabs(fn - applied_norm) > 0.01f) {
                update_biquad(fn);
            }

            const double inv_n = 1.0 / static_cast<double>(hop_frames);
            const float rms_full = static_cast<float>(std::sqrt(hop_full_sq * inv_n));
            const float rms_bass = static_cast<float>(std::sqrt(hop_bass_sq * inv_n));
            const float rms_high = static_cast<float>(std::sqrt(hop_high_sq * inv_n));

            hop_count   = 0;
            hop_full_sq = 0.0;
            hop_bass_sq = 0.0;
            hop_high_sq = 0.0;

            cooldown_sec = std::max(0.0f, cooldown_sec - hop_dt);
            since_beat   = std::min(10.0f, since_beat + hop_dt);

            if (since_beat < 0.08f) {
                beat_peak = std::max(beat_peak, rms_bass);
            }
            min_since_beat = std::min(min_since_beat, rms_bass);

            const float norm_level = std::clamp(rms_full * 4.5f, 0.0f, 1.0f);
            const float norm_bass  = std::clamp(rms_bass * 6.5f, 0.0f, 1.0f);
            smooth_level = smooth_level * 0.72f + norm_level * 0.28f;
            smooth_bass  = smooth_bass  * 0.65f + norm_bass  * 0.35f;

            const float flux = std::max(0.0f, rms_bass - prev_bass);
            prev_bass = rms_bass;

            // At 0% frequency, emit zero beats while keeping rolling baselines warm for instant resume
            if (enabled) {
                const float high_ratio  = 0.28f - 0.16f * fn; // 0.28 (strict sub-bass) -> 0.12 (broad punch)
                const float flux_mult   = 2.35f - 1.00f * fn; // 2.35x -> 1.35x
                const float floor_mult  = 1.30f - 0.24f * fn; // 1.30x -> 1.06x
                const float dip_ratio   = 0.75f + 0.17f * fn; // 0.75 -> 0.92
                const float dip_timeout = 0.50f - 0.28f * fn; // 0.50s -> 0.22s
                const float cooldown_cd = 0.44f - 0.31f * fn; // 0.44s (rare drops) -> 0.13s (fast kicks)

                const bool is_bassy    = (rms_bass > 0.0006f) && (rms_bass > rms_high * high_ratio);
                const bool has_attack  = (flux > std::max(0.00018f, avg_flux * flux_mult));
                const bool above_floor = (rms_bass > avg_bass * floor_mult);
                const bool dipped      = (min_since_beat < beat_peak * dip_ratio) || (since_beat >= dip_timeout);

                if (is_bassy && has_attack && above_floor && dipped && cooldown_sec <= 0.0f) {
                    const float ratio = rms_bass / std::max(0.0006f, avg_bass);
                    const float strength = std::clamp((ratio - 0.85f) * 0.68f, 0.58f, 1.0f);
                    m_beat_strength.store(strength, std::memory_order_relaxed);
                    m_beat_count.fetch_add(1, std::memory_order_relaxed);

                    cooldown_sec   = cooldown_cd;
                    since_beat     = 0.0f;
                    beat_peak      = rms_bass;
                    min_since_beat = rms_bass;
                }
            }

            const float clamped_flux = std::min(flux, avg_flux * 3.0f + 0.0008f);
            avg_flux = std::max(0.00008f, avg_flux * 0.955f + clamped_flux * 0.045f);

            const float bass_rate = (rms_bass > avg_bass) ? 0.015f : 0.050f;
            avg_bass = std::max(0.0003f, avg_bass * (1.0f - bass_rate) + rms_bass * bass_rate);

            m_level.store(smooth_level, std::memory_order_relaxed);
            m_bass.store(smooth_bass, std::memory_order_relaxed);
        };

        while (m_running) {
            const auto now = std::chrono::steady_clock::now();
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - last_dev_check).count() >= 1000) {
                last_dev_check = now;
                winrt::com_ptr<IMMDevice> cur_dev;
                if (get_active_render_device(enumerator.get(), cur_dev)) {
                    if (get_device_id(cur_dev.get()) != active_dev_id) {
                        break;
                    }
                }
            }

            UINT32 packet_len = 0;
            hr = capture->GetNextPacketSize(&packet_len);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) break;

            if (packet_len == 0) {
                smooth_level *= 0.90f;
                smooth_bass  *= 0.90f;
                prev_bass    *= 0.85f;
                cooldown_sec = std::max(0.0f, cooldown_sec - 0.010f);
                since_beat   = std::min(10.0f, since_beat + 0.010f);
                min_since_beat = 0.0f;
                m_level.store(smooth_level, std::memory_order_relaxed);
                m_bass.store(smooth_bass, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            while (packet_len > 0 && m_running) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(hr)) break;

                auto push_sample = [&](double mono) {
                    const double bass = b0 * mono + z1;
                    z1 = b1 * mono - a1 * bass + z2;
                    z2 = b2 * mono - a2 * bass;
                    const double mid_high = mono - bass;

                    hop_full_sq += mono * mono;
                    hop_bass_sq += bass * bass;
                    hop_high_sq += mid_high * mid_high;

                    if (++hop_count >= hop_frames) {
                        evaluate_hop();
                    }
                };

                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                    for (UINT32 i = 0; i < frames; ++i) push_sample(0.0);
                } else if (is_float) {
                    const float* fdata = reinterpret_cast<const float*>(data);
                    for (UINT32 i = 0; i < frames; ++i) {
                        double mono = 0.0;
                        for (uint32_t c = 0; c < channels; ++c) mono += static_cast<double>(fdata[i * channels + c]);
                        push_sample(mono / static_cast<double>(channels));
                    }
                } else if (is_pcm16) {
                    const int16_t* sdata = reinterpret_cast<const int16_t*>(data);
                    for (UINT32 i = 0; i < frames; ++i) {
                        double mono = 0.0;
                        for (uint32_t c = 0; c < channels; ++c) mono += static_cast<double>(sdata[i * channels + c]) / 32768.0;
                        push_sample(mono / static_cast<double>(channels));
                    }
                }

                capture->ReleaseBuffer(frames);

                if (FAILED(capture->GetNextPacketSize(&packet_len))) break;
            }
        }

        client->Stop();
    }

    std::atomic<bool> m_running{ false };
    std::thread m_thread;
    std::atomic<float> m_frequency{ 0.25f };
    std::atomic<float> m_level{ 0.0f };
    std::atomic<float> m_bass{ 0.0f };
    std::atomic<float> m_beat_strength{ 0.0f };
    std::atomic<uint32_t> m_beat_count{ 0 };
};