/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "web_setup_service.h"

#include "../config/config_registry.h"
#include "../config/safe_nvs.h"
#include "../hal.h"
#include "../storage/sd_storage_service.h"

#include <cJSON.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#ifdef ESP_PLATFORM
#include <dns_server.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/idf_additions.h>
#include <freertos/task.h>
#include <lwip/ip_addr.h>
#include <ssid_manager.h>
#include <wifi_manager.h>

extern const uint8_t setup_portal_html_gz_start[] asm("_binary_setup_portal_html_gz_start");
extern const uint8_t setup_portal_html_gz_end[] asm("_binary_setup_portal_html_gz_end");
#endif

namespace hal::web_setup {

namespace {

#ifdef ESP_PLATFORM
constexpr const char* TAG   = "WebSetup";
constexpr int kWifiConnBit  = BIT0;
constexpr int kWifiFailBit  = BIT1;
constexpr int kWifiGotIpBit = BIT2;

uint64_t nowMs()
{
    return static_cast<uint64_t>(esp_timer_get_time() / 1000);
}

const char* authModeName(wifi_auth_mode_t m)
{
    switch (m) {
        case WIFI_AUTH_OPEN: return "open";
        case WIFI_AUTH_WEP: return "wep";
        case WIFI_AUTH_WPA_PSK: return "wpa";
        case WIFI_AUTH_WPA2_PSK: return "wpa2";
        case WIFI_AUTH_WPA_WPA2_PSK: return "wpa_wpa2";
        case WIFI_AUTH_WPA3_PSK: return "wpa3";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "wpa2_wpa3";
        default: return "secured";
    }
}

esp_err_t sendJsonResponse(httpd_req_t* req, const char* statusStr, const std::string& body)
{
    httpd_resp_set_status(req, statusStr);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, body.c_str(), static_cast<ssize_t>(body.size()));
}

esp_err_t sendErrorJson(httpd_req_t* req, const char* httpStatus, const std::string& code, const std::string& msg)
{
    cJSON* err = cJSON_CreateObject();
    cJSON_AddBoolToObject(err, "ok", false);
    cJSON_AddStringToObject(err, "error", code.c_str());
    cJSON_AddStringToObject(err, "message", msg.c_str());
    char* printed = cJSON_PrintUnformatted(err);
    cJSON_Delete(err);
    std::string body = printed ? printed : R"({"ok":false,"error":"internal"})";
    if (printed) cJSON_free(printed);
    return sendJsonResponse(req, httpStatus, body);
}

esp_err_t readRequestBody(httpd_req_t* req, std::string& out, size_t maxBytes)
{
    out.clear();
    if (static_cast<size_t>(req->content_len) > maxBytes) {
        return ESP_ERR_INVALID_SIZE;
    }
    if (req->content_len == 0) {
        out = "{}";
        return ESP_OK;
    }
    out.resize(static_cast<size_t>(req->content_len));
    size_t got = 0;
    while (got < out.size()) {
        int r = httpd_req_recv(req, out.data() + got, out.size() - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            return ESP_FAIL;
        }
        got += static_cast<size_t>(r);
    }
    return ESP_OK;
}

bool readHeaderString(httpd_req_t* req, const char* name, std::string& out)
{
    out.clear();
    const size_t len = httpd_req_get_hdr_value_len(req, name);
    if (len == 0 || len > 128) {
        return false;
    }
    out.resize(len + 1);
    if (httpd_req_get_hdr_value_str(req, name, out.data(), out.size()) != ESP_OK) {
        out.clear();
        return false;
    }
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return true;
}

bool readQueryParam(httpd_req_t* req, const char* key, std::string& out)
{
    out.clear();
    char q[128] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return false;
    }
    char val[64] = {0};
    if (httpd_query_key_value(q, key, val, sizeof(val)) != ESP_OK) {
        return false;
    }
    out = val;
    return !out.empty();
}

bool isSoftApStatus(const PortalStatus& st)
{
    return st.mode == PortalMode::SoftApProvisioning || st.mode == PortalMode::FallbackSoftAp ||
           (st.mode == PortalMode::SwitchingWifi && !st.apSsid.empty());
}

std::string describeWifiDisconnectReason(uint8_t reason)
{
    switch (reason) {
        case WIFI_REASON_MIC_FAILURE:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
        case WIFI_REASON_AUTH_EXPIRE:
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_CONNECTION_FAIL:
            return "Wrong Wi-Fi password or auth rejected";
        case WIFI_REASON_NO_AP_FOUND:
        case 210:  // WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY
        case 211:  // WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD
        case 212:  // WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD
            return "Network not found (ensure 2.4 GHz)";
        case WIFI_REASON_ASSOC_TOOMANY:
        case WIFI_REASON_ASSOC_FAIL:
            return "Router rejected connection";
        case 0:
            return "Connection timed out";
        default:
            return "Connection failed (code " + std::to_string(reason) + ")";
    }
}

bool isAuthorizedRequest(httpd_req_t* req, const PortalStatus& st, bool allowUnauthGet)
{
    if (isSoftApStatus(st)) {
        return true;
    }
    std::string tok;
    if (readHeaderString(req, "X-Setup-Token", tok) && !st.token.empty() && tok == st.token) {
        return true;
    }
    if (st.browserAuthorized) {
        return true;
    }
    return allowUnauthGet;
}

esp_err_t parseWifiCredsRequest(httpd_req_t* req, std::string& outSsid, std::string& outPw)
{
    std::string raw;
    if (readRequestBody(req, raw, 512) != ESP_OK) {
        return sendErrorJson(req, "400 Bad Request", "invalid_json", "Body invalid or > 512 B");
    }
    cJSON* json = cJSON_Parse(raw.c_str());
    if (!json) {
        return sendErrorJson(req, "400 Bad Request", "invalid_json", "Malformed JSON");
    }
    const cJSON* ssidItem = cJSON_GetObjectItemCaseSensitive(json, "ssid");
    const cJSON* pwItem   = cJSON_GetObjectItemCaseSensitive(json, "password");
    outSsid               = (cJSON_IsString(ssidItem) && ssidItem->valuestring) ? ssidItem->valuestring : "";
    outPw                 = (cJSON_IsString(pwItem) && pwItem->valuestring) ? pwItem->valuestring : "";
    cJSON_Delete(json);

    if (outSsid.empty() || outSsid.size() > 32 || outPw.size() > 64) {
        return sendErrorJson(req, "400 Bad Request", "field_limit", "SSID 1..32 B and password <= 64 B");
    }
    return ESP_OK;
}

void syncWifiStoreAdd(const std::string& ssid, const std::string& password, uint8_t channel, std::string& outErr)
{
    auto& nvs  = hal::config::SafeNvs::instance();
    auto& mgr  = SsidManager::GetInstance();
    auto& reg  = hal::config::ConfigRegistry::instance();

    if (!nvs.hasRoomFor(12)) {
        outErr = "nvs_full: NVS partition full";
        return;
    }
    // Check if already stored before trimming to MAX 5.
    const auto& list = mgr.GetSsidList();
    bool exists      = false;
    for (const auto& item : list) {
        if (item.ssid == ssid) {
            exists = true;
            break;
        }
    }
    if (!exists) {
        while (mgr.GetSsidList().size() >= hal::config::kMaxWifiNetworks) {
            mgr.RemoveSsid(static_cast<int>(mgr.GetSsidList().size()) - 1);
        }
    }
    mgr.AddSsid(ssid, password, channel);
    reg.setOfflineMode(false);
    reg.setAppConfiged(true);
}

