/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <apps/common/music_engine.h>
#include <cJSON.h>

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * @brief Lightweight status reported by any background Voice Skill to AppVoice.
 *
 * AppVoice uses `needs_exclusive_speaker` to automatically pause the mic/wake
 * engine while heavy audio plays (music, radio, speaker) for zero lag, while
 * keeping hands-free Wake Word active for silent skills (alarms, timers, etc.).
 */
struct VoiceSkillStatus {
    bool active                  = false;
    bool needs_exclusive_speaker = false;
    bool has_audio_energy        = false;
    float audio_level            = 0.0f;
    std::string badge;
    std::string bar_text;
};

/**
 * @brief Pluggable interface for background services controlled by AppVoice.
 * Add new capabilities (Alarm, Speaker, Dance, Home) by implementing this
 * interface and registering it in AppVoice — no changes to the voice core.
 */
class IVoiceSkill {
public:
    virtual ~IVoiceSkill() = default;

    virtual void start() = 0;
    virtual void stop()  = 0;

    // Gemini Live Function Calling schema & execution
    virtual void appendToolsJson(cJSON* fn_array) const                                       = 0;
    virtual std::string promptSummary() const                                                 = 0;
    virtual bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) = 0;

    // Speaker arbitration & UI telemetry
    virtual void setPausedForVoice(bool paused)                  = 0;
    virtual size_t popAudio24k(int16_t* out, size_t max_samples) = 0;
    virtual VoiceSkillStatus getStatus() const                   = 0;
};

/**
 * @brief Background Music & Internet Radio skill backed by MusicEngine.
 */
class MusicVoiceSkill : public IVoiceSkill {
public:
    void start() override { MusicEngine::instance().start(); }
    void stop() override { MusicEngine::instance().stop(); }

    void appendToolsJson(cJSON* fn_array) const override
    {
        // 1. music_play(query?)
        {
            cJSON* fn = cJSON_CreateObject();
            cJSON_AddStringToObject(fn, "name", "music_play");
            cJSON_AddStringToObject(fn, "description",
                                    "Play music from microSD card. Optional `query` searches by song/artist.");
            cJSON* p     = cJSON_AddObjectToObject(fn, "parameters");
            cJSON_AddStringToObject(p, "type", "OBJECT");
            cJSON* props = cJSON_AddObjectToObject(p, "properties");
            cJSON* q     = cJSON_AddObjectToObject(props, "query");
            cJSON_AddStringToObject(q, "type", "STRING");
            cJSON_AddStringToObject(q, "description", "Optional song title or artist keyword.");
            cJSON_AddItemToArray(fn_array, fn);
        }
        // 2. music_radio(station?)
        {
            cJSON* fn = cJSON_CreateObject();
            cJSON_AddStringToObject(fn, "name", "music_radio");
            cJSON_AddStringToObject(fn, "description",
                                    "Play live Internet Radio. Optional `station` name or 1-based number.");
            cJSON* p     = cJSON_AddObjectToObject(fn, "parameters");
            cJSON_AddStringToObject(p, "type", "OBJECT");
            cJSON* props = cJSON_AddObjectToObject(p, "properties");
            cJSON* st    = cJSON_AddObjectToObject(props, "station");
            cJSON_AddStringToObject(st, "type", "STRING");
            cJSON_AddStringToObject(st, "description", "Optional radio station name or index.");
            cJSON_AddItemToArray(fn_array, fn);
        }
        // 3. music_control(action)
        {
            cJSON* fn = cJSON_CreateObject();
            cJSON_AddStringToObject(fn, "name", "music_control");
            cJSON_AddStringToObject(fn, "description",
                                    "Control music playback: pause, resume, next, prev, or stop.");
            cJSON* p     = cJSON_AddObjectToObject(fn, "parameters");
            cJSON_AddStringToObject(p, "type", "OBJECT");
            cJSON* props = cJSON_AddObjectToObject(p, "properties");
            cJSON* act   = cJSON_AddObjectToObject(props, "action");
            cJSON_AddStringToObject(act, "type", "STRING");
            cJSON_AddStringToObject(act, "description", "One of: pause, resume, next, prev, stop.");
            cJSON* req = cJSON_AddArrayToObject(p, "required");
            cJSON_AddItemToArray(req, cJSON_CreateString("action"));
            cJSON_AddItemToArray(fn_array, fn);
        }
        // 4. set_volume(level?, delta?)
        {
            cJSON* fn = cJSON_CreateObject();
            cJSON_AddStringToObject(fn, "name", "set_volume");
            cJSON_AddStringToObject(fn, "description",
                                    "Set speaker volume (`level` 10..100) or relative change (`delta` -30..+30).");
            cJSON* p     = cJSON_AddObjectToObject(fn, "parameters");
            cJSON_AddStringToObject(p, "type", "OBJECT");
            cJSON* props = cJSON_AddObjectToObject(p, "properties");
            cJSON* lv    = cJSON_AddObjectToObject(props, "level");
            cJSON_AddStringToObject(lv, "type", "INTEGER");
            cJSON* dl    = cJSON_AddObjectToObject(props, "delta");
            cJSON_AddStringToObject(dl, "type", "INTEGER");
            cJSON_AddItemToArray(fn_array, fn);
        }
    }

