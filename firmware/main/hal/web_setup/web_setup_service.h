/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

#ifdef ESP_PLATFORM
#include <esp_event.h>
#include <esp_http_server.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi_types_generic.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <vector>
#endif

class DnsServer;

namespace hal::web_setup {

enum class PortalMode {
    Stopped = 0,
    SoftApProvisioning,
    LanPortal,
    SwitchingWifi,
    FallbackSoftAp,
    WifiConnected,
};

struct PortalStatus {
    PortalMode mode            = PortalMode::Stopped;
    std::string apSsid;
    std::string url;
    std::string qrPayload;
    std::string token;
    std::string stateMsg;
    std::string wifiState      = "idle";  // "idle" | "connecting" | "connected" | "failed"
    std::string wifiSsid;
    std::string wifiIp;
    std::string wifiError;
    bool browserAuthorized     = false;
    uint32_t pendingNonceCount = 0;
    bool finishedAndConnected  = false;
    bool offlineRequested      = false;
};

/**
 * @brief On-demand HTTP :80 and SoftAP provisioning portal integrated with WifiManager & DnsServer.
 */
class WebSetupService {
public:
    static constexpr uint32_t kInactivityTimeoutMs = 10u * 60u * 1000u;

    static WebSetupService& instance();

    /**
     * @brief Starts either LAN portal (when STA already connected) or SoftAP captive portal.
     */
    bool startAuto();
    bool startSoftAp();
    bool startLan();

    /**
     * @brief Stops HTTP server and SoftAP/DNS completely; reconnects STA if requested and SSID saved.
     */
    void stop(bool reconnectStaIfSaved = true);

    /**
     * @brief Periodic check called by UI worker to enforce inactivity timeout & background updates.
     */
    void tick();

    /**
     * @brief Touchpad 1-tap authorization on robot LCD for LAN IP visitors without QR.
     */
    void authorizePendingBrowser();

    /**
     * @brief User tapped "Use Offline" on robot LCD during SoftAP provisioning.
     */
    void selectUseOffline();

    /**
     * @brief User acknowledged the "WI-FI CONNECTED!" screen on robot LCD.
     */
    void acknowledgeConnected();

    /**
     * @brief Transitions "WI-FI CONNECTED!" screen back to LAN Web Setup so user can keep configuring.
     */
    void enterLanPortalMode();

    PortalStatus getStatus() const;

    // Public helpers exposed for HTTP handlers (not intended for general callers).
    void touchActivity();
    std::string generateNonceTokenResult(const std::string& nonce, bool& outAuthorized);

private:
    WebSetupService() = default;

    void generateSessionToken();
    bool startHttpServer();
    void stopServerAndRadio(bool* outWasSoftAp = nullptr);

#ifdef ESP_PLATFORM
    static void wifiEventHandler(void* arg, esp_event_base_t base, int32_t id, void* data);
    static void ipEventHandler(void* arg, esp_event_base_t base, int32_t id, void* data);
    bool verifyWifiApsta(const std::string& ssid, const std::string& password, std::string& outIp, uint8_t& outChannel,
                         std::string& outError);
    void switchSoftApToStaAndEnterConnected(const std::string& expectedSsid, const std::string& fallbackIp);
    void runSoftApConnectTask(std::string ssid, std::string password);
    void runLanSwitchTask(std::string ssid, std::string password);

    httpd_handle_t _server                    = nullptr;
    std::unique_ptr<DnsServer> _dnsServer;
    esp_netif_t* _apNetif                     = nullptr;
    esp_netif_t* _staProbeNetif               = nullptr;
    esp_event_handler_instance_t _wifiEvtInst = nullptr;
    esp_event_handler_instance_t _ipEvtInst   = nullptr;
    esp_timer_handle_t _scanTimer             = nullptr;
    EventGroupHandle_t _apEventGroup          = nullptr;
    std::vector<wifi_ap_record_t> _apRecords;
    uint8_t _lastConnectedChannel             = 0;
    std::string _lastStaIp;
    std::atomic<uint8_t> _lastDisconnReason{0};
    std::atomic<bool> _isScanning{false};
    std::atomic<bool> _isConnecting{false};
    std::atomic<bool> _abortConnect{false};
    std::atomic<int> _bgTasksActive{0};
#endif

    mutable std::mutex _mtx;
    PortalStatus _status;
    std::string _pendingNonce;
    uint64_t _lastActivityMs = 0;
};

}  // namespace hal::web_setup
