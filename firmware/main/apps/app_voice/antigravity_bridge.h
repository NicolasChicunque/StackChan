/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cJSON.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

struct httpd_req;

/**
 * @brief Modular Auto-Attach Antigravity / MCP HTTP bridge for AppVoice.
 * Exposes port :80 endpoints compatible with stackchan_bridge.py (/stackchanchat)
 * and stackchan_see (/snapshot), plus Gemini Live escalation tools when attached.
 */
class AntigravityBridge {
public:
    struct StatusCallbacks {
        std::function<bool()> is_listening;
        std::function<bool()> is_speaking;
        std::function<std::string()> get_voice_name;
    };

    AntigravityBridge() = default;
    ~AntigravityBridge();

    bool startHttp(StatusCallbacks cbs);
    void stopHttp();
    bool isHttpRunning() const { return _httpd != nullptr; }

    /**
     * @brief Periodic check called from AppVoice loop to expire heartbeat lease cleanly.
     */
    void tick(uint32_t now_ms);

    // State queries
    bool isAttached() const { return _attached.load(); }
    bool isAgentActive() const { return _agent_active.load(); }
    bool isWaitReplyMode() const { return _wait_reply_mode.load(); }
    bool isPlayingWav() const { return _playing_wav.load(); }
    bool hasPendingPlay() const { return _play_pending.load(); }
    bool hasPendingEvent() const
    {
        return _play_pending.load() || _just_attached.load() || _just_detached.load() || _need_reconnect.load() ||
               _end_requested.load() || _want_arm_listen.load();
    }

    // Event flags consumed by AppVoice net/UI loops
    bool consumeJustAttached() { return _just_attached.exchange(false); }
    bool consumeJustDetached() { return _just_detached.exchange(false); }
    bool consumeNeedReconnect() { return _need_reconnect.exchange(false); }
    bool consumeWantArmListen() { return _want_arm_listen.exchange(false); }
    bool consumeEndRequested() { return _end_requested.exchange(false); }

    std::string getSubtitle();
    void abortPlayback() { _play_abort.store(true); }
    void detach();

    // Gemini Live integration (active only while attached)
    void appendToolsJson(cJSON* fn_array) const;
    void appendSystemPrompt(std::string& sys_prompt) const;
    bool handleTool(const std::string& name, const cJSON* args, std::string& out_msg);

    // Transcription hooks from Gemini Live
    void onUserTranscriptChunk(const std::string& text);
    void onBotTranscriptChunk(const std::string& text);
    void onUserTurnFinished();

    /**
     * @brief Downloads and streams the queued /play WAV URL into 24 kHz mono PCM via push_pcm24k.
     * @param out_wait_reply Set to true if Antigravity requested listening for a spoken reply afterwards.
     */
    bool streamPendingWav(const std::function<void(const int16_t*, size_t)>& push_pcm24k,
                          const std::function<bool()>& should_abort, bool& out_wait_reply,
                          std::string& out_subtitle);

private:
    static int handle_audio_status(httpd_req* req);
    static int handle_playback_status(httpd_req* req);
    static int handle_play(httpd_req* req);
    static int handle_mcp_attach(httpd_req* req);
    static int handle_mcp_detach(httpd_req* req);
    static int handle_mcp_escalation(httpd_req* req);
    static int handle_mcp_wait_reply(httpd_req* req);
    static int handle_mcp_reply(httpd_req* req);
    static int handle_agent_mode(httpd_req* req);
    static int handle_listen_resume(httpd_req* req);
    static int handle_move(httpd_req* req);
    static int handle_nod(httpd_req* req);
    static int handle_shake(httpd_req* req);
    static int handle_home(httpd_req* req);
    static int handle_face(httpd_req* req);
    static int handle_snapshot(httpd_req* req);

    void* _httpd = nullptr;
    StatusCallbacks _cbs;

    mutable std::mutex _mtx;
    std::string _context;
    std::string _next_play_url;
    std::string _next_subtitle;
    std::string _active_subtitle;
    std::string _last_user_text;
    std::string _last_bot_text;
    std::string _prev_user_text;
    std::string _prev_bot_text;
    std::string _escalation_task;
    std::string _escalation_user;
    std::string _reply_text;

    std::atomic<bool> _attached{false};
    std::atomic<bool> _agent_active{false};
    std::atomic<bool> _wait_reply_mode{false};
    std::atomic<bool> _escalation_ready{false};
    std::atomic<bool> _reply_ready{false};
    std::atomic<bool> _playing_wav{false};
    std::atomic<bool> _play_pending{false};
    std::atomic<bool> _play_abort{false};
    std::atomic<bool> _play_wait_reply{false};
    std::atomic<uint32_t> _play_started_ms{0};
    std::atomic<uint32_t> _lease_until_ms{0};

    std::atomic<bool> _just_attached{false};
    std::atomic<bool> _just_detached{false};
    std::atomic<bool> _need_reconnect{false};
    std::atomic<bool> _want_arm_listen{false};
    std::atomic<bool> _end_requested{false};
    std::atomic<bool> _user_ended{false};
};