void syncWifiListFromRegistryToSsidManager()
{
    auto& nvs = hal::config::SafeNvs::instance();
    if (!nvs.hasRoomFor(12)) return;

    auto& mgr = SsidManager::GetInstance();
    // Read persisted entries from SafeNvs and mirror into SsidManager without exceeding cap 5.
    struct Item {
        std::string ssid;
        std::string pw;
        uint8_t ch = 0;
    };
    std::vector<Item> wanted;
    for (int i = 0; i < static_cast<int>(hal::config::kMaxWifiNetworks); ++i) {
        std::string kS = (i == 0) ? "ssid" : ("ssid" + std::to_string(i));
        std::string kP = (i == 0) ? "password" : ("password" + std::to_string(i));
        std::string kC = (i == 0) ? "channel" : ("channel" + std::to_string(i));
        std::string ss, pw;
        uint8_t ch = 0;
        if (nvs.getString("wifi", kS.c_str(), ss) == hal::config::kNvsOk && !ss.empty()) {
            nvs.getString("wifi", kP.c_str(), pw, "");
            nvs.getU8("wifi", kC.c_str(), ch, 0);
            wanted.push_back({ss, pw, ch});
        }
    }
    mgr.Clear();
    for (auto it = wanted.rbegin(); it != wanted.rend(); ++it) {
        mgr.AddSsid(it->ssid, it->pw, it->ch);
    }
}

/* -------------------------------------------------------------------------- */
/*                               HTTP Handlers                                */
/* -------------------------------------------------------------------------- */

esp_err_t handleRoot(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    const size_t gzLen = static_cast<size_t>(setup_portal_html_gz_end - setup_portal_html_gz_start);
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, reinterpret_cast<const char*>(setup_portal_html_gz_start), static_cast<ssize_t>(gzLen));
}

esp_err_t handleCaptiveRedirect(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    const auto st = svc->getStatus();
    if (st.mode != PortalMode::SoftApProvisioning && st.mode != PortalMode::FallbackSoftAp) {
        httpd_resp_send_404(req);
        return ESP_OK;
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, nullptr, 0);
}

esp_err_t handleAuthPoll(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    std::string nonce;
    if (!readQueryParam(req, "nonce", nonce) || nonce.size() < 8 || nonce.size() > 32) {
        return sendErrorJson(req, "400 Bad Request", "invalid_nonce", "Missing or invalid nonce");
    }
    bool authorized         = false;
    const std::string token = svc->generateNonceTokenResult(nonce, authorized);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "authorized", authorized);
    if (authorized && !token.empty()) {
        cJSON_AddStringToObject(root, "token", token.c_str());
    }
    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    std::string body = printed ? printed : R"({"authorized":false})";
    if (printed) cJSON_free(printed);
    return sendJsonResponse(req, "200 OK", body);
}

esp_err_t handleGetConfig(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    const PortalStatus st = svc->getStatus();

    std::string tok;
    const bool hdrMatch = readHeaderString(req, "X-Setup-Token", tok) && !st.token.empty() && tok == st.token;
    const bool isSoftAp = isSoftApStatus(st);
    const bool auth     = isSoftAp || hdrMatch || st.browserAuthorized;

    std::string body;
    const bool workerOk = hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "mode", isSoftAp ? "softap" : "lan");
        cJSON_AddBoolToObject(root, "authorized", auth);

        bool sdMounted = false, sdFat32 = false;
        hal::storage::SdStorageService::instance().probeStatus(sdMounted, sdFat32, 1200);
        cJSON* sdObj = cJSON_AddObjectToObject(root, "sd");
        cJSON_AddBoolToObject(sdObj, "mounted", sdMounted);
        cJSON_AddBoolToObject(sdObj, "fat32", sdFat32);

        hal::config::NvsStats stats{};
        hal::config::SafeNvs::instance().getUsageStats(stats);
        cJSON* nvsObj = cJSON_AddObjectToObject(root, "nvs");
        cJSON_AddNumberToObject(nvsObj, "used", static_cast<double>(stats.usedEntries));
        cJSON_AddNumberToObject(nvsObj, "total", static_cast<double>(stats.totalEntries));

        cJSON* exported = hal::config::ConfigRegistry::instance().exportCanonicalJson(true);
        cJSON* secs     = cJSON_DetachItemFromObjectCaseSensitive(exported, "sections");
        cJSON_Delete(exported);
        cJSON_AddItemToObject(root, "sections", secs ? secs : cJSON_CreateObject());

        char* printed = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        if (printed) {
            body = printed;
            cJSON_free(printed);
        }
    });

    if (!workerOk || body.empty()) {
        return sendErrorJson(req, "500 Internal Server Error", "worker_error", "Failed building configuration payload");
    }
    return sendJsonResponse(req, "200 OK", body);
}

esp_err_t handlePostConfig(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    const PortalStatus st = svc->getStatus();
    if (!isAuthorizedRequest(req, st, false)) {
        return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
    }

    std::string raw;
    if (readRequestBody(req, raw, 8192) != ESP_OK) {
        return sendErrorJson(req, "400 Bad Request", "invalid_json", "Payload invalid or exceeds 8 KB limit");
    }

    bool ok = false;
    std::string err, errCode;
    hal::config::NvsStats stats{};
    const bool workerOk = hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        std::vector<std::string> applied;
        ok = hal::config::ConfigRegistry::instance().applyCanonicalJsonString(raw, applied, err, errCode);
        if (ok) {
            for (const auto& s : applied) {
                if (s == "wifi") {
                    syncWifiListFromRegistryToSsidManager();
                }
            }
            hal::config::SafeNvs::instance().getUsageStats(stats);
        }
    });

    if (!workerOk) {
        return sendErrorJson(req, "500 Internal Server Error", "worker_error", "NVS worker busy");
    }
    if (!ok) {
        const char* status = (errCode == "nvs_full") ? "507 Insufficient Storage" : "400 Bad Request";
        return sendErrorJson(req, status, errCode.empty() ? "invalid_json" : errCode, err);
    }

    cJSON* res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON* nvsObj = cJSON_AddObjectToObject(res, "nvs");
    cJSON_AddNumberToObject(nvsObj, "used", static_cast<double>(stats.usedEntries));
    cJSON_AddNumberToObject(nvsObj, "total", static_cast<double>(stats.totalEntries));
    char* printed = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    std::string body = printed ? printed : R"({"ok":true})";
    if (printed) cJSON_free(printed);
    return sendJsonResponse(req, "200 OK", body);
}

esp_err_t handleGetExport(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    std::string payload;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        payload = hal::config::ConfigRegistry::instance().exportCanonicalJsonString(true, true);
    });
    if (payload.empty()) {
        return sendErrorJson(req, "500 Internal Server Error", "export_failed", "Failed generating backup JSON");
    }
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"stackchan-backup.json\"");
    return sendJsonResponse(req, "200 OK", payload);
}

esp_err_t handlePostImport(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    if (!isAuthorizedRequest(req, svc->getStatus(), false)) {
        return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
    }
    std::string raw;
    if (readRequestBody(req, raw, 16384) != ESP_OK) {
        return sendErrorJson(req, "400 Bad Request", "invalid_json", "Backup JSON invalid or > 16 KB");
    }

    bool ok = false;
    std::vector<std::string> applied;
    std::string err, errCode;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        ok = hal::config::ConfigRegistry::instance().applyCanonicalJsonString(raw, applied, err, errCode);
        if (ok) {
            for (const auto& s : applied) {
                if (s == "wifi") syncWifiListFromRegistryToSsidManager();
            }
        }
    });
    if (!ok) {
        const char* status = (errCode == "nvs_full") ? "507 Insufficient Storage" : "400 Bad Request";
        return sendErrorJson(req, status, errCode.empty() ? "invalid_json" : errCode, err);
    }

    cJSON* res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON* arr = cJSON_AddArrayToObject(res, "applied");
    for (const auto& s : applied) cJSON_AddItemToArray(arr, cJSON_CreateString(s.c_str()));
    char* printed = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    std::string body = printed ? printed : R"({"ok":true,"applied":[]})";
    if (printed) cJSON_free(printed);
    return sendJsonResponse(req, "200 OK", body);
}

