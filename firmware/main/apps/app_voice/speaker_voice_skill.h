/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "voice_skill.h"

#include <apps/app_speaker/speaker_uac_service.h>
#include <apps/app_speaker/speaker_wifi_service.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/hal.h>
#include <mooncake_log.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

/**
 * @brief Lazy External Speaker skill supporting both Wi-Fi (Web/WS + UDP 8765)
 *        and USB-C OTG Audio Class (UAC2, "StackChan Speaker").
 *
 * Zero RAM and zero servers while OFF. Switches cleanly between Wi-Fi and USB-C
 * modes, syncing host/web volume, mute, dance, and RGB lights.
 */
class SpeakerVoiceSkill : public IVoiceSkill {
public:
    SpeakerVoiceSkill(std::function<void(bool)> on_set_dance, std::function<bool()> on_get_dance,
                      std::function<void(bool)> on_wifi_http_claim = {})
        : _on_set_dance(std::move(on_set_dance)),
          _on_get_dance(std::move(on_get_dance)),
          _on_wifi_http_claim(std::move(on_wifi_http_claim))
    {
    }

    ~SpeakerVoiceSkill() override { stop(); }

    void start() override
    {
        _mode.store(static_cast<int>(Mode::Off));
        _muted.store(false);
        _paused_for_voice.store(false);
        _lights_enabled.store(true);
        _pending_vol.store(-1);
        _last_sound_ms.store(0);
        _audio_level.store(0.0f);
        _buffering = true;
    }

    void stop() override { disable_speaker(); }

    void deactivateAudio() override { disable_speaker(); }

    void tick() override
    {
        int pv = _pending_vol.exchange(-1);
        if (pv >= 0) {
            GetHAL().setSpeakerVolume(static_cast<uint8_t>(pv), false);
        }
    }

    void appendToolsJson(cJSON* fn_array) const override
    {
        using namespace voice_skill_detail;
        cJSON* props = nullptr;
        cJSON* p     = begin_tool(
            fn_array, "speaker_control",
            "External speaker (Wi-Fi http://<ip> + UDP 8765, or USB-C UAC2 PC speaker): "
            "start (optional `mode`: wifi/usb), start_wifi, start_usb, stop, mute, unmute, lights_on, lights_off, status.",
            props);
        add_prop(props, "action", "STRING",
                 "start, start_wifi, start_usb, stop, mute, unmute, lights_on, lights_off, or status.");
        add_prop(props, "mode", "STRING", "Optional mode for start: wifi (default) or usb.");
        add_required(p, "action");
    }

