/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include "board/hal_bridge.h"
#include "config/config_registry.h"
#include <stackchan/stackchan.h>
#include <mooncake.h>
#include <mooncake_log.h>
#include <wifi_manager.h>
#include <ssid_manager.h>
#include <board.h>
#include <esp_mac.h>
#include <mutex>
#include <queue>
#include <vector>
#include <ctime>
#include <sys/time.h>
#include <esp_sntp.h>
#include <atomic>

static std::string _tag = "Network";

static void time_sync_notification_cb(struct timeval*)
{
    mclog::tagInfo(_tag, "SNTP time synchronized");
    GetHAL().syncSystemTimeToRtc();
}

void Hal::startSntp()
{
    mclog::tagInfo(_tag, "SNTP init");

    if (esp_sntp_enabled()) {
    } else {
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);

        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_setservername(1, "time.google.com");
        esp_sntp_setservername(2, "cn.pool.ntp.org");

        sntp_set_time_sync_notification_cb(time_sync_notification_cb);

        esp_sntp_init();
    }
}

void Hal::ensureWifiInitialized()
{
    auto& wifi = WifiManager::GetInstance();
    if (_wifi_initialized && wifi.IsInitialized()) {
        return;
    }

    WifiManagerConfig cfg;
    cfg.ssid_prefix = hal::config::sanitizeApPrefix(getRobotName());
    cfg.language    = "en-US";

    uint8_t mac[6]{};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        char host[36];
        snprintf(host, sizeof(host), "%s-%02X%02X", cfg.ssid_prefix.c_str(), mac[4], mac[5]);
        cfg.station_hostname = host;
    }

    wifi.Initialize(cfg);
    _wifi_initialized = true;
}

void Hal::startNetwork(std::function<void(std::string_view)> onLog)
{
    if (isOfflineMode() && SsidManager::GetInstance().GetSsidList().empty()) {
        mclog::tagInfo(_tag, "offline mode enabled with no saved Wi-Fi");
        if (onLog) {
            onLog("Offline mode. Open SETUP > Web Setup to add Wi-Fi.");
        }
        return;
    }

    ensureWifiInitialized();

    // A network diagnostic or background startup may already have connected saved Wi-Fi.
    if (WifiManager::GetInstance().IsConnected()) {
        mclog::tagInfo(_tag, "network already connected");
        startSntp();
        return;
    }

    if (SsidManager::GetInstance().GetSsidList().empty()) {
        mclog::tagWarn(_tag, "no saved Wi-Fi credentials");
        if (hal_bridge::is_xiaozhi_mode()) {
            requestWarmRebootByName("SETUP", SetupMode::Provisioning);
        }
        setPendingSetupMode(SetupMode::Provisioning);
        if (onLog) {
            onLog("No Wi-Fi saved. Open SETUP > Web Setup.");
        }
        return;
    }

    std::atomic<bool> network_connected = false;
    std::atomic<bool> setup_required    = false;

    auto& board = Board::GetInstance();
    mclog::tagInfo(_tag, "start and wait for network connected...");

    board.SetNetworkEventCallback(
        [&network_connected, &setup_required, &onLog](NetworkEvent event, const std::string& data) {
            switch (event) {
                case NetworkEvent::Scanning:
                    if (onLog) {
                        onLog("WiFi scanning...");
                    }
                    break;
                case NetworkEvent::Connecting: {
                    if (data.empty()) {
                        if (onLog) {
                            onLog("WiFi connecting...");
                        }
                    } else {
                        if (onLog) {
                            onLog(fmt::format("Connecting to {} ...", data));
                        }
                    }
                    break;
                }
                case NetworkEvent::Connected: {
                    network_connected = true;
                    break;
                }
                case NetworkEvent::Disconnected:
                    break;
                case NetworkEvent::WifiConfigModeEnter:
                    setup_required = true;
                    break;
                case NetworkEvent::WifiConfigModeExit:
                    break;
                case NetworkEvent::ModemDetecting:
                case NetworkEvent::ModemErrorNoSim:
                case NetworkEvent::ModemErrorRegDenied:
                case NetworkEvent::ModemErrorInitFailed:
                case NetworkEvent::ModemErrorTimeout:
                    break;
            }
        });
    const uint32_t started_at = millis();
    board.StartNetwork();

    while (!network_connected && !WifiManager::GetInstance().IsConnected()) {
        if (setup_required || uint32_t(millis() - started_at) >= 65000) {
            board.SetNetworkEventCallback(nullptr);
            if (hal_bridge::is_xiaozhi_mode()) {
                if (onLog) {
                    onLog("WiFi unavailable. Opening Web Setup...");
                }
                requestWarmRebootByName("SETUP", SetupMode::Provisioning);
            }
            setPendingSetupMode(SetupMode::Provisioning);
            if (onLog) {
                onLog("WiFi unavailable. Open SETUP > Web Setup.");
            }
            return;
        }
        GetHAL().delay(50);
    }
    mclog::tagInfo(_tag, "network connected");
    board.SetNetworkEventCallback(nullptr);

    startSntp();
}

WifiStatus Hal::getWifiStatus()
{
    auto& wifi = WifiManager::GetInstance();

    if (wifi.IsConfigMode()) {
        return WifiStatus::None;
    }
    if (!wifi.IsConnected()) {
        return WifiStatus::None;
    }

    int rssi = wifi.GetRssi();
    if (rssi >= -65) {
        return WifiStatus::High;
    } else if (rssi >= -75) {
        return WifiStatus::Medium;
    }
    return WifiStatus::Low;
}