esp_err_t handlePostSdExport(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    if (!isAuthorizedRequest(req, svc->getStatus(), false)) {
        return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
    }

    auto mr = hal::storage::MountResult::IoError;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        mr = hal::storage::SdStorageService::instance().exportBackupJson(
            hal::config::ConfigRegistry::instance(), 2000);
    });
    if (mr != hal::storage::MountResult::Ok) {
        const char* status = (mr == hal::storage::MountResult::Busy) ? "503 Service Unavailable" : "409 Conflict";
        return sendErrorJson(req, status, hal::storage::mountResultCode(mr), hal::storage::mountResultMessage(mr));
    }
    return sendJsonResponse(req, "200 OK", R"({"ok":true,"path":"/sd/config/backup.json"})");
}

esp_err_t handlePostSdImport(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    if (!isAuthorizedRequest(req, svc->getStatus(), false)) {
        return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
    }

    auto mr = hal::storage::MountResult::IoError;
    std::string source, err;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        mr = hal::storage::SdStorageService::instance().importFromSd(
            hal::config::ConfigRegistry::instance(), source, err, 2500);
        if (mr == hal::storage::MountResult::Ok) {
            syncWifiListFromRegistryToSsidManager();
        }
    });
    if (mr != hal::storage::MountResult::Ok) {
        if (source == "not_found") {
            return sendErrorJson(req, "409 Conflict", "not_found", err);
        }
        if (err.rfind("nvs_full", 0) == 0) {
            return sendErrorJson(req, "507 Insufficient Storage", "nvs_full", err);
        }
        const char* status = (mr == hal::storage::MountResult::Busy) ? "503 Service Unavailable" : "409 Conflict";
        return sendErrorJson(req, status, hal::storage::mountResultCode(mr),
                             err.empty() ? hal::storage::mountResultMessage(mr) : err);
    }

    cJSON* res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", true);
    cJSON_AddStringToObject(res, "source", source.c_str());
    char* printed = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    std::string body = printed ? printed : R"({"ok":true,"source":"backup_json"})";
    if (printed) cJSON_free(printed);
    return sendJsonResponse(req, "200 OK", body);
}

esp_err_t handlePostReboot(httpd_req_t* req)
{
    auto* svc = static_cast<WebSetupService*>(req->user_ctx);
    svc->touchActivity();
    if (!isAuthorizedRequest(req, svc->getStatus(), false)) {
        return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
    }
    sendJsonResponse(req, "200 OK", R"({"ok":true})");
    xTaskCreate([](void*) {
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }, "web_reboot", 2048, nullptr, 4, nullptr);
    return ESP_OK;
}

#endif  // ESP_PLATFORM

}  // namespace

WebSetupService& WebSetupService::instance()
{
    static WebSetupService inst;
    return inst;
}

PortalStatus WebSetupService::getStatus() const
{
    std::lock_guard<std::mutex> lock(_mtx);
    return _status;
}

void WebSetupService::touchActivity()
{
#ifdef ESP_PLATFORM
    std::lock_guard<std::mutex> lock(_mtx);
    _lastActivityMs = nowMs();
#endif
}

std::string WebSetupService::generateNonceTokenResult(const std::string& nonce, bool& outAuthorized)
{
    std::lock_guard<std::mutex> lock(_mtx);
    if (_status.mode == PortalMode::SoftApProvisioning || _status.mode == PortalMode::FallbackSoftAp) {
        outAuthorized = true;
        return "";
    }
    if (_pendingNonce != nonce) {
        _pendingNonce = nonce;
        ++_status.pendingNonceCount;
    }
    if (_status.browserAuthorized && !_status.token.empty()) {
        outAuthorized = true;
        return _status.token;
    }
    outAuthorized = false;
    return "";
}

void WebSetupService::authorizePendingBrowser()
{
    std::lock_guard<std::mutex> lock(_mtx);
    if (_status.mode == PortalMode::LanPortal || _status.mode == PortalMode::WifiConnected) {
        _status.browserAuthorized = true;
        _status.stateMsg          = "Browser authorized!";
    }
}

void WebSetupService::selectUseOffline()
{
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        auto& reg = hal::config::ConfigRegistry::instance();
        reg.setOfflineMode(true);
        reg.setAppConfiged(true);
    });
    {
        std::lock_guard<std::mutex> lock(_mtx);
        _status.offlineRequested = true;
        _status.stateMsg         = "Offline mode enabled";
    }
    stop(false);
}

void WebSetupService::acknowledgeConnected()
{
    {
        std::lock_guard<std::mutex> lock(_mtx);
        _status.finishedAndConnected = true;
    }
    stop(false);
}

void WebSetupService::enterLanPortalMode()
{
    std::lock_guard<std::mutex> lock(_mtx);
    if (_status.mode == PortalMode::WifiConnected) {
        _status.mode     = PortalMode::LanPortal;
        _status.stateMsg = "Scan QR or enter " + _status.url;
    }
}

void WebSetupService::generateSessionToken()
{
#ifdef ESP_PLATFORM
    static constexpr char kAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    char buf[7]                       = {0};
    for (int i = 0; i < 6; ++i) {
        buf[i] = kAlphabet[esp_random() % (sizeof(kAlphabet) - 1)];
    }
    _status.token = buf;
#else
    _status.token = "TEST01";
#endif
}

bool WebSetupService::startAuto()
{
#ifdef ESP_PLATFORM
    if (WifiManager::GetInstance().IsConnected()) {
        return startLan();
    }
    return startSoftAp();
#else
    return false;
#endif
}

#ifdef ESP_PLATFORM
void WebSetupService::wifiEventHandler(void* arg, esp_event_base_t, int32_t eventId, void* data)
{
    auto* self = static_cast<WebSetupService*>(arg);
    if (!self) return;

    if (eventId == WIFI_EVENT_STA_CONNECTED) {
        if (self->_isConnecting && self->_apEventGroup) {
            xEventGroupSetBits(self->_apEventGroup, kWifiConnBit);
        }
    } else if (eventId == WIFI_EVENT_STA_DISCONNECTED) {
        uint8_t reason = 0;
        if (data) {
            reason = static_cast<const wifi_event_sta_disconnected_t*>(data)->reason;
        }
        self->_lastDisconnReason = reason;
        if (self->_isConnecting && self->_apEventGroup) {
            xEventGroupSetBits(self->_apEventGroup, kWifiFailBit);
        }
    } else if (eventId == WIFI_EVENT_SCAN_DONE) {
        uint16_t num = 0;
        esp_wifi_scan_get_ap_num(&num);
        std::vector<wifi_ap_record_t> recs(num);
        if (num > 0) {
            esp_wifi_scan_get_ap_records(&num, recs.data());
            recs.resize(num);
        }
        std::lock_guard<std::mutex> lock(self->_mtx);
        self->_apRecords  = std::move(recs);
        self->_isScanning = false;
        if (self->_scanTimer && !self->_isConnecting && !self->_abortConnect) {
            esp_timer_start_once(self->_scanTimer, 12ULL * 1000000ULL);
        }
    }
}

