#pragma once
#include <windows.h>
#include <unknwn.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

constexpr UINT kMsgMediaUpdated = WM_APP + 1;

struct MediaInfo {
    std::wstring title;
    std::wstring artist;
    bool has_session = false;
    bool is_playing = false;

    double duration_sec = 0.0;
    double position_sec = 0.0;
    std::chrono::steady_clock::time_point position_sync = std::chrono::steady_clock::now();

    uint64_t thumbnail_id = 0;
    std::vector<uint8_t> thumbnail_bytes;
};

enum class MediaCommand { None, TogglePlayPause, Next, Previous, Seek, SeekAndPlay };

class MediaWatcher {
public:
    ~MediaWatcher() { stop(); }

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

    MediaInfo snapshot() const {
        std::lock_guard lock(m_info_mtx);
        return m_info;
    }

    void send_command(MediaCommand cmd, double seek_sec = 0.0) {
        {
            std::lock_guard lock(m_cmd_mtx);
            m_pending_cmd = cmd;
            m_pending_seek_sec = seek_sec;
        }
        m_cv.notify_one();
    }

private:
    static uint64_t fnv1a_64(const std::vector<uint8_t>& bytes) noexcept {
        uint64_t hash = 14695981039346656037ull;
        for (uint8_t b : bytes) {
            hash ^= static_cast<uint64_t>(b);
            hash *= 1099511628211ull;
        }
        return hash;
    }

    static std::vector<uint8_t> read_thumbnail_bytes(
        const winrt::Windows::Storage::Streams::IRandomAccessStreamReference& ref)
    {
        std::vector<uint8_t> out;
        if (!ref) return out;
        try {
            auto stream = ref.OpenReadAsync().get();
            if (!stream) return out;
            const auto size = static_cast<uint32_t>(std::min<uint64_t>(stream.Size(), 4u * 1024u * 1024u));
            if (size == 0) return out;

            winrt::Windows::Storage::Streams::DataReader reader(stream.GetInputStreamAt(0));
            const uint32_t loaded = reader.LoadAsync(size).get();
            if (loaded == 0) return out;

            out.resize(loaded);
            reader.ReadBytes(out);
        } catch (...) {
            out.clear();
        }
        return out;
    }

