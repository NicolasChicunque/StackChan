/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace hal::config {
class ConfigRegistry;
}

namespace hal::storage {

enum class MountResult {
    Ok = 0,
    NoCard,
    NotFat32,
    Busy,
    IoError,
};

inline constexpr const char* mountResultCode(MountResult r)
{
    switch (r) {
        case MountResult::Ok: return "ok";
        case MountResult::NoCard: return "no_sd_card";
        case MountResult::NotFat32: return "not_fat32";
        case MountResult::Busy: return "sd_busy";
        case MountResult::IoError: return "sd_io_error";
    }
    return "sd_io_error";
}

inline constexpr const char* mountResultMessage(MountResult r)
{
    switch (r) {
        case MountResult::Ok: return "microSD FAT32 ready";
        case MountResult::NoCard: return "No microSD card detected";
        case MountResult::NotFat32: return "microSD card must be formatted as FAT32";
        case MountResult::Busy: return "microSD storage busy; try again";
        case MountResult::IoError: return "microSD read/write error";
    }
    return "microSD read/write error";
}

/**
 * @brief Shared HAL service serializing SPI3_HOST / GPIO_NUM_4 FAT32 microSD access.
 */
class SdStorageService {
public:
    static constexpr const char* kMountPoint      = "/sd";
    static constexpr const char* kConfigDir       = "/sd/config";
    static constexpr const char* kBackupJsonPath  = "/sd/config/backup.json";

    /**
     * @brief Ref-counted RAII mount lease. Unmounts only when the last active lease releases.
     */
    class ScopedMount {
    public:
        ScopedMount() = default;
        ~ScopedMount();

        ScopedMount(const ScopedMount&)            = delete;
        ScopedMount& operator=(const ScopedMount&) = delete;
        ScopedMount(ScopedMount&& other) noexcept;
        ScopedMount& operator=(ScopedMount&& other) noexcept;

        bool ok() const { return _result == MountResult::Ok; }
        MountResult result() const { return _result; }

    private:
        friend class SdStorageService;
        ScopedMount(SdStorageService* svc, MountResult res, bool active);

        SdStorageService* _svc = nullptr;
        MountResult _result    = MountResult::NoCard;
        bool _active           = false;
    };

    static SdStorageService& instance();
    static void setHostRootForTesting(const std::string& rootDir);

    ScopedMount acquireMount(int maxFreqKhz = 12000, int timeoutMs = 2000);
    MountResult probeStatus(bool& outMounted, bool& outFat32, int timeoutMs = 1500);

    std::string resolvePath(const char* relativeOrSdPath) const;
    bool fileExists(const char* relativeOrSdPath, int timeoutMs = 1500);

    MountResult readTextFile(const char* relativeOrSdPath, std::string& out, size_t maxBytes = 65536,
                             int timeoutMs = 2000);
    MountResult readLines(const char* relativeOrSdPath, std::vector<std::string>& outLines, size_t maxLines = 64,
                          int timeoutMs = 2000);
    MountResult writeTextFileAtomic(const char* relativeOrSdPath, const std::string& content, int timeoutMs = 2000);

    MountResult exportBackupJson(hal::config::ConfigRegistry& registry, int timeoutMs = 3000);
    MountResult importFromSd(hal::config::ConfigRegistry& registry, std::string& outSource, std::string& outErr,
                             int timeoutMs = 3000);

private:
    SdStorageService() = default;

    MountResult acquireMountInternal(int maxFreqKhz, int timeoutMs);
    void releaseMountInternal();
    MountResult ensureConfigDirLocked();

    std::timed_mutex _mtx;
    int _mountRefCount     = 0;
    bool _mountedByService = false;
    void* _card            = nullptr;
};

}  // namespace hal::storage
