/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "antigravity_bridge.h"
#include "voice_skill.h"
#include "voice_wake_engine.h"

#include <lvgl.h>
#include <mooncake.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class WebSocket;
struct cJSON;

/**
 * @brief Always-On Foreground Voice Assistant ("VOICE") for StackChan (v2).
 *
 * Clean 5-state half-duplex architecture:
 *  - Opens directly into LISTENING (local VAD + 300 ms pre-roll, 0 cloud quota in silence).
 *  - THINKING -> SPEAKING (head or screen tap interrupts immediately -> LISTENING).
 *  - APP_RUNNING (Music/Radio): mic OFF (0% CPU, 0 lag); head/screen tap pauses audio -> LISTENING.
 *  - SLEEP (after configurable idle timeout, default 120 s): closes WS and loads offline Wake Word;
 *    waking unloads WakeNet (+20 KB internal DMA SRAM free for TLS/AES).
 *  - Extensible: register future skills (Alarm, Timer, Speaker, Dance) via IVoiceSkill.
 */
class AppVoice : public mooncake::AppAbility {
public:
    AppVoice();
    ~AppVoice() override;

    void onCreate() override;
    void onOpen() override;
    void onRunning() override;
    void onClose() override;

private:
    enum class VoiceState : int {
        NeedKey = 0,
        ConnectingWifi,
        Listening,   // Active mic with local VAD (0 bytes sent while silent)
        Thinking,    // Running skill tools / waiting for Gemini reply
        Speaking,    // Playing Gemini voice reply (tap interrupts -> Listening)
        AppRunning,  // Exclusive audio skill playing (Music/Radio); mic OFF
        Sleep,       // Idle timeout reached: WS closed, offline Wake Word active
        Error,
    };

