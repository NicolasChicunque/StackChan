/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "hal.h"
#include "config/config_registry.h"
#include "config/safe_nvs.h"

#include <esp_ota_ops.h>
#include <esp_system.h>
#include <mooncake_log.h>

namespace {

constexpr const char* kTag         = "WarmBoot";
constexpr const char* kWarmNs      = "warm_boot";
constexpr const char* kKeyAppIndex = "app_index";
constexpr const char* kKeyAppName  = "app_name";
constexpr const char* kKeySetup    = "setup_mode";
constexpr const char* kKeyLegacy   = "app_setup";

void confirmRunningOtaIfPending()
{
    // Deliberate provisioning/app-switch reboot must not roll back a working OTA partition.
    const auto* running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running && esp_ota_get_state_partition(running, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

}  // namespace

void Hal::requestWarmReboot(int appIndex)
{
    mclog::tagInfo(kTag, "warm reboot request by legacy index: {}", appIndex);
    auto& nvs = hal::config::SafeNvs::instance();
    nvs.setInt(kWarmNs, kKeyAppIndex, appIndex);
    nvs.eraseKey(kWarmNs, kKeyAppName);
    delay(100);
    esp_restart();
}

int Hal::getWarmRebootTarget()
{
    int32_t idx = -1;
    hal::config::SafeNvs::instance().getInt(kWarmNs, kKeyAppIndex, idx, -1);
    return static_cast<int>(idx);
}

void Hal::requestWarmRebootByName(std::string_view appName, SetupMode mode)
{
    mclog::tagInfo(kTag, "warm reboot request: app='{}', setup_mode={}", appName, static_cast<int>(mode));
    confirmRunningOtaIfPending();
    auto& nvs = hal::config::SafeNvs::instance();
    nvs.writeStringSparse(kWarmNs, kKeyAppName,
                          hal::config::truncateUtf8Bytes(appName, hal::config::kMaxRobotNameBytes));
    nvs.setInt(kWarmNs, kKeyAppIndex, -1);
    nvs.setU8(kWarmNs, kKeySetup, static_cast<uint8_t>(mode));
    delay(100);
    esp_restart();
}

std::string Hal::getWarmRebootTargetName()
{
    std::string name;
    hal::config::SafeNvs::instance().getString(kWarmNs, kKeyAppName, name, "");
    return name;
}

void Hal::clearWarmRebootRequest()
{
    mclog::tagInfo(kTag, "clear warm reboot request");
    auto& nvs = hal::config::SafeNvs::instance();
    nvs.setInt(kWarmNs, kKeyAppIndex, -1);
    nvs.eraseKey(kWarmNs, kKeyAppName);
}

void Hal::setPendingSetupMode(SetupMode mode)
{
    _pending_setup_mode = mode;
}

SetupMode Hal::consumeSetupMode()
{
    if (_pending_setup_mode != SetupMode::None) {
        const SetupMode mode = _pending_setup_mode;
        _pending_setup_mode  = SetupMode::None;
        return mode;
    }

    auto& nvs      = hal::config::SafeNvs::instance();
    uint8_t stored = 0;
    nvs.getU8(kWarmNs, kKeySetup, stored, 0);
    if (stored != 0) {
        nvs.setU8(kWarmNs, kKeySetup, 0);
        return static_cast<SetupMode>(stored <= 2 ? stored : 1);
    }

    int32_t legacy = 0;
    nvs.getInt(kWarmNs, kKeyLegacy, legacy, 0);
    if (legacy != 0) {
        nvs.setInt(kWarmNs, kKeyLegacy, 0);
        return SetupMode::XiaozhiBind;
    }
    return SetupMode::None;
}

[[noreturn]] void Hal::requestAppSetup()
{
    requestWarmRebootByName("SETUP", SetupMode::XiaozhiBind);
    esp_restart();
}

bool Hal::consumeAppSetupRequest()
{
    return consumeSetupMode() != SetupMode::None;
}