    std::string promptSummary() const override
    {
        const Mode m = current_mode();
        if (m == Mode::Wifi) return "External Speaker Wi-Fi ON (" + url_text() + ")";
        if (m == Mode::Usb) return "External Speaker USB-C ON (StackChan Speaker)";
        return "External Speaker (Wi-Fi & USB-C, off)";
    }

    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) override
    {
        if (name != "speaker_control") return false;

        using namespace voice_skill_detail;
        const std::string act  = arg_str(args, "action");
        const std::string mode = arg_str(args, "mode");

        if (act == "start_usb" || act == "usb" || ((act == "start" || act == "on" || act == "enable") && mode == "usb")) {
            out_msg = enable_usb();
            return true;
        }
        if (act == "start" || act == "start_wifi" || act == "wifi" || act == "on" || act == "enable") {
            out_msg = enable_wifi();
            return true;
        }
        if (act == "stop" || act == "off" || act == "disable") {
            if (current_mode() == Mode::Off) {
                out_msg = "External speaker is already off";
                return true;
            }
            disable_speaker();
            out_msg = "External speaker stopped";
            return true;
        }
        if (act == "mute" || act == "unmute") {
            if (current_mode() == Mode::Off) {
                out_msg = "External speaker is not active";
                return true;
            }
            const bool m = (act == "mute");
            _muted.store(m);
            out_msg = m ? "Speaker muted" : "Speaker unmuted";
            return true;
        }
        if (act == "lights_on" || act == "lights_off") {
            const bool en = (act == "lights_on");
            _lights_enabled.store(en);
            out_msg = en ? "Speaker RGB lights enabled" : "Speaker RGB lights disabled";
            return true;
        }
        if (act == "status" || act == "info") {
            out_msg = build_status_reply();
            return true;
        }

        out_msg = "Unknown speaker action";
        return true;
    }

    void setPausedForVoice(bool paused) override
    {
        bool prev = _paused_for_voice.exchange(paused);
        if (paused && !prev) {
            _ring.clear();
            _buffering = true;
            _audio_level.store(0.0f);
        }
    }

    size_t popAudio24k(int16_t* out, size_t max_samples) override
    {
        const Mode m = current_mode();
        if (m == Mode::Off || _paused_for_voice.load() || !out || max_samples == 0) {
            _audio_level.store(0.0f);
            return 0;
        }

        const size_t prebuf = (m == Mode::Usb) ? kPrebufferUsbSamples : kPrebufferWifiSamples;
        if (_buffering) {
            if (_ring.available() < prebuf) {
                decay_level();
                return 0;
            }
            _buffering = false;
        }

        size_t got = _ring.pop(out, max_samples);
        if (got < max_samples) {
            _buffering = true;
            if (got == 0) {
                decay_level();
                return 0;
            }
            std::memset(out + got, 0, (max_samples - got) * sizeof(int16_t));
        }

        if (_muted.load()) {
            std::memset(out, 0, max_samples * sizeof(int16_t));
            _audio_level.store(0.0f);
            return max_samples;
        }

        int32_t peak = 0;
        for (size_t i = 0; i < max_samples; i += 4) {
            int32_t v = std::abs(static_cast<int32_t>(out[i]));
            if (v > peak) peak = v;
        }
        float lvl = std::min(1.0f, static_cast<float>(peak) / 14000.0f);
        _audio_level.store(_audio_level.load() * 0.4f + lvl * 0.6f);
        return max_samples;
    }

    VoiceSkillStatus getStatus() const override
    {
        VoiceSkillStatus st;
        const Mode m = current_mode();
        if (m == Mode::Off) return st;

        const bool muted     = _muted.load();
        const bool streaming = is_streaming_now() && !muted;

        st.active                  = true;
        st.needs_exclusive_speaker = true;
        st.has_audio_energy        = streaming;
        st.audio_level             = streaming ? _audio_level.load() : 0.0f;
        st.leds_enabled            = _lights_enabled.load();
        st.urgent                  = false;
        st.accent_color            = 0x2DD4BF;  // COL_TEAL
        st.badge_bg                = 0x0F766E;  // COL_TEAL_DK

        if (m == Mode::Usb) {
            st.badge = streaming ? "USB LIVE" : "USB SPK";
            if (muted) st.bar_text = "Muted | USB-C Speaker";
            else if (streaming) st.bar_text = "LIVE | USB-C Speaker";
            else st.bar_text = "USB-C | StackChan Speaker";
            return st;
        }

        const std::string u = url_text();
        st.badge            = streaming ? "SPK LIVE" : "SPEAKER";
        if (muted) st.bar_text = "Muted | " + u;
        else if (streaming) st.bar_text = "LIVE | " + u;
        else st.bar_text = u + " | UDP 8765";
        return st;
    }