void WebSetupService::ipEventHandler(void* arg, esp_event_base_t, int32_t eventId, void* data)
{
    auto* self = static_cast<WebSetupService*>(arg);
    if (!self || eventId != IP_EVENT_STA_GOT_IP) return;
    auto* evt = static_cast<ip_event_got_ip_t*>(data);
    char ipBuf[20];
    snprintf(ipBuf, sizeof(ipBuf), IPSTR, IP2STR(&evt->ip_info.ip));
    {
        std::lock_guard<std::mutex> lock(self->_mtx);
        self->_lastStaIp = ipBuf;
    }
    if (self->_isConnecting && self->_apEventGroup) {
        xEventGroupSetBits(self->_apEventGroup, kWifiConnBit | kWifiGotIpBit);
    }
}

bool WebSetupService::verifyWifiApsta(const std::string& ssid, const std::string& password, std::string& outIp,
                                      uint8_t& outChannel, std::string& outError)
{
    outIp.clear();
    outChannel = 0;
    outError.clear();
    if (ssid.empty() || ssid.size() > 32 || password.size() > 64) {
        outError = "SSID 1..32 B and password <= 64 B";
        return false;
    }

    if (_scanTimer) {
        esp_timer_stop(_scanTimer);
    }
    if (_isScanning) {
        esp_wifi_scan_stop();
        _isScanning = false;
    }

    uint8_t knownChannel = 0;
    {
        std::lock_guard<std::mutex> lock(_mtx);
        _lastStaIp.clear();
        _status.stateMsg = "Testing Wi-Fi: " + ssid;
        for (const auto& rec : _apRecords) {
            if (ssid == reinterpret_cast<const char*>(rec.ssid) && rec.primary >= 1 && rec.primary <= 14) {
                knownChannel = rec.primary;
                break;
            }
        }
    }

    constexpr int kMaxAttempts  = 2;
    constexpr int kRetryDelayMs = 2000;
    bool connected              = false;
    uint8_t lastReason          = 0;
    bool timedOutIp             = false;

    for (int attempt = 1; attempt <= kMaxAttempts && !connected && !_abortConnect; ++attempt) {
        if (attempt > 1) {
            for (int w = 0; w < kRetryDelayMs / 100 && !_abortConnect; ++w) {
                vTaskDelay(pdMS_TO_TICKS(100));
            }
            if (_abortConnect) break;
        }

        _isConnecting = false;
        esp_wifi_scan_stop();
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(100));
        xEventGroupClearBits(_apEventGroup, kWifiConnBit | kWifiFailBit | kWifiGotIpBit);
        _lastDisconnReason = 0;
        {
            std::lock_guard<std::mutex> lock(_mtx);
            _lastStaIp.clear();
        }
        _isConnecting = true;

        wifi_config_t wifiCfg{};
        std::memcpy(wifiCfg.sta.ssid, ssid.data(), std::min(ssid.size(), sizeof(wifiCfg.sta.ssid)));
        std::memcpy(wifiCfg.sta.password, password.data(), std::min(password.size(), sizeof(wifiCfg.sta.password)));
        if (attempt == 1 && knownChannel >= 1 && knownChannel <= 14) {
            wifiCfg.sta.channel     = knownChannel;
            wifiCfg.sta.scan_method = WIFI_FAST_SCAN;
        } else {
            wifiCfg.sta.channel     = 0;
            wifiCfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        }
        wifiCfg.sta.sort_method       = WIFI_CONNECT_AP_BY_SIGNAL;
        wifiCfg.sta.failure_retry_cnt = 1;
        wifiCfg.sta.pmf_cfg.capable   = true;
        wifiCfg.sta.pmf_cfg.required  = false;

        if (esp_wifi_set_config(WIFI_IF_STA, &wifiCfg) != ESP_OK || esp_wifi_connect() != ESP_OK) {
            _isConnecting = false;
            lastReason    = 0;
            continue;
        }

        const EventBits_t bits = xEventGroupWaitBits(
            _apEventGroup, kWifiConnBit | kWifiFailBit, pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
        if (bits & kWifiConnBit) {
            const EventBits_t ipBits = xEventGroupWaitBits(
                _apEventGroup, kWifiGotIpBit | kWifiFailBit, pdTRUE, pdFALSE, pdMS_TO_TICKS(8000));
            if (ipBits & kWifiGotIpBit) {
                std::lock_guard<std::mutex> lock(_mtx);
                outIp     = _lastStaIp;
                connected = !outIp.empty();
            }
            if (!connected) {
                lastReason = _lastDisconnReason;
                if (!(ipBits & kWifiFailBit)) {
                    timedOutIp = true;
                }
                esp_wifi_disconnect();
            }
        } else {
            lastReason = _lastDisconnReason;
            if (bits == 0) {
                esp_wifi_disconnect();
            }
        }
    }

    _isConnecting = false;
    if (connected) {
        wifi_ap_record_t ap{};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            outChannel = ap.primary;
        }
        esp_wifi_disconnect();
        return true;
    }

    if (lastReason != 0) {
        outError = describeWifiDisconnectReason(lastReason);
    } else if (timedOutIp) {
        outError = "Associated with router, but DHCP IP timed out";
    } else {
        outError = "Connection timed out (check SSID & 2.4 GHz)";
    }

    if (_scanTimer && !_abortConnect) {
        esp_timer_start_once(_scanTimer, 3ULL * 1000000ULL);
    }
    return false;
}

void WebSetupService::switchSoftApToStaAndEnterConnected(const std::string& expectedSsid, const std::string& fallbackIp)
{
    if (_abortConnect) return;

    {
        std::lock_guard<std::mutex> lock(_mtx);
        _status.mode      = PortalMode::SwitchingWifi;
        _status.apSsid.clear();
        _status.wifiState = "connecting";
        if (!expectedSsid.empty()) {
            _status.wifiSsid = expectedSsid;
        }
        _status.stateMsg = expectedSsid.empty() ? "Connecting to saved Wi-Fi..." : ("Connecting to " + expectedSsid + "...");
    }
    stopServerAndRadio();

    auto& wifiMgr = WifiManager::GetInstance();
    wifiMgr.StartStation();
    bool staOk = false;
    for (int i = 0; i < 60 && !_abortConnect; ++i) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (wifiMgr.IsConnected()) {
            staOk = true;
            break;
        }
    }

    if (_abortConnect) return;

    if (staOk) {
        const std::string actualSsid = wifiMgr.GetSsid();
        const std::string rawIp      = wifiMgr.GetIpAddress();
        const std::string staIp      = rawIp.empty() ? fallbackIp : rawIp;
        if (!startHttpServer()) {
            ESP_LOGW(TAG, "LAN HTTP portal restart failed after STA connect; status card still shown");
        }
        std::lock_guard<std::mutex> lock(_mtx);
        if (_status.token.empty()) {
            generateSessionToken();
        }
        _status.mode              = PortalMode::WifiConnected;
        _status.wifiState         = "connected";
        _status.wifiSsid          = actualSsid.empty() ? expectedSsid : actualSsid;
        _status.wifiIp            = staIp;
        _status.wifiError.clear();
        _status.browserAuthorized = true;
        _status.url               = staIp.empty() ? "" : ("http://" + staIp + "/");
        _status.qrPayload         = staIp.empty() ? "" : ("http://" + staIp + "/?t=" + _status.token);
        _status.stateMsg          = "Connected to " + _status.wifiSsid + "\nIP: " + staIp;
        _lastActivityMs           = nowMs();
        return;
    }

    startSoftAp();
    std::lock_guard<std::mutex> lock(_mtx);
    _status.mode      = PortalMode::FallbackSoftAp;
    _status.wifiState = "failed";
    _status.wifiSsid  = expectedSsid;
    _status.wifiIp.clear();
    _status.wifiError = "Router reconnect timed out";
    _status.stateMsg  = "Wi-Fi connect timed out — SoftAP active";
}

