/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <apps/common/music_engine.h>
#include <cJSON.h>
#include <stackchan/stackchan.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

/**
 * @brief Lightweight status reported by any background Voice Skill to AppVoice.
 *
 * `needs_exclusive_speaker`: when true (Music, Radio, Speaker), AppVoice pauses
 * the mic at 0% CPU so audio plays smoothly; silent skills (Alarm, Timer, Robot)
 * leave `needs_exclusive_speaker = false` so voice stays hands-free.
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
 */
class IVoiceSkill {
public:
    virtual ~IVoiceSkill() = default;

    virtual void start() = 0;
    virtual void stop()  = 0;

    virtual void appendToolsJson(cJSON* fn_array) const                                       = 0;
    virtual std::string promptSummary() const                                                 = 0;
    virtual bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) = 0;

    virtual void setPausedForVoice(bool paused)                  = 0;
    virtual size_t popAudio24k(int16_t* out, size_t max_samples) = 0;
    virtual VoiceSkillStatus getStatus() const                   = 0;
};

namespace voice_skill_detail {

inline cJSON* begin_tool(cJSON* fn_array, const char* name, const char* desc, cJSON*& out_props)
{
    cJSON* fn = cJSON_CreateObject();
    cJSON_AddStringToObject(fn, "name", name);
    cJSON_AddStringToObject(fn, "description", desc);
    cJSON* p = cJSON_AddObjectToObject(fn, "parameters");
    cJSON_AddStringToObject(p, "type", "OBJECT");
    out_props = cJSON_AddObjectToObject(p, "properties");
    cJSON_AddItemToArray(fn_array, fn);
    return p;
}

inline void add_prop(cJSON* props, const char* key, const char* type, const char* desc = nullptr)
{
    cJSON* o = cJSON_AddObjectToObject(props, key);
    cJSON_AddStringToObject(o, "type", type);
    if (desc) cJSON_AddStringToObject(o, "description", desc);
}

inline void add_required(cJSON* params, const char* key)
{
    cJSON* req = cJSON_AddArrayToObject(params, "required");
    cJSON_AddItemToArray(req, cJSON_CreateString(key));
}

inline std::string arg_str(const cJSON* args, const char* key)
{
    if (!args || !cJSON_IsObject(args)) return "";
    cJSON* v = cJSON_GetObjectItem(args, key);
    return (v && cJSON_IsString(v) && v->valuestring) ? std::string(v->valuestring) : "";
}

inline bool arg_bool(const cJSON* args, const char* key)
{
    if (!args || !cJSON_IsObject(args)) return false;
    cJSON* v = cJSON_GetObjectItem(args, key);
    return (v && cJSON_IsTrue(v));
}

}  // namespace voice_skill_detail

/**
 * @brief Background Music & Internet Radio skill backed by MusicEngine.
 */
class MusicVoiceSkill : public IVoiceSkill {
public:
    void start() override { MusicEngine::instance().start(); }
    void stop() override { MusicEngine::instance().stop(); }

    void appendToolsJson(cJSON* fn_array) const override
    {
        using namespace voice_skill_detail;
        cJSON* props = nullptr;

        begin_tool(fn_array, "music_play", "Play SD music by song/artist `query`, or random track if `random`=true.",
                   props);
        add_prop(props, "query", "STRING", "Optional song or artist keywords.");
        add_prop(props, "random", "BOOLEAN", "Set true to play a random song.");

        begin_tool(fn_array, "music_radio", "Play live Internet Radio by optional `station` name or 1-based number.",
                   props);
        add_prop(props, "station", "STRING", "Station name or index.");

        cJSON* p_ctrl = begin_tool(
            fn_array, "music_control",
            "Control playback: pause, resume, next, prev, stop, random, restart, shuffle_on, shuffle_off, repeat_on, "
            "repeat_off, info (current song).",
            props);
        add_prop(props, "action", "STRING", "Playback action.");
        add_required(p_ctrl, "action");

        begin_tool(fn_array, "set_volume", "Set speaker volume (`level` 10..100) or relative `delta` (-30..+30).",
                   props);
        add_prop(props, "level", "INTEGER");
        add_prop(props, "delta", "INTEGER");
    }

