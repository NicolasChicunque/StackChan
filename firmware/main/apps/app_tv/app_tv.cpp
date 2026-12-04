/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "app_tv.h"

#include <apps/common/common.h>
#include <apps/common/community_helpers.h>
#include <assets/assets.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/hal.h>
#include <mooncake_log.h>
#include <stackchan/stackchan.h>
#include <wifi_manager.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace community;

namespace {

constexpr const char* TAG    = "TV";
constexpr uint32_t THEME_COL = COL_BLUE;
constexpr int W              = 320;
constexpr int H              = 240;
constexpr int APPS_PER_PAGE  = 6;

void set_btn_colors(lv_obj_t* btn, lv_obj_t* lbl, uint32_t bg, uint32_t fg)
{
    if (btn) lv_obj_set_style_bg_color(btn, lv_color_hex(bg), 0);
    if (lbl) lv_obj_set_style_text_color(lbl, lv_color_hex(fg), 0);
}

lv_obj_t* make_key_btn(lv_obj_t* parent, int x, int y, int w, int h, const char* label, const char* action, uint32_t bg,
                       uint32_t fg, const lv_font_t* font, lv_event_cb_t cb, void* user_data)
{
    lv_obj_t* b = make_btn(parent, x, y, w, h, label, bg, fg, font);
    lv_obj_set_user_data(b, const_cast<char*>(action));
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, user_data);
    return b;
}

std::string short_label(const std::string& s, size_t max_len)
{
    if (s.size() <= max_len) return s;
    return s.substr(0, max_len);
}

bool is_valid_ipv4(const std::string& s)
{
    int parts = 0;
    size_t i  = 0;
    while (i < s.size()) {
        if (parts >= 4) return false;
        size_t start = i;
        int val      = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            val = val * 10 + (s[i] - '0');
            if (val > 255) return false;
            ++i;
        }
        if (i == start || (i - start > 1 && s[start] == '0')) return false;
        ++parts;
        if (i < s.size()) {
            if (s[i] != '.') return false;
            ++i;
            if (i == s.size()) return false;
        }
    }
    return parts == 4;
}

static constexpr const char* kRoomPresets[4] = {"Living", "Bedroom", "Studio", "Office"};

}  // namespace

/* -------------------------------------------------------------------------- */
/*                             Mooncake Lifecycle                             */
/* -------------------------------------------------------------------------- */

AppTv::AppTv()
{
    setAppInfo().name = "TV";

    static lv_image_dsc_t icon = assets::get_image("icon_controller.bin");
    if (icon.data != nullptr && icon.data_size > 0) {
        setAppInfo().icon = (void*)&icon;
    } else {
        static lv_image_dsc_t fallback = assets::get_image("icon_app_center.bin");
        if (fallback.data != nullptr && fallback.data_size > 0) {
            setAppInfo().icon = (void*)&fallback;
        }
    }

    static uint32_t theme_col = THEME_COL;
    setAppInfo().userData     = (void*)&theme_col;
}

AppTv::~AppTv()
{
    stop_worker();
}

void AppTv::onCreate()
{
    mclog::tagInfo(TAG, "on create");
}

void AppTv::onOpen()
{
    mclog::tagInfo(TAG, "on open");

    auto& tv = TvRemoteService::instance();
    tv.loadConfig();

    _overlay               = Overlay::None;
    _tab                   = tv.isPaired() ? Tab::Remote : Tab::Setup;
    _last_ui_ms            = 0;
    _busy                  = false;
    _pair_in_flight        = false;
    _pending_open_pin      = false;
    _pending_pair_done     = false;
    _pending_pair_fail     = false;
    _pending_pin_retry     = false;
    _setup_list_dirty      = false;
    _apps_page             = 0;
    _shown_apps_ver        = 0;
    _ip_draft.clear();
    _pin_draft.clear();
    _wiz_target_ip.clear();
    _wiz_target_name.clear();
    _wiz_pair_msg.clear();
    _wiz_pair_failed       = false;
    _del_confirm_until_ms  = 0;
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        _discovered.clear();
        _feedback_msg = tv.isPaired() ? "Connecting..." : "Tap + ADD TV or SCAN TV";
        _feedback_err = false;
        _feedback_ms  = 0;
    }

    GetHAL().showRgbColor(0, 0, 0);

    // Quick capacitive head shortcuts when paired on main remote tabs
    _head_pet_conn = GetHAL().onHeadPetGesture.connect([this](HeadPetGesture g) {
        if (_overlay != Overlay::None || !TvRemoteService::instance().isPaired()) return;
        if (g == HeadPetGesture::Press) enqueue_job(JobType::SendKey, "play_pause");
        else if (g == HeadPetGesture::SwipeForward) enqueue_job(JobType::SendKey, "vol_up");
        else if (g == HeadPetGesture::SwipeBackward) enqueue_job(JobType::SendKey, "vol_down");
    });

    {
        LvglLockGuard lock;
        build_ui();
        switch_tab(_tab);
        view::create_home_indicator([&]() { close(); }, THEME_COL, COL_BG);
        view::create_status_bar(THEME_COL, COL_BG);
    }

    start_worker();
    enqueue_job(JobType::ConnectWifi);
    if (tv.isPaired()) {
        enqueue_job(JobType::RefreshStatus);
    }
}

void AppTv::onRunning()
{
    uint32_t now = GetHAL().millis();
    auto& tv     = TvRemoteService::instance();

    // Persist newly auto-learned TV apps safely from internal-SRAM main thread
    tv.flushLearnedApps();

    {
        LvglLockGuard lock;
        view::update_home_indicator();
        view::update_status_bar();

        if (_pending_open_pin.exchange(false)) {
            _pin_draft.clear();
            refresh_pin_display();
            set_overlay(Overlay::WizPin);
        }
        if (_pending_pin_retry.exchange(false)) {
            _pin_draft.clear();
            refresh_pin_display();
        }
        if (_pending_pair_fail.exchange(false)) {
            _wiz_pair_failed = true;
            refresh_pair_wait_display();
            set_overlay(Overlay::WizPairWait);
        }
        if (_pending_pair_done.exchange(false)) {
            rebuild_setup_list();
            refresh_setup_view();
            refresh_done_display();
            set_overlay(Overlay::WizDone);
        }
        if (_setup_list_dirty.exchange(false)) {
            rebuild_setup_list();
            refresh_setup_view();
        }
        if (tv.getAppsVersion() != _shown_apps_ver) {
            rebuild_apps_page();
        }
        if (now - _last_ui_ms >= 150) {
            _last_ui_ms = now;
            refresh_ui(now);
        }
    }

    GetStackChan().update();
}

void AppTv::onClose()
{
    mclog::tagInfo(TAG, "on close");

    if (_head_pet_conn >= 0) {
        GetHAL().onHeadPetGesture.disconnect(_head_pet_conn);
        _head_pet_conn = -1;
    }

    stop_worker();
    TvRemoteService::instance().flushLearnedApps();
    GetHAL().showRgbColor(0, 0, 0);

    LvglLockGuard lock;
    view::destroy_home_indicator();
    view::destroy_status_bar();
    destroy_ui();
}

/* -------------------------------------------------------------------------- */
/*                               Worker Thread                                */
/* -------------------------------------------------------------------------- */

void AppTv::start_worker()
{
    if (_worker_running.load()) return;
    {
        std::lock_guard<std::mutex> lk(_job_mtx);
        _jobs.clear();
    }
    _worker_running = true;
    _worker_exited  = false;

    // 12 KB PSRAM stack (all NVS writes marshal through SafeNvs internal-SRAM worker)
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(worker_task_entry, "tv_ui_wrk", 12288, this, 4, nullptr, 0,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(worker_task_entry, "tv_ui_wrk", 6144, this, 4, nullptr, 0);
    }
    if (ok != pdPASS) {
        mclog::tagError(TAG, "Failed to create tv_ui_wrk task");
        set_feedback("Out of RAM (worker failed)", true);
        _worker_running = false;
        _worker_exited  = true;
    }
}

void AppTv::stop_worker()
{
    _worker_running = false;
    {
        std::lock_guard<std::mutex> lk(_job_mtx);
        _jobs.clear();
    }
    TvRemoteService::instance().requestDisconnect();
    for (int i = 0; i < 120 && !_worker_exited.load(); ++i) {
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(25)));
    }
    TvRemoteService::instance().cancelPairing();
    TvRemoteService::instance().disconnect();
}

