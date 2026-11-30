/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "voice_skill.h"

#include <apps/common/tv_remote_service.h>

#include <algorithm>
#include <string>

/**
 * @brief Silent Multi-TV Android TV / Google TV voice control skill for AppVoice.
 *
 * Supports multiple paired Android TVs (selectable by name/room/number via `tv`
 * parameter or `select_tv`), auto-learned installed apps + /sd/config/tv_apps.txt,
 * YouTube search, IME text input, and live TV telemetry.
 */
class TvVoiceSkill : public IVoiceSkill {
public:
    void start() override { TvRemoteService::instance().loadConfig(); }

    void stop() override { TvRemoteService::instance().disconnect(); }

    void tick() override { TvRemoteService::instance().flushLearnedApps(); }

    void appendToolsJson(cJSON* fn_array) const override
    {
        using namespace voice_skill_detail;
        cJSON* props = nullptr;
        cJSON* p     = begin_tool(
            fn_array, "tv_control",
            "Control one or more paired Android TVs / Google TVs over Wi-Fi. Optional `tv` targets a specific TV by "
            "name or number (e.g. 'sala', 'cuarto', '2'). Actions: power, power_on, power_off, up, down, left, right, "
            "ok, back, home, menu, vol_up, vol_down, mute, play_pause, next, prev, ch_up, ch_down, input, launch "
            "(open app via `app`), search_youtube (via `text`), type (via `text`), pin_app, sync_apps (pull all real "
            "installed apps from TV via ADB), list_apps, select_tv, list_tvs, status.",
            props);
        add_prop(props, "action", "STRING",
                 "power, power_on, power_off, up, down, left, right, ok, back, home, menu, vol_up, vol_down, mute, "
                 "play_pause, next, prev, ch_up, ch_down, input, launch, search_youtube, type, pin_app, sync_apps, "
                 "list_apps, select_tv, list_tvs, or status.");
        add_prop(props, "tv", "STRING", "Optional TV name or 1-based number to switch to before running the command.");
        add_prop(props, "count", "INTEGER", "Optional repeat count 1..15 (e.g., volume up 5 times).");
        add_prop(props, "app", "STRING", "App name (learned/installed TV app or popular app) or URL for launch.");
        add_prop(props, "text", "STRING", "Search query for search_youtube, or text to type for type.");
        add_required(p, "action");
    }

    std::string promptSummary() const override
    {
        return "Android TVs (" + TvRemoteService::instance().listTvsSummary() + ")";
    }

    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg) override
    {
        if (name != "tv_control") return false;

        auto& tv = TvRemoteService::instance();
        using namespace voice_skill_detail;
        const std::string act   = arg_str(args, "action");
        const std::string tv_q  = arg_str(args, "tv");
        const std::string app   = arg_str(args, "app");
        const std::string text  = arg_str(args, "text");
        const int count         = std::clamp(arg_int(args, "count", 1), 1, 15);

        if (act == "list_tvs" || act == "tvs") {
            out_msg = tv.listTvsSummary();
            return true;
        }
        if (act == "select_tv" || act == "switch_tv") {
            std::string q = !tv_q.empty() ? tv_q : (!text.empty() ? text : app);
            if (q.empty()) {
                if (tv.cycleNextTv(true)) {
                    auto st = tv.getStatus();
                    out_msg = "Switched to TV: " + st.tv_name;
                } else {
                    out_msg = tv.listTvsSummary();
                }
                return true;
            }
            tv.selectTvByQuery(q, out_msg);
            return true;
        }
        if (act == "list_apps") {
            auto apps = tv.getAppCatalog();
            std::string list;
            int n = 0;
            for (const auto& a : apps) {
                if (n >= 12) break;
                if (!list.empty()) list += ", ";
                list += a.label;
                if (a.installed) list += " (on TV)";
                ++n;
            }
            out_msg = "Available TV apps: " + list;
            return true;
        }

        // Optional TV targeting before executing control action (e.g. "abre YouTube en el TV del cuarto")
        if (!tv_q.empty()) {
            std::string sel_msg;
            if (!tv.selectTvByQuery(tv_q, sel_msg)) {
                out_msg = sel_msg;
                return true;
            }
        }

        if (!tv.isPaired()) {
            auto st = tv.getStatus();
            std::string which = st.tv_name.empty() ? "Android TV" : st.tv_name;
            out_msg = which + " is not paired yet. Open the TV app on StackChan -> SETUP and pair it first.";
            return true;
        }

        if (act == "status" || act == "info") {
            tv.refreshStatus(out_msg);
            return true;
        }
        if (act == "pin_app") {
            tv.pinCurrentApp(out_msg);
            return true;
        }
        if (act == "sync_apps") {
            tv.syncInstalledApps(out_msg);
            return true;
        }
        if (act == "launch" || act == "open" || act == "open_app") {
            std::string target = !app.empty() ? app : text;
            if (target.empty()) {
                out_msg = "Specify which TV app to open.";
                return true;
            }
            tv.launchApp(target, out_msg);
            return true;
        }
        if (act == "search_youtube" || act == "youtube_search") {
            std::string q = !text.empty() ? text : app;
            if (q.empty()) {
                tv.launchApp("youtube", out_msg);
                return true;
            }
            tv.searchYouTube(q, out_msg);
            return true;
        }
        if (act == "type" || act == "text" || act == "input_text") {
            tv.sendText(text, out_msg);
            return true;
        }
        if (act == "pause" || act == "play") {
            tv.sendKeyByName("play_pause", 1, out_msg);
            return true;
        }
        if (act == "youtube" && !text.empty()) {
            tv.searchYouTube(text, out_msg);
            return true;
        }

        tv.sendKeyByName(act, count, out_msg);
        return true;
    }

    void setPausedForVoice(bool /*paused*/) override {}
    size_t popAudio24k(int16_t* /*out*/, size_t /*max_samples*/) override { return 0; }
    VoiceSkillStatus getStatus() const override { return VoiceSkillStatus{}; }
};