    void worker_loop() {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        using namespace winrt::Windows::Media::Control;

        GlobalSystemMediaTransportControlsSessionManager mgr{ nullptr };
        try {
            mgr = GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        } catch (...) {
            winrt::uninit_apartment();
            return;
        }

        std::wstring last_track_key;
        uint64_t thumb_counter = 0;
        uint64_t cached_thumb_hash = 0;
        std::vector<uint8_t> cached_thumb;
        auto track_changed_at = std::chrono::steady_clock::now();
        auto last_thumb_poll  = std::chrono::steady_clock::time_point{};

        std::wstring last_title, last_artist;
        bool last_session = false;
        bool last_playing = false;
        double last_duration = -1.0;
        double last_reported_pos = -1.0;
        uint64_t last_thumb_id = 0;

        while (m_running) {
            MediaCommand cmd = MediaCommand::None;
            double seek_sec = 0.0;
            {
                std::lock_guard lock(m_cmd_mtx);
                cmd = m_pending_cmd;
                seek_sec = m_pending_seek_sec;
                m_pending_cmd = MediaCommand::None;
            }

            try {
                auto session = mgr.GetCurrentSession();
                if (session && cmd != MediaCommand::None) {
                    if (cmd == MediaCommand::TogglePlayPause) {
                        session.TryTogglePlayPauseAsync().get();
                    } else if (cmd == MediaCommand::Next) {
                        session.TrySkipNextAsync().get();
                    } else if (cmd == MediaCommand::Previous) {
                        session.TrySkipPreviousAsync().get();
                    } else if (cmd == MediaCommand::Seek || cmd == MediaCommand::SeekAndPlay) {
                        auto tl = session.GetTimelineProperties();
                        const int64_t start_ticks = tl.StartTime().count();
                        const int64_t req_ticks = start_ticks + static_cast<int64_t>(seek_sec * 10'000'000.0);
                        session.TryChangePlaybackPositionAsync(req_ticks).get();
                        if (cmd == MediaCommand::SeekAndPlay) {
                            session.TryPlayAsync().get();
                        }
                    }
                }

                const auto now = std::chrono::steady_clock::now();
                MediaInfo current{};
                current.position_sync = now;

                if (session) {
                    current.has_session = true;
                    auto pb = session.GetPlaybackInfo();
                    current.is_playing =
                        (pb.PlaybackStatus() == GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing);

                    auto props = session.TryGetMediaPropertiesAsync().get();
                    if (props) {
                        current.title  = props.Title().c_str();
                        current.artist = props.Artist().c_str();

                        const std::wstring key = current.title + L"||" + current.artist;
                        if (key != last_track_key) {
                            last_track_key    = key;
                            track_changed_at  = now;
                            last_thumb_poll   = now;
                            cached_thumb      = read_thumbnail_bytes(props.Thumbnail());
                            cached_thumb_hash = fnv1a_64(cached_thumb);
                            ++thumb_counter;
                        } else {
                            // Browsers often publish a placeholder icon first and update artwork asynchronously
                            const auto since_track_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                now - track_changed_at).count();
                            const auto since_poll_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                now - last_thumb_poll).count();

                            if (cached_thumb.empty() || since_track_ms < 12000 || since_poll_ms >= 2500) {
                                last_thumb_poll = now;
                                std::vector<uint8_t> fresh = read_thumbnail_bytes(props.Thumbnail());
                                if (!fresh.empty()) {
                                    const uint64_t fresh_hash = fnv1a_64(fresh);
                                    if (fresh.size() != cached_thumb.size() || fresh_hash != cached_thumb_hash) {
                                        cached_thumb      = std::move(fresh);
                                        cached_thumb_hash = fresh_hash;
                                        ++thumb_counter;
                                    }
                                }
                            }
                        }

                        current.thumbnail_id    = thumb_counter;
                        current.thumbnail_bytes = cached_thumb;
                    }

                    auto tl = session.GetTimelineProperties();
                    const double start_s = std::chrono::duration<double>(tl.StartTime()).count();
                    const double end_s   = std::chrono::duration<double>(tl.EndTime()).count();
                    double pos_s         = std::chrono::duration<double>(tl.Position()).count();

                    auto last_upd = tl.LastUpdatedTime();
                    if (current.is_playing && last_upd.time_since_epoch().count() > 0) {
                        const double elapsed = std::chrono::duration<double>(winrt::clock::now() - last_upd).count();
                        if (elapsed > 0.0 && elapsed < 1200.0) {
                            pos_s += elapsed;
                        }
                    }

                    current.duration_sec = std::max(0.0, end_s - start_s);
                    current.position_sec = std::clamp(pos_s - start_s, 0.0, std::max(0.0, current.duration_sec));
                } else {
                    last_track_key.clear();
                    cached_thumb.clear();
                    cached_thumb_hash = 0;
                }

                const bool changed =
                    current.has_session != last_session ||
                    current.is_playing  != last_playing ||
                    current.title       != last_title ||
                    current.artist      != last_artist ||
                    current.thumbnail_id != last_thumb_id ||
                    std::fabs(current.duration_sec - last_duration) > 0.25 ||
                    std::fabs(current.position_sec - last_reported_pos) > 1.2 ||
                    cmd == MediaCommand::Seek ||
                    cmd == MediaCommand::SeekAndPlay;

                if (changed) {
                    last_session      = current.has_session;
                    last_playing      = current.is_playing;
                    last_title        = current.title;
                    last_artist       = current.artist;
                    last_thumb_id     = current.thumbnail_id;
                    last_duration     = current.duration_sec;
                    last_reported_pos = current.position_sec;

                    {
                        std::lock_guard lock(m_info_mtx);
                        m_info = current;
                    }
                    if (m_hwnd) PostMessageW(m_hwnd, kMsgMediaUpdated, 0, 0);
                }
            } catch (...) {
                // Transient SMTC error while tab/app reloads
            }

            std::unique_lock lock(m_cmd_mtx);
            m_cv.wait_for(lock, std::chrono::milliseconds(400), [this] {
                return !m_running || m_pending_cmd != MediaCommand::None;
            });
        }

        winrt::uninit_apartment();
    }

    HWND m_hwnd = nullptr;
    std::atomic<bool> m_running{ false };
    std::thread m_thread;

    mutable std::mutex m_info_mtx;
    MediaInfo m_info;

    std::mutex m_cmd_mtx;
    std::condition_variable m_cv;
    MediaCommand m_pending_cmd = MediaCommand::None;
    double m_pending_seek_sec = 0.0;
};