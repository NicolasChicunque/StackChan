/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <esp_mn_iface.h>
#include <esp_wn_iface.h>
#include <model_path.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

class AudioCodec;

/**
 * @brief Lightweight half-duplex Wake Word & Mic Capture engine (zero AFE).
 *
 * `mic_task_loop` exclusively owns I2S RX and the WakeNet/MultiNet detector:
 *  - Paused:   I2S RX closed + detector unloaded (0% CPU, +20 KB internal DMA free).
 *  - Capture:  I2S RX open (150 ms anti-pop), detector unloaded, streams DC-blocked 16 kHz PCM.
 *  - WakeWord: loads WakeNet9L / SD MultiNet7 on demand for offline SLEEP wake detection.
 */
class VoiceWakeEngine {
public:
    enum class Mode : int { Paused = 0, WakeWord, Capture };
    enum class Backend { None = 0, WakeNetBuiltin, CustomMultiNet };

    struct Config {
        std::string wake_phrase = "Hi StackChan";
        int sensitivity_pct     = 75;  // 10..95 (higher = easier to trigger)
    };

    VoiceWakeEngine() = default;
    ~VoiceWakeEngine();

    bool start(const Config& cfg,
               std::function<void(const std::string& phrase)> on_wake,
               std::function<void(const int16_t* pcm16k, size_t samples, int rms)> on_capture_pcm);
    void stop();

    void setMode(Mode mode);
    Mode mode() const { return static_cast<Mode>(_mode.load()); }
    bool isRunning() const { return _running.load(); }

    Backend backend() const { return _backend; }
    std::string activePhrase() const;
    std::string statusText() const;

    bool updatePhrase(const std::string& raw_phrase, int sensitivity_pct);

    static std::string sanitizePhrase(const std::string& raw);
    static std::string toPhoneticEn(const std::string& clean_phrase);

private:
    bool probe_sd_mn7();
    bool load_custom_mn7_models();
    bool load_builtin_assets_models();
    bool load_detector();
    void unload_detector();
    void apply_sensitivity_locked();

    void sync_codec_input(AudioCodec* codec, bool want_on, int& warmup_frames);
    bool detect_chunk_locked(int16_t* pcm16k);
    void fire_wake_if_ready();

    static void mic_task_entry(void* arg);
    void mic_task_loop();

    Config _cfg;
    Backend _backend = Backend::None;
    std::string _active_phrase;
    std::string _status_text = "Idle";
    mutable std::mutex _mtx;

    std::function<void(const std::string&)> _on_wake;
    std::function<void(const int16_t*, size_t, int)> _on_capture;

    uint8_t* _psram_model_blob   = nullptr;
    size_t _psram_model_size     = 0;
    bool _has_sd_mn7             = false;
    srmodel_list_t* _models      = nullptr;
    const esp_wn_iface_t* _wn    = nullptr;
    model_iface_data_t* _wn_data = nullptr;
    esp_mn_iface_t* _mn          = nullptr;
    model_iface_data_t* _mn_data = nullptr;
    int _chunk_samples           = 0;

    std::atomic<bool> _running{false};
    std::atomic<bool> _exited{true};
    std::atomic<int> _mode{static_cast<int>(Mode::Paused)};
    std::atomic<bool> _input_active{false};
    std::atomic<bool> _detector_loaded{false};
    std::atomic<bool> _reapply_sens{false};
    std::atomic<uint32_t> _last_wake_ms{0};
};
