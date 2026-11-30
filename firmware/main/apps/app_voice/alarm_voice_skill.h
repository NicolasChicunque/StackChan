/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "voice_skill.h"

#include <apps/app_alarm/alarm_service.h>
#include <hal/board/config.h>
#include <hal/hal.h>
#include <mooncake_log.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <string>

/**
 * @brief Background Alarm, Countdown Timer & Clock skill backed by AlarmService.
 *
 * Hybrid IVoiceSkill:
 *  - Armed / Counting down: silent (`needs_exclusive_speaker = false`), shows countdown
 *    or next alarm in the bottom bar while Wake Word / Music stay unaffected.
 *  - Ringing: urgent exclusive speaker (`needs_exclusive_speaker = true`), synthesizes
 *    a pleasant rising chime directly into `voice_spk` (0 extra RAM/tasks).
 *  - One tap on head or screen calls `onPhysicalDismiss()` and silences cleanly.
 */
class AlarmVoiceSkill : public IVoiceSkill {
public:
    void start() override
    {
        auto& svc = AlarmService::instance();
        svc.start(0, -1);       // Idempotent if main.cpp already started it
        svc.setAppOpen(true);   // Handle rings inside AppVoice without warm reboot
        _ringing.store(false);
        _ring_idx.store(-1);
        _ring_tone.store(0);
        _phase_sample = 0;
        _audio_level.store(0.0f);
        _sw_running.store(false);
        _sw_start_ms.store(0);
        _sw_accum_ms.store(0);
    }

    void stop() override
    {
        _ringing.store(false);
        _ring_idx.store(-1);
        _audio_level.store(0.0f);
        AlarmService::instance().setAppOpen(false);
    }

    void tick() override
    {
        if (_ringing.load()) {
            // Auto-silence safety cap after 90 s
            if ((GetHAL().millis() - _ring_start_ms.load()) >= 90000U) {
                stop_ringing();
            }
            return;
        }

        int pending = AlarmService::instance().consumePendingRingIdx();
        if (pending < 0) return;

        _ring_idx.store(pending);
        uint8_t tone = 0;
        if (pending != AlarmService::RING_IDX_TIMER) {
            auto list = AlarmService::instance().getAlarms();
            if (pending >= 0 && pending < static_cast<int>(list.size())) tone = list[pending].tone;
        }
        _ring_tone.store(tone);
        _ring_start_ms.store(GetHAL().millis());
        _phase_sample = 0;
        _ringing.store(true);
        mclog::tagInfo("VOICE_ALM", "Ringing triggered (idx={}, tone={})", pending, tone);
    }

    void appendToolsJson(cJSON* fn_array) const override
    {
        using namespace voice_skill_detail;
        cJSON* props = nullptr;

        begin_tool(fn_array, "alarm_set",
                   "Set an alarm by 24h `hour`+`minute` OR relative `in_minutes`. Optional `days` "
                   "(once/daily/weekdays/weekends), `label` (alarm/wake_up/work/gym/study/meds), `tone` "
                   "(chime/classic/radar/energetic).",
                   props);
        add_prop(props, "hour", "INTEGER", "Hour 0..23.");
        add_prop(props, "minute", "INTEGER", "Minute 0..59.");
        add_prop(props, "in_minutes", "INTEGER", "Alternative: ring N minutes from now.");
        add_prop(props, "days", "STRING", "once, daily, weekdays, or weekends.");
        add_prop(props, "label", "STRING", "alarm, wake_up, work, gym, study, or meds.");
        add_prop(props, "tone", "STRING", "chime, classic, radar, or energetic.");

        cJSON* p_ac = begin_tool(
            fn_array, "alarm_control",
            "Manage alarms & clock: list, time, enable (`index`), disable (`index`), delete (`index`), disable_all, "
            "stop (dismiss ringing), snooze, set_snooze (`minutes` 1..30).",
            props);
        add_prop(props, "action", "STRING", "Action name.");
        add_prop(props, "index", "INTEGER", "1-based alarm index for enable/disable/delete.");
        add_prop(props, "minutes", "INTEGER", "Snooze duration 1..30 for set_snooze.");
        add_required(p_ac, "action");

        cJSON* p_tm = begin_tool(
            fn_array, "timer_control",
            "Countdown timer & stopwatch: start (`seconds` 1..7200), pause, resume, cancel, status, "
            "sw_start, sw_stop, sw_reset, sw_status.",
            props);
        add_prop(props, "action", "STRING",
                 "start, pause, resume, cancel, status, sw_start, sw_stop, sw_reset, or sw_status.");
        add_prop(props, "seconds", "INTEGER", "Duration in seconds for timer start.");
        add_required(p_tm, "action");
    }