void WebSetupService::runSoftApConnectTask(std::string ssid, std::string password)
{
    vTaskDelay(pdMS_TO_TICKS(250));
    if (_abortConnect) return;

    std::string ip;
    uint8_t ch = 0;
    std::string err;
    if (!verifyWifiApsta(ssid, password, ip, ch, err)) {
        if (_abortConnect) return;
        std::lock_guard<std::mutex> lock(_mtx);
        _status.mode      = PortalMode::FallbackSoftAp;
        _status.wifiState = "failed";
        _status.wifiSsid  = ssid;
        _status.wifiIp.clear();
        _status.wifiError = err.empty() ? "Could not connect (check password and 2.4 GHz)" : err;
        _status.stateMsg  = "Failed: " + _status.wifiError;
        return;
    }

    if (_abortConnect) return;

    std::string saveErr;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        syncWifiStoreAdd(ssid, password, ch, saveErr);
    });
    if (!saveErr.empty()) {
        std::lock_guard<std::mutex> lock(_mtx);
        _status.mode      = PortalMode::FallbackSoftAp;
        _status.wifiState = "failed";
        _status.wifiSsid  = ssid;
        _status.wifiIp.clear();
        _status.wifiError = saveErr;
        _status.stateMsg  = "Save failed: " + saveErr;
        return;
    }

    {
        std::lock_guard<std::mutex> lock(_mtx);
        if (_status.token.empty()) {
            generateSessionToken();
        }
        _status.wifiState         = "connected";
        _status.wifiSsid          = ssid;
        _status.wifiIp            = ip;
        _status.wifiError.clear();
        _status.browserAuthorized = true;
        _status.url               = ip.empty() ? "" : ("http://" + ip + "/");
        _status.qrPayload         = ip.empty() ? "" : ("http://" + ip + "/?t=" + _status.token);
        _status.stateMsg          = "Verified! IP: " + ip;
        _lastActivityMs           = nowMs();
    }

    // Keep SoftAP alive briefly so the polling browser receives "connected" + IP + LAN URL before handoff.
    for (int i = 0; i < 15 && !_abortConnect; ++i) {
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    switchSoftApToStaAndEnterConnected(ssid, ip);
}

void WebSetupService::runLanSwitchTask(std::string ssid, std::string password)
{
    vTaskDelay(pdMS_TO_TICKS(300));  // Drain HTTP response socket cleanly.
    if (_abortConnect) return;

    auto& wifiMgr  = WifiManager::GetInstance();
    auto& ssidMgr  = SsidManager::GetInstance();
    const std::string prevDefault = ssidMgr.GetSsidList().empty() ? "" : ssidMgr.GetSsidList().front().ssid;

    std::string err;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        syncWifiStoreAdd(ssid, password, 0, err);
    });
    if (!err.empty()) {
        std::lock_guard<std::mutex> lock(_mtx);
        _status.mode      = PortalMode::LanPortal;
        _status.wifiState = "failed";
        _status.wifiSsid  = ssid;
        _status.wifiError = err;
        _status.stateMsg  = "Save failed: " + err;
        return;
    }

    wifiMgr.StopStation();
    wifiMgr.StartStation();

    bool ok = false;
    for (int i = 0; i < 90 && !_abortConnect; ++i) {
        vTaskDelay(pdMS_TO_TICKS(200));
        if (wifiMgr.IsConnected() && wifiMgr.GetSsid() == ssid) {
            ok = true;
            break;
        }
    }

    if (_abortConnect) return;

    if (ok) {
        std::lock_guard<std::mutex> lock(_mtx);
        const std::string ip = wifiMgr.GetIpAddress();
        _status.mode         = PortalMode::WifiConnected;
        _status.wifiState    = "connected";
        _status.wifiSsid     = ssid;
        _status.wifiIp       = ip;
        _status.wifiError.clear();
        _status.url          = "http://" + ip + "/";
        _status.qrPayload    = "http://" + ip + "/?t=" + _status.token;
        _status.stateMsg     = "Connected to " + ssid + "\nIP: " + ip;
        _lastActivityMs      = nowMs();
        return;
    }

    // Remove or demote failing network before falling back cleanly to previous or SoftAP.
    if (!prevDefault.empty() && prevDefault != ssid) {
        hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
            const auto& list = SsidManager::GetInstance().GetSsidList();
            for (size_t i = 0; i < list.size(); ++i) {
                if (list[i].ssid == prevDefault) {
                    SsidManager::GetInstance().SetDefaultSsid(static_cast<int>(i));
                    break;
                }
            }
        });
        wifiMgr.StopStation();
        wifiMgr.StartStation();
        for (int i = 0; i < 50 && !_abortConnect; ++i) {
            vTaskDelay(pdMS_TO_TICKS(200));
            if (wifiMgr.IsConnected()) {
                std::lock_guard<std::mutex> lock(_mtx);
                const std::string ip       = wifiMgr.GetIpAddress();
                const std::string restored = wifiMgr.GetSsid();
                _status.mode               = PortalMode::LanPortal;
                _status.wifiState          = "failed";
                _status.wifiSsid           = ssid;
                _status.wifiIp             = ip;
                _status.wifiError          = "Could not connect to \"" + ssid + "\"; restored \"" + restored + "\"";
                _status.url                = "http://" + ip + "/";
                _status.qrPayload          = "http://" + ip + "/?t=" + _status.token;
                _status.stateMsg           = "Failed \"" + ssid + "\"; back on " + restored;
                return;
            }
        }
    }

    if (_abortConnect) return;

    // Neither new nor previous Wi-Fi succeeded: switch seamlessly into reactive SoftAP mode.
    startSoftAp();
    std::lock_guard<std::mutex> lock(_mtx);
    _status.mode      = PortalMode::FallbackSoftAp;
    _status.wifiState = "failed";
    _status.wifiSsid  = ssid;
    _status.wifiIp.clear();
    _status.wifiError = "Wi-Fi switch failed — SoftAP active";
    _status.stateMsg  = "Wi-Fi switch failed — SoftAP active";
}
#endif