    enum class ListenResult {
        Spoke = 0,
        TimeoutNoApp,
        TimeoutResumeApp,
        UrgentAudio,
        BridgeEvent,
        Aborted,
    };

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
        void trimToLatest(size_t keep_samples);
        size_t available() const;
    };

    struct PendingTool {
        std::string id;
        std::string name;
        std::string args_json;
    };

    /* ---------------------------- Config ---------------------------------- */
    bool load_voice_config();
    void save_voice_config();

    /* -------------------------- Skills & Input ---------------------------- */
    int exclusive_skill_index() const;
    VoiceSkillStatus active_skill_status() const;
    void tick_skills();
    void pause_skills_for_voice(bool paused);
    void sync_skill_speaker_ownership();
    void on_user_touch(const char* source);

    /* ------------------------ Background Tasks ---------------------------- */
    void start_tasks();
    void stop_tasks();
    static void net_task_entry(void* arg);
    static void spk_task_entry(void* arg);
    void net_task_loop();
    void spk_task_loop();

    /* -------------------------- State Machine ----------------------------- */
    bool ensure_live_connected();
    void disconnect_live();
    bool send_setup_message(bool include_search);
    bool send_pcm16k_chunk(const int16_t* pcm, size_t samples);
    bool send_image_jpeg(const uint8_t* jpeg, size_t len);
    bool send_text_turn(const std::string& text);
    bool capture_and_send_camera_frame(std::string& out_err);
    void start_antigravity_http();
    void play_bridge_wav_turn();
    void handle_server_json(const char* data, size_t len);
    void handle_model_turn(const cJSON* model_turn);
    void handle_tool_call(const cJSON* tool_call);
    bool execute_pending_tools();

    void play_chime_and_settle();
    ListenResult run_listening_phase(bool app_was_paused);
    bool run_thinking_and_speaking();
    void enter_app_running();
    void enter_sleep_mode();
    void wake_from_sleep();
    void sync_after_turn(bool& next_app_paused);

    /* -------------------------- Robot & UI -------------------------------- */
    void set_state(VoiceState st);
    void set_hint(const std::string& msg);
    void move_home(int speed = 500);
    void update_robot_feedback(uint32_t now);

    void build_ui();
    void destroy_ui();
    void apply_stage_layout(bool full_face);
    void refresh_ui(uint32_t now);
    void refresh_avatar_anim(uint32_t now);
    void refresh_settings_ui();

    /* ------------------------------ State --------------------------------- */
    std::string _api_key;
    std::string _model_name  = "gemini-3.8-live";
    std::string _voice_name  = "Charon";
    int _pitch_pct           = 100;
    std::string _wake_phrase = "Hi StackChan";
    int _sensitivity_pct     = 75;
    int _listen_timeout_s    = 120;  // 30 / 60 / 120 / 300 s
    int _mic_sens            = 75;
    std::atomic<bool> _speak_move{true};
    std::atomic<bool> _dance_enabled{true};
    std::atomic<bool> _google_search{true};
    std::atomic<bool> _user_led_override{false};
    std::atomic<uint8_t> _user_led_r{0};
    std::atomic<uint8_t> _user_led_g{0};
    std::atomic<uint8_t> _user_led_b{0};
    bool _in_settings        = false;
    bool _speak_moving       = false;
    int _speak_move_step     = 0;
    uint32_t _speak_move_next = 0;

    std::vector<std::unique_ptr<IVoiceSkill>> _skills;
    AntigravityBridge _bridge;
    VoiceWakeEngine _wake_engine;
    std::unique_ptr<WebSocket> _ws;

    PcmRing _capture_ring;
    PcmRing _tts_ring;
    uint8_t* _b64_decode_buf = nullptr;
    size_t _b64_decode_cap   = 0;
    uint8_t* _mic_b64_buf    = nullptr;

    std::atomic<int> _state{static_cast<int>(VoiceState::ConnectingWifi)};
    std::atomic<bool> _closing{false};
    std::atomic<bool> _net_running{false};
    std::atomic<bool> _net_exited{true};
    std::atomic<bool> _spk_running{false};
    std::atomic<bool> _spk_exited{true};
    std::atomic<bool> _speaker_allowed{false};
    std::atomic<bool> _setup_complete{false};
    std::atomic<bool> _server_turn_done{false};
    std::atomic<bool> _accepting_reply{false};
    std::atomic<bool> _tts_resampler_busy{false};
    std::atomic<bool> _tool_reply_pending{false};
    std::atomic<bool> _touch_trigger{false};
    std::atomic<bool> _barge_in{false};
    std::atomic<uint32_t> _last_touch_ms{0};
    std::atomic<uint32_t> _last_tts_rx_ms{0};
    std::atomic<int> _capture_rms{0};
    std::atomic<int> _tts_rms{0};

    mutable std::mutex _ui_mtx;
    std::string _hint_text;
    std::string _last_reply_text;

    std::mutex _tool_mtx;
    std::vector<PendingTool> _pending_tools;

    int _head_pet_conn      = -1;
    int _sway_side          = 1;
    uint32_t _last_dance_ms = 0;
    uint32_t _last_rgb_ms   = 0;
    uint32_t _last_ui_ms    = 0;
    uint32_t _last_anim_ms  = 0;
    int _last_rgb_r         = -1;
    int _last_rgb_g         = -1;
    int _last_rgb_b         = -1;
    bool _avatar_happy      = false;
    bool _was_dancing       = false;
    bool _full_face_layout  = false;
    int _shown_full_idx     = -1;

    lv_image_dsc_t _img_avatar_calm  = {};
    lv_image_dsc_t _img_avatar_happy = {};
    // FullFace sprites (0:calm, 1:thinking, 2:happy, 3:sleepy, 4:shy, 5:pouty) from /sd/avatars_full/ or /sd/avatars/
    lv_image_dsc_t _full_imgs[6]     = {};
    bool _full_is_native[6]          = {false};
    bool _full_imgs_loaded           = false;

    /* ---------------------------- LVGL Widgets ---------------------------- */
    lv_obj_t* _root_screen     = nullptr;
    lv_obj_t* _main_cont       = nullptr;
    lv_obj_t* _set_cont        = nullptr;
    lv_obj_t* _stage           = nullptr;
    lv_obj_t* _badge_box       = nullptr;
    lv_obj_t* _lbl_badge       = nullptr;
    lv_obj_t* _avatar_img      = nullptr;
    lv_obj_t* _face_eye_l      = nullptr;
    lv_obj_t* _face_eye_r      = nullptr;
    lv_obj_t* _face_mouth      = nullptr;
    lv_obj_t* _dual_wrap       = nullptr;
    lv_obj_t* _dual_card[2]    = {nullptr, nullptr};
    lv_obj_t* _dual_dot[2]     = {nullptr, nullptr};
    lv_obj_t* _dual_lbl[2]     = {nullptr, nullptr};
    lv_obj_t* _dual_img[2]     = {nullptr, nullptr};
    lv_obj_t* _dual_face[2]    = {nullptr, nullptr};
    lv_obj_t* _dual_mouth[2]   = {nullptr, nullptr};
    bool _dual_happy[2]        = {false, false};
    lv_obj_t* _halo_bar        = nullptr;
    lv_obj_t* _ctx_pill        = nullptr;
    lv_obj_t* _lbl_ctx         = nullptr;
    lv_obj_t* _btn_set         = nullptr;
    lv_obj_t* _lbl_set_phrase  = nullptr;
    lv_obj_t* _lbl_set_backend = nullptr;
    lv_obj_t* _lbl_set_sens    = nullptr;
    lv_obj_t* _lbl_set_timeout = nullptr;
    lv_obj_t* _btn_set_dance   = nullptr;
    lv_obj_t* _lbl_set_dance   = nullptr;
};