    std::string promptSummary() const override
    {
        std::string next;
        bool has = AlarmService::instance().findNextAlarmText(next);
        return has ? ("Alarms & Timer (" + next + ")") : "Alarms, Timer & Clock";
    }

    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) override
    {
        if (name == "alarm_set") {
            out_msg = handle_alarm_set(args);
            return true;
        }
        if (name == "alarm_control") {
            out_msg = handle_alarm_control(args);
            return true;
        }
        if (name == "timer_control") {
            out_msg = handle_timer_control(args);
            return true;
        }
        return false;
    }

    void setPausedForVoice(bool paused) override { _paused_for_voice.store(paused); }

    bool onPhysicalDismiss() override
    {
        if (!_ringing.load()) return false;
        stop_ringing();
        mclog::tagInfo("VOICE_ALM", "Dismissed via physical touch");
        return true;
    }

    size_t popAudio24k(int16_t* out, size_t max_samples) override
    {
        if (!_ringing.load() || _paused_for_voice.load() || !out || max_samples == 0) {
            _audio_level.store(0.0f);
            return 0;
        }

        // Synthesize alarm tone (0=Chime, 1=Classic, 2=Radar, 3=Energetic) with gentle 3 s fade-in
        constexpr uint32_t SR = AUDIO_OUTPUT_SAMPLE_RATE;  // 24000 Hz
        const uint8_t tone    = _ring_tone.load();

        uint32_t elapsed_ms = GetHAL().millis() - _ring_start_ms.load();
        float ramp          = std::min(1.0f, 0.35f + 0.65f * (static_cast<float>(elapsed_ms) / 3000.0f));

        int peak = 0;
        for (size_t i = 0; i < max_samples; ++i) {
            int16_t s = synth_tone_sample(tone, _phase_sample, SR, ramp);
            out[i]    = s;
            int a     = std::abs(static_cast<int>(s));
            if (a > peak) peak = a;
            ++_phase_sample;
        }

        _audio_level.store(std::min(1.0f, static_cast<float>(peak) / 11500.0f));
        return max_samples;
    }

    VoiceSkillStatus getStatus() const override
    {
        VoiceSkillStatus st;
        if (_ringing.load()) {
            const bool is_timer        = (_ring_idx.load() == AlarmService::RING_IDX_TIMER);
            st.active                  = true;
            st.needs_exclusive_speaker = true;
            st.has_audio_energy        = true;
            st.urgent                  = true;
            st.audio_level             = _audio_level.load();
            st.accent_color            = 0xFF9F1C;  // COL_AMBER
            st.badge_bg                = 0x78350F;
            st.badge                   = is_timer ? "TIMER!" : "ALARM!";
            st.bar_text                = is_timer ? "Timer done | Tap to stop" : "Alarm ringing | Tap to stop";
            return st;
        }

        std::string next_txt;
        if (AlarmService::instance().findNextAlarmText(next_txt)) {
            st.active                  = true;
            st.needs_exclusive_speaker = false;
            st.badge                   = "ALARM";
            st.bar_text                = next_txt;
            return st;
        }

        if (_sw_running.load()) {
            uint32_t ms = stopwatch_elapsed_ms();
            char buf[32];
            std::snprintf(buf, sizeof(buf), "Stopwatch %02u:%02u", static_cast<unsigned>(ms / 60000U),
                          static_cast<unsigned>((ms / 1000U) % 60U));
            st.active                  = true;
            st.needs_exclusive_speaker = false;
            st.badge                   = "STOPWATCH";
            st.bar_text                = buf;
        }
        return st;
    }