bool WebSetupService::startSoftAp()
{
#ifndef ESP_PLATFORM
    return false;
#else
    GetHAL().ensureWifiInitialized();
    stop(false);
    _abortConnect = false;
    _abortConnect = false;

    WifiManager::GetInstance().StopStation();

    std::unique_lock<std::mutex> lock(_mtx);
    if (!_apEventGroup) {
        _apEventGroup = xEventGroupCreate();
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &WebSetupService::wifiEventHandler,
                                                        this, &_wifiEvtInst));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &WebSetupService::ipEventHandler,
                                                        this, &_ipEvtInst));

    _staProbeNetif = esp_netif_create_default_wifi_sta();
    _apNetif      = esp_netif_create_default_wifi_ap();
    esp_netif_ip_info_t ipInfo{};
    IP4_ADDR(&ipInfo.ip, 192, 168, 4, 1);
    IP4_ADDR(&ipInfo.gw, 192, 168, 4, 1);
    IP4_ADDR(&ipInfo.netmask, 255, 255, 255, 0);
    esp_netif_dhcps_stop(_apNetif);
    esp_netif_set_ip_info(_apNetif, &ipInfo);
    esp_netif_dhcps_start(_apNetif);

    _dnsServer = std::make_unique<DnsServer>();
    _dnsServer->Start(ipInfo.gw);

    uint8_t mac[6]{};
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    const std::string prefix = hal::config::sanitizeApPrefix(GetHAL().getRobotName());
    char ssidBuf[33];
    snprintf(ssidBuf, sizeof(ssidBuf), "%.*s-%02X%02X", 26, prefix.c_str(), mac[4], mac[5]);

    wifi_config_t wifiCfg{};
    std::strncpy(reinterpret_cast<char*>(wifiCfg.ap.ssid), ssidBuf, sizeof(wifiCfg.ap.ssid) - 1);
    wifiCfg.ap.ssid_len       = static_cast<uint8_t>(std::strlen(ssidBuf));
    wifiCfg.ap.max_connection = 4;
    wifiCfg.ap.authmode       = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifiCfg));
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_band_mode(WIFI_BAND_MODE_2G_ONLY));

    esp_timer_create_args_t timerArgs{};
    timerArgs.callback              = [](void* arg) {
        auto* self = static_cast<WebSetupService*>(arg);
        if (!self->_isConnecting) {
            self->_isScanning = true;
            esp_wifi_scan_start(nullptr, false);
        }
    };
    timerArgs.arg                   = this;
    timerArgs.dispatch_method       = ESP_TIMER_TASK;
    timerArgs.name                  = "websetup_scan";
    timerArgs.skip_unhandled_events = false;
    ESP_ERROR_CHECK(esp_timer_create(&timerArgs, &_scanTimer));

    _isScanning = true;
    esp_wifi_scan_start(nullptr, false);

    _status                     = PortalStatus{};
    _status.mode                = PortalMode::SoftApProvisioning;
    _status.apSsid              = ssidBuf;
    _status.url                 = "http://192.168.4.1/";
    _status.qrPayload           = "WIFI:T:nopass;S:" + _status.apSsid + ";;";
    _status.browserAuthorized   = true;
    _status.stateMsg            = "Scan QR to connect to hotspot";
    _lastActivityMs             = nowMs();

    if (!startHttpServer()) {
        _status.mode = PortalMode::Stopped;
        lock.unlock();
        stopServerAndRadio();
        return false;
    }

    ESP_LOGI(TAG, "SoftAP captive setup ready: SSID=%s", ssidBuf);
    return true;
#endif
}

bool WebSetupService::startLan()
{
#ifndef ESP_PLATFORM
    return false;
#else
    GetHAL().ensureWifiInitialized();
    stop(false);
    _abortConnect = false;

    auto& wifiMgr = WifiManager::GetInstance();
    if (!wifiMgr.IsConnected()) {
        return startSoftAp();
    }

    std::lock_guard<std::mutex> lock(_mtx);
    _pendingNonce.clear();
    _status                   = PortalStatus{};
    _status.mode              = PortalMode::LanPortal;
    generateSessionToken();
    const std::string ip      = wifiMgr.GetIpAddress();
    _status.url               = "http://" + ip + "/";
    _status.qrPayload         = "http://" + ip + "/?t=" + _status.token;
    _status.stateMsg          = "Scan QR or enter " + _status.url;
    _lastActivityMs           = nowMs();

    if (!startHttpServer()) {
        _status.mode = PortalMode::Stopped;
        return false;
    }

    ESP_LOGI(TAG, "LAN Web Setup ready at %s", _status.qrPayload.c_str());
    return true;
#endif
}

