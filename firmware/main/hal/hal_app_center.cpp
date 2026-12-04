/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include "config/config_registry.h"
#include "storage/sd_storage_service.h"
#include "utils/ota/ota.h"
#include "utils/secret_logic/secret_logic.h"
#include <mooncake_log.h>
#include <board.h>
#include <cJSON.h>
#include <algorithm>
#include <cstdio>
#include <dirent.h>
#include <memory>
#include <sys/stat.h>

static const std::string_view _tag = "HAL-AppCenter";

static constexpr const char *kSdAppsDir = "/sd/apps";

static int source_str_to_int(std::string_view src)
{
    if (src == "Community") return 1;
    if (src == "SD") return 2;
    return 0;
}

static const char *source_int_to_str(int source)
{
    switch (std::clamp(source, 0, 2)) {
        case 1: return "Community";
        case 2: return "SD";
        case 0:
        default: return "Official";
    }
}

int Hal::getAppStoreSource()
{
    return source_str_to_int(hal::config::ConfigRegistry::instance().loadAppCenterConfig().source);
}

void Hal::setAppStoreSource(int source)
{
    auto &reg = hal::config::ConfigRegistry::instance();
    auto cfg  = reg.loadAppCenterConfig();
    cfg.source = source_int_to_str(source);
    std::string err;
    reg.saveAppCenterConfig(cfg, err);
}

bool Hal::isCustomAppStoreEnabled()
{
    return getAppStoreSource() == 1;
}

void Hal::setCustomAppStoreEnabled(bool enabled)
{
    setAppStoreSource(enabled ? 1 : 0);
}

std::string Hal::getCustomAppStoreUrl()
{
    return hal::config::ConfigRegistry::instance().loadAppCenterConfig().customUrl;
}

void Hal::setCustomAppStoreUrl(std::string_view url)
{
    auto &reg = hal::config::ConfigRegistry::instance();
    auto cfg  = reg.loadAppCenterConfig();
    cfg.customUrl = hal::config::truncateUtf8Bytes(url, hal::config::kMaxCustomUrlBytes);
    std::string err;
    reg.saveAppCenterConfig(cfg, err);
}

static std::string get_app_info_list_url(Hal &hal)
{
    if (hal.getAppStoreSource() == 1) {
        return hal.getCustomAppStoreUrl();
    }
    return secret_logic::get_server_url() + "/stackChan/apps";
}

static app_center::AppInfoList_t fetch_sd_app_list()
{
    app_center::AppInfoList_t app_list;
    auto sd_lease = hal::storage::SdStorageService::instance().acquireMount(12000, 2000);
    if (!sd_lease.ok()) {
        mclog::tagWarn(_tag, "microSD unavailable for /sd/apps scan ({})",
                       hal::storage::mountResultMessage(sd_lease.result()));
        return app_list;
    }

    DIR *dir = opendir(kSdAppsDir);
    if (dir) {
        struct dirent *ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
            std::string fname = ent->d_name;
            if (fname.size() <= 4 || fname.substr(fname.size() - 4) != ".bin") {
                continue;
            }
            std::string full_path = std::string(kSdAppsDir) + "/" + fname;
            struct stat fst       = {};
            long kb               = 0;
            if (stat(full_path.c_str(), &fst) == 0) {
                kb = static_cast<long>(fst.st_size / 1024);
            }
            app_center::AppInfo_t info;
            info.name        = fname.substr(0, fname.size() - 4);
            info.version     = "SD";
            char desc[96];
            std::snprintf(desc, sizeof(desc), "Offline MicroSD firmware (%ld KB) from /sd/apps/%s", kb, fname.c_str());
            info.description = desc;
            info.firmwareUrl = "sd://" + full_path;
            app_list.push_back(std::move(info));
        }
        closedir(dir);
    }

    std::sort(app_list.begin(), app_list.end(),
              [](const app_center::AppInfo_t &a, const app_center::AppInfo_t &b) { return a.name < b.name; });
    return app_list;
}