private:
    enum class Mode : int { Off = 0, Wifi = 1, Usb = 2 };

    static constexpr size_t kRingSamples           = 48000;  // 2.0 s @ 24 kHz in PSRAM (96 KB)
    static constexpr size_t kMaxLatencyWifiSamples = 24000;  // 1.0 s jitter headroom for Wi-Fi
    static constexpr size_t kMaxLatencyUsbSamples  = 4800;   // 200 ms tight latency for USB-C
    static constexpr size_t kPrebufferWifiSamples  = 6000;   // 250 ms pre-buffer for Wi-Fi
    static constexpr size_t kPrebufferUsbSamples   = 960;    // 40 ms pre-buffer for USB-C
    static constexpr uint32_t kActiveTimeoutMs     = 1200;

    struct PcmRing {
        int16_t* buf    = nullptr;
        size_t capacity = 0;
        size_t head     = 0;
        size_t tail     = 0;
        size_t count    = 0;
        mutable std::mutex mtx;

        bool allocate(size_t samples)
        {
            release();
            buf = static_cast<int16_t*>(heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (!buf) buf = static_cast<int16_t*>(heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_8BIT));
            if (!buf) return false;
            capacity = samples;
            head = tail = count = 0;
            return true;
        }

        void release()
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (buf) {
                heap_caps_free(buf);
                buf = nullptr;
            }
            capacity = head = tail = count = 0;
        }

        void clear()
        {
            std::lock_guard<std::mutex> lk(mtx);
            head = tail = count = 0;
        }

        void push(const int16_t* src, size_t n, size_t max_lat)
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (!buf || capacity == 0 || !src || n == 0) return;

            if (n >= capacity) {
                src += (n - capacity);
                n = capacity;
            }
            if (count + n > capacity) {
                size_t drop = (count + n) - capacity;
                tail        = (tail + drop) % capacity;
                count -= drop;
            }

            size_t first = std::min(n, capacity - head);
            std::memcpy(buf + head, src, first * sizeof(int16_t));
            if (n > first) {
                std::memcpy(buf, src + first, (n - first) * sizeof(int16_t));
            }
            head = (head + n) % capacity;
            count += n;

            if (max_lat > 0 && count > max_lat) {
                size_t drop = count - max_lat;
                tail        = (tail + drop) % capacity;
                count       = max_lat;
            }
        }

        size_t pop(int16_t* dst, size_t max_n)
        {
            std::lock_guard<std::mutex> lk(mtx);
            if (!buf || count == 0 || !dst || max_n == 0) return 0;

            size_t n     = std::min(count, max_n);
            size_t first = std::min(n, capacity - tail);
            std::memcpy(dst, buf + tail, first * sizeof(int16_t));
            if (n > first) {
                std::memcpy(dst + first, buf, (n - first) * sizeof(int16_t));
            }
            tail = (tail + n) % capacity;
            count -= n;
            return n;
        }

        size_t available() const
        {
            std::lock_guard<std::mutex> lk(mtx);
            return count;
        }
    };

    Mode current_mode() const { return static_cast<Mode>(_mode.load()); }

    void decay_level()
    {
        float cur = _audio_level.load();
        _audio_level.store((cur > 0.02f) ? (cur * 0.78f) : 0.0f);
    }

    bool is_streaming_now() const
    {
        uint32_t last = _last_sound_ms.load();
        return (last != 0) && ((GetHAL().millis() - last) < kActiveTimeoutMs);
    }

    std::string url_text() const
    {
        std::lock_guard<std::mutex> lk(_svc_mtx);
        if (!_wifi_svc) return "Wi-Fi Speaker";
        std::string ip = _wifi_svc->get_ip_address();
        return ip.empty() ? "Wi-Fi Speaker" : ("http://" + ip);
    }

    void push_pcm_24k(const int16_t* samples, size_t count, size_t max_lat)
    {
        if (current_mode() == Mode::Off || _paused_for_voice.load() || !samples || count == 0) return;

        _ring.push(samples, count, max_lat);

        int32_t peak = 0;
        for (size_t i = 0; i < count; i += 4) {
            int32_t v = std::abs(static_cast<int32_t>(samples[i]));
            if (v > peak) peak = v;
        }
        if (peak > 150) {
            _last_sound_ms.store(GetHAL().millis());
        }
    }

    std::string build_web_status_json() const
    {
        const int pv      = _pending_vol.load();
        const int vol     = (pv >= 0) ? pv : static_cast<int>(GetHAL().getSpeakerVolume());
        const bool muted  = _muted.load();
        const bool dance  = _on_get_dance ? _on_get_dance() : true;
        const bool lights = _lights_enabled.load();
        const bool live   = is_streaming_now() && !muted;

        char buf[160];
        std::snprintf(buf, sizeof(buf),
                      "{\"vol\":%d,\"muted\":%s,\"move\":%s,\"lights\":%s,\"mode\":\"wifi\",\"streaming\":%s}",
                      vol, muted ? "true" : "false", dance ? "true" : "false", lights ? "true" : "false",
                      live ? "true" : "false");
        return buf;
    }

    std::string build_status_reply() const
    {
        const Mode m = current_mode();
        if (m == Mode::Off) return "External speaker is off (supports Wi-Fi or USB-C mode)";
        std::string out = (m == Mode::Usb)
                              ? "USB-C speaker is on (select 'StackChan Speaker' on your computer)"
                              : ("Wi-Fi speaker is on at " + url_text() + " and UDP port 8765");
        out += is_streaming_now() ? ", currently streaming audio" : ", waiting for audio";
        if (_muted.load()) out += " (muted)";
        return out;
    }

    bool prepare_ring()
    {
        if (!_ring.allocate(kRingSamples)) return false;
        _buffering = true;
        _muted.store(false);
        _last_sound_ms.store(0);
        _audio_level.store(0.0f);
        // Stay paused while Gemini speaks confirmation; AppVoice::enter_app_running() unpauses cleanly
        _paused_for_voice.store(true);
        return true;
    }

    std::string enable_wifi()
    {
        if (current_mode() == Mode::Wifi) {
            return "Wi-Fi speaker already active at " + url_text() + " and UDP port 8765";
        }
        disable_speaker();
        if (!prepare_ring()) return "Out of memory for speaker buffer";

        auto svc = std::make_unique<SpeakerWifiService>();
        SpeakerWifiService::Callbacks cbs;
        cbs.on_pcm_24k = [this](const int16_t* samples, size_t count) {
            if (current_mode() == Mode::Wifi) push_pcm_24k(samples, count, kMaxLatencyWifiSamples);
        };
        cbs.get_status_json = [this]() { return build_web_status_json(); };
        cbs.on_remote_cmd   = [this](const std::string& action, int value) {
            if (action == "vol") _pending_vol.store(std::clamp(value, 0, 100));
            else if (action == "mute") _muted.store(!_muted.load());
            else if (action == "move" && _on_set_dance && _on_get_dance) _on_set_dance(!_on_get_dance());
            else if (action == "lights") _lights_enabled.store(!_lights_enabled.load());
        };

        if (_on_wifi_http_claim) _on_wifi_http_claim(true);
        svc->start(cbs);
        for (int i = 0; i < 24 && !svc->is_web_running(); ++i) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(25)));
        }
        if (!svc->is_web_running()) {
            svc->stop();
            _ring.release();
            _paused_for_voice.store(false);
            if (_on_wifi_http_claim) _on_wifi_http_claim(false);
            return "Failed to start Wi-Fi speaker server";
        }

        const std::string ip = svc->get_ip_address();
        {
            std::lock_guard<std::mutex> lk(_svc_mtx);
            _wifi_svc = std::move(svc);
        }
        _mode.store(static_cast<int>(Mode::Wifi));

        mclog::tagInfo("VOICE_SPK", "Wi-Fi speaker active at http://{} (free SRAM={} KB)", ip,
                       heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
        return "Wi-Fi speaker active at http://" + ip +
               " (browser web app) and UDP port 8765. Open this URL on your PC or phone to stream audio.";
    }

    std::string enable_usb()
    {
        if (current_mode() == Mode::Usb) {
            return "USB-C speaker already active. Select 'StackChan Speaker' as audio output on your computer.";
        }
        disable_speaker();
        if (!prepare_ring()) return "Out of memory for speaker buffer";

        SpeakerUacService::Callbacks cbs;
        cbs.on_pcm_24k = [this](const int16_t* samples, size_t count) {
            if (current_mode() == Mode::Usb) push_pcm_24k(samples, count, kMaxLatencyUsbSamples);
        };
        cbs.on_volume = [this](uint32_t vol) { _pending_vol.store(std::clamp(static_cast<int>(vol), 0, 100)); };
        cbs.on_mute   = [this](uint32_t m) { _muted.store(m != 0); };

        std::string status;
        if (!SpeakerUacService::instance().attach(this, cbs, status)) {
            _ring.release();
            _paused_for_voice.store(false);
            return "Failed to enable USB-C speaker: " + status;
        }

        _mode.store(static_cast<int>(Mode::Usb));
        mclog::tagInfo("VOICE_SPK", "USB-C UAC2 speaker active (free SRAM={} KB)",
                       heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
        return "USB-C speaker active. Select 'StackChan Speaker' as your computer's audio output.";
    }

    void disable_speaker()
    {
        const Mode prev = static_cast<Mode>(_mode.exchange(static_cast<int>(Mode::Off)));
        _paused_for_voice.store(false);
        _audio_level.store(0.0f);
        _last_sound_ms.store(0);
        _buffering = true;

        SpeakerUacService::instance().detach(this);

        std::unique_ptr<SpeakerWifiService> svc;
        {
            std::lock_guard<std::mutex> lk(_svc_mtx);
            svc.swap(_wifi_svc);
        }
        const bool had_wifi = (svc != nullptr);
        if (svc) svc->stop();
        _ring.release();
        if (had_wifi && _on_wifi_http_claim) _on_wifi_http_claim(false);

        if (prev != Mode::Off) {
            mclog::tagInfo("VOICE_SPK", "Speaker stopped (free SRAM={} KB)",
                           heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
        }
    }

    std::function<void(bool)> _on_set_dance;
    std::function<bool()> _on_get_dance;
    std::function<void(bool)> _on_wifi_http_claim;

    mutable std::mutex _svc_mtx;
    std::unique_ptr<SpeakerWifiService> _wifi_svc;
    PcmRing _ring;

    std::atomic<int> _mode{static_cast<int>(Mode::Off)};
    std::atomic<bool> _muted{false};
    std::atomic<bool> _paused_for_voice{false};
    std::atomic<bool> _lights_enabled{true};
    std::atomic<int> _pending_vol{-1};
    std::atomic<uint32_t> _last_sound_ms{0};
    std::atomic<float> _audio_level{0.0f};
    bool _buffering = true;
};