bool WebSetupService::startHttpServer()
{
#ifndef ESP_PLATFORM
    return false;
#else
    httpd_config_t cfg    = HTTPD_DEFAULT_CONFIG();
    cfg.server_port       = 80;
    cfg.stack_size        = 6144;
    cfg.max_uri_handlers  = 28;
    cfg.max_open_sockets  = 6;
    cfg.lru_purge_enable  = true;
    cfg.recv_wait_timeout = 12;
    cfg.send_wait_timeout = 12;
    cfg.task_priority     = 4;
    cfg.uri_match_fn      = httpd_uri_match_wildcard;

    if (httpd_start(&_server, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start httpd on :80");
        _server = nullptr;
        return false;
    }

    auto registerRoute = [&](const char* uri, httpd_method_t m, esp_err_t (*fn)(httpd_req_t*)) {
        httpd_uri_t u{uri, m, fn, this};
        httpd_register_uri_handler(_server, &u);
    };

    registerRoute("/", HTTP_GET, handleRoot);
    registerRoute("/api/config", HTTP_GET, handleGetConfig);
    registerRoute("/api/auth/poll", HTTP_GET, handleAuthPoll);
    registerRoute("/api/config", HTTP_POST, handlePostConfig);
    registerRoute("/api/config/export", HTTP_GET, handleGetExport);
    registerRoute("/api/config/import", HTTP_POST, handlePostImport);
    registerRoute("/api/sd/export", HTTP_POST, handlePostSdExport);
    registerRoute("/api/sd/import", HTTP_POST, handlePostSdImport);
    registerRoute("/api/reboot", HTTP_POST, handlePostReboot);

    registerRoute("/api/wifi/scan", HTTP_GET, [](httpd_req_t* req) -> esp_err_t {
        auto* svc = static_cast<WebSetupService*>(req->user_ctx);
        svc->touchActivity();

        std::string refreshVal;
        const bool wantRefresh = readQueryParam(req, "refresh", refreshVal) && refreshVal == "1";
        const PortalStatus st  = svc->getStatus();
        const bool isLanSta    = (st.mode == PortalMode::LanPortal || st.mode == PortalMode::WifiConnected);

        std::vector<wifi_ap_record_t> list;
        if (isLanSta) {
            wifi_scan_config_t sc{};
            esp_wifi_scan_start(&sc, true);
            uint16_t num = 0;
            esp_wifi_scan_get_ap_num(&num);
            list.resize(num);
            if (num > 0) {
                esp_wifi_scan_get_ap_records(&num, list.data());
                list.resize(num);
            }
        } else {
            if (!svc->_isConnecting) {
                if ((wantRefresh || svc->_apRecords.empty()) && !svc->_isScanning) {
                    if (svc->_scanTimer) esp_timer_stop(svc->_scanTimer);
                    svc->_isScanning = true;
                    if (esp_wifi_scan_start(nullptr, false) != ESP_OK) {
                        svc->_isScanning = false;
                    }
                }
                for (int i = 0; i < 35 && svc->_isScanning && !svc->_isConnecting; ++i) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
            }
            std::lock_guard<std::mutex> lock(svc->_mtx);
            list = svc->_apRecords;
        }

        cJSON* root = cJSON_CreateObject();
        cJSON* arr  = cJSON_AddArrayToObject(root, "aps");
        for (const auto& rec : list) {
            const char* ss = reinterpret_cast<const char*>(rec.ssid);
            if (!ss || ss[0] == '\0') continue;
            cJSON* obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "ssid", ss);
            cJSON_AddNumberToObject(obj, "rssi", rec.rssi);
            cJSON_AddStringToObject(obj, "auth", authModeName(rec.authmode));
            cJSON_AddItemToArray(arr, obj);
        }
        char* printed = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        std::string body = printed ? printed : R"({"aps":[]})";
        if (printed) cJSON_free(printed);
        return sendJsonResponse(req, "200 OK", body);
    });

    registerRoute("/api/wifi/status", HTTP_GET, [](httpd_req_t* req) -> esp_err_t {
        auto* svc = static_cast<WebSetupService*>(req->user_ctx);
        svc->touchActivity();
        const PortalStatus st = svc->getStatus();
        const bool authorized = isAuthorizedRequest(req, st, false);

        const char* modeStr = "lan";
        if (st.mode == PortalMode::SoftApProvisioning || st.mode == PortalMode::FallbackSoftAp) {
            modeStr = "softap";
        } else if (st.mode == PortalMode::SwitchingWifi) {
            modeStr = "switching";
        } else if (st.mode == PortalMode::WifiConnected) {
            modeStr = "connected";
        } else if (st.mode == PortalMode::Stopped) {
            modeStr = "stopped";
        }

        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "mode", modeStr);
        cJSON_AddStringToObject(root, "wifi_state", st.wifiState.c_str());
        cJSON_AddStringToObject(root, "ssid", st.wifiSsid.c_str());
        cJSON_AddStringToObject(root, "ip", st.wifiIp.c_str());
        cJSON_AddStringToObject(root, "error", st.wifiError.c_str());
        cJSON_AddStringToObject(root, "state_msg", st.stateMsg.c_str());
        cJSON_AddStringToObject(root, "url", st.url.c_str());
        if (authorized && !st.qrPayload.empty()) {
            cJSON_AddStringToObject(root, "portal_url", st.qrPayload.c_str());
        }
        char* printed = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        std::string body = printed ? printed : R"({"wifi_state":"idle"})";
        if (printed) cJSON_free(printed);
        return sendJsonResponse(req, "200 OK", body);
    });

    registerRoute("/api/wifi/test", HTTP_POST, [](httpd_req_t* req) -> esp_err_t {
        auto* svc = static_cast<WebSetupService*>(req->user_ctx);
        svc->touchActivity();
        const PortalStatus st = svc->getStatus();
        if (!isAuthorizedRequest(req, st, false)) {
            return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
        }
        if ((st.mode != PortalMode::SoftApProvisioning && st.mode != PortalMode::FallbackSoftAp) ||
            svc->_apEventGroup == nullptr) {
            return sendErrorJson(req, "409 Conflict", "not_softap", "Wi-Fi test is only available in SoftAP mode");
        }
        std::string ssid, pw;
        if (parseWifiCredsRequest(req, ssid, pw) != ESP_OK) {
            return ESP_OK;
        }

        std::string ip, verifyErr;
        uint8_t ch = 0;
        if (!svc->verifyWifiApsta(ssid, pw, ip, ch, verifyErr)) {
            std::lock_guard<std::mutex> lock(svc->_mtx);
            svc->_status.stateMsg = "Wi-Fi test failed: " + ssid;
            return sendErrorJson(req, "409 Conflict", "wifi_auth_failed",
                                 verifyErr.empty() ? "Could not connect to Wi-Fi (check password and 2.4 GHz band)"
                                                   : verifyErr);
        }

        std::string saveErr;
        hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
            syncWifiStoreAdd(ssid, pw, ch, saveErr);
        });
        if (!saveErr.empty()) {
            return sendErrorJson(req, "507 Insufficient Storage", "nvs_full", saveErr);
        }

        {
            std::lock_guard<std::mutex> lock(svc->_mtx);
            svc->_status.stateMsg = "Verified: " + ssid;
        }
        cJSON* ok = cJSON_CreateObject();
        cJSON_AddBoolToObject(ok, "ok", true);
        cJSON_AddStringToObject(ok, "ip", ip.empty() ? "0.0.0.0" : ip.c_str());
        char* printed = cJSON_PrintUnformatted(ok);
        cJSON_Delete(ok);
        std::string body = printed ? printed : R"({"ok":true,"ip":""})";
        if (printed) cJSON_free(printed);
        return sendJsonResponse(req, "200 OK", body);
    });

    registerRoute("/api/wifi/connect", HTTP_POST, [](httpd_req_t* req) -> esp_err_t {
        auto* svc = static_cast<WebSetupService*>(req->user_ctx);
        svc->touchActivity();
        const PortalStatus st = svc->getStatus();
        if (!isAuthorizedRequest(req, st, false)) {
            return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
        }
        if (st.mode == PortalMode::SwitchingWifi) {
            return sendErrorJson(req, "409 Conflict", "wifi_busy", "Wi-Fi connection already in progress");
        }
        std::string ssid, pw;
        if (parseWifiCredsRequest(req, ssid, pw) != ESP_OK) {
            return ESP_OK;
        }
        if (!hal::config::SafeNvs::instance().hasRoomFor(12)) {
            return sendErrorJson(req, "507 Insufficient Storage", "nvs_full", "Insufficient NVS entries");
        }

        {
            std::lock_guard<std::mutex> lock(svc->_mtx);
            svc->_abortConnect     = false;
            svc->_status.mode      = PortalMode::SwitchingWifi;
            svc->_status.wifiState = "connecting";
            svc->_status.wifiSsid  = ssid;
            svc->_status.wifiIp.clear();
            svc->_status.wifiError.clear();
            svc->_status.stateMsg  = "Testing & connecting: " + ssid;
        }
        sendJsonResponse(req, "200 OK", R"({"status":"connecting"})");

        struct ConnectArgs {
            WebSetupService* svc;
            std::string ssid;
            std::string pw;
        };
        auto* args = new ConnectArgs{svc, std::move(ssid), std::move(pw)};
        svc->_bgTasksActive.fetch_add(1);
        if (xTaskCreateWithCaps(
                [](void* ctx) {
                    auto* a = static_cast<ConnectArgs*>(ctx);
                    a->svc->runSoftApConnectTask(a->ssid, a->pw);
                    a->svc->_bgTasksActive.fetch_sub(1);
                    delete a;
                    vTaskDelete(nullptr);
                },
                "wifi_ap_conn", 6144, args, 4, nullptr, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            svc->_bgTasksActive.fetch_sub(1);
            delete args;
        }
        return ESP_OK;
    });

    registerRoute("/api/wifi/switch", HTTP_POST, [](httpd_req_t* req) -> esp_err_t {
        auto* svc = static_cast<WebSetupService*>(req->user_ctx);
        svc->touchActivity();
        const PortalStatus st = svc->getStatus();
        if (!isAuthorizedRequest(req, st, false)) {
            return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
        }
        if (st.mode == PortalMode::SwitchingWifi) {
            return sendErrorJson(req, "409 Conflict", "wifi_busy", "Wi-Fi switch already in progress");
        }
        std::string ssid, pw;
        if (parseWifiCredsRequest(req, ssid, pw) != ESP_OK) {
            return ESP_OK;
        }
        if (!hal::config::SafeNvs::instance().hasRoomFor(12)) {
            return sendErrorJson(req, "507 Insufficient Storage", "nvs_full", "Insufficient NVS entries");
        }

        {
            std::lock_guard<std::mutex> lock(svc->_mtx);
            svc->_abortConnect     = false;
            svc->_status.mode      = PortalMode::SwitchingWifi;
            svc->_status.wifiState = "connecting";
            svc->_status.wifiSsid  = ssid;
            svc->_status.wifiIp.clear();
            svc->_status.wifiError.clear();
            svc->_status.stateMsg  = "Switching to " + ssid + "...";
        }
        sendJsonResponse(req, "200 OK", R"({"status":"switching"})");

        struct SwitchArgs {
            WebSetupService* svc;
            std::string ssid;
            std::string pw;
        };
        auto* args = new SwitchArgs{svc, std::move(ssid), std::move(pw)};
        svc->_bgTasksActive.fetch_add(1);
        if (xTaskCreateWithCaps(
                [](void* ctx) {
                    auto* a = static_cast<SwitchArgs*>(ctx);
                    a->svc->runLanSwitchTask(a->ssid, a->pw);
                    a->svc->_bgTasksActive.fetch_sub(1);
                    delete a;
                    vTaskDelete(nullptr);
                },
                "wifi_switch", 6144, args, 4, nullptr, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            svc->_bgTasksActive.fetch_sub(1);
            delete args;
        }
        return ESP_OK;
    });

    registerRoute("/api/wifi/softap", HTTP_POST, [](httpd_req_t* req) -> esp_err_t {
        auto* svc = static_cast<WebSetupService*>(req->user_ctx);
        svc->touchActivity();
        if (!isAuthorizedRequest(req, svc->getStatus(), false)) {
            return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
        }
        sendJsonResponse(req, "200 OK", R"({"status":"starting_softap"})");
        svc->_abortConnect = false;
        svc->_bgTasksActive.fetch_add(1);
        if (xTaskCreateWithCaps(
                [](void* ctx) {
                    auto* s = static_cast<WebSetupService*>(ctx);
                    vTaskDelay(pdMS_TO_TICKS(300));
                    if (!s->_abortConnect.load()) {
                        s->startSoftAp();
                    }
                    s->_bgTasksActive.fetch_sub(1);
                    vTaskDelete(nullptr);
                },
                "wifi_softap", 6144, svc, 4, nullptr, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            svc->_bgTasksActive.fetch_sub(1);
        }
        return ESP_OK;
    });

    registerRoute("/api/wifi/finish", HTTP_POST, [](httpd_req_t* req) -> esp_err_t {
        auto* svc = static_cast<WebSetupService*>(req->user_ctx);
        svc->touchActivity();
        const PortalStatus st = svc->getStatus();
        if (!isAuthorizedRequest(req, st, false)) {
            return sendErrorJson(req, "403 Forbidden", "token_required", "Valid X-Setup-Token required");
        }
        if (st.mode == PortalMode::SwitchingWifi) {
            return sendErrorJson(req, "409 Conflict", "wifi_busy", "Wi-Fi switch already in progress");
        }
        const auto ssids = SsidManager::GetInstance().GetSsidList();
        if (ssids.empty()) {
            return sendErrorJson(req, "409 Conflict", "no_saved_wifi", "Save and test a Wi-Fi network first");
        }
        const std::string primarySsid = ssids.front().ssid;
        hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
            auto& reg = hal::config::ConfigRegistry::instance();
            reg.setOfflineMode(false);
            reg.setAppConfiged(true);
        });
        {
            std::lock_guard<std::mutex> lock(svc->_mtx);
            svc->_abortConnect     = false;
            svc->_status.mode      = PortalMode::SwitchingWifi;
            svc->_status.wifiState = "connecting";
            svc->_status.wifiSsid  = primarySsid;
            svc->_status.stateMsg  = "Connecting to " + primarySsid + "...";
        }
        sendJsonResponse(req, "200 OK", R"({"ok":true})");

        struct FinishArgs {
            WebSetupService* svc;
            std::string ssid;
        };
        auto* args = new FinishArgs{svc, primarySsid};
        svc->_bgTasksActive.fetch_add(1);
        if (xTaskCreateWithCaps(
                [](void* ctx) {
                    auto* a = static_cast<FinishArgs*>(ctx);
                    vTaskDelay(pdMS_TO_TICKS(300));
                    if (!a->svc->_abortConnect.load()) {
                        a->svc->switchSoftApToStaAndEnterConnected(a->ssid, "");
                    }
                    a->svc->_bgTasksActive.fetch_sub(1);
                    delete a;
                    vTaskDelete(nullptr);
                },
                "wifi_finish", 6144, args, 4, nullptr, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
            svc->_bgTasksActive.fetch_sub(1);
            delete args;
        }
        return ESP_OK;
    });

    static constexpr const char* kCaptiveUrls[] = {
        "/hotspot-detect.html",
        "/generate_204*",
        "/mobile/status.php",
        "/check_network_status.txt",
        "/ncsi.txt",
        "/connecttest.txt",
        "/fwlink/*",
        "/connectivity-check.html",
        "/success.txt",
        "/portal.html",
        "/library/test/success.html",
    };
    for (const char* u : kCaptiveUrls) {
        registerRoute(u, HTTP_GET, handleCaptiveRedirect);
    }
    return true;
#endif
}

void WebSetupService::stopServerAndRadio(bool* outWasSoftAp)
{
#ifdef ESP_PLATFORM
    httpd_handle_t srv                     = nullptr;
    esp_timer_handle_t scanTimer           = nullptr;
    std::unique_ptr<DnsServer> dnsServer;
    esp_event_handler_instance_t wifiEvt   = nullptr;
    esp_event_handler_instance_t ipEvt     = nullptr;
    esp_netif_t* apNetif                   = nullptr;
    esp_netif_t* staProbeNetif             = nullptr;

    {
        std::lock_guard<std::mutex> lock(_mtx);
        srv           = _server;
        _server       = nullptr;
        scanTimer     = _scanTimer;
        _scanTimer    = nullptr;
        dnsServer     = std::move(_dnsServer);
        wifiEvt       = _wifiEvtInst;
        _wifiEvtInst  = nullptr;
        ipEvt         = _ipEvtInst;
        _ipEvtInst    = nullptr;
        apNetif       = _apNetif;
        _apNetif      = nullptr;
        staProbeNetif = _staProbeNetif;
        _staProbeNetif = nullptr;
    }

    if (outWasSoftAp) {
        *outWasSoftAp = (apNetif != nullptr);
    }
    if (srv) {
        httpd_stop(srv);
    }
    if (scanTimer) {
        esp_timer_stop(scanTimer);
        esp_timer_delete(scanTimer);
    }
    if (dnsServer) {
        dnsServer->Stop();
        dnsServer.reset();
    }
    if (wifiEvt) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifiEvt);
    }
    if (ipEvt) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ipEvt);
    }
    if (apNetif || staProbeNetif) {
        esp_wifi_stop();
    }
    if (apNetif) {
        esp_netif_destroy_default_wifi(apNetif);
    }
    if (staProbeNetif) {
        esp_netif_destroy_default_wifi(staProbeNetif);
    }
