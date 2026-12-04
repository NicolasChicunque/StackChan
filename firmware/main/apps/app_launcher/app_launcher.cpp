/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "app_launcher.h"
#if STACKCHAN_ENABLE_APP_ALARM
#include <apps/app_alarm/alarm_service.h>
#endif
#include <hal/hal.h>
#include <hal/hal_toggles.h>
#include <mooncake.h>
#include <mooncake_log.h>
#include <ssid_manager.h>
#include <stackchan/stackchan.h>
#include <wifi_manager.h>
#include <cstdint>

using namespace mooncake;

void AppLauncher::onLauncherCreate()
{
    mclog::tagInfo(getAppInfo().name, "on create");

    // 打开自己
    open();
}

void AppLauncher::onLauncherOpen()
{
    mclog::tagInfo(getAppInfo().name, "on open");

#if STACKCHAN_ENABLE_APP_ALARM
    AlarmService::instance().setLauncherActive(true);
#endif

    LvglLockGuard lock;

    const SetupMode pending_setup = !_startup_checked ? GetHAL().consumeSetupMode() : SetupMode::None;
    const bool has_saved_wifi     = !SsidManager::GetInstance().GetSsidList().empty();
    if (pending_setup == SetupMode::Provisioning ||
        (!_startup_checked && !GetHAL().isOfflineMode() && (!GetHAL().isAppConfiged() || !has_saved_wifi))) {
        mclog::tagInfo(getAppInfo().name, "no Wi-Fi configured -> open autonomous Web Setup QR");
        _startup_worker = std::make_unique<setup_workers::WebSetupWorker>(true);
    } else {
        _startup_checked = true;
        create_launcher_view();
    }
}

void AppLauncher::onLauncherRunning()
{
    LvglLockGuard lock;

    if (_startup_worker) {
        _startup_worker->update();
        if (_startup_worker->isDone()) {
            _startup_worker.reset();
            _startup_checked = true;
            create_launcher_view();
        }
    } else {
        _view->update();
        screensaver_update();

#if STACKCHAN_ENABLE_APP_ALARM
        // Background alarm fired while on the launcher: open AppAlarm directly
        auto& alarm_svc = AlarmService::instance();
        if (alarm_svc.hasLauncherOpenRequest() && alarm_svc.appId() >= 0) {
            alarm_svc.clearLauncherOpenRequest();
            _screensaver.reset();
            openApp(alarm_svc.appId());
        }
#endif
    }

    GetStackChan().update();
}

void AppLauncher::onLauncherClose()
{
    mclog::tagInfo(getAppInfo().name, "on close");

#if STACKCHAN_ENABLE_APP_ALARM
    AlarmService::instance().setLauncherActive(false);
#endif

    LvglLockGuard lock;

    _view.reset();
}

void AppLauncher::onLauncherDestroy()
{
    mclog::tagInfo(getAppInfo().name, "on close");
}

void AppLauncher::create_launcher_view()
{
    _view = std::make_unique<view::LauncherView>();
    hal_toggles::ToggleStates states;
    if (!hal_toggles::load_states(states)) {
        mclog::tagWarn(getAppInfo().name, "Unable to load menu preferences; showing all apps");
    }
    auto app_props            = getAppProps();
    int restore_app_id        = -1;
    const std::string target  = GetHAL().getWarmRebootTargetName();
    const int warm_index      = GetHAL().getWarmRebootTarget();
    if (!target.empty()) {
        for (const auto& props : app_props) {
            if (props.info.name == target) {
                restore_app_id = props.appID;
                break;
            }
        }
        GetHAL().clearWarmRebootRequest();
    } else if (warm_index >= 0) {
        if (!app_props.empty()) {
            const auto index = uitk::clamp(warm_index, 0, static_cast<int>(app_props.size()) - 1);
            restore_app_id   = app_props[index].appID;
        }
        GetHAL().clearWarmRebootRequest();
    }

    // Asynchronously reconnect Wi-Fi in background on configured non-offline boots.
    if (!GetHAL().isOfflineMode() && !SsidManager::GetInstance().GetSsidList().empty()) {
        GetHAL().ensureWifiInitialized();
        if (!WifiManager::GetInstance().IsConnected()) {
            WifiManager::GetInstance().StartStation();
        }
    }
    std::vector<mooncake::AppProps_t> filtered_props;
    for (const auto& props : app_props) {
        if (hal_toggles::is_app_enabled(props.appID, states)) {
            filtered_props.push_back(props);
        }
    }
    _view->init(filtered_props, restore_app_id);
    _view->onAppClicked = [&](int appID) {
        mclog::tagInfo(getAppInfo().name, "handle open app, app id: {}", appID);
        openApp(appID);
    };
}

void AppLauncher::screensaver_update()
{
    const uint32_t SCREENSAVER_TIMEOUT_MS = 30000;

    uint32_t idle_time = lv_display_get_inactive_time(NULL);
    if (idle_time >= SCREENSAVER_TIMEOUT_MS) {
        if (!_screensaver) {
            _screensaver = std::make_unique<view::Screensaver>();
            _screensaver->init();
        }
    } else if (_screensaver) {
        _screensaver.reset();
    }

    // Update in 30ms interval
    if (_screensaver && GetHAL().millis() - _screensaver_timecount > 30) {
        _screensaver_timecount = GetHAL().millis();
        _screensaver->update();
    }
}
