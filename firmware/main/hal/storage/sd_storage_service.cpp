/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "sd_storage_service.h"

#include "../config/config_registry.h"

#include <cJSON.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sys/stat.h>

#ifdef ESP_PLATFORM
#include <driver/gpio.h>
#include <driver/sdspi_host.h>
#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <sdmmc_cmd.h>
#endif

namespace hal::storage {

namespace {

std::string g_hostRootDir;

std::string trimLine(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t')) {
        ++start;
    }
    return s.substr(start);
}

#ifdef ESP_PLATFORM
constexpr const char* TAG = "SdStorage";

bool probeRawSdCardPresent(int maxFreqKhz)
{
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot         = SPI3_HOST;
    host.max_freq_khz = maxFreqKhz;

    sdspi_device_config_t slotCfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slotCfg.gpio_cs               = GPIO_NUM_4;
    slotCfg.host_id               = SPI3_HOST;

    sdspi_dev_handle_t devHandle = -1;
    if (sdspi_host_init_device(&slotCfg, &devHandle) != ESP_OK) {
        return false;
    }

    host.slot          = devHandle;
    sdmmc_card_t* card = static_cast<sdmmc_card_t*>(std::calloc(1, sizeof(sdmmc_card_t)));
    bool present       = false;
    if (card) {
        present = (sdmmc_card_init(&host, card) == ESP_OK);
        std::free(card);
    }
    sdspi_host_remove_device(devHandle);
    return present;
}
#endif

MountResult readTextLocked(const std::string& resolvedPath, std::string& out, size_t maxBytes)
{
    out.clear();
    FILE* f = std::fopen(resolvedPath.c_str(), "rb");
    if (!f) {
        return MountResult::IoError;
    }
    std::string buf;
    char tmp[512];
    while (buf.size() < maxBytes) {
        const size_t want = std::min(sizeof(tmp), maxBytes - buf.size());
        const size_t n    = std::fread(tmp, 1, want, f);
        if (n == 0) {
            break;
        }
        buf.append(tmp, n);
    }
    const bool ioErr = std::ferror(f) != 0;
    std::fclose(f);
    if (ioErr) {
        return MountResult::IoError;
    }
    out = std::move(buf);
    return MountResult::Ok;
}

MountResult readLinesLocked(const std::string& resolvedPath, std::vector<std::string>& outLines, size_t maxLines)
{
    outLines.clear();
    std::string raw;
    const MountResult mr = readTextLocked(resolvedPath, raw, 65536);
    if (mr != MountResult::Ok) {
        return mr;
    }
    size_t pos = 0;
    while (pos < raw.size() && outLines.size() < maxLines) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) {
            nl = raw.size();
        }
        std::string line = trimLine(raw.substr(pos, nl - pos));
        pos              = nl + 1;
        if (!line.empty() && line[0] != '#') {
            outLines.push_back(std::move(line));
        }
    }
    return MountResult::Ok;
}

}  // namespace

SdStorageService::ScopedMount::ScopedMount(SdStorageService* svc, MountResult res, bool active)
    : _svc(svc), _result(res), _active(active)
{
}

SdStorageService::ScopedMount::~ScopedMount()
{
    if (_active && _svc) {
        _svc->releaseMountInternal();
    }
}

SdStorageService::ScopedMount::ScopedMount(ScopedMount&& other) noexcept
    : _svc(other._svc), _result(other._result), _active(other._active)
{
    other._svc    = nullptr;
    other._active = false;
    other._result = MountResult::NoCard;
}

SdStorageService::ScopedMount& SdStorageService::ScopedMount::operator=(ScopedMount&& other) noexcept
{
    if (this != &other) {
        if (_active && _svc) {
            _svc->releaseMountInternal();
        }
        _svc          = other._svc;
        _result       = other._result;
        _active       = other._active;
        other._svc    = nullptr;
        other._active = false;
        other._result = MountResult::NoCard;
    }
    return *this;
}

SdStorageService& SdStorageService::instance()
{
    static SdStorageService inst;
    return inst;
}

void SdStorageService::setHostRootForTesting(const std::string& rootDir)
{
    g_hostRootDir = rootDir;
}