#else
    if (outWasSoftAp) *outWasSoftAp = false;
#endif
}

void WebSetupService::stop(bool reconnectStaIfSaved)
{
#ifdef ESP_PLATFORM
    _abortConnect = true;
    _isConnecting = false;
    if (_apEventGroup) {
        xEventGroupSetBits(_apEventGroup, kWifiFailBit);
    }
    for (int i = 0; i < 60 && _bgTasksActive.load() > 0; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    bool wasSoftAp = false;
    stopServerAndRadio(&wasSoftAp);
    {
        std::lock_guard<std::mutex> lock(_mtx);
        _status.mode = PortalMode::Stopped;
        _pendingNonce.clear();
    }
    if (reconnectStaIfSaved && wasSoftAp && !GetHAL().isOfflineMode() && !SsidManager::GetInstance().GetSsidList().empty()) {
        WifiManager::GetInstance().StartStation();
    }
#else
    (void)reconnectStaIfSaved;
    std::lock_guard<std::mutex> lock(_mtx);
    _status.mode = PortalMode::Stopped;
#endif
}

void WebSetupService::tick()
{
#ifdef ESP_PLATFORM
    bool expired = false;
    {
        std::lock_guard<std::mutex> lock(_mtx);
        if (_status.mode != PortalMode::Stopped && _status.mode != PortalMode::SwitchingWifi && !_isConnecting) {
            if (_lastActivityMs != 0 && (nowMs() - _lastActivityMs) >= kInactivityTimeoutMs) {
                expired = true;
            }
        }
    }
    if (expired) {
        ESP_LOGI(TAG, "WebSetup inactivity timeout (10 min); closing portal");
        stop(true);
    }
#endif
}

}  // namespace hal::web_setup
