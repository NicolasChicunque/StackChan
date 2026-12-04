/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace hal::config {

using NvsStatus = int32_t;

inline constexpr NvsStatus kNvsOk         = 0;
inline constexpr NvsStatus kNvsInvalidArg = 0x102;   // ESP_ERR_INVALID_ARG
inline constexpr NvsStatus kNvsNotFound   = 0x1102;  // ESP_ERR_NVS_NOT_FOUND
inline constexpr NvsStatus kNvsNoSpace    = 0x1105;  // ESP_ERR_NVS_NOT_ENOUGH_SPACE
inline constexpr NvsStatus kNvsTimeout    = 0x107;   // ESP_ERR_TIMEOUT
inline constexpr NvsStatus kNvsFail       = -1;

// 16 KB partition = 4 x 4 KB pages; 1 page reserved for erase/compaction -> 3 x 126 usable 32-byte entries.
inline constexpr size_t kNvsUsableEntries = 378;
inline constexpr size_t kNvsEntryBytes    = 32;

struct NvsStats {
    size_t usedEntries    = 0;
    size_t freeEntries    = kNvsUsableEntries;
    size_t totalEntries   = kNvsUsableEntries;
    size_t namespaceCount = 0;
};

/**
 * @brief Backend abstraction for SafeNvs so NVS logic runs identically on ESP-IDF and host unit tests.
 */
class INvsBackend {
public:
    virtual ~INvsBackend() = default;

    virtual NvsStatus getString(const char* ns, const char* key, std::string& out)         = 0;
    virtual NvsStatus setString(const char* ns, const char* key, const std::string& value) = 0;
    virtual NvsStatus getInt(const char* ns, const char* key, int32_t& out)                = 0;
    virtual NvsStatus setInt(const char* ns, const char* key, int32_t value)               = 0;
    virtual NvsStatus getU32(const char* ns, const char* key, uint32_t& out)               = 0;
    virtual NvsStatus setU32(const char* ns, const char* key, uint32_t value)              = 0;
    virtual NvsStatus getU16(const char* ns, const char* key, uint16_t& out)               = 0;
    virtual NvsStatus setU16(const char* ns, const char* key, uint16_t value)              = 0;
    virtual NvsStatus getU8(const char* ns, const char* key, uint8_t& out)                 = 0;
    virtual NvsStatus setU8(const char* ns, const char* key, uint8_t value)                = 0;
    virtual NvsStatus eraseKey(const char* ns, const char* key)                            = 0;
    virtual NvsStatus eraseNamespace(const char* ns)                                       = 0;
    virtual NvsStatus getStats(NvsStats& out)                                              = 0;
};

/**
 * @brief Host-side in-memory NVS simulator accounting 32-byte entries per namespace and string length.
 */
class InMemoryNvsBackend final : public INvsBackend {
public:
    explicit InMemoryNvsBackend(size_t capacityEntries = kNvsUsableEntries);

    NvsStatus getString(const char* ns, const char* key, std::string& out) override;
    NvsStatus setString(const char* ns, const char* key, const std::string& value) override;
    NvsStatus getInt(const char* ns, const char* key, int32_t& out) override;
    NvsStatus setInt(const char* ns, const char* key, int32_t value) override;
    NvsStatus getU32(const char* ns, const char* key, uint32_t& out) override;
    NvsStatus setU32(const char* ns, const char* key, uint32_t value) override;
    NvsStatus getU16(const char* ns, const char* key, uint16_t& out) override;
    NvsStatus setU16(const char* ns, const char* key, uint16_t value) override;
    NvsStatus getU8(const char* ns, const char* key, uint8_t& out) override;
    NvsStatus setU8(const char* ns, const char* key, uint8_t value) override;
    NvsStatus eraseKey(const char* ns, const char* key) override;
    NvsStatus eraseNamespace(const char* ns) override;
    NvsStatus getStats(NvsStats& out) override;

    void setReservedEntries(size_t reserved);
    void clear();

private:
    enum class ValueType { Str, I32, U32, U16, U8 };
    struct Entry {
        ValueType type = ValueType::Str;
        std::string strVal;
        int32_t i32Val  = 0;
        uint32_t u32Val = 0;
        uint16_t u16Val = 0;
        uint8_t u8Val   = 0;

        size_t entryCost() const;
    };

    using NamespaceMap = std::unordered_map<std::string, Entry>;

    size_t computeUsedEntriesLocked() const;
    NvsStatus upsertEntry(const char* ns, const char* key, const Entry& next);

    mutable std::mutex _mtx;
    size_t _capacity        = kNvsUsableEntries;
    size_t _reservedEntries = 0;
    std::unordered_map<std::string, NamespaceMap> _store;
};

/**
 * @brief Non-aborting NVS access wrapper with sparse-delta writes and internal-SRAM task execution.
 */
class SafeNvs {
public:
    static SafeNvs& instance();
    static void setBackendForTesting(INvsBackend* backend);

    bool exists(const char* ns, const char* key);
    NvsStatus getString(const char* ns, const char* key, std::string& out, const std::string& fallback = "");
    NvsStatus setString(const char* ns, const char* key, const std::string& value);
    NvsStatus writeStringSparse(const char* ns, const char* key, const std::string& value,
                                const std::string& defaultValue = "");

    NvsStatus getInt(const char* ns, const char* key, int32_t& out, int32_t fallback = 0);
    NvsStatus setInt(const char* ns, const char* key, int32_t value);

    NvsStatus getBool(const char* ns, const char* key, bool& out, bool fallback = false);
    NvsStatus setBool(const char* ns, const char* key, bool value);

    NvsStatus getU32(const char* ns, const char* key, uint32_t& out, uint32_t fallback = 0);
    NvsStatus setU32(const char* ns, const char* key, uint32_t value);

    NvsStatus getU16(const char* ns, const char* key, uint16_t& out, uint16_t fallback = 0);
    NvsStatus setU16(const char* ns, const char* key, uint16_t value);

    NvsStatus getU8(const char* ns, const char* key, uint8_t& out, uint8_t fallback = 0);
    NvsStatus setU8(const char* ns, const char* key, uint8_t value);

    NvsStatus eraseKey(const char* ns, const char* key);
    NvsStatus eraseNamespace(const char* ns);
    NvsStatus getUsageStats(NvsStats& out);
    bool hasRoomFor(size_t requiredEntries);

    /**
     * @brief Marshals flash/SD work onto a dedicated FreeRTOS task with internal SRAM stack.
     *        Executes inline on host builds or when already running inside the worker task.
     */
    bool runOnInternalSramWorker(std::function<void()> fn, uint32_t timeoutMs = 15000);

private:
    SafeNvs() = default;
    INvsBackend& backend();
};

}  // namespace hal::config
