/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <apps/common/music_engine.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <hal/hal.h>
#include <stackchan/avatar/skins/default/default.h>
#include <stackchan/stackchan.h>
#include <wifi_manager.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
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
    bool leds_enabled            = true;
    bool urgent                  = false;
    float audio_level            = 0.0f;
    uint32_t accent_color        = 0;  // 0 = default green
    uint32_t badge_bg            = 0;  // 0 = default dark green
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
    virtual void tick() {}

    virtual void appendToolsJson(cJSON* fn_array) const                                       = 0;
    virtual std::string promptSummary() const                                                 = 0;
    virtual bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) = 0;

    virtual void setPausedForVoice(bool paused)                  = 0;
    virtual void deactivateAudio() {}
    virtual bool onPhysicalDismiss() { return false; }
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

inline int arg_int(const cJSON* args, const char* key, int fallback = -1)
{
    if (!args || !cJSON_IsObject(args)) return fallback;
    cJSON* v = cJSON_GetObjectItem(args, key);
    return (v && cJSON_IsNumber(v)) ? v->valueint : fallback;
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
            "repeat_off, info (current song), stations (list radio stations).",
            props);
        add_prop(props, "action", "STRING", "Playback action.");
        add_required(p_ctrl, "action");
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
            else if (act == "stations") out_msg = music.listStations();
            else out_msg = "Unknown music action";
            return true;
        }
        return false;
    }

    void setPausedForVoice(bool paused) override { MusicEngine::instance().setDucking(paused); }
    void deactivateAudio() override { MusicEngine::instance().stopPlayback(); }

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
    using LedCallback = std::function<void(bool override_en, uint8_t r, uint8_t g, uint8_t b)>;
    using SeeCallback = std::function<bool(std::string& out_err)>;

    explicit RobotVoiceSkill(std::function<void(bool)> on_set_dance, LedCallback on_set_led = {},
                             SeeCallback on_camera_see = {})
        : _on_set_dance(std::move(on_set_dance)),
          _on_set_led(std::move(on_set_led)),
          _on_camera_see(std::move(on_camera_see))
    {
    }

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

        cJSON* p_dev = begin_tool(
            fn_array, "device_control",
            "Read device status/battery/Wi-Fi/IP/brightness/volume (`status` or `battery`), set screen `brightness` "
            "(`value` 10..100 or `delta` -30..+30), control RGB `led` (`color`: auto, off, red, green, blue, cyan, "
            "purple, yellow, orange, white, or `r`/`g`/`b` 0..255), or switch `avatar` (`mode`: classic, custom, full).",
            props);
        add_prop(props, "action", "STRING", "status, battery, brightness, volume, led, or avatar.");
        add_prop(props, "value", "INTEGER", "Target screen brightness or volume 10..100.");
        add_prop(props, "delta", "INTEGER", "Relative brightness or volume change -30..+30.");
        add_prop(props, "mode", "STRING", "For avatar action: classic, custom, or full.");
        add_prop(props, "color", "STRING", "For led action: auto, off, red, green, blue, cyan, purple, yellow, orange, white.");
        add_prop(props, "r", "INTEGER", "Red 0..255 for led action.");
        add_prop(props, "g", "INTEGER", "Green 0..255 for led action.");
        add_prop(props, "b", "INTEGER", "Blue 0..255 for led action.");
        add_required(p_dev, "action");

        begin_tool(fn_array, "set_volume", "Set speaker volume (`level` 10..100) or relative `delta` (-30..+30).",
                   props);
        add_prop(props, "level", "INTEGER");
        add_prop(props, "delta", "INTEGER");

        begin_tool(fn_array, "camera_see",
                   "Capture a live photo from StackChan's camera so you can see what is in front of the robot and "
                   "describe it to the user.",
                   props);
    }

    std::string promptSummary() const override
    {
        return "Robot movement/dance & Device volume/brightness/led/camera/avatar/status";
    }

    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) override
    {
        if (name == "camera_see") {
            out_msg = handle_camera_see();
            return true;
        }
        if (name == "set_volume") {
            out_msg = handle_set_volume(args);
            return true;
        }
        if (name == "device_control") {
            out_msg = handle_device_control(args);
            return true;
        }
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
    static std::string handle_set_volume(const cJSON* args)
    {
        using namespace voice_skill_detail;
        auto& hal = GetHAL();
        int level = arg_int(args, "level", -1);
        if (level < 0) {
            level = arg_int(args, "value", -1);
        }
        const int delta = arg_int(args, "delta", 0);
        int cur         = static_cast<int>(hal.getSpeakerVolume());
        if (level >= 0) {
            cur = std::clamp(level, 10, 100);
        } else if (delta != 0) {
            cur = std::clamp(cur + delta, 10, 100);
        } else {
            return "Speaker volume is " + std::to_string(cur) + "%";
        }
        hal.setSpeakerVolume(static_cast<uint8_t>(cur), true);
        return "Volume set to " + std::to_string(cur) + "%";
    }

    std::string handle_device_control(const cJSON* args) const
    {
        using namespace voice_skill_detail;
        const std::string act = arg_str(args, "action");
        auto& hal             = GetHAL();

        if (act == "volume") {
            return handle_set_volume(args);
        }
        if (act == "see" || act == "camera") {
            return handle_camera_see();
        }

        if (act == "led" || act == "rgb" || act == "lights") {
            const std::string color = arg_str(args, "color");
            if (color == "auto" || color == "default" || color == "reset") {
                if (_on_set_led) _on_set_led(false, 0, 0, 0);
                return "LED lights set to automatic mode";
            }
            int r = arg_int(args, "r", -1);
            int g = arg_int(args, "g", -1);
            int b = arg_int(args, "b", -1);
            if (r >= 0 || g >= 0 || b >= 0) {
                uint8_t ur = static_cast<uint8_t>(std::clamp(r < 0 ? 0 : r, 0, 255));
                uint8_t ug = static_cast<uint8_t>(std::clamp(g < 0 ? 0 : g, 0, 255));
                uint8_t ub = static_cast<uint8_t>(std::clamp(b < 0 ? 0 : b, 0, 255));
                if (_on_set_led) _on_set_led(true, ur, ug, ub);
                else hal.showRgbColor(ur, ug, ub);
                return "LED color updated";
            }
            uint8_t ur = 0, ug = 0, ub = 0;
            if (color == "off" || color == "black") { ur = 0; ug = 0; ub = 0; }
            else if (color == "red") { ur = 220; ug = 20; ub = 20; }
            else if (color == "green") { ur = 20; ug = 200; ub = 40; }
            else if (color == "blue") { ur = 20; ug = 80; ub = 230; }
            else if (color == "cyan" || color == "teal") { ur = 0; ug = 200; ub = 210; }
            else if (color == "purple" || color == "magenta") { ur = 170; ug = 30; ub = 220; }
            else if (color == "yellow") { ur = 220; ug = 180; ub = 10; }
            else if (color == "orange") { ur = 230; ug = 100; ub = 10; }
            else if (color == "white") { ur = 180; ug = 180; ub = 180; }
            else return "Specify color (auto, off, red, green, blue, cyan, purple, yellow, orange, white) or r/g/b";
            if (_on_set_led) _on_set_led(true, ur, ug, ub);
            else hal.showRgbColor(ur, ug, ub);
            return "LED lights set to " + color;
        }

        if (act == "avatar") {
            const std::string mode = arg_str(args, "mode");
            if (mode == "full" || mode == "full_face" || mode == "fullscreen") {
                stackchan::avatar::setAvatarStyle(stackchan::avatar::AvatarStyle::FullFace);
                return "Avatar switched to Full Face mode";
            }
            if (mode == "custom" || mode == "sd") {
                stackchan::avatar::setAvatarStyle(stackchan::avatar::AvatarStyle::Custom);
                return "Avatar switched to Custom sprite mode";
            }
            if (mode == "classic") {
                stackchan::avatar::setAvatarStyle(stackchan::avatar::AvatarStyle::Classic);
                return "Avatar switched to Classic mode";
            }
            return "Specify avatar mode: classic, custom, or full";
        }

        if (act == "brightness") {
            int val   = arg_int(args, "value", -1);
            int delta = arg_int(args, "delta", 0);
            int cur   = static_cast<int>(hal.getBackLightBrightness());
            if (val >= 0) cur = std::clamp(val, 10, 100);
            else if (delta != 0) cur = std::clamp(cur + delta, 10, 100);
            else return "Screen brightness is " + std::to_string(cur) + "%";
            hal.setBackLightBrightness(static_cast<uint8_t>(cur), true);
            return "Screen brightness set to " + std::to_string(cur) + "%";
        }

        if (act == "status" || act == "battery" || act == "info") {
            const int bat       = static_cast<int>(hal.getBatteryLevel());
            const bool charging = hal.isBatteryCharging();
            const int vol       = static_cast<int>(hal.getSpeakerVolume());
            const int bright    = static_cast<int>(hal.getBackLightBrightness());
            const auto& wifi    = WifiManager::GetInstance();
            const bool wf_ok    = wifi.IsConnected();
            const size_t sram   = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;

            time_t now   = std::time(nullptr);
            struct tm lt = {};
            localtime_r(&now, &lt);

            char buf[220];
            std::snprintf(buf, sizeof(buf),
                          "Battery: %d%% (%s). Volume: %d%%. Brightness: %d%%. Wi-Fi: %s (IP %s, RSSI %d dBm). "
                          "Time: %02d:%02d. Free SRAM: %u KB.",
                          bat, charging ? "charging" : "on battery", vol, bright,
                          wf_ok ? wifi.GetSsid().c_str() : "disconnected",
                          wf_ok ? wifi.GetIpAddress().c_str() : "none", wf_ok ? wifi.GetRssi() : 0, lt.tm_hour,
                          lt.tm_min, static_cast<unsigned>(sram));
            return buf;
        }

        return "Unknown device action";
    }

    std::string handle_camera_see() const
    {
        if (!_on_camera_see) return "Camera vision is not connected";
        std::string err;
        if (!_on_camera_see(err)) {
            return err.empty() ? "Camera capture failed" : ("Camera error: " + err);
        }
        return "Live camera photo captured and sent to your visual input. Describe concisely what you see.";
    }

    std::function<void(bool)> _on_set_dance;
    LedCallback _on_set_led;
    SeeCallback _on_camera_see;
};