void AppTv::enqueue_job(JobType type, const std::string& arg)
{
    std::lock_guard<std::mutex> lk(_job_mtx);
    if (_jobs.size() >= 6) {
        if (type == JobType::SendKey) _jobs.pop_front();
        else return;
    }
    _jobs.push_back({type, arg});
}

void AppTv::worker_task_entry(void* arg)
{
    static_cast<AppTv*>(arg)->worker_task_loop();
    vTaskDelete(nullptr);
}

void AppTv::worker_task_loop()
{
    while (_worker_running.load()) {
        Job job;
        bool has_job = false;
        {
            std::lock_guard<std::mutex> lk(_job_mtx);
            if (!_jobs.empty()) {
                job = std::move(_jobs.front());
                _jobs.pop_front();
                has_job = true;
            }
        }
        if (!has_job) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(25)));
            continue;
        }
        _busy.store(true);
        process_job(job);
        _busy.store(false);
    }
    _worker_exited = true;
}

void AppTv::set_feedback(const std::string& msg, bool is_err)
{
    std::lock_guard<std::mutex> lk(_ui_mtx);
    _feedback_msg = msg;
    _feedback_err = is_err;
    _feedback_ms  = GetHAL().millis();
}

void AppTv::process_job(const Job& job)
{
    auto& tv = TvRemoteService::instance();
    std::string msg;

    switch (job.type) {
        case JobType::ConnectWifi: {
            if (!WifiManager::GetInstance().IsConnected()) {
                set_feedback("Connecting Wi-Fi...");
                GetHAL().startNetwork([this](std::string_view st) {
                    set_feedback(std::string(st.data(), st.size()));
                });
            }
            if (WifiManager::GetInstance().IsConnected()) {
                set_feedback(tv.isPaired() ? ("Wi-Fi OK | " + tv.getTvIp()) : "Wi-Fi OK | Tap SCAN TV");
            } else {
                set_feedback("Wi-Fi not connected (configure in SETUP)", true);
            }
            return;
        }

        case JobType::RefreshStatus: {
            bool ok = tv.refreshStatus(msg);
            set_feedback(msg, !ok);
            return;
        }

        case JobType::SendKey: {
            if (!tv.isPaired()) {
                set_feedback("Pair this TV first in SETUP tab", true);
                return;
            }
            bool ok = tv.sendKeyByName(job.arg, 1, msg);
            set_feedback(msg, !ok);
            return;
        }

        case JobType::LaunchApp: {
            if (!tv.isPaired()) {
                set_feedback("Pair this TV first in SETUP tab", true);
                return;
            }
            set_feedback("Launching " + job.arg + "...");
            bool ok = tv.launchApp(job.arg, msg);
            set_feedback(msg, !ok);
            return;
        }

        case JobType::SyncApps: {
            if (!WifiManager::GetInstance().IsConnected()) {
                set_feedback("Connect Wi-Fi first", true);
                return;
            }
            set_feedback("Syncing TV apps via ADB (approve on TV)...");
            bool ok = tv.syncInstalledApps(msg);
            set_feedback(msg, !ok);
            return;
        }

        case JobType::DiscoverTvs: {
            if (!WifiManager::GetInstance().IsConnected()) {
                set_feedback("Connect Wi-Fi first", true);
                return;
            }
            set_feedback("Scanning Wi-Fi for Android TVs...");
            auto list = tv.discoverTvs(1800);
            {
                std::lock_guard<std::mutex> lk(_ui_mtx);
                _discovered = std::move(list);
            }
            _setup_list_dirty.store(true);
            if (_discovered.empty()) {
                set_feedback("No TV found via mDNS - use + ADD IP", true);
            } else {
                set_feedback("Found " + std::to_string(_discovered.size()) + " TV(s) - tap any to select");
            }
            return;
        }

        case JobType::StartPairing: {
            if (!WifiManager::GetInstance().IsConnected()) {
                _pair_in_flight.store(false);
                {
                    std::lock_guard<std::mutex> lk(_ui_mtx);
                    _wiz_pair_msg = "Wi-Fi is not connected.\nConfigure Wi-Fi in SETUP first.";
                }
                set_feedback("Connect Wi-Fi first", true);
                _pending_pair_fail.store(true);
                return;
            }
            set_feedback("Contacting TV (cert + TLS)...");
            if (tv.startPairing(job.arg, msg)) {
                _pair_in_flight.store(false);
                set_feedback("Enter the 6-char code shown on TV");
                _pending_open_pin.store(true);
            } else {
                _pair_in_flight.store(false);
                {
                    std::lock_guard<std::mutex> lk(_ui_mtx);
                    _wiz_pair_msg = msg + "\nMake sure TV is ON & on same Wi-Fi.";
                }
                set_feedback(msg, true);
                _pending_pair_fail.store(true);
            }
            return;
        }

        case JobType::FinishPairing: {
            set_feedback("Verifying PIN with TV...");
            if (tv.finishPairing(job.arg, msg)) {
                _pair_in_flight.store(false);
                set_feedback("TV Paired!");
                _pending_pair_done.store(true);
                std::string st_msg;
                if (tv.refreshStatus(st_msg)) set_feedback(st_msg);
            } else {
                _pair_in_flight.store(false);
                set_feedback(msg, true);
                if (tv.getStatus().pairing_active) {
                    _pending_pin_retry.store(true);
                } else {
                    {
                        std::lock_guard<std::mutex> lk(_ui_mtx);
                        _wiz_pair_msg = msg + "\nTap RETRY to get a new code.";
                    }
                    _pending_pair_fail.store(true);
                }
            }
            return;
        }

        case JobType::CancelPairing: {
            _pair_in_flight.store(false);
            tv.cancelPairing();
            set_feedback("Pairing cancelled");
            return;
        }

        case JobType::RemoveActiveTv: {
            int idx = tv.getActiveTvIndex();
            if (idx >= 0 && tv.removeTv(idx)) {
                _setup_list_dirty.store(true);
                set_feedback("Removed TV from saved list");
            }
            return;
        }
    }
}

/* -------------------------------------------------------------------------- */
/*                                 LVGL UI                                    */
/* -------------------------------------------------------------------------- */

