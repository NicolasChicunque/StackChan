/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <mooncake_log.h>

#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32P4
#include <usb_device_uac.h>
#define STACKCHAN_SPEAKER_HAS_UAC 1
#else
#define STACKCHAN_SPEAKER_HAS_UAC 0
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

/**
 * @brief Shared one-shot USB-C Audio Class (UAC2) receiver ("StackChan Speaker").
 *
 * TinyUSB UAC2 can only initialize once per boot on ESP32-S3/P4 USB-OTG.
 * Sharing this singleton lets both standalone AppSpeaker and AppVoice's
 * SpeakerVoiceSkill attach/detach cleanly with zero duplicate downsampling code.
 */
class SpeakerUacService {
public:
    struct Callbacks {
        std::function<void(const int16_t* samples, size_t count)> on_pcm_24k;
        std::function<void(uint32_t volume)> on_volume;
        std::function<void(uint32_t mute)> on_mute;
    };

    static SpeakerUacService& instance()
    {
        static SpeakerUacService s_inst;
        return s_inst;
    }

    bool attach(void* owner, const Callbacks& cbs, std::string& out_status)
    {
#if STACKCHAN_SPEAKER_HAS_UAC
        std::lock_guard<std::mutex> lk(_mtx);
        _owner = owner;
        _cbs   = cbs;

        if (!_initialized) {
            uac_device_config_t cfg = {};
            cfg.skip_tinyusb_init   = false;
            cfg.output_cb           = uac_output_cb;
            cfg.input_cb            = nullptr;
            cfg.set_mute_cb         = uac_mute_cb;
            cfg.set_volume_cb       = uac_volume_cb;
            cfg.cb_ctx              = this;

            esp_err_t err = uac_device_init(&cfg);
            if (err != ESP_OK) {
                _owner     = nullptr;
                _cbs       = {};
                out_status = "USB-C init failed";
                mclog::tagError("SPK_UAC", "uac_device_init failed: {}", static_cast<int>(err));
                return false;
            }
            _initialized = true;
            mclog::tagInfo("SPK_UAC", "USB-C UAC2 speaker initialized");
        }

        out_status = "USB-C ready: StackChan Speaker";
        return true;
#else
        (void)owner;
        (void)cbs;
        out_status = "USB-C UAC not supported";
        return false;
#endif
    }

    void detach(void* owner)
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_owner == owner) {
            _owner = nullptr;
            _cbs   = {};
        }
    }

    bool isSupported() const
    {
#if STACKCHAN_SPEAKER_HAS_UAC
        return true;
#else
        return false;
#endif
    }

    bool isInitialized() const
    {
        std::lock_guard<std::mutex> lk(_mtx);
        return _initialized;
    }

private:
    SpeakerUacService() = default;

    void handle_pcm_48k(const int16_t* samples, size_t count)
    {
        if (!samples || count < 2) return;

        std::lock_guard<std::mutex> lk(_mtx);
        if (!_owner || !_cbs.on_pcm_24k) return;

        constexpr size_t kMaxOut = 512;
        int16_t down[kMaxOut];
#if defined(CONFIG_UAC_SPEAKER_CHANNEL_NUM) && (CONFIG_UAC_SPEAKER_CHANNEL_NUM == 2)
        // 48 kHz stereo (L,R) -> 24 kHz mono: average 2 stereo frames (4 samples) per output sample
        size_t pos = 0;
        while (pos + 3 < count) {
            size_t out_n = std::min((count - pos) / 4, kMaxOut);
            for (size_t i = 0; i < out_n; ++i) {
                size_t base = pos + i * 4;
                int32_t avg = (static_cast<int32_t>(samples[base]) + static_cast<int32_t>(samples[base + 1]) +
                               static_cast<int32_t>(samples[base + 2]) + static_cast<int32_t>(samples[base + 3])) >>
                              2;
                down[i] = static_cast<int16_t>(avg);
            }
            _cbs.on_pcm_24k(down, out_n);
            pos += out_n * 4;
        }
#else
        // 2:1 boxcar downsample 48 kHz mono -> 24 kHz mono (matches AW88298 codec)
        size_t pos = 0;
        while (pos + 1 < count) {
            size_t pairs = std::min((count - pos) / 2, kMaxOut);
            for (size_t i = 0; i < pairs; ++i) {
                int32_t avg = (static_cast<int32_t>(samples[pos + i * 2]) +
                               static_cast<int32_t>(samples[pos + i * 2 + 1])) >>
                              1;
                down[i] = static_cast<int16_t>(avg);
            }
            _cbs.on_pcm_24k(down, pairs);
            pos += pairs * 2;
        }
#endif
    }

    void handle_volume(uint32_t volume)
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_owner && _cbs.on_volume) _cbs.on_volume(volume);
    }

    void handle_mute(uint32_t mute)
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_owner && _cbs.on_mute) _cbs.on_mute(mute);
    }

#if STACKCHAN_SPEAKER_HAS_UAC
    static esp_err_t uac_output_cb(uint8_t* buf, size_t len, void* ctx)
    {
        if (ctx && buf && len >= 2) {
            static_cast<SpeakerUacService*>(ctx)->handle_pcm_48k(reinterpret_cast<const int16_t*>(buf),
                                                                 len / sizeof(int16_t));
        }
        return ESP_OK;
    }

    static void uac_volume_cb(uint32_t volume, void* ctx)
    {
        if (ctx) static_cast<SpeakerUacService*>(ctx)->handle_volume(volume);
    }

    static void uac_mute_cb(uint32_t mute, void* ctx)
    {
        if (ctx) static_cast<SpeakerUacService*>(ctx)->handle_mute(mute);
    }
#endif

    mutable std::mutex _mtx;
    void* _owner      = nullptr;
    bool _initialized = false;
    Callbacks _cbs;
};
