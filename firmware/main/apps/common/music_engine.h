/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <apps/app_music_player/music_wifi_service.h>
#include <esp_heap_caps.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/**
 * @brief Shared, full-duplex-safe background Music & Internet Radio engine.
 *
 * Designed to run behind AppVoice (or any foreground app) without disabling the
 * microphone input channel (preserves ES7210 hardware AEC reference loopback).
 * Supports MicroSD MP3/WAV playback, HTTP/HTTPS MP3/AAC Internet Radio, smooth
 * voice-turn ducking, and real-time peak/RMS metering for audio-reactive dance.
 */
class MusicEngine {
public:
    struct Snapshot {
        bool started       = false;
        bool playing       = false;
        bool ducked        = false;
        bool is_radio      = false;
        bool sd_mounted    = false;
        bool has_sound     = false;
        int track_count    = 0;
        int station_count  = 0;
        int track_index    = 0;
        int station_index  = 0;
        int volume         = 60;
        int peak           = 0;
        float level        = 0.0f;
        std::string title;
    };

    static MusicEngine& instance();

    void start();
    void stop();
    bool isRunning() const { return _task_running.load(); }

    /* ------------------------- Voice / App Controls ----------------------- */
    std::string play(const std::string& query = "");
    std::string playRandom();
    std::string playRadio(const std::string& station_query = "");
    std::string pause();
    std::string resume();
    std::string stopPlayback();
    std::string nextTrack();
    std::string prevTrack();
    std::string restartTrack();
    std::string setShuffle(bool enabled);
    std::string setRepeat(bool enabled);
    std::string nowPlayingInfo() const;
    std::string setVolume(int vol);
    std::string changeVolume(int delta);
    std::string listStations() const;
    std::string listSummary() const;

    // Pause PCM output cleanly during a voice command turn without losing state
    void setDucking(bool ducked);
    bool isDucked() const { return _ducked.load(); }
    bool isPlaying() const { return _playing.load(); }

    // Decoupled 24 kHz mono PCM pull API for the single I2S output feeder task
    size_t popPcm24k(int16_t* out, size_t max_samples);
    size_t pcmAvailable() const;

    Snapshot getSnapshot() const;

private:
    template <typename T>
    struct PsramAlloc {
        using value_type = T;
        PsramAlloc() noexcept = default;
        template <class U>
        constexpr PsramAlloc(const PsramAlloc<U>&) noexcept {}
        T* allocate(std::size_t n)
        {
            void* p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!p) p = heap_caps_malloc(n * sizeof(T), MALLOC_CAP_8BIT);
            return static_cast<T*>(p);
        }
        void deallocate(T* p, std::size_t) noexcept { heap_caps_free(p); }
        template <class U>
        bool operator==(const PsramAlloc<U>&) const noexcept { return true; }
        template <class U>
        bool operator!=(const PsramAlloc<U>&) const noexcept { return false; }
    };

    using PsramStr = std::basic_string<char, std::char_traits<char>, PsramAlloc<char>>;

    struct TrackItem {
        PsramStr path;
        PsramStr title;
        bool is_mp3 = false;
    };

    struct AudioProbe {
        uint32_t duration_ms = 0;
        uint32_t byte_rate   = 0;
        uint16_t format_tag  = 0;
        uint16_t channels    = 0;
        uint16_t bits        = 0;
        uint32_t sample_rate = 0;
        uint32_t data_offset = 0;
        uint32_t data_size   = 0;
        bool valid           = false;
    };

    MusicEngine() = default;
    ~MusicEngine();

    bool mount_sd();
    void unmount_sd();
    void scan_tracks();
    void load_prefs();
    void save_prefs();

    bool start_track_locked(int idx);
    bool start_radio_locked(int station_idx);
    int pick_random_track_locked() const;

    static AudioProbe probe_wav(const std::string& path);
    static AudioProbe probe_mp3(const std::string& path);
    static std::string to_lower(const std::string& s);
    static std::string ext_of(const std::string& name);
    static std::string base_title(const std::string& path);

    static void audio_task_entry(void* arg);
    void audio_task_loop();

    mutable std::mutex _mtx;
    std::vector<TrackItem, PsramAlloc<TrackItem>> _tracks;
    int _track_idx        = 0;
    int _radio_idx        = 0;
    int _volume           = 60;
    bool _sd_mounted      = false;
    bool _sd_owned        = false;
    void* _sd_card_handle = nullptr;

    std::unique_ptr<MusicWifiService> _wifi_svc;

    std::string _active_path;
    std::string _now_playing;
    bool _active_is_mp3   = false;
    bool _active_is_radio = false;
    AudioProbe _active_probe;

    struct PcmRing {
        int16_t* buf    = nullptr;
        size_t capacity = 0;
        size_t head     = 0;
        size_t tail     = 0;
        size_t count    = 0;
        mutable std::mutex mtx;

        bool allocate(size_t samples);
        void release();
        void clear();
        size_t push(const int16_t* data, size_t samples);
        size_t pop(int16_t* out, size_t max_samples);
        size_t available() const;
        size_t freeSpace() const;
    };

    std::atomic<bool> _task_running{false};
    std::atomic<bool> _task_exited{true};
    std::atomic<bool> _started{false};
    std::atomic<bool> _playing{false};
    std::atomic<bool> _ducked{false};
    std::atomic<bool> _radio_mode{false};
    std::atomic<bool> _shuffle{false};
    std::atomic<bool> _repeat{false};
    std::atomic<bool> _prebuffering{false};
    std::atomic<bool> _cmd_reload{false};
    std::atomic<bool> _cmd_close{false};
    std::atomic<int> _peak{0};
    std::atomic<uint32_t> _last_sound_ms{0};
    PcmRing _pcm_ring;
};