    std::string promptSummary() const override
    {
        return "Music library (" + MusicEngine::instance().listSummary() + ")";
    }

    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) override
    {
        auto& music = MusicEngine::instance();
        auto str_arg = [&](const char* key) -> std::string {
            if (!args || !cJSON_IsObject(args)) return "";
            cJSON* v = cJSON_GetObjectItem(args, key);
            return (v && cJSON_IsString(v) && v->valuestring) ? std::string(v->valuestring) : "";
        };

        if (name == "music_play") {
            out_msg = music.play(str_arg("query"));
            return true;
        }
        if (name == "music_radio") {
            out_msg = music.playRadio(str_arg("station"));
            return true;
        }
        if (name == "music_control") {
            std::string act = str_arg("action");
            if (act == "pause") out_msg = music.pause();
            else if (act == "resume") out_msg = music.resume();
            else if (act == "next") out_msg = music.nextTrack();
            else if (act == "prev") out_msg = music.prevTrack();
            else if (act == "stop") out_msg = music.stopPlayback();
            else out_msg = "Unknown music action";
            return true;
        }
        if (name == "set_volume") {
            int level = -1;
            int delta = 0;
            if (args && cJSON_IsObject(args)) {
                if (cJSON* jl = cJSON_GetObjectItem(args, "level"); jl && cJSON_IsNumber(jl)) level = jl->valueint;
                if (cJSON* jd = cJSON_GetObjectItem(args, "delta"); jd && cJSON_IsNumber(jd)) delta = jd->valueint;
            }
            if (level >= 0) out_msg = music.setVolume(level);
            else if (delta != 0) out_msg = music.changeVolume(delta);
            else out_msg = "Volume unchanged";
            return true;
        }
        return false;
    }

    void setPausedForVoice(bool paused) override { MusicEngine::instance().setDucking(paused); }

    size_t popAudio24k(int16_t* out, size_t max_samples) override
    {
        return MusicEngine::instance().popPcm24k(out, max_samples);
    }

    VoiceSkillStatus getStatus() const override
    {
        auto snap = MusicEngine::instance().getSnapshot();
        VoiceSkillStatus st;
        st.active                  = snap.playing;
        st.needs_exclusive_speaker = snap.playing;
        st.has_audio_energy        = snap.has_sound;
        st.audio_level             = snap.level;
        if (snap.playing) {
            st.badge    = snap.is_radio ? "RADIO" : "MUSIC";
            st.bar_text = (snap.title.empty() ? "Playing" : snap.title) + (snap.is_radio ? " | LIVE" : " | SD");
        }
        return st;
    }
};