private:
    static int16_t synth_tone_sample(uint8_t tone, uint32_t sample_idx, uint32_t sr, float ramp)
    {
        constexpr float PI2 = 6.2831853f;
        if (tone == 1) {  // Classic double beep (880 Hz)
            uint32_t pos = sample_idx % sr;
            if ((pos < sr / 6) || (pos >= sr / 4 && pos < (sr * 5) / 12)) {
                return static_cast<int16_t>(11000.0f * ramp * std::sin(PI2 * 880.0f * static_cast<float>(pos) / sr));
            }
            return 0;
        }
        if (tone == 2) {  // Radar triple ping (1174 Hz)
            uint32_t pos  = sample_idx % sr;
            uint32_t step = sr / 6;
            if (pos < step * 3 && (pos % step) < (step / 2)) {
                float env = std::sin(3.1415926f * static_cast<float>(pos % step) / static_cast<float>(step / 2));
                return static_cast<int16_t>(11500.0f * ramp * env *
                                            std::sin(PI2 * 1174.66f * static_cast<float>(pos) / sr));
            }
            return 0;
        }
        if (tone == 3) {  // Energetic fast arpeggio (E5-G5-B5-E6)
            constexpr float N[4] = {659.25f, 783.99f, 987.77f, 1318.51f};
            uint32_t note_s      = sr / 10;
            uint32_t pos         = sample_idx % (note_s * 6);
            if (pos >= note_s * 4) return 0;
            uint32_t ni = pos / note_s;
            uint32_t np = pos % note_s;
            float env   = std::sin(3.1415926f * static_cast<float>(np) / static_cast<float>(note_s));
            return static_cast<int16_t>(12000.0f * ramp * env * std::sin(PI2 * N[ni] * static_cast<float>(np) / sr));
        }

        // Default (0 = Chime): pleasant rising C5-E5-G5-C6
        constexpr float NOTES[4] = {523.25f, 659.25f, 783.99f, 1046.50f};
        uint32_t cycle_s         = (sr * 12) / 10;
        uint32_t note_s          = (sr * 14) / 100;
        uint32_t pos             = sample_idx % cycle_s;
        if (pos >= note_s * 4) return 0;
        uint32_t ni = pos / note_s;
        uint32_t np = pos % note_s;
        float env   = std::sin(3.1415926f * static_cast<float>(np) / static_cast<float>(note_s));
        return static_cast<int16_t>(11500.0f * ramp * env * std::sin(PI2 * NOTES[ni] * static_cast<float>(np) / sr));
    }

    uint32_t stopwatch_elapsed_ms() const
    {
        uint32_t acc = _sw_accum_ms.load();
        if (_sw_running.load()) acc += (GetHAL().millis() - _sw_start_ms.load());
        return acc;
    }

    static std::string format_sw(uint32_t ms)
    {
        char buf[40];
        std::snprintf(buf, sizeof(buf), "%u min %u.%u sec", static_cast<unsigned>(ms / 60000U),
                      static_cast<unsigned>((ms / 1000U) % 60U), static_cast<unsigned>((ms % 1000U) / 100U));
        return buf;
    }

    static uint8_t parse_tone_idx(const std::string& t)
    {
        if (t == "classic") return 1;
        if (t == "radar") return 2;
        if (t == "energetic") return 3;
        return 0;
    }
    void stop_ringing()
    {
        _ringing.store(false);
        _ring_idx.store(-1);
        _audio_level.store(0.0f);
        AlarmService::instance().clearSnooze();
    }

    static std::string current_time_str()
    {
        time_t now = std::time(nullptr);
        struct tm lt = {};
        localtime_r(&now, &lt);
        char buf[48];
        std::snprintf(buf, sizeof(buf), "%02d:%02d (%04d-%02d-%02d)",
                      lt.tm_hour, lt.tm_min, lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday);
        return buf;
    }

    static uint8_t parse_days_mask(const std::string& days)
    {
        if (days == "daily" || days == "everyday") return 0x7F;
        if (days == "weekdays" || days == "mon-fri") return 0x3E;
        if (days == "weekends") return 0x41;
        return 0;  // Once
    }

    static uint8_t parse_label_idx(const std::string& lbl)
    {
        if (lbl == "wake_up" || lbl == "wakeup") return 1;
        if (lbl == "work") return 2;
        if (lbl == "gym") return 3;
        if (lbl == "study") return 4;
        if (lbl == "meds") return 5;
        return 0;
    }

    std::string handle_alarm_set(const cJSON* args)
    {
        using namespace voice_skill_detail;
        int hour   = arg_int(args, "hour", -1);
        int minute = arg_int(args, "minute", 0);
        int in_min = arg_int(args, "in_minutes", -1);

        if (in_min > 0) {
            time_t target = std::time(nullptr) + static_cast<time_t>(in_min) * 60;
            struct tm lt  = {};
            localtime_r(&target, &lt);
            hour   = lt.tm_hour;
            minute = lt.tm_min;
        }
        if (hour < 0 || hour > 23 || minute < 0 || minute > 59) {
            return "Invalid alarm time (need hour 0..23 and minute 0..59, or in_minutes)";
        }

        AlarmItem it;
        it.enabled   = true;
        it.hour      = static_cast<uint8_t>(hour);
        it.minute    = static_cast<uint8_t>(minute);
        it.days_mask = parse_days_mask(arg_str(args, "days"));
        it.label_idx = parse_label_idx(arg_str(args, "label"));
        it.tone      = parse_tone_idx(arg_str(args, "tone"));

        auto& svc  = AlarmService::instance();
        auto list  = svc.getAlarms();
        bool saved = false;

        // Reuse matching HH:MM slot first, then disabled slot, else append up to MAX_ALARMS
        for (auto& a : list) {
            if (a.hour == it.hour && a.minute == it.minute) {
                a     = it;
                saved = true;
                break;
            }
        }
        if (!saved && list.size() < AlarmService::MAX_ALARMS) {
            list.push_back(it);
            saved = true;
        }
        if (!saved) {
            for (auto& a : list) {
                if (!a.enabled) {
                    a     = it;
                    saved = true;
                    break;
                }
            }
        }
        if (!saved) return "Alarm list full (max 6 alarms); delete one first";

        svc.setAlarms(list);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Alarm set for %02u:%02u (%s, %s)",
                      it.hour, it.minute, AlarmService::formatDays(it.days_mask).c_str(),
                      AlarmService::labelName(it.label_idx));
        return buf;
    }

    std::string handle_alarm_control(const cJSON* args)
    {
        using namespace voice_skill_detail;
        const std::string act = arg_str(args, "action");
        auto& svc             = AlarmService::instance();

        if (act == "time") return "Current local time is " + current_time_str();

        if (act == "stop" || act == "dismiss") {
            if (!_ringing.load()) return "No alarm is currently ringing";
            stop_ringing();
            return "Alarm dismissed";
        }
        if (act == "snooze") {
            if (!_ringing.load()) return "No alarm is currently ringing";
            int idx = _ring_idx.load();
            stop_ringing();
            if (idx != AlarmService::RING_IDX_TIMER) {
                svc.scheduleSnooze(std::max(0, idx));
                return "Snoozed for " + std::to_string(svc.getSnoozeMin()) + " minutes";
            }
            svc.startTimer(static_cast<uint32_t>(svc.getSnoozeMin()) * 60U);
            return "Timer snoozed for " + std::to_string(svc.getSnoozeMin()) + " minutes";
        }

        if (act == "set_snooze") {
            int mins = arg_int(args, "minutes", 0);
            if (mins < 1 || mins > 30) return "Specify snooze minutes between 1 and 30";
            svc.setSnoozeMin(mins);
            return "Snooze duration set to " + std::to_string(mins) + " minutes";
        }

        auto list = svc.getAlarms();
        if (act == "list") {
            std::string out = "Time " + current_time_str() + ". ";
            if (svc.isTimerRunning()) {
                uint32_t r = svc.getTimerRemainingSec();
                out += "Timer running: " + std::to_string(r / 60) + "m " + std::to_string(r % 60) + "s. ";
            }
            if (_sw_running.load() || _sw_accum_ms.load() > 0) {
                out += "Stopwatch: " + format_sw(stopwatch_elapsed_ms()) + (_sw_running.load() ? " (running). " : " (paused). ");
            }
            if (list.empty()) {
                out += "No alarms saved.";
                return out;
            }
            for (size_t i = 0; i < list.size(); ++i) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "#%u %02u:%02u %s (%s); ", static_cast<unsigned>(i + 1), list[i].hour,
                              list[i].minute, list[i].enabled ? "ON" : "OFF",
                              AlarmService::formatDays(list[i].days_mask).c_str());
                out += buf;
            }
            return out;
        }

        if (act == "disable_all" || act == "delete_all") {
            for (auto& a : list) a.enabled = false;
            svc.setAlarms(list);
            return "All alarms disabled";
        }

        int idx = arg_int(args, "index", -1) - 1;
        if (idx < 0 || idx >= static_cast<int>(list.size())) {
            const bool want_enabled = (act != "enable");
            int single              = -1;
            for (size_t i = 0; i < list.size(); ++i) {
                if (list[i].enabled != want_enabled) continue;
                if (single >= 0) return "Multiple matching alarms; specify which number";
                single = static_cast<int>(i);
            }
            if (single < 0) return want_enabled ? "No active alarm found" : "No disabled alarm found";
            idx = single;
        }

        if (act == "delete") {
            list.erase(list.begin() + idx);
            svc.setAlarms(list);
            return "Alarm deleted";
        }
        if (act == "enable") {
            list[idx].enabled = true;
            svc.setAlarms(list);
            return "Alarm enabled";
        }
        if (act == "disable") {
            list[idx].enabled = false;
            svc.setAlarms(list);
            return "Alarm disabled";
        }
        return "Unknown alarm action";
    }

    std::string handle_timer_control(const cJSON* args)
    {
        using namespace voice_skill_detail;
        const std::string act = arg_str(args, "action");
        auto& svc             = AlarmService::instance();

        if (act == "sw_start") {
            if (!_sw_running.load()) {
                _sw_start_ms.store(GetHAL().millis());
                _sw_running.store(true);
            }
            return "Stopwatch running (" + format_sw(stopwatch_elapsed_ms()) + ")";
        }
        if (act == "sw_stop") {
            if (_sw_running.load()) {
                _sw_accum_ms.store(stopwatch_elapsed_ms());
                _sw_running.store(false);
            }
            return "Stopwatch stopped at " + format_sw(_sw_accum_ms.load());
        }
        if (act == "sw_reset") {
            _sw_running.store(false);
            _sw_start_ms.store(0);
            _sw_accum_ms.store(0);
            return "Stopwatch reset to zero";
        }
        if (act == "sw_status") {
            return std::string("Stopwatch: ") + format_sw(stopwatch_elapsed_ms()) +
                   (_sw_running.load() ? " (running)" : " (stopped)");
        }

        if (act == "start") {
            int sec = arg_int(args, "seconds", 0);
            if (sec <= 0) return "Specify timer duration in seconds";
            svc.startTimer(static_cast<uint32_t>(sec));
            char buf[64];
            if (sec >= 60) {
                std::snprintf(buf, sizeof(buf), "Timer started for %d min %d sec", sec / 60, sec % 60);
            } else {
                std::snprintf(buf, sizeof(buf), "Timer started for %d seconds", sec);
            }
            return buf;
        }
        if (act == "resume") {
            uint32_t rem = svc.getTimerRemainingSec();
            if (rem == 0) return "No paused timer to resume";
            svc.startTimer(rem);
            return "Timer resumed with " + std::to_string(rem / 60) + " min " + std::to_string(rem % 60) + " sec left";
        }
        if (act == "pause") {
            svc.pauseTimer();
            return "Timer paused";
        }
        if (act == "cancel" || act == "stop") {
            if (_ringing.load() && _ring_idx.load() == AlarmService::RING_IDX_TIMER) stop_ringing();
            svc.resetTimer(svc.getTimerPresetSec());
            return "Timer cancelled";
        }
        if (act == "status") {
            if (!svc.isTimerRunning()) return "No timer running. Current time is " + current_time_str();
            uint32_t r = svc.getTimerRemainingSec();
            char buf[64];
            std::snprintf(buf, sizeof(buf), "Timer remaining: %u min %u sec",
                          static_cast<unsigned>(r / 60), static_cast<unsigned>(r % 60));
            return buf;
        }
        return "Unknown timer action";
    }

    std::atomic<bool> _ringing{false};
    std::atomic<bool> _paused_for_voice{false};
    std::atomic<int> _ring_idx{-1};
    std::atomic<uint8_t> _ring_tone{0};
    std::atomic<uint32_t> _ring_start_ms{0};
    std::atomic<float> _audio_level{0.0f};
    std::atomic<bool> _sw_running{false};
    std::atomic<uint32_t> _sw_start_ms{0};
    std::atomic<uint32_t> _sw_accum_ms{0};
    uint32_t _phase_sample = 0;
};