void AppTv::build_ui()
{
    lv_obj_t* scr = lv_screen_active();
    _root         = lv_obj_create(scr);
    lv_obj_set_size(_root, W, H);
    style_box(_root, COL_BG, 0);

    const int top_y     = view::get_status_bar_top_offset();
    const int bar_y     = top_y + 4;
    const int content_y = top_y + 34;
    const int content_h = 216 - content_y;

    // Top 3-tab selector pills
    static constexpr const char* kTabLabels[3] = {"REMOTE", "APPS", "SETUP"};
    static constexpr int kTabX[3]              = {8, 69, 118};
    static constexpr int kTabW[3]              = {58, 46, 50};

    for (int i = 0; i < 3; ++i) {
        lv_obj_t* b = lv_button_create(_root);
        lv_obj_set_pos(b, kTabX[i], bar_y);
        lv_obj_set_size(b, kTabW[i], 26);
        style_box(b, COL_CARD, 13);
        lv_obj_set_user_data(b, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(
            b,
            [](lv_event_t* e) {
                auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
                auto* tgt  = static_cast<lv_obj_t*>(lv_event_get_target(e));
                int idx    = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(tgt)));
                self->switch_tab(static_cast<Tab>(idx));
            },
            LV_EVENT_CLICKED, this);

        lv_obj_t* l = lv_label_create(b);
        lv_obj_center(l);
        lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_text_font(l, &lv_font_montserrat_12, 0);
        lv_label_set_text(l, kTabLabels[i]);

        _btn_tab[i] = b;
        _lbl_tab[i] = l;
    }

    // Active TV Switcher / Status Pill (tap cycles to next saved TV, or refreshes status if only 1 TV)
    _badge_state = lv_button_create(_root);
    lv_obj_set_pos(_badge_state, 172, bar_y);
    lv_obj_set_size(_badge_state, 140, 26);
    style_box(_badge_state, COL_CARD_HI, 13);
    lv_obj_add_event_cb(
        _badge_state,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            auto& tv   = TvRemoteService::instance();
            auto st    = tv.getStatus();
            if (st.saved_tv_count > 1) {
                self->on_switch_active_tv(1);
            } else if (st.paired) {
                self->enqueue_job(JobType::RefreshStatus);
            }
        },
        LV_EVENT_CLICKED, this);

    _lbl_badge = lv_label_create(_badge_state);
    lv_obj_center(_lbl_badge);
    lv_obj_set_width(_lbl_badge, 128);
    lv_label_set_long_mode(_lbl_badge, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(_lbl_badge, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(_lbl_badge, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_font(_lbl_badge, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_badge, lv_color_hex(COL_WHITE), 0);
    lv_label_set_text(_lbl_badge, "NO TV");

    build_tab_remote(content_y, content_h);
    build_tab_apps(content_y, content_h);
    build_tab_setup(content_y, content_h);

    // Bottom status / live telemetry strip
    _lbl_footer = lv_label_create(_root);
    lv_obj_set_pos(_lbl_footer, 8, 219);
    lv_obj_set_width(_lbl_footer, 304);
    lv_label_set_long_mode(_lbl_footer, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(_lbl_footer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(_lbl_footer, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_footer, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(_lbl_footer, "Ready");

    build_overlay_ip(top_y);
    build_overlay_pair_wait(top_y);
    build_overlay_pin(top_y);
    build_overlay_done(top_y);
}

void AppTv::build_tab_remote(int content_y, int content_h)
{
    _tab_remote = lv_obj_create(_root);
    lv_obj_set_pos(_tab_remote, 0, content_y);
    lv_obj_set_size(_tab_remote, W, content_h);
    style_box(_tab_remote, COL_BG, 0);

    auto on_key = [](lv_event_t* e) {
        auto* self      = static_cast<AppTv*>(lv_event_get_user_data(e));
        auto* tgt       = static_cast<lv_obj_t*>(lv_event_get_target(e));
        const char* act = static_cast<const char*>(lv_obj_get_user_data(tgt));
        if (act) self->enqueue_job(JobType::SendKey, act);
    };

    const bool roomy = (content_h >= 165);
    const int gap    = roomy ? 5 : 4;

    // Left Column: D-Pad (3 rows) + BACK / HOME row
    const int d_h  = roomy ? 42 : 34;
    const int bh_h = roomy ? 34 : 28;
    const int d_w  = 51;
    const int lx   = 8;

    make_key_btn(_tab_remote, lx + (d_w + 4), 0, d_w, d_h, "^", "up", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_16,
                 on_key, this);
    make_key_btn(_tab_remote, lx, d_h + gap, d_w, d_h, "<", "left", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_16,
                 on_key, this);
    make_key_btn(_tab_remote, lx + (d_w + 4), d_h + gap, d_w, d_h, "OK", "ok", COL_BLUE, COL_WHITE,
                 &lv_font_montserrat_14, on_key, this);
    make_key_btn(_tab_remote, lx + 2 * (d_w + 4), d_h + gap, d_w, d_h, ">", "right", COL_CARD_HI, COL_WHITE,
                 &lv_font_montserrat_16, on_key, this);
    make_key_btn(_tab_remote, lx + (d_w + 4), 2 * (d_h + gap), d_w, d_h, "v", "down", COL_CARD_HI, COL_WHITE,
                 &lv_font_montserrat_16, on_key, this);

    const int bh_y = 3 * d_h + 3 * gap;
    make_key_btn(_tab_remote, lx, bh_y, 79, bh_h, "BACK", "back", COL_CARD, COL_TEXT, &lv_font_montserrat_12, on_key,
                 this);
    make_key_btn(_tab_remote, lx + 83, bh_y, 79, bh_h, "HOME", "home", COL_CARD, COL_TEXT, &lv_font_montserrat_12,
                 on_key, this);

    // Right Column: Power / Mute, Vol- / Vol+, Play/Pause, Prev / Menu / Next
    const int rx    = 178;
    const int rw    = 134;
    const int row_h = (content_h - 3 * gap) / 4;
    const int half  = (rw - 4) / 2;
    const int tri   = (rw - 8) / 3;

    make_key_btn(_tab_remote, rx, 0, half, row_h, "PWR", "power", COL_RED, COL_WHITE, &lv_font_montserrat_12, on_key,
                 this);
    make_key_btn(_tab_remote, rx + half + 4, 0, half, row_h, "MUTE", "mute", COL_CARD_HI, COL_AMBER,
                 &lv_font_montserrat_12, on_key, this);

    const int r1 = row_h + gap;
    make_key_btn(_tab_remote, rx, r1, half, row_h, "VOL -", "vol_down", COL_CARD_HI, COL_WHITE,
                 &lv_font_montserrat_12, on_key, this);
    make_key_btn(_tab_remote, rx + half + 4, r1, half, row_h, "VOL +", "vol_up", COL_TEAL_DK, COL_WHITE,
                 &lv_font_montserrat_12, on_key, this);

    const int r2 = 2 * (row_h + gap);
    make_key_btn(_tab_remote, rx, r2, rw, row_h, "PLAY / PAUSE", "play_pause", COL_BLUE, COL_WHITE,
                 &lv_font_montserrat_12, on_key, this);

    const int r3 = 3 * (row_h + gap);
    make_key_btn(_tab_remote, rx, r3, tri, row_h, "<<", "prev", COL_CARD, COL_TEXT, &lv_font_montserrat_12, on_key,
                 this);
    make_key_btn(_tab_remote, rx + tri + 4, r3, tri, row_h, "MENU", "menu", COL_CARD, COL_TEXT,
                 &lv_font_montserrat_12, on_key, this);
    make_key_btn(_tab_remote, rx + 2 * (tri + 4), r3, tri, row_h, ">>", "next", COL_CARD, COL_TEXT,
                 &lv_font_montserrat_12, on_key, this);
}

void AppTv::build_tab_apps(int content_y, int content_h)
{
    _tab_apps = lv_obj_create(_root);
    lv_obj_set_pos(_tab_apps, 0, content_y);
    lv_obj_set_size(_tab_apps, W, content_h);
    style_box(_tab_apps, COL_BG, 0);

    // Top micro-bar: SYNC (ADB real TV apps) + 1-tap "+ PIN" for live TV app + Page < 1/N >
    lv_obj_t* b_sync = make_btn(_tab_apps, 8, 0, 54, 24, "SYNC", COL_BLUE, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_sync,
        [](lv_event_t* e) {
            auto* self       = static_cast<AppTv*>(lv_event_get_user_data(e));
            self->_apps_page = 0;
            self->enqueue_job(JobType::SyncApps);
        },
        LV_EVENT_CLICKED, this);

    _btn_pin_app = lv_button_create(_tab_apps);
    lv_obj_set_pos(_btn_pin_app, 66, 0);
    lv_obj_set_size(_btn_pin_app, 130, 24);
    style_box(_btn_pin_app, COL_CARD_HI, 8);
    lv_obj_add_event_cb(
        _btn_pin_app,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            std::string msg;
            bool ok = TvRemoteService::instance().pinCurrentApp(msg);
            self->set_feedback(msg, !ok);
            if (ok) {
                self->_apps_page = 0;
                self->rebuild_apps_page();
            }
        },
        LV_EVENT_CLICKED, this);

    _lbl_pin_app = lv_label_create(_btn_pin_app);
    lv_obj_center(_lbl_pin_app);
    lv_obj_set_width(_lbl_pin_app, 122);
    lv_label_set_long_mode(_lbl_pin_app, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_align(_lbl_pin_app, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_remove_flag(_lbl_pin_app, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_text_font(_lbl_pin_app, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_pin_app, lv_color_hex(COL_TEAL), 0);
    lv_label_set_text(_lbl_pin_app, "PIN CURRENT");

    lv_obj_t* b_prev = make_btn(_tab_apps, 202, 0, 32, 24, "<", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_prev,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            if (self->_apps_page > 0) {
                --self->_apps_page;
                self->rebuild_apps_page();
            }
        },
        LV_EVENT_CLICKED, this);

    _lbl_apps_pg = lv_label_create(_tab_apps);
    lv_obj_set_pos(_lbl_apps_pg, 236, 5);
    lv_obj_set_width(_lbl_apps_pg, 40);
    lv_obj_set_style_text_align(_lbl_apps_pg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(_lbl_apps_pg, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_apps_pg, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(_lbl_apps_pg, "1/1");

    lv_obj_t* b_next = make_btn(_tab_apps, 280, 0, 32, 24, ">", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_next,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            int pages  = std::max(1, static_cast<int>((self->_apps_cache.size() + APPS_PER_PAGE - 1) / APPS_PER_PAGE));
            if (self->_apps_page + 1 < pages) {
                ++self->_apps_page;
                self->rebuild_apps_page();
            }
        },
        LV_EVENT_CLICKED, this);

    _apps_grid_h = std::max(90, content_h - 28);
    _apps_grid   = lv_obj_create(_tab_apps);
    lv_obj_set_pos(_apps_grid, 0, 28);
    lv_obj_set_size(_apps_grid, W, _apps_grid_h);
    style_box(_apps_grid, COL_BG, 0);

    rebuild_apps_page();
}

void AppTv::build_tab_setup(int content_y, int content_h)
{
    _tab_setup = lv_obj_create(_root);
    lv_obj_set_pos(_tab_setup, 0, content_y);
    lv_obj_set_size(_tab_setup, W, content_h);
    style_box(_tab_setup, COL_BG, 0);

    // Top multi-TV selector card: [<] [>] | TV Name + IP/Paired | [DEL]
    lv_obj_t* card = lv_obj_create(_tab_setup);
    lv_obj_set_pos(card, 8, 0);
    lv_obj_set_size(card, 304, 44);
    style_box(card, COL_CARD, 10);

    _btn_tv_prev = make_btn(card, 4, 8, 26, 28, "<", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        _btn_tv_prev,
        [](lv_event_t* e) { static_cast<AppTv*>(lv_event_get_user_data(e))->on_switch_active_tv(-1); },
        LV_EVENT_CLICKED, this);

    _btn_tv_next = make_btn(card, 33, 8, 26, 28, ">", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        _btn_tv_next,
        [](lv_event_t* e) { static_cast<AppTv*>(lv_event_get_user_data(e))->on_switch_active_tv(1); },
        LV_EVENT_CLICKED, this);

    _lbl_tv_hdr = lv_label_create(card);
    lv_obj_set_pos(_lbl_tv_hdr, 65, 5);
    lv_obj_set_width(_lbl_tv_hdr, 174);
    lv_label_set_long_mode(_lbl_tv_hdr, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(_lbl_tv_hdr, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_tv_hdr, lv_color_hex(COL_WHITE), 0);
    lv_label_set_text(_lbl_tv_hdr, "No TV saved");

    _lbl_tv_sub = lv_label_create(card);
    lv_obj_set_pos(_lbl_tv_sub, 65, 24);
    lv_obj_set_width(_lbl_tv_sub, 174);
    lv_label_set_long_mode(_lbl_tv_sub, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(_lbl_tv_sub, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_tv_sub, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(_lbl_tv_sub, "Tap + ADD TV or SCAN TV");

    _btn_del_tv = make_btn(card, 242, 4, 58, 36, "DEL", COL_CARD_HI, COL_RED, &lv_font_montserrat_12);
    _lbl_del_tv = lv_obj_get_child(_btn_del_tv, 0);
    lv_obj_add_event_cb(
        _btn_del_tv,
        [](lv_event_t* e) {
            auto* self   = static_cast<AppTv*>(lv_event_get_user_data(e));
            uint32_t now = GetHAL().millis();
            if (self->_del_confirm_until_ms == 0 || static_cast<int32_t>(now - self->_del_confirm_until_ms) >= 0) {
                self->_del_confirm_until_ms = now + 5000;
                self->set_feedback("Tap SURE? again to delete TV", true);
                self->refresh_setup_view();
                return;
            }
            self->_del_confirm_until_ms = 0;
            auto& tv = TvRemoteService::instance();
            int idx  = tv.getActiveTvIndex();
            if (idx >= 0 && tv.removeTv(idx)) {
                {
                    std::lock_guard<std::mutex> lk(self->_ui_mtx);
                    self->_discovered.clear();
                }
                self->set_feedback("Removed TV from saved list");
                self->refresh_setup_view();
                self->rebuild_setup_list();
            } else {
                self->set_feedback("No TV selected to remove", true);
                self->refresh_setup_view();
            }
        },
        LV_EVENT_CLICKED, this);

    // Action row: + ADD TV (guided wizard) | SCAN TV | PAIR TV
    const int act_y  = 49;
    lv_obj_t* b_ip   = make_btn(_tab_setup, 8, act_y, 98, 32, "+ ADD TV", COL_GREEN, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_ip,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            std::string wf_ip = WifiManager::GetInstance().GetIpAddress();
            auto last_dot     = wf_ip.rfind('.');
            self->_ip_draft   = (last_dot != std::string::npos) ? wf_ip.substr(0, last_dot + 1) : "";
            self->refresh_ip_display();
            self->set_overlay(Overlay::WizIp);
            self->set_feedback("Step 1/3: Enter your TV's IP address");
        },
        LV_EVENT_CLICKED, this);

    lv_obj_t* b_scan = make_btn(_tab_setup, 111, act_y, 98, 32, "SCAN TV", COL_TEAL_DK, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_scan,
        [](lv_event_t* e) {
            static_cast<AppTv*>(lv_event_get_user_data(e))->enqueue_job(JobType::DiscoverTvs);
        },
        LV_EVENT_CLICKED, this);

    lv_obj_t* b_pair = make_btn(_tab_setup, 214, act_y, 98, 32, "PAIR TV", COL_BLUE, COL_WHITE, &lv_font_montserrat_12);
    _lbl_pair_btn    = lv_obj_get_child(b_pair, 0);
    lv_obj_add_event_cb(
        b_pair,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            auto st    = TvRemoteService::instance().getStatus();
            if (st.tv_ip.empty()) {
                self->set_feedback("Tap + ADD TV or SCAN TV first", true);
                return;
            }
            self->begin_guided_pairing(st.tv_ip, st.tv_name);
        },
        LV_EVENT_CLICKED, this);

    // Lower area: discovered TVs (after scan) or quick 1-tap Saved TVs list
    const int list_y = 86;
    const int list_h = std::max(54, content_h - list_y);
    _setup_list      = lv_obj_create(_tab_setup);
    lv_obj_set_pos(_setup_list, 8, list_y);
    lv_obj_set_size(_setup_list, 304, list_h);
    style_box(_setup_list, COL_CARD, 10);

    rebuild_setup_list();
}

void AppTv::build_overlay_ip(int top_y)
{
    const int oy = top_y + 2;
    const int oh = 216 - oy;

    _ov_ip = lv_obj_create(_root);
    lv_obj_set_pos(_ov_ip, 0, oy);
    lv_obj_set_size(_ov_ip, W, oh);
    style_box(_ov_ip, COL_BG, 0);

    lv_obj_t* hdr = lv_label_create(_ov_ip);
    lv_obj_set_pos(hdr, 8, 0);
    lv_obj_set_width(hdr, 304);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(COL_TEAL), 0);
    lv_label_set_text(hdr, "STEP 1/3  ENTER TV IP ADDRESS");

    lv_obj_t* b_cancel = make_btn(_ov_ip, 8, 17, 68, 26, "< BACK", COL_CARD_HI, COL_TEXT, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_cancel,
        [](lv_event_t* e) { static_cast<AppTv*>(lv_event_get_user_data(e))->set_overlay(Overlay::None); },
        LV_EVENT_CLICKED, this);

    lv_obj_t* box = lv_obj_create(_ov_ip);
    lv_obj_set_pos(box, 80, 17);
    lv_obj_set_size(box, 232, 26);
    style_box(box, COL_CARD, 8);

    _lbl_ip_val = lv_label_create(box);
    lv_obj_center(_lbl_ip_val);
    lv_obj_set_style_text_font(_lbl_ip_val, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(_lbl_ip_val, lv_color_hex(COL_TEAL), 0);
    lv_label_set_text(_lbl_ip_val, "");

    auto on_k = [](lv_event_t* e) {
        auto* self    = static_cast<AppTv*>(lv_event_get_user_data(e));
        auto* tgt     = static_cast<lv_obj_t*>(lv_event_get_target(e));
        const char* k = static_cast<const char*>(lv_obj_get_user_data(tgt));
        if (k) self->on_ip_key(k);
    };

    const int ky0   = 47;
    const int gap   = 4;
    const int row_h = (oh - ky0 - 4 - 3 * gap) / 4;
    const int col_w = 73;

    static constexpr const char* kRows[3][4] = {
        {"1", "2", "3", "DEL"},
        {"4", "5", "6", "CLR"},
        {"7", "8", "9", "."},
    };
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            uint32_t bg = (c == 3 && r < 2) ? COL_CARD : COL_CARD_HI;
            uint32_t fg = (c == 3 && r < 2) ? COL_AMBER : COL_WHITE;
            make_key_btn(_ov_ip, 8 + c * (col_w + gap), ky0 + r * (row_h + gap), col_w, row_h, kRows[r][c], kRows[r][c],
                         bg, fg, &lv_font_montserrat_16, on_k, this);
        }
    }
    const int r3y  = ky0 + 3 * (row_h + gap);
    const int wide = col_w * 2 + gap;
    make_key_btn(_ov_ip, 8, r3y, wide, row_h, "0", "0", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_16, on_k, this);
    _btn_ip_next = make_key_btn(_ov_ip, 8 + wide + gap, r3y, wide, row_h, "NEXT >", "OK", COL_CARD, COL_DIM,
                                &lv_font_montserrat_14, on_k, this);

    lv_obj_add_flag(_ov_ip, LV_OBJ_FLAG_HIDDEN);
}

void AppTv::build_overlay_pair_wait(int top_y)
{
    const int oy = top_y + 2;
    const int oh = 216 - oy;

    _ov_pair_wait = lv_obj_create(_root);
    lv_obj_set_pos(_ov_pair_wait, 0, oy);
    lv_obj_set_size(_ov_pair_wait, W, oh);
    style_box(_ov_pair_wait, COL_BG, 0);

    lv_obj_t* hdr = lv_label_create(_ov_pair_wait);
    lv_obj_set_pos(hdr, 8, 2);
    lv_obj_set_width(hdr, 304);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(COL_TEAL), 0);
    lv_label_set_text(hdr, "STEP 2/3  PAIR WITH TV");

    lv_obj_t* card = lv_obj_create(_ov_pair_wait);
    lv_obj_set_pos(card, 8, 22);
    lv_obj_set_size(card, 304, oh - 66);
    style_box(card, COL_CARD, 12);

    _lbl_pw_title = lv_label_create(card);
    lv_obj_set_pos(_lbl_pw_title, 10, 12);
    lv_obj_set_width(_lbl_pw_title, 284);
    lv_obj_set_style_text_align(_lbl_pw_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(_lbl_pw_title, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(_lbl_pw_title, lv_color_hex(COL_WHITE), 0);
    lv_label_set_text(_lbl_pw_title, "Connecting...");

    _lbl_pw_msg = lv_label_create(card);
    lv_obj_set_pos(_lbl_pw_msg, 10, 42);
    lv_obj_set_width(_lbl_pw_msg, 284);
    lv_label_set_long_mode(_lbl_pw_msg, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(_lbl_pw_msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(_lbl_pw_msg, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_pw_msg, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(_lbl_pw_msg, "Check your TV screen for the 6-char code...");

    const int by = oh - 38;
    lv_obj_t* b_cancel = make_btn(_ov_pair_wait, 8, by, 96, 32, "CANCEL", COL_CARD_HI, COL_RED, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_cancel,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            self->set_overlay(Overlay::None);
            self->enqueue_job(JobType::CancelPairing);
        },
        LV_EVENT_CLICKED, this);

    _btn_pw_edit = make_btn(_ov_pair_wait, 112, by, 96, 32, "< EDIT IP", COL_CARD_HI, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        _btn_pw_edit,
        [](lv_event_t* e) {
            auto* self     = static_cast<AppTv*>(lv_event_get_user_data(e));
            self->_ip_draft = self->_wiz_target_ip;
            self->refresh_ip_display();
            self->set_overlay(Overlay::WizIp);
        },
        LV_EVENT_CLICKED, this);

    _btn_pw_retry = make_btn(_ov_pair_wait, 216, by, 96, 32, "RETRY", COL_BLUE, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        _btn_pw_retry,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            self->begin_guided_pairing(self->_wiz_target_ip, self->_wiz_target_name);
        },
        LV_EVENT_CLICKED, this);

    lv_obj_add_flag(_ov_pair_wait, LV_OBJ_FLAG_HIDDEN);
}

void AppTv::build_overlay_pin(int top_y)
{
    const int oy = top_y + 2;
    const int oh = 216 - oy;

    _ov_pin = lv_obj_create(_root);
    lv_obj_set_pos(_ov_pin, 0, oy);
    lv_obj_set_size(_ov_pin, W, oh);
    style_box(_ov_pin, COL_BG, 0);

    lv_obj_t* hdr = lv_label_create(_ov_pin);
    lv_obj_set_pos(hdr, 8, 0);
    lv_obj_set_width(hdr, 304);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(COL_TEAL), 0);
    lv_label_set_text(hdr, "STEP 2/3  TYPE 6-CHAR CODE FROM TV");

    lv_obj_t* b_cancel = make_btn(_ov_pin, 8, 17, 72, 26, "CANCEL", COL_RED, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        b_cancel,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            self->set_overlay(Overlay::None);
            self->enqueue_job(JobType::CancelPairing);
        },
        LV_EVENT_CLICKED, this);

    lv_obj_t* box = lv_obj_create(_ov_pin);
    lv_obj_set_pos(box, 84, 17);
    lv_obj_set_size(box, 152, 26);
    style_box(box, COL_CARD, 8);

    _lbl_pin_val = lv_label_create(box);
    lv_obj_center(_lbl_pin_val);
    lv_obj_set_style_text_font(_lbl_pin_val, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(_lbl_pin_val, lv_color_hex(COL_AMBER), 0);
    lv_label_set_text(_lbl_pin_val, "PIN: ______");

    _btn_pin_ok = make_btn(_ov_pin, 240, 17, 72, 26, "PAIR", COL_GREEN, COL_WHITE, &lv_font_montserrat_12);
    lv_obj_add_event_cb(
        _btn_pin_ok,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            if (self->_pair_in_flight.load()) return;
            if (self->_pin_draft.size() != 6) {
                self->set_feedback("Enter all 6 hex characters", true);
                return;
            }
            self->_pair_in_flight.store(true);
            self->enqueue_job(JobType::FinishPairing, self->_pin_draft);
        },
        LV_EVENT_CLICKED, this);

    auto on_k = [](lv_event_t* e) {
        auto* self    = static_cast<AppTv*>(lv_event_get_user_data(e));
        auto* tgt     = static_cast<lv_obj_t*>(lv_event_get_target(e));
        const char* k = static_cast<const char*>(lv_obj_get_user_data(tgt));
        if (k) self->on_pin_key(k);
    };

    static constexpr const char* kHexKeys[3][6] = {
        {"0", "1", "2", "3", "4", "5"},
        {"6", "7", "8", "9", "A", "B"},
        {"C", "D", "E", "F", "DEL", "CLR"},
    };

    const int ky0   = 47;
    const int gap   = 4;
    const int col_w = 47;
    const int row_h = (oh - ky0 - 4 - 2 * gap) / 3;

    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 6; ++c) {
            const bool is_ctrl = (r == 2 && c >= 4);
            const bool is_hex  = (r == 1 && c >= 4) || (r == 2 && c < 4);
            uint32_t bg        = is_ctrl ? COL_CARD : (is_hex ? COL_TEAL_DK : COL_CARD_HI);
            uint32_t fg        = is_ctrl ? COL_AMBER : COL_WHITE;
            const lv_font_t* f = is_ctrl ? &lv_font_montserrat_12 : &lv_font_montserrat_16;
            make_key_btn(_ov_pin, 9 + c * (col_w + gap), ky0 + r * (row_h + gap), col_w, row_h, kHexKeys[r][c],
                         kHexKeys[r][c], bg, fg, f, on_k, this);
        }
    }

    lv_obj_add_flag(_ov_pin, LV_OBJ_FLAG_HIDDEN);
}

void AppTv::build_overlay_done(int top_y)
{
    const int oy = top_y + 2;
    const int oh = 216 - oy;

    _ov_done = lv_obj_create(_root);
    lv_obj_set_pos(_ov_done, 0, oy);
    lv_obj_set_size(_ov_done, W, oh);
    style_box(_ov_done, COL_BG, 0);

    lv_obj_t* hdr = lv_label_create(_ov_done);
    lv_obj_set_pos(hdr, 8, 2);
    lv_obj_set_width(hdr, 304);
    lv_obj_set_style_text_font(hdr, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hdr, lv_color_hex(COL_GREEN), 0);
    lv_label_set_text(hdr, "STEP 3/3  TV PAIRED & READY!");

    lv_obj_t* card = lv_obj_create(_ov_done);
    lv_obj_set_pos(card, 8, 22);
    lv_obj_set_size(card, 304, 46);
    style_box(card, COL_CARD, 10);

    _lbl_done_sub = lv_label_create(card);
    lv_obj_center(_lbl_done_sub);
    lv_obj_set_width(_lbl_done_sub, 288);
    lv_obj_set_style_text_align(_lbl_done_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(_lbl_done_sub, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(_lbl_done_sub, lv_color_hex(COL_WHITE), 0);
    lv_label_set_text(_lbl_done_sub, "TV Paired!");

    lv_obj_t* lbl_rn = lv_label_create(_ov_done);
    lv_obj_set_pos(lbl_rn, 8, 74);
    lv_obj_set_width(lbl_rn, 304);
    lv_obj_set_style_text_font(lbl_rn, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(lbl_rn, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(lbl_rn, "Optional: tap a room name:");

    const int cw = 72;
    for (int i = 0; i < 4; ++i) {
        _btn_name[i] = make_btn(_ov_done, 8 + i * (cw + 5), 94, cw, 30, kRoomPresets[i], COL_CARD_HI, COL_WHITE,
                                &lv_font_montserrat_12);
        lv_obj_set_user_data(_btn_name[i], reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_obj_add_event_cb(
            _btn_name[i],
            [](lv_event_t* e) {
                auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
                auto* tgt  = static_cast<lv_obj_t*>(lv_event_get_target(e));
                int idx    = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(tgt)));
                if (idx >= 0 && idx < 4) {
                    TvRemoteService::instance().renameActiveTv(kRoomPresets[idx]);
                    self->refresh_done_display();
                    self->refresh_setup_view();
                    self->rebuild_setup_list();
                }
            },
            LV_EVENT_CLICKED, this);
    }

    lv_obj_t* b_open = make_btn(_ov_done, 8, oh - 40, 304, 34, "OPEN REMOTE", COL_GREEN, COL_WHITE,
                                &lv_font_montserrat_14);
    lv_obj_add_event_cb(
        b_open,
        [](lv_event_t* e) {
            auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
            self->set_overlay(Overlay::None);
            self->switch_tab(Tab::Remote);
        },
        LV_EVENT_CLICKED, this);

    lv_obj_add_flag(_ov_done, LV_OBJ_FLAG_HIDDEN);
}

void AppTv::destroy_ui()
{
    if (_root) {
        lv_obj_delete(_root);
        _root = nullptr;
    }
    for (int i = 0; i < 3; ++i) {
        _btn_tab[i] = nullptr;
        _lbl_tab[i] = nullptr;
    }
    _badge_state = _lbl_badge = _lbl_footer = nullptr;
    _tab_remote = _tab_apps = _tab_setup = nullptr;
    _btn_pin_app = _lbl_pin_app = _lbl_apps_pg = _apps_grid = nullptr;
    _lbl_tv_hdr = _lbl_tv_sub = _btn_tv_prev = _btn_tv_next = _btn_del_tv = _lbl_del_tv = _lbl_pair_btn =
        _setup_list = nullptr;
    _ov_ip = _lbl_ip_val = _btn_ip_next = nullptr;
    _ov_pair_wait = _lbl_pw_title = _lbl_pw_msg = _btn_pw_retry = _btn_pw_edit = nullptr;
    _ov_pin = _lbl_pin_val = _btn_pin_ok = nullptr;
    _ov_done = _lbl_done_sub = nullptr;
    for (int i = 0; i < 4; ++i) _btn_name[i] = nullptr;
}

/* -------------------------------------------------------------------------- */
/*                               UI Updates                                   */
/* -------------------------------------------------------------------------- */

void AppTv::switch_tab(Tab tab)
{
    _tab = tab;
    if (_tab_remote) {
        if (tab == Tab::Remote) lv_obj_remove_flag(_tab_remote, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(_tab_remote, LV_OBJ_FLAG_HIDDEN);
    }
    if (_tab_apps) {
        if (tab == Tab::Apps) lv_obj_remove_flag(_tab_apps, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(_tab_apps, LV_OBJ_FLAG_HIDDEN);
    }
    if (_tab_setup) {
        if (tab == Tab::Setup) lv_obj_remove_flag(_tab_setup, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(_tab_setup, LV_OBJ_FLAG_HIDDEN);
    }
    refresh_tab_bar();
    if (tab == Tab::Apps) rebuild_apps_page();
    if (tab == Tab::Setup) {
        refresh_setup_view();
        rebuild_setup_list();
    }
}

void AppTv::set_overlay(Overlay ov)
{
    _overlay = ov;
    auto toggle = [](lv_obj_t* obj, bool show) {
        if (!obj) return;
        if (show) lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    };
    toggle(_ov_ip, ov == Overlay::WizIp);
    toggle(_ov_pair_wait, ov == Overlay::WizPairWait);
    toggle(_ov_pin, ov == Overlay::WizPin);
    toggle(_ov_done, ov == Overlay::WizDone);
}

void AppTv::begin_guided_pairing(const std::string& ip, const std::string& label)
{
    if (ip.empty() || _pair_in_flight.load()) return;
    _pair_in_flight.store(true);
    _wiz_target_ip   = ip;
    _wiz_target_name = label.empty() ? ip : label;
    _wiz_pair_failed = false;
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        _wiz_pair_msg = "Contacting " + ip + "...\nLook at your TV screen for a 6-char code.";
    }
    refresh_pair_wait_display();
    set_overlay(Overlay::WizPairWait);
    enqueue_job(JobType::StartPairing, ip);
}

void AppTv::refresh_tab_bar()
{
    for (int i = 0; i < 3; ++i) {
        bool active = (static_cast<int>(_tab) == i);
        set_btn_colors(_btn_tab[i], _lbl_tab[i], active ? THEME_COL : COL_CARD, active ? COL_WHITE : COL_DIM);
    }
}

void AppTv::on_switch_active_tv(int delta)
{
    _del_confirm_until_ms = 0;
    auto& tv = TvRemoteService::instance();
    auto list = tv.getSavedTvs();
    if (list.size() <= 1) return;

    int cur  = tv.getActiveTvIndex();
    int n    = static_cast<int>(list.size());
    int next = (cur + delta + n) % n;
    if (!tv.selectTv(next)) return;

    set_feedback("Active TV: " + list[next].name + (list[next].paired ? "" : " (tap PAIR TV)"));
    refresh_setup_view();
    rebuild_setup_list();
    if (list[next].paired) {
        enqueue_job(JobType::RefreshStatus);
    }
}

void AppTv::rebuild_apps_page()
{
    if (!_apps_grid) return;
    auto& tv        = TvRemoteService::instance();
    _apps_cache     = tv.getAppCatalog();
    _shown_apps_ver = tv.getAppsVersion();

    const int total = static_cast<int>(_apps_cache.size());
    const int pages = std::max(1, (total + APPS_PER_PAGE - 1) / APPS_PER_PAGE);
    if (_apps_page >= pages) _apps_page = pages - 1;
    if (_apps_page < 0) _apps_page = 0;

    if (_lbl_apps_pg) {
        char pbuf[24];
        std::snprintf(pbuf, sizeof(pbuf), "%d/%d", _apps_page + 1, pages);
        lv_label_set_text(_lbl_apps_pg, pbuf);
    }

    lv_obj_clean(_apps_grid);

    const int col_w = 98;
    const int gap_x = 5;
    const int gap_y = 6;
    const int row_h = (_apps_grid_h - gap_y) / 2;
    const int start = _apps_page * APPS_PER_PAGE;

    for (int slot = 0; slot < APPS_PER_PAGE && (start + slot) < total; ++slot) {
        const int idx  = start + slot;
        const auto& ae = _apps_cache[idx];
        const int col  = slot % 3;
        const int row  = slot / 3;

        std::string txt = short_label(ae.label, 12);
        lv_obj_t* b = make_btn(_apps_grid, 8 + col * (col_w + gap_x), row * (row_h + gap_y), col_w, row_h, txt.c_str(),
                               ae.color, COL_WHITE, &lv_font_montserrat_12);
        // Subtle crisp outline marks apps actually seen/pinned on the user's TV vs built-in defaults
        if (ae.installed) {
            lv_obj_set_style_border_width(b, 2, 0);
            lv_obj_set_style_border_color(b, lv_color_hex(ae.pinned ? COL_AMBER : COL_TEAL), 0);
        }
        lv_obj_set_user_data(b, reinterpret_cast<void*>(static_cast<intptr_t>(idx)));
        lv_obj_add_event_cb(
            b,
            [](lv_event_t* e) {
                auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
                auto* tgt  = static_cast<lv_obj_t*>(lv_event_get_target(e));
                int i      = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(tgt)));
                if (i < 0 || i >= static_cast<int>(self->_apps_cache.size())) return;
                const auto& entry = self->_apps_cache[i];
                self->enqueue_job(JobType::LaunchApp, !entry.link.empty() ? entry.link : entry.label);
            },
            LV_EVENT_CLICKED, this);
    }
}

void AppTv::refresh_apps_header(const TvRemoteService::Status& st)
{
    if (!_btn_pin_app || !_lbl_pin_app) return;
    if (!st.current_app.empty()) {
        std::string friendly = TvRemoteService::friendlyAppName(st.current_app);
        if (friendly != "Home") {
            std::string txt = "+ " + short_label(friendly, 12);
            lv_label_set_text(_lbl_pin_app, txt.c_str());
            set_btn_colors(_btn_pin_app, _lbl_pin_app, COL_TEAL_DK, COL_WHITE);
            return;
        }
    }
    lv_label_set_text(_lbl_pin_app, "PIN CURRENT");
    set_btn_colors(_btn_pin_app, _lbl_pin_app, COL_CARD, COL_DIM);
}

void AppTv::refresh_setup_view()
{
    if (!_lbl_tv_hdr || !_lbl_tv_sub) return;
    auto st = TvRemoteService::instance().getStatus();

    if (st.saved_tv_count == 0) {
        lv_label_set_text(_lbl_tv_hdr, "No TV saved");
        lv_label_set_text(_lbl_tv_sub, "Tap SCAN TV or + ADD IP");
        lv_obj_set_style_text_color(_lbl_tv_sub, lv_color_hex(COL_DIM), 0);
    } else {
        char hdr[64];
        std::snprintf(hdr, sizeof(hdr), "[%d/%d] %s", st.active_tv_index + 1, st.saved_tv_count,
                      st.tv_name.empty() ? "Android TV" : st.tv_name.c_str());
        lv_label_set_text(_lbl_tv_hdr, hdr);

        std::string sub = st.tv_ip + (st.paired ? " | Paired" : " | Unpaired");
        lv_label_set_text(_lbl_tv_sub, sub.c_str());
        lv_obj_set_style_text_color(_lbl_tv_sub, lv_color_hex(st.paired ? COL_GREEN : COL_AMBER), 0);
    }

    if (_lbl_pair_btn) {
        lv_label_set_text(_lbl_pair_btn, st.paired ? "RE-PAIR" : "PAIR TV");
    }
    if (_btn_del_tv) {
        if (st.saved_tv_count > 0) {
            lv_obj_remove_flag(_btn_del_tv, LV_OBJ_FLAG_HIDDEN);
            const bool confirming = (_del_confirm_until_ms != 0 &&
                                     static_cast<int32_t>(GetHAL().millis() - _del_confirm_until_ms) < 0);
            if (!confirming) _del_confirm_until_ms = 0;
            set_btn_colors(_btn_del_tv, _lbl_del_tv, confirming ? COL_RED : COL_CARD_HI,
                           confirming ? COL_WHITE : COL_RED);
            if (_lbl_del_tv) lv_label_set_text(_lbl_del_tv, confirming ? "SURE?" : "DEL");
        } else {
            _del_confirm_until_ms = 0;
            lv_obj_add_flag(_btn_del_tv, LV_OBJ_FLAG_HIDDEN);
        }
    }
    const bool multi = (st.saved_tv_count > 1);
    if (_btn_tv_prev) lv_obj_set_style_bg_color(_btn_tv_prev, lv_color_hex(multi ? COL_BLUE : COL_CARD_HI), 0);
    if (_btn_tv_next) lv_obj_set_style_bg_color(_btn_tv_next, lv_color_hex(multi ? COL_BLUE : COL_CARD_HI), 0);
}

void AppTv::rebuild_setup_list()
{
    if (!_setup_list) return;
    lv_obj_clean(_setup_list);

    std::vector<TvRemoteService::DiscoveredTv> disc;
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        disc = _discovered;
    }

    const int list_h = lv_obj_get_height(_setup_list);
    const int max_n  = (list_h >= 82) ? 3 : 2;

    // Mode A: Show freshly scanned TVs from Wi-Fi (tap adds/selects that TV)
    auto saved     = TvRemoteService::instance().getSavedTvs();
    int active_idx = TvRemoteService::instance().getActiveTvIndex();

    if (!disc.empty()) {
        const int count  = std::min<int>(static_cast<int>(disc.size()), max_n);
        const int item_h = std::max(22, (list_h - 6 - (count - 1) * 4) / count);
        for (int i = 0; i < count; ++i) {
            bool is_paired = false;
            for (const auto& sv : saved) {
                if (sv.ip == disc[i].ip && sv.paired) {
                    is_paired = true;
                    break;
                }
            }
            std::string txt = (is_paired ? "OK " : "+ ") + short_label(disc[i].name, 13) + " (" + disc[i].ip + ")";
            lv_obj_t* b     = make_btn(_setup_list, 6, 3 + i * (item_h + 4), 292, item_h, txt.c_str(), COL_CARD_HI,
                                       is_paired ? COL_GREEN : COL_TEAL, &lv_font_montserrat_12);
            lv_obj_set_user_data(b, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
            lv_obj_add_event_cb(
                b,
                [](lv_event_t* e) {
                    auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
                    auto* tgt  = static_cast<lv_obj_t*>(lv_event_get_target(e));
                    int idx    = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(tgt)));
                    TvRemoteService::DiscoveredTv picked;
                    {
                        std::lock_guard<std::mutex> lk(self->_ui_mtx);
                        if (idx < 0 || idx >= static_cast<int>(self->_discovered.size())) return;
                        picked = self->_discovered[idx];
                    }
                    TvRemoteService::instance().addOrSelectTv(picked.ip, picked.name);
                    bool already = TvRemoteService::instance().isPaired();
                    self->refresh_setup_view();
                    if (already) {
                        self->set_feedback("Selected " + picked.name);
                        self->enqueue_job(JobType::RefreshStatus);
                    } else {
                        self->begin_guided_pairing(picked.ip, picked.name);
                    }
                },
                LV_EVENT_CLICKED, this);
        }
        return;
    }

    // Mode B: Show saved TVs so the user can jump between all 3 TVs in 1 tap
    if (!saved.empty()) {
        const int count  = std::min<int>(static_cast<int>(saved.size()), max_n);
        const int item_h = std::max(22, (list_h - 6 - (count - 1) * 4) / count);
        int start_i      = 0;
        if (active_idx >= max_n) start_i = active_idx - max_n + 1;

        for (int row = 0; row < count && (start_i + row) < static_cast<int>(saved.size()); ++row) {
            const int i      = start_i + row;
            const bool is_ac = (i == active_idx);
            std::string txt  = std::to_string(i + 1) + ". " + short_label(saved[i].name, 14) +
                              (saved[i].paired ? " | PAIRED" : " | UNPAIRED");
            lv_obj_t* b = make_btn(_setup_list, 6, 3 + row * (item_h + 4), 292, item_h, txt.c_str(),
                                   is_ac ? COL_BLUE : COL_CARD_HI, COL_WHITE, &lv_font_montserrat_12);
            lv_obj_set_user_data(b, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
            lv_obj_add_event_cb(
                b,
                [](lv_event_t* e) {
                    auto* self = static_cast<AppTv*>(lv_event_get_user_data(e));
                    auto* tgt  = static_cast<lv_obj_t*>(lv_event_get_target(e));
                    int idx    = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(tgt)));
                    auto& tv   = TvRemoteService::instance();
                    if (tv.selectTv(idx)) {
                        auto st = tv.getStatus();
                        self->set_feedback("Active: " + st.tv_name + (st.paired ? "" : " - tap PAIR TV"));
                        self->refresh_setup_view();
                        self->rebuild_setup_list();
                        if (st.paired) self->enqueue_job(JobType::RefreshStatus);
                    }
                },
                LV_EVENT_CLICKED, this);
        }
        return;
    }

    // Mode C: First-time instructions
    lv_obj_t* hint = lv_label_create(_setup_list);
    lv_obj_set_pos(hint, 10, 6);
    lv_obj_set_width(hint, 284);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(hint, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(COL_DIM), 0);
    lv_label_set_text(hint,
                      "1. Tap + ADD TV (enter IP) or SCAN TV.\n"
                      "2. Enter the 6-char code shown on TV.\n"
                      "3. Name your TV & start controlling!");
}

void AppTv::refresh_ui(uint32_t now)
{
    if (!_root || !_lbl_badge || !_lbl_footer) return;

    auto st        = TvRemoteService::instance().getStatus();
    const bool wf  = WifiManager::GetInstance().IsConnected();
    const bool bsy = _busy.load();

    // Update top-right Active TV Switcher / Status badge
    std::string tv_tag = st.tv_name.empty() ? ("TV " + std::to_string(st.active_tv_index + 1)) : short_label(st.tv_name, 10);
    if (st.saved_tv_count > 1 && st.active_tv_index >= 0) {
        tv_tag = std::to_string(st.active_tv_index + 1) + "/" + std::to_string(st.saved_tv_count) + " " +
                 short_label(st.tv_name.empty() ? "TV" : st.tv_name, 9);
    }

    if (!wf) {
        set_btn_colors(_badge_state, _lbl_badge, COL_RED, COL_WHITE);
        lv_label_set_text(_lbl_badge, "NO WIFI");
    } else if (bsy) {
        set_btn_colors(_badge_state, _lbl_badge, COL_BLUE, COL_WHITE);
        lv_label_set_text(_lbl_badge, "WORKING...");
    } else if (st.pairing_active) {
        set_btn_colors(_badge_state, _lbl_badge, COL_AMBER, COL_BG);
        lv_label_set_text(_lbl_badge, "PAIRING");
    } else if (!st.paired) {
        set_btn_colors(_badge_state, _lbl_badge, COL_CARD_HI, COL_DIM);
        lv_label_set_text(_lbl_badge, st.configured ? tv_tag.c_str() : "NO TV");
    } else if (st.connected) {
        set_btn_colors(_badge_state, _lbl_badge, st.tv_power_on ? COL_GREEN : COL_AMBER, COL_BG);
        lv_label_set_text(_lbl_badge, (st.saved_tv_count > 1) ? tv_tag.c_str() : (st.tv_power_on ? "TV ON" : "STANDBY"));
    } else {
        set_btn_colors(_badge_state, _lbl_badge, COL_TEAL_DK, COL_WHITE);
        lv_label_set_text(_lbl_badge, (st.saved_tv_count > 1) ? tv_tag.c_str() : "PAIRED");
    }

    // Update bottom telemetry / command feedback strip
    std::string fb;
    bool fb_err    = false;
    uint32_t fb_ms = 0;
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        fb     = _feedback_msg;
        fb_err = _feedback_err;
        fb_ms  = _feedback_ms;
    }

    const bool show_live = st.connected && !bsy && (fb_ms == 0 || (now - fb_ms) >= 3500);
    if (show_live) {
        std::string live = st.tv_power_on ? "ON" : "Standby";
        if (!st.tv_name.empty() && st.saved_tv_count > 1) live = short_label(st.tv_name, 10) + " " + live;
        else live = "TV " + live;
        if (!st.current_app.empty()) live += " | " + TvRemoteService::friendlyAppName(st.current_app);
        if (st.tv_volume >= 0) {
            live += " | Vol " + std::to_string(st.tv_volume);
            if (st.tv_volume_max > 0) live += "/" + std::to_string(st.tv_volume_max);
            if (st.tv_muted) live += " (M)";
        }
        lv_obj_set_style_text_color(_lbl_footer, lv_color_hex(COL_TEAL), 0);
        lv_label_set_text(_lbl_footer, live.c_str());
    } else {
        lv_obj_set_style_text_color(_lbl_footer, lv_color_hex(fb_err ? COL_AMBER : COL_DIM), 0);
        lv_label_set_text(_lbl_footer, fb.c_str());
    }

    if (_tab == Tab::Apps && _overlay == Overlay::None) {
        refresh_apps_header(st);
    }
    if (_tab == Tab::Setup && _overlay == Overlay::None) {
        refresh_setup_view();
    }
}

void AppTv::refresh_ip_display()
{
    if (!_lbl_ip_val) return;
    const bool valid = is_valid_ipv4(_ip_draft);
    std::string disp = _ip_draft.empty() ? "192.168.x.x" : (_ip_draft + "_");
    lv_label_set_text(_lbl_ip_val, disp.c_str());
    lv_obj_set_style_text_color(_lbl_ip_val, lv_color_hex(_ip_draft.empty() ? COL_DIM : (valid ? COL_GREEN : COL_TEAL)), 0);
    if (_btn_ip_next) {
        lv_obj_t* lbl = lv_obj_get_child(_btn_ip_next, 0);
        set_btn_colors(_btn_ip_next, lbl, valid ? COL_GREEN : COL_CARD, valid ? COL_WHITE : COL_DIM);
    }
}

void AppTv::refresh_pair_wait_display()
{
    if (!_lbl_pw_title || !_lbl_pw_msg) return;
    std::string msg;
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        msg = _wiz_pair_msg;
    }
    if (_wiz_pair_failed) {
        lv_label_set_text(_lbl_pw_title, "Could not pair TV");
        lv_obj_set_style_text_color(_lbl_pw_title, lv_color_hex(COL_AMBER), 0);
    } else {
        std::string ttl = "Connecting " + short_label(_wiz_target_name, 15) + "...";
        lv_label_set_text(_lbl_pw_title, ttl.c_str());
        lv_obj_set_style_text_color(_lbl_pw_title, lv_color_hex(COL_WHITE), 0);
    }
    lv_label_set_text(_lbl_pw_msg, msg.c_str());
    auto show_btn = [](lv_obj_t* b, bool show) {
        if (!b) return;
        if (show) lv_obj_remove_flag(b, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(b, LV_OBJ_FLAG_HIDDEN);
    };
    show_btn(_btn_pw_retry, _wiz_pair_failed);
    show_btn(_btn_pw_edit, _wiz_pair_failed);
}

void AppTv::refresh_pin_display()
{
    if (!_lbl_pin_val) return;
    std::string disp = "PIN: " + _pin_draft;
    while (disp.size() < 11) disp.push_back('_');
    lv_label_set_text(_lbl_pin_val, disp.c_str());
    if (_btn_pin_ok) {
        lv_obj_set_style_bg_color(_btn_pin_ok, lv_color_hex(_pin_draft.size() == 6 ? COL_GREEN : COL_CARD_HI), 0);
    }
}

void AppTv::refresh_done_display()
{
    auto st = TvRemoteService::instance().getStatus();
    if (_lbl_done_sub) {
        std::string txt = (st.tv_name.empty() ? "Android TV" : st.tv_name) + " (" + st.tv_ip + ")";
        lv_label_set_text(_lbl_done_sub, txt.c_str());
    }
    for (int i = 0; i < 4; ++i) {
        if (!_btn_name[i]) continue;
        const bool sel = (st.tv_name == kRoomPresets[i]);
        lv_obj_t* lbl  = lv_obj_get_child(_btn_name[i], 0);
        set_btn_colors(_btn_name[i], lbl, sel ? COL_BLUE : COL_CARD_HI, COL_WHITE);
    }
}

void AppTv::on_ip_key(const char* key)
{
    if (std::strcmp(key, "DEL") == 0) {
        if (!_ip_draft.empty()) _ip_draft.pop_back();
    } else if (std::strcmp(key, "CLR") == 0) {
        _ip_draft.clear();
    } else if (std::strcmp(key, "OK") == 0) {
        if (!is_valid_ipv4(_ip_draft)) {
            set_feedback("Enter a valid IPv4 (e.g. 192.168.1.50)", true);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(_ui_mtx);
            _discovered.clear();
        }
        TvRemoteService::instance().addOrSelectTv(_ip_draft);
        refresh_setup_view();
        rebuild_setup_list();
        begin_guided_pairing(_ip_draft, _ip_draft);
        return;
    } else if (_ip_draft.size() < 15) {
        _ip_draft.append(key);
    }
    refresh_ip_display();
}

void AppTv::on_pin_key(const char* key)
{
    if (std::strcmp(key, "DEL") == 0) {
        if (!_pin_draft.empty()) _pin_draft.pop_back();
    } else if (std::strcmp(key, "CLR") == 0) {
        _pin_draft.clear();
    } else if (_pin_draft.size() < 6) {
        _pin_draft.append(key);
    }
    refresh_pin_display();
}