static const char *get_json_string(cJSON *item, std::initializer_list<const char *> keys)
{
    for (const auto *key : keys) {
        cJSON *value = cJSON_GetObjectItemCaseSensitive(item, key);
        if (cJSON_IsString(value) && value->valuestring != nullptr) {
            return value->valuestring;
        }
    }

    return nullptr;
}

app_center::AppInfoList_t Hal::fetchAppList()
{
    if (getAppStoreSource() == 2) {
        return fetch_sd_app_list();
    }

    app_center::AppInfoList_t app_list;
    auto &board  = Board::GetInstance();
    auto network = board.GetNetwork();

    const std::string url = get_app_info_list_url(*this);
    mclog::tagInfo(_tag, "fetching app list from: {}", url);

    auto http = network->CreateHttp(0);
    if (!http->Open("GET", url)) {
        mclog::tagError(_tag, "failed to open http connection");
        return app_list;
    }

    const auto status = http->GetStatusCode();
    if (!status || *status != 200) {
        mclog::tagError(_tag, "failed to fetch app list, status code: {}", status.value_or(-1));
        http->Close();
        return app_list;
    }

    std::string data = http->ReadAll();
    http->Close();

    cJSON *root = cJSON_Parse(data.c_str());
    if (root == NULL) {
        mclog::tagError(_tag, "failed to parse json response");
        return app_list;
    }

    cJSON *app_array = nullptr;
    if (cJSON_IsArray(root)) {
        app_array = root;
    } else if (cJSON_IsObject(root)) {
        cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
        if (cJSON_IsNumber(code) && code->valueint != 0) {
            cJSON *message = cJSON_GetObjectItemCaseSensitive(root, "message");
            mclog::tagError(_tag, "failed to fetch app list, code: {}, message: {}", code->valueint,
                            cJSON_IsString(message) ? message->valuestring : "unknown");
            cJSON_Delete(root);
            return app_list;
        }

        app_array = cJSON_GetObjectItemCaseSensitive(root, "data");
        if (!cJSON_IsArray(app_array)) {
            mclog::tagError(_tag, "invalid app list response: data is not an array");
            cJSON_Delete(root);
            return app_list;
        }
    }

    if (cJSON_IsArray(app_array)) {
        cJSON *item = NULL;
        cJSON_ArrayForEach(item, app_array)
        {
            app_center::AppInfo_t info;

            if (const char *name = get_json_string(item, {"appName", "name"})) {
                info.name = name;
            }

            if (const char *version = get_json_string(item, {"version", "appVersion"})) {
                info.version = version;
            }

            if (const char *icon = get_json_string(item, {"iconUrl", "appIcon", "icon"})) {
                info.iconUrl = icon;
            }

            if (const char *desc = get_json_string(item, {"description", "appDescription", "desc"})) {
                info.description = desc;
            }

            if (const char *fw_url = get_json_string(item, {"firmwareUrl", "downloadUrl", "otaUrl", "url"})) {
                info.firmwareUrl = fw_url;
            }

            app_list.push_back(info);
        }
    } else {
        mclog::tagError(_tag, "invalid app list response: unexpected json shape");
    }

    cJSON_Delete(root);
    return app_list;
}

static std::function<void(int)> _on_progress = nullptr;
static void ota_callback(int progress)
{
    if (_on_progress) {
        _on_progress(progress);
    }
}

bool Hal::launchApp(std::string_view url, std::function<void(int)> onProgress)
{
    mclog::tagInfo(_tag, "launching app from url: {}", url);
    _on_progress = onProgress;

    if (url.rfind("sd://", 0) == 0) {
        auto sd_lease = hal::storage::SdStorageService::instance().acquireMount(12000, 2000);
        if (!sd_lease.ok()) {
            return false;
        }
        std::string filepath(url.substr(5));
        return start_ota_from_file(filepath.c_str(), ota_callback);
    }

    return start_ota_update(url.data(), ota_callback);
}