std::string SdStorageService::resolvePath(const char* relativeOrSdPath) const
{
    std::string path = relativeOrSdPath ? relativeOrSdPath : "";
    if (!g_hostRootDir.empty()) {
        std::string rel = path;
        if (rel.rfind("/sd/", 0) == 0) {
            rel = rel.substr(4);
        } else if (rel == "/sd") {
            rel.clear();
        } else if (rel.rfind("/sdcard/", 0) == 0) {
            rel = rel.substr(8);
        } else if (!rel.empty() && rel[0] == '/') {
            rel = rel.substr(1);
        }
        std::filesystem::path base(g_hostRootDir);
        if (!rel.empty()) {
            base /= rel;
        }
        return base.string();
    }

    if (path.empty()) return kMountPoint;
    if (path.rfind("/sd/", 0) == 0 || path == "/sd") {
        return path;
    }
    if (path.rfind("/sdcard/", 0) == 0) {
        return std::string("/sd/") + path.substr(8);
    }
    if (path[0] == '/') {
        return std::string(kMountPoint) + path;
    }
    return std::string(kMountPoint) + "/" + path;
}

MountResult SdStorageService::acquireMountInternal(int maxFreqKhz, int timeoutMs)
{
    std::unique_lock<std::timed_mutex> lock(_mtx, std::chrono::milliseconds(std::max(10, timeoutMs)));
    if (!lock.owns_lock()) {
        return MountResult::Busy;
    }

    if (!g_hostRootDir.empty()) {
        std::error_code ec;
        if (!std::filesystem::exists(g_hostRootDir, ec)) {
            return MountResult::NoCard;
        }
        ++_mountRefCount;
        return MountResult::Ok;
    }

#ifdef ESP_PLATFORM
    if (_mountRefCount > 0) {
        ++_mountRefCount;
        return MountResult::Ok;
    }

    struct stat st {};
    if (stat(kMountPoint, &st) == 0) {
        _mountedByService = false;
        _mountRefCount    = 1;
        return MountResult::Ok;
    }

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot         = SPI3_HOST;
    host.max_freq_khz = maxFreqKhz;

    sdspi_device_config_t slotCfg = SDSPI_DEVICE_CONFIG_DEFAULT();
    slotCfg.gpio_cs               = GPIO_NUM_4;
    slotCfg.host_id               = SPI3_HOST;

    esp_vfs_fat_sdmmc_mount_config_t mountCfg{};
    mountCfg.format_if_mount_failed = false;
    mountCfg.max_files              = 4;
    mountCfg.allocation_unit_size   = 16 * 1024;

    sdmmc_card_t* card = nullptr;
    esp_err_t ret      = esp_vfs_fat_sdspi_mount(kMountPoint, &host, &slotCfg, &mountCfg, &card);
    if (ret == ESP_OK) {
        _card             = card;
        _mountedByService = true;
        _mountRefCount    = 1;
        return MountResult::Ok;
    }

    ESP_LOGW(TAG, "SD mount failed (%s)", esp_err_to_name(ret));
    if (ret == ESP_ERR_NOT_SUPPORTED) {
        return MountResult::NotFat32;
    }
    if (ret == ESP_ERR_TIMEOUT || ret == ESP_ERR_NOT_FOUND || ret == ESP_ERR_INVALID_RESPONSE) {
        return MountResult::NoCard;
    }
    if (ret == ESP_FAIL) {
        return probeRawSdCardPresent(maxFreqKhz) ? MountResult::NotFat32 : MountResult::NoCard;
    }
    return MountResult::IoError;
#else
    (void)maxFreqKhz;
    return MountResult::NoCard;
#endif
}

void SdStorageService::releaseMountInternal()
{
    std::lock_guard<std::timed_mutex> lock(_mtx);
    if (_mountRefCount <= 0) {
        return;
    }
    --_mountRefCount;
    if (_mountRefCount > 0) {
        return;
    }
#ifdef ESP_PLATFORM
    if (_mountedByService && _card) {
        esp_vfs_fat_sdcard_unmount(kMountPoint, static_cast<sdmmc_card_t*>(_card));
    }
#endif
    _card             = nullptr;
    _mountedByService = false;
}

