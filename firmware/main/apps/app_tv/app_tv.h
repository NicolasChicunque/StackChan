/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <apps/common/tv_remote_service.h>
#include <lvgl.h>
#include <mooncake.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

/**
 * @brief Direct Wi-Fi Multi-TV Android TV / Google TV Remote App (Protocol v2).
 *
 * Tabs:
 *  - REMOTE: D-Pad, OK, Back, Home, Power, Mute, Volume, Play/Pause, Prev/Menu/Next.
 *  - APPS:   Auto-learned & pinned apps from the TV first, plus /sd/config/tv_apps.txt
 *            and paginated built-in launchers with 1-tap "+ PIN" for the live TV app.
 *  - SETUP:  Multi-TV manager (up to 6 saved Android TVs), mDNS scan, IP keypad,
 *            and 6-char Hex PIN pairing sharing one RSA-2048 cert.
 */
class AppTv : public mooncake::AppAbility {
public:
    AppTv();
    ~AppTv() override;

    void onCreate() override;
    void onOpen() override;
    void onRunning() override;
    void onClose() override;

private:
    enum class Tab : uint8_t { Remote = 0, Apps = 1, Setup = 2 };
    enum class Overlay : uint8_t { None = 0, WizIp = 1, WizPairWait = 2, WizPin = 3, WizDone = 4 };

    enum class JobType : uint8_t {
        ConnectWifi,
        RefreshStatus,
        SendKey,
        LaunchApp,
        SyncApps,
        DiscoverTvs,
        StartPairing,
        FinishPairing,
        CancelPairing,
        RemoveActiveTv,
    };

    struct Job {
        JobType type;
        std::string arg;
    };

    /* --------------------------- Worker Thread ---------------------------- */
    void start_worker();
    void stop_worker();
    void enqueue_job(JobType type, const std::string& arg = "");
    static void worker_task_entry(void* arg);
    void worker_task_loop();
    void process_job(const Job& job);
    void set_feedback(const std::string& msg, bool is_err = false);

    /* ---------------------------- LVGL UI --------------------------------- */
    void build_ui();
    void build_tab_remote(int content_y, int content_h);
    void build_tab_apps(int content_y, int content_h);
    void build_tab_setup(int content_y, int content_h);
    void build_overlay_ip(int top_y);
    void build_overlay_pair_wait(int top_y);
    void build_overlay_pin(int top_y);
    void build_overlay_done(int top_y);
    void destroy_ui();

    void switch_tab(Tab tab);
    void set_overlay(Overlay ov);
    void begin_guided_pairing(const std::string& ip, const std::string& label = "");
    void refresh_ui(uint32_t now);
    void refresh_tab_bar();
    void rebuild_apps_page();
    void refresh_apps_header(const TvRemoteService::Status& st);
    void refresh_setup_view();
    void rebuild_setup_list();
    void refresh_ip_display();
    void refresh_pair_wait_display();
    void refresh_pin_display();
    void refresh_done_display();

    void on_ip_key(const char* key);
    void on_pin_key(const char* key);
    void on_switch_active_tv(int delta);

    /* ------------------------------ State --------------------------------- */
    Tab _tab         = Tab::Remote;
    Overlay _overlay = Overlay::None;

    std::atomic<bool> _worker_running{false};
    std::atomic<bool> _worker_exited{true};
    std::atomic<bool> _busy{false};
    std::atomic<bool> _pair_in_flight{false};
    std::atomic<bool> _pending_open_pin{false};
    std::atomic<bool> _pending_pair_done{false};
    std::atomic<bool> _pending_pair_fail{false};
    std::atomic<bool> _pending_pin_retry{false};
    std::atomic<bool> _setup_list_dirty{false};

    mutable std::mutex _job_mtx;
    std::deque<Job> _jobs;

    mutable std::mutex _ui_mtx;
    std::string _feedback_msg = "Ready";
    bool _feedback_err        = false;
    uint32_t _feedback_ms     = 0;
    std::vector<TvRemoteService::DiscoveredTv> _discovered;

    // Apps catalog & pagination
    std::vector<TvRemoteService::TvAppEntry> _apps_cache;
    int _apps_page            = 0;
    uint32_t _shown_apps_ver  = 0;
    int _apps_grid_h          = 112;

    std::string _ip_draft;
    std::string _pin_draft;
    std::string _wiz_target_ip;
    std::string _wiz_target_name;
    std::string _wiz_pair_msg;
    bool _wiz_pair_failed = false;
    uint32_t _del_confirm_until_ms = 0;

    int _head_pet_conn   = -1;
    uint32_t _last_ui_ms = 0;

    /* --------------------------- LVGL Widgets ----------------------------- */
    lv_obj_t* _root         = nullptr;
    lv_obj_t* _btn_tab[3]   = {nullptr, nullptr, nullptr};
    lv_obj_t* _lbl_tab[3]   = {nullptr, nullptr, nullptr};
    lv_obj_t* _badge_state  = nullptr;
    lv_obj_t* _lbl_badge    = nullptr;
    lv_obj_t* _lbl_footer   = nullptr;

    lv_obj_t* _tab_remote   = nullptr;
    lv_obj_t* _tab_apps     = nullptr;
    lv_obj_t* _tab_setup    = nullptr;

    // Apps tab widgets
    lv_obj_t* _btn_pin_app  = nullptr;
    lv_obj_t* _lbl_pin_app  = nullptr;
    lv_obj_t* _lbl_apps_pg  = nullptr;
    lv_obj_t* _apps_grid    = nullptr;

    // Setup widgets
    lv_obj_t* _lbl_tv_hdr   = nullptr;
    lv_obj_t* _lbl_tv_sub   = nullptr;
    lv_obj_t* _btn_tv_prev  = nullptr;
    lv_obj_t* _btn_tv_next  = nullptr;
    lv_obj_t* _btn_del_tv   = nullptr;
    lv_obj_t* _lbl_pair_btn = nullptr;
    lv_obj_t* _setup_list   = nullptr;

    // Overlays (3-step guided wizard)
    lv_obj_t* _ov_ip         = nullptr;
    lv_obj_t* _lbl_ip_val    = nullptr;
    lv_obj_t* _btn_ip_next   = nullptr;
    lv_obj_t* _ov_pair_wait  = nullptr;
    lv_obj_t* _lbl_pw_title  = nullptr;
    lv_obj_t* _lbl_pw_msg    = nullptr;
    lv_obj_t* _btn_pw_retry  = nullptr;
    lv_obj_t* _btn_pw_edit   = nullptr;
    lv_obj_t* _ov_pin        = nullptr;
    lv_obj_t* _lbl_pin_val   = nullptr;
    lv_obj_t* _btn_pin_ok    = nullptr;
    lv_obj_t* _ov_done       = nullptr;
    lv_obj_t* _lbl_done_sub  = nullptr;
    lv_obj_t* _btn_name[4]   = {nullptr, nullptr, nullptr, nullptr};
    lv_obj_t* _lbl_del_tv    = nullptr;
};