    std::string promptSummary() const override { return "Music (" + MusicEngine::instance().listSummary() + ")"; }

    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) override
    {
        using namespace voice_skill_detail;
        auto& music = MusicEngine::instance();

        if (name == "music_play") {
            out_msg = arg_bool(args, "random") ? music.playRandom() : music.play(arg_str(args, "query"));
            return true;
        }
        if (name == "music_radio") {
            out_msg = music.playRadio(arg_str(args, "station"));
            return true;
        }
        if (name == "music_control") {
            const std::string act = arg_str(args, "action");
            if (act == "pause") out_msg = music.pause();
            else if (act == "resume") out_msg = music.resume();
            else if (act == "next") out_msg = music.nextTrack();
            else if (act == "prev") out_msg = music.prevTrack();
            else if (act == "stop") out_msg = music.stopPlayback();
            else if (act == "random") out_msg = music.playRandom();
            else if (act == "restart") out_msg = music.restartTrack();
            else if (act == "shuffle_on") out_msg = music.setShuffle(true);
            else if (act == "shuffle_off") out_msg = music.setShuffle(false);
            else if (act == "repeat_on") out_msg = music.setRepeat(true);
            else if (act == "repeat_off") out_msg = music.setRepeat(false);
            else if (act == "info") out_msg = music.nowPlayingInfo();
            else out_msg = "Unknown music action";
            return true;
        }
        if (name == "set_volume") {
            int level = -1, delta = 0;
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

/**
 * @brief Silent Robot Body & Dance skill (proves multi-skill IVoiceSkill extensibility).
 * Lets the user say "stop moving", "don't dance", "dance", "look left/right/up", "nod", "shake", "center".
 */
class RobotVoiceSkill : public IVoiceSkill {
public:
    explicit RobotVoiceSkill(std::function<void(bool)> on_set_dance) : _on_set_dance(std::move(on_set_dance)) {}

    void start() override {}
    void stop() override {}

    void appendToolsJson(cJSON* fn_array) const override
    {
        using namespace voice_skill_detail;
        cJSON* props = nullptr;
        cJSON* p     = begin_tool(
            fn_array, "robot_control",
            "Control robot movement/dance: dance_on, dance_off (stop moving), center, look_left, look_right, look_up, "
            "nod, shake.",
            props);
        add_prop(props, "action", "STRING", "Movement action.");
        add_required(p, "action");
    }

    std::string promptSummary() const override { return "Robot movement & dance control"; }

    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) override
    {
        if (name != "robot_control") return false;

        const std::string act = voice_skill_detail::arg_str(args, "action");
        auto& motion          = GetStackChan().motion();

        if (act == "dance_on") {
            if (_on_set_dance) _on_set_dance(true);
            out_msg = "Dancing enabled";
            return true;
        }
        if (act == "dance_off") {
            if (_on_set_dance) _on_set_dance(false);
            motion.moveWithSpeed(0, 0, 500);
            out_msg = "Stopped moving (dance disabled)";
            return true;
        }
        if (act == "center") {
            motion.moveWithSpeed(0, 0, 500);
            out_msg = "Head centered";
            return true;
        }
        if (act == "look_left") {
            motion.moveWithSpeed(350, 0, 450);
            out_msg = "Looking left";
            return true;
        }
        if (act == "look_right") {
            motion.moveWithSpeed(-350, 0, 450);
            out_msg = "Looking right";
            return true;
        }
        if (act == "look_up") {
            motion.moveWithSpeed(0, 260, 450);
            out_msg = "Looking up";
            return true;
        }
        if (act == "nod") {
            motion.moveWithSpeed(0, 200, 600);
            out_msg = "Nodded yes";
            return true;
        }
        if (act == "shake") {
            motion.moveWithSpeed(220, 0, 600);
            out_msg = "Shook head";
            return true;
        }

        out_msg = "Unknown robot action";
        return true;
    }

    void setPausedForVoice(bool /*paused*/) override {}
    size_t popAudio24k(int16_t* /*out*/, size_t /*max_samples*/) override { return 0; }
    VoiceSkillStatus getStatus() const override { return VoiceSkillStatus{}; }

private:
    std::function<void(bool)> _on_set_dance;
};