SdStorageService::ScopedMount SdStorageService::acquireMount(int maxFreqKhz, int timeoutMs)
{
    const MountResult res = acquireMountInternal(maxFreqKhz, timeoutMs);
    return ScopedMount(this, res, res == MountResult::Ok);
}

MountResult SdStorageService::probeStatus(bool& outMounted, bool& outFat32, int timeoutMs)
{
    outMounted  = false;
    outFat32    = false;
    auto lease  = acquireMount(12000, timeoutMs);
    if (lease.ok()) {
        outMounted = true;
        outFat32   = true;
        return MountResult::Ok;
    }
    return lease.result();
}

bool SdStorageService::fileExists(const char* relativeOrSdPath, int timeoutMs)
{
    auto lease = acquireMount(12000, timeoutMs);
    if (!lease.ok()) {
        return false;
    }
    const std::string resolved = resolvePath(relativeOrSdPath);
    struct stat st {};
    return stat(resolved.c_str(), &st) == 0;
}

MountResult SdStorageService::ensureConfigDirLocked()
{
    const std::string cfgDir = resolvePath(kConfigDir);
    std::error_code ec;
    if (std::filesystem::exists(cfgDir, ec)) {
        return MountResult::Ok;
    }
#ifdef ESP_PLATFORM
    if (mkdir(cfgDir.c_str(), 0775) == 0) {
        return MountResult::Ok;
    }
    struct stat st {};
    if (stat(cfgDir.c_str(), &st) == 0) {
        return MountResult::Ok;
    }
    return MountResult::IoError;
#else
    if (std::filesystem::create_directories(cfgDir, ec) || std::filesystem::exists(cfgDir, ec)) {
        return MountResult::Ok;
    }
    return MountResult::IoError;
#endif
}

MountResult SdStorageService::readTextFile(const char* relativeOrSdPath, std::string& out, size_t maxBytes,
                                           int timeoutMs)
{
    out.clear();
    auto lease = acquireMount(12000, timeoutMs);
    if (!lease.ok()) {
        return lease.result();
    }
    std::unique_lock<std::timed_mutex> ioLock(_mtx, std::chrono::milliseconds(std::max(10, timeoutMs)));
    if (!ioLock.owns_lock()) {
        return MountResult::Busy;
    }
    return readTextLocked(resolvePath(relativeOrSdPath), out, maxBytes);
}

MountResult SdStorageService::readLines(const char* relativeOrSdPath, std::vector<std::string>& outLines,
                                        size_t maxLines, int timeoutMs)
{
    outLines.clear();
    auto lease = acquireMount(12000, timeoutMs);
    if (!lease.ok()) {
        return lease.result();
    }
    std::unique_lock<std::timed_mutex> ioLock(_mtx, std::chrono::milliseconds(std::max(10, timeoutMs)));
    if (!ioLock.owns_lock()) {
        return MountResult::Busy;
    }
    return readLinesLocked(resolvePath(relativeOrSdPath), outLines, maxLines);
}

MountResult SdStorageService::writeTextFileAtomic(const char* relativeOrSdPath, const std::string& content,
                                                  int timeoutMs)
{
    auto lease = acquireMount(12000, timeoutMs);
    if (!lease.ok()) {
        return lease.result();
    }
    std::unique_lock<std::timed_mutex> ioLock(_mtx, std::chrono::milliseconds(std::max(10, timeoutMs)));
    if (!ioLock.owns_lock()) {
        return MountResult::Busy;
    }
    if (ensureConfigDirLocked() != MountResult::Ok) {
        return MountResult::IoError;
    }

    const std::string finalPath = resolvePath(relativeOrSdPath);
    const std::string tmpPath   = finalPath + ".tmp";

    FILE* f = std::fopen(tmpPath.c_str(), "wb");
    if (!f) {
        return MountResult::IoError;
    }
    const size_t written = content.empty() ? 0 : std::fwrite(content.data(), 1, content.size(), f);
    const int flushErr   = std::fflush(f);
    const int closeErr   = std::fclose(f);
    if (written != content.size() || flushErr != 0 || closeErr != 0) {
        std::remove(tmpPath.c_str());
        return MountResult::IoError;
    }

    // FatFS f_rename refuses overwriting existing paths, so remove old file only after tmp succeeds.
    std::remove(finalPath.c_str());
    if (std::rename(tmpPath.c_str(), finalPath.c_str()) != 0) {
        std::remove(tmpPath.c_str());
        return MountResult::IoError;
    }
    return MountResult::Ok;
}

MountResult SdStorageService::exportBackupJson(hal::config::ConfigRegistry& registry, int timeoutMs)
{
    const std::string payload = registry.exportCanonicalJsonString(true, true);
    if (payload.empty()) {
        return MountResult::IoError;
    }
    return writeTextFileAtomic(kBackupJsonPath, payload, timeoutMs);
}

MountResult SdStorageService::importFromSd(hal::config::ConfigRegistry& registry, std::string& outSource,
                                           std::string& outErr, int timeoutMs)
{
    outSource.clear();
    outErr.clear();

    auto lease = acquireMount(12000, timeoutMs);
    if (!lease.ok()) {
        return lease.result();
    }

    std::string backupRaw;
    MountResult mr = MountResult::IoError;
    {
        std::unique_lock<std::timed_mutex> ioLock(_mtx, std::chrono::milliseconds(std::max(10, timeoutMs)));
        if (!ioLock.owns_lock()) {
            return MountResult::Busy;
        }
        mr = readTextLocked(resolvePath(kBackupJsonPath), backupRaw, 32768);
    }

    if (mr == MountResult::Ok && !backupRaw.empty()) {
        std::vector<std::string> applied;
        std::string errCode;
        if (!registry.applyCanonicalJsonString(backupRaw, applied, outErr, errCode)) {
            return MountResult::IoError;
        }
        outSource = "backup_json";
        return MountResult::Ok;
    }

    hal::config::LegacyTxtBundle bundle;
    {
        std::unique_lock<std::timed_mutex> ioLock(_mtx, std::chrono::milliseconds(std::max(10, timeoutMs)));
        if (!ioLock.owns_lock()) {
            return MountResult::Busy;
        }
        auto readFirst = [&](const char* primary, const char* fallback, std::vector<std::string>& dst, size_t maxLines) {
            if (readLinesLocked(resolvePath(primary), dst, maxLines) != MountResult::Ok && fallback) {
                readLinesLocked(resolvePath(fallback), dst, maxLines);
            }
        };
        readFirst("/sd/config/gemini.txt", "/sd/gemini.txt", bundle.geminiLines, 4);
        readFirst("/sd/config/voice.txt", "/sd/voice.txt", bundle.voiceLines, 4);
        readFirst("/sd/config/radio.txt", "/sd/radio.txt", bundle.radioLines, 64);
        readFirst("/sd/config/tv.txt", nullptr, bundle.tvLines, hal::config::kMaxTvSavedDevices);
        readFirst("/sd/config/tv_apps.txt", nullptr, bundle.tvAppsLines, hal::config::kMaxTvLearnedApps);
        readFirst("/sd/config/store.txt", "/sd/store.txt", bundle.storeLines, 2);
        readFirst("/sd/config/personality_ext.txt", nullptr, bundle.personalityLines, 32);
    }

    const bool anyTxt = !bundle.geminiLines.empty() || !bundle.voiceLines.empty() || !bundle.radioLines.empty() ||
                        !bundle.tvLines.empty() || !bundle.tvAppsLines.empty() || !bundle.storeLines.empty() ||
                        !bundle.personalityLines.empty();
    if (!anyTxt) {
        outSource = "not_found";
        outErr    = "not_found: No /sd/config/backup.json or legacy .txt files found";
        return MountResult::IoError;
    }

    std::vector<std::string> applied;
    if (!registry.importLegacyTxtBundle(bundle, applied, outErr)) {
        return MountResult::IoError;
    }
    outSource = "legacy_txt";
    return MountResult::Ok;
}

}  // namespace hal::storage
