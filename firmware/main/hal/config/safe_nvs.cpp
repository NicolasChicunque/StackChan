/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "safe_nvs.h"

#include <algorithm>
#include <cstring>

#ifdef ESP_PLATFORM
#include <atomic>
#include <deque>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/idf_additions.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <memory>
#include <nvs.h>
#include <nvs_flash.h>
#endif

namespace hal::config {

namespace {

bool isValidNvsIdentifier(const char* name)
{
    if (!name || name[0] == '\0') {
        return false;
    }
    return std::strlen(name) <= 15;
}

}  // namespace

size_t InMemoryNvsBackend::Entry::entryCost() const
{
    if (type != ValueType::Str) {
        return 1;
    }
    const size_t totalBytes = strVal.size() + 1;  // Include null terminator like ESP-IDF NVS.
    return 1 + ((totalBytes + kNvsEntryBytes - 1) / kNvsEntryBytes);
}

InMemoryNvsBackend::InMemoryNvsBackend(size_t capacityEntries) : _capacity(capacityEntries)
{
}

size_t InMemoryNvsBackend::computeUsedEntriesLocked() const
{
    size_t used = _reservedEntries;
    for (const auto& [ns, kv] : _store) {
        (void)ns;
        if (kv.empty()) {
            continue;
        }
        used += 1;  // Namespace entry in page index.
        for (const auto& [k, entry] : kv) {
            (void)k;
            used += entry.entryCost();
        }
    }
    return used;
}

NvsStatus InMemoryNvsBackend::upsertEntry(const char* ns, const char* key, const Entry& next)
{
    if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) {
        return kNvsInvalidArg;
    }
    std::lock_guard<std::mutex> lock(_mtx);
    auto& nsMap        = _store[ns];
    const bool newNs   = nsMap.empty();
    auto existingIt    = nsMap.find(key);
    const size_t oldSz = (existingIt != nsMap.end()) ? existingIt->second.entryCost() : 0;
    const size_t newSz = next.entryCost() + (newNs ? 1 : 0);
    const size_t cur   = computeUsedEntriesLocked();
    if (cur - oldSz + newSz > _capacity) {
        if (newNs) {
            _store.erase(ns);
        }
        return kNvsNoSpace;
    }
    nsMap[key] = next;
    return kNvsOk;
}

NvsStatus InMemoryNvsBackend::getString(const char* ns, const char* key, std::string& out)
{
    if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) {
        return kNvsInvalidArg;
    }
    std::lock_guard<std::mutex> lock(_mtx);
    auto nsIt = _store.find(ns);
    if (nsIt == _store.end()) return kNvsNotFound;
    auto it = nsIt->second.find(key);
    if (it == nsIt->second.end() || it->second.type != ValueType::Str) return kNvsNotFound;
    out = it->second.strVal;
    return kNvsOk;
}

NvsStatus InMemoryNvsBackend::setString(const char* ns, const char* key, const std::string& value)
{
    Entry e;
    e.type   = ValueType::Str;
    e.strVal = value;
    return upsertEntry(ns, key, e);
}

NvsStatus InMemoryNvsBackend::getInt(const char* ns, const char* key, int32_t& out)
{
    if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
    std::lock_guard<std::mutex> lock(_mtx);
    auto nsIt = _store.find(ns);
    if (nsIt == _store.end()) return kNvsNotFound;
    auto it = nsIt->second.find(key);
    if (it == nsIt->second.end() || it->second.type != ValueType::I32) return kNvsNotFound;
    out = it->second.i32Val;
    return kNvsOk;
}

NvsStatus InMemoryNvsBackend::setInt(const char* ns, const char* key, int32_t value)
{
    Entry e;
    e.type   = ValueType::I32;
    e.i32Val = value;
    return upsertEntry(ns, key, e);
}

NvsStatus InMemoryNvsBackend::getU32(const char* ns, const char* key, uint32_t& out)
{
    if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
    std::lock_guard<std::mutex> lock(_mtx);
    auto nsIt = _store.find(ns);
    if (nsIt == _store.end()) return kNvsNotFound;
    auto it = nsIt->second.find(key);
    if (it == nsIt->second.end() || it->second.type != ValueType::U32) return kNvsNotFound;
    out = it->second.u32Val;
    return kNvsOk;
}

NvsStatus InMemoryNvsBackend::setU32(const char* ns, const char* key, uint32_t value)
{
    Entry e;
    e.type   = ValueType::U32;
    e.u32Val = value;
    return upsertEntry(ns, key, e);
}

NvsStatus InMemoryNvsBackend::getU16(const char* ns, const char* key, uint16_t& out)
{
    if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
    std::lock_guard<std::mutex> lock(_mtx);
    auto nsIt = _store.find(ns);
    if (nsIt == _store.end()) return kNvsNotFound;
    auto it = nsIt->second.find(key);
    if (it == nsIt->second.end() || it->second.type != ValueType::U16) return kNvsNotFound;
    out = it->second.u16Val;
    return kNvsOk;
}

NvsStatus InMemoryNvsBackend::setU16(const char* ns, const char* key, uint16_t value)
{
    Entry e;
    e.type   = ValueType::U16;
    e.u16Val = value;
    return upsertEntry(ns, key, e);
}

NvsStatus InMemoryNvsBackend::getU8(const char* ns, const char* key, uint8_t& out)
{
    if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
    std::lock_guard<std::mutex> lock(_mtx);
    auto nsIt = _store.find(ns);
    if (nsIt == _store.end()) return kNvsNotFound;
    auto it = nsIt->second.find(key);
    if (it == nsIt->second.end() || it->second.type != ValueType::U8) return kNvsNotFound;
    out = it->second.u8Val;
    return kNvsOk;
}

NvsStatus InMemoryNvsBackend::setU8(const char* ns, const char* key, uint8_t value)
{
    Entry e;
    e.type  = ValueType::U8;
    e.u8Val = value;
    return upsertEntry(ns, key, e);
}

NvsStatus InMemoryNvsBackend::eraseKey(const char* ns, const char* key)
{
    if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
    std::lock_guard<std::mutex> lock(_mtx);
    auto nsIt = _store.find(ns);
    if (nsIt == _store.end()) return kNvsNotFound;
    const size_t removed = nsIt->second.erase(key);
    if (nsIt->second.empty()) {
        _store.erase(nsIt);
    }
    return removed > 0 ? kNvsOk : kNvsNotFound;
}

NvsStatus InMemoryNvsBackend::eraseNamespace(const char* ns)
{
    if (!isValidNvsIdentifier(ns)) return kNvsInvalidArg;
    std::lock_guard<std::mutex> lock(_mtx);
    return _store.erase(ns) > 0 ? kNvsOk : kNvsNotFound;
}

NvsStatus InMemoryNvsBackend::getStats(NvsStats& out)
{
    std::lock_guard<std::mutex> lock(_mtx);
    const size_t used = computeUsedEntriesLocked();
    out.totalEntries  = _capacity;
    out.usedEntries   = std::min(used, _capacity);
    out.freeEntries   = (_capacity > used) ? (_capacity - used) : 0;
    size_t nsCount    = 0;
    for (const auto& [ns, kv] : _store) {
        (void)ns;
        if (!kv.empty()) ++nsCount;
    }
    out.namespaceCount = nsCount;
    return kNvsOk;
}

void InMemoryNvsBackend::setReservedEntries(size_t reserved)
{
    std::lock_guard<std::mutex> lock(_mtx);
    _reservedEntries = reserved;
}

void InMemoryNvsBackend::clear()
{
    std::lock_guard<std::mutex> lock(_mtx);
    _store.clear();
    _reservedEntries = 0;
}

#ifdef ESP_PLATFORM
namespace {

constexpr const char* TAG = "SafeNvs";

class EspIdfNvsBackend final : public INvsBackend {
public:
    NvsStatus getString(const char* ns, const char* key, std::string& out) override
    {
        if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
        nvs_handle_t h = 0;
        esp_err_t err  = nvs_open(ns, NVS_READONLY, &h);
        if (err != ESP_OK) return static_cast<NvsStatus>(err);

        size_t len = 0;
        err        = nvs_get_str(h, key, nullptr, &len);
        if (err != ESP_OK || len == 0) {
            nvs_close(h);
            return static_cast<NvsStatus>(err == ESP_OK ? ESP_ERR_NVS_NOT_FOUND : err);
        }

        std::string tmp(len, '\0');
        err = nvs_get_str(h, key, tmp.data(), &len);
        nvs_close(h);
        if (err == ESP_OK) {
            if (!tmp.empty() && tmp.back() == '\0') tmp.pop_back();
            out = std::move(tmp);
        }
        return static_cast<NvsStatus>(err);
    }

    NvsStatus setString(const char* ns, const char* key, const std::string& value) override
    {
        return writeAndCommit(ns, key, [&](nvs_handle_t h) { return nvs_set_str(h, key, value.c_str()); });
    }

    NvsStatus getInt(const char* ns, const char* key, int32_t& out) override
    {
        return readScalar(ns, key, [&](nvs_handle_t h) { return nvs_get_i32(h, key, &out); });
    }

    NvsStatus setInt(const char* ns, const char* key, int32_t value) override
    {
        return writeAndCommit(ns, key, [&](nvs_handle_t h) { return nvs_set_i32(h, key, value); });
    }

    NvsStatus getU32(const char* ns, const char* key, uint32_t& out) override
    {
        return readScalar(ns, key, [&](nvs_handle_t h) { return nvs_get_u32(h, key, &out); });
    }

    NvsStatus setU32(const char* ns, const char* key, uint32_t value) override
    {
        return writeAndCommit(ns, key, [&](nvs_handle_t h) { return nvs_set_u32(h, key, value); });
    }

    NvsStatus getU16(const char* ns, const char* key, uint16_t& out) override
    {
        return readScalar(ns, key, [&](nvs_handle_t h) { return nvs_get_u16(h, key, &out); });
    }

    NvsStatus setU16(const char* ns, const char* key, uint16_t value) override
    {
        return writeAndCommit(ns, key, [&](nvs_handle_t h) { return nvs_set_u16(h, key, value); });
    }

    NvsStatus getU8(const char* ns, const char* key, uint8_t& out) override
    {
        return readScalar(ns, key, [&](nvs_handle_t h) { return nvs_get_u8(h, key, &out); });
    }

    NvsStatus setU8(const char* ns, const char* key, uint8_t value) override
    {
        return writeAndCommit(ns, key, [&](nvs_handle_t h) { return nvs_set_u8(h, key, value); });
    }

    NvsStatus eraseKey(const char* ns, const char* key) override
    {
        if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
        nvs_handle_t h = 0;
        esp_err_t err  = nvs_open(ns, NVS_READWRITE, &h);
        if (err != ESP_OK) return static_cast<NvsStatus>(err);
        err = nvs_erase_key(h, key);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
        return static_cast<NvsStatus>(err);
    }

    NvsStatus eraseNamespace(const char* ns) override
    {
        if (!isValidNvsIdentifier(ns)) return kNvsInvalidArg;
        nvs_handle_t h = 0;
        esp_err_t err  = nvs_open(ns, NVS_READWRITE, &h);
        if (err != ESP_OK) return static_cast<NvsStatus>(err);
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
        return static_cast<NvsStatus>(err);
    }

    NvsStatus getStats(NvsStats& out) override
    {
        nvs_stats_t stats{};
        esp_err_t err = nvs_get_stats(nullptr, &stats);
        if (err != ESP_OK) return static_cast<NvsStatus>(err);
        out.usedEntries    = stats.used_entries;
        out.freeEntries    = stats.free_entries;
        out.totalEntries   = stats.total_entries;
        out.namespaceCount = stats.namespace_count;
        return kNvsOk;
    }

private:
    template <typename Fn>
    NvsStatus readScalar(const char* ns, const char* key, Fn&& reader)
    {
        if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
        nvs_handle_t h = 0;
        esp_err_t err  = nvs_open(ns, NVS_READONLY, &h);
        if (err != ESP_OK) return static_cast<NvsStatus>(err);
        err = reader(h);
        nvs_close(h);
        return static_cast<NvsStatus>(err);
    }

    template <typename Fn>
    NvsStatus writeAndCommit(const char* ns, const char* key, Fn&& writer)
    {
        if (!isValidNvsIdentifier(ns) || !isValidNvsIdentifier(key)) return kNvsInvalidArg;
        nvs_handle_t h = 0;
        esp_err_t err  = nvs_open(ns, NVS_READWRITE, &h);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs_open(%s) failed: %s", ns, esp_err_to_name(err));
            return static_cast<NvsStatus>(err);
        }
        err = writer(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "nvs write(%s/%s) failed: %s", ns, key, esp_err_to_name(err));
        }
        nvs_close(h);
        return static_cast<NvsStatus>(err);
    }
};

struct InternalWorkerMsg {
    std::function<void()> fn;
    SemaphoreHandle_t done = nullptr;
    std::atomic<bool> cancelled{false};

    ~InternalWorkerMsg()
    {
        if (done) {
            vSemaphoreDelete(done);
            done = nullptr;
        }
    }
};

struct InternalWorkerState {
    std::mutex initMtx;
    std::mutex queueMtx;
    std::deque<std::shared_ptr<InternalWorkerMsg>> queue;
    SemaphoreHandle_t workSem = nullptr;
    TaskHandle_t taskHandle   = nullptr;
};

InternalWorkerState& workerState()
{
    static InternalWorkerState s;
    return s;
}

void internalWorkerTask(void* arg)
{
    auto* state = static_cast<InternalWorkerState*>(arg);
    while (true) {
        if (xSemaphoreTake(state->workSem, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        std::shared_ptr<InternalWorkerMsg> msg;
        {
            std::lock_guard<std::mutex> lock(state->queueMtx);
            if (!state->queue.empty()) {
                msg = std::move(state->queue.front());
                state->queue.pop_front();
            }
        }
        if (!msg) continue;
        if (!msg->cancelled.load() && msg->fn) {
            msg->fn();
        }
        if (msg->done) {
            xSemaphoreGive(msg->done);
        }
    }
}

bool ensureInternalWorkerStarted(InternalWorkerState& state)
{
    std::lock_guard<std::mutex> lock(state.initMtx);
    if (state.workSem && state.taskHandle) {
        return true;
    }
    state.workSem = xSemaphoreCreateCounting(16, 0);
    if (!state.workSem) {
        ESP_LOGE(TAG, "Failed to allocate internal worker semaphore");
        return false;
    }
    BaseType_t ok = xTaskCreateWithCaps(
        internalWorkerTask, "cfg_io_worker", 6144, &state, 4, &state.taskHandle,
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create internal SRAM worker task");
        vSemaphoreDelete(state.workSem);
        state.workSem    = nullptr;
        state.taskHandle = nullptr;
        return false;
    }
    return true;
}

}  // namespace
#endif  // ESP_PLATFORM

namespace {
INvsBackend* g_overrideBackend = nullptr;

INvsBackend& platformDefaultBackend()
{
#ifdef ESP_PLATFORM
    static EspIdfNvsBackend backend;
    return backend;
#else
    static InMemoryNvsBackend backend;
    return backend;
#endif
}

}  // namespace

SafeNvs& SafeNvs::instance()
{
    static SafeNvs inst;
    return inst;
}

void SafeNvs::setBackendForTesting(INvsBackend* backend)
{
    g_overrideBackend = backend;
}

INvsBackend& SafeNvs::backend()
{
    return g_overrideBackend ? *g_overrideBackend : platformDefaultBackend();
}

bool SafeNvs::exists(const char* ns, const char* key)
{
    std::string s;
    if (backend().getString(ns, key, s) == kNvsOk) return true;
    int32_t i = 0;
    if (backend().getInt(ns, key, i) == kNvsOk) return true;
    uint32_t u32 = 0;
    if (backend().getU32(ns, key, u32) == kNvsOk) return true;
    uint16_t u16 = 0;
    if (backend().getU16(ns, key, u16) == kNvsOk) return true;
    uint8_t u8 = 0;
    return backend().getU8(ns, key, u8) == kNvsOk;
}

NvsStatus SafeNvs::getString(const char* ns, const char* key, std::string& out, const std::string& fallback)
{
    std::string tmp;
    const NvsStatus err = backend().getString(ns, key, tmp);
    if (err == kNvsOk) {
        out = std::move(tmp);
    } else {
        out = fallback;
    }
    return err;
}

NvsStatus SafeNvs::setString(const char* ns, const char* key, const std::string& value)
{
    return backend().setString(ns, key, value);
}

NvsStatus SafeNvs::writeStringSparse(const char* ns, const char* key, const std::string& value,
                                     const std::string& defaultValue)
{
    if (value.empty() || value == defaultValue) {
        const NvsStatus err = backend().eraseKey(ns, key);
        return (err == kNvsNotFound) ? kNvsOk : err;
    }
    return backend().setString(ns, key, value);
}

NvsStatus SafeNvs::getInt(const char* ns, const char* key, int32_t& out, int32_t fallback)
{
    int32_t tmp         = 0;
    const NvsStatus err = backend().getInt(ns, key, tmp);
    out                 = (err == kNvsOk) ? tmp : fallback;
    return err;
}

NvsStatus SafeNvs::setInt(const char* ns, const char* key, int32_t value)
{
    return backend().setInt(ns, key, value);
}

NvsStatus SafeNvs::getBool(const char* ns, const char* key, bool& out, bool fallback)
{
    uint8_t u8 = 0;
    NvsStatus err = backend().getU8(ns, key, u8);
    if (err == kNvsOk) {
        out = (u8 != 0);
        return kNvsOk;
    }
    // Fall back to i32 because legacy Settings::SetBool stores u8 while some modules wrote i32.
    int32_t i32 = 0;
    err         = backend().getInt(ns, key, i32);
    if (err == kNvsOk) {
        out = (i32 != 0);
        return kNvsOk;
    }
    out = fallback;
    return err;
}

NvsStatus SafeNvs::setBool(const char* ns, const char* key, bool value)
{
    return backend().setU8(ns, key, value ? 1 : 0);
}

NvsStatus SafeNvs::getU32(const char* ns, const char* key, uint32_t& out, uint32_t fallback)
{
    uint32_t tmp        = 0;
    const NvsStatus err = backend().getU32(ns, key, tmp);
    out                 = (err == kNvsOk) ? tmp : fallback;
    return err;
}

NvsStatus SafeNvs::setU32(const char* ns, const char* key, uint32_t value)
{
    return backend().setU32(ns, key, value);
}

NvsStatus SafeNvs::getU16(const char* ns, const char* key, uint16_t& out, uint16_t fallback)
{
    uint16_t tmp        = 0;
    const NvsStatus err = backend().getU16(ns, key, tmp);
    out                 = (err == kNvsOk) ? tmp : fallback;
    return err;
}

NvsStatus SafeNvs::setU16(const char* ns, const char* key, uint16_t value)
{
    return backend().setU16(ns, key, value);
}

NvsStatus SafeNvs::getU8(const char* ns, const char* key, uint8_t& out, uint8_t fallback)
{
    uint8_t tmp         = 0;
    const NvsStatus err = backend().getU8(ns, key, tmp);
    out                 = (err == kNvsOk) ? tmp : fallback;
    return err;
}

NvsStatus SafeNvs::setU8(const char* ns, const char* key, uint8_t value)
{
    return backend().setU8(ns, key, value);
}

NvsStatus SafeNvs::eraseKey(const char* ns, const char* key)
{
    const NvsStatus err = backend().eraseKey(ns, key);
    return (err == kNvsNotFound) ? kNvsOk : err;
}

NvsStatus SafeNvs::eraseNamespace(const char* ns)
{
    const NvsStatus err = backend().eraseNamespace(ns);
    return (err == kNvsNotFound) ? kNvsOk : err;
}

NvsStatus SafeNvs::getUsageStats(NvsStats& out)
{
    return backend().getStats(out);
}

bool SafeNvs::hasRoomFor(size_t requiredEntries)
{
    NvsStats stats{};
    if (getUsageStats(stats) != kNvsOk) {
        return false;
    }
    return stats.freeEntries >= requiredEntries;
}

bool SafeNvs::runOnInternalSramWorker(std::function<void()> fn, uint32_t timeoutMs)
{
    if (!fn) return true;
#ifdef ESP_PLATFORM
    auto& state = workerState();
    if (!ensureInternalWorkerStarted(state)) {
        return false;
    }
    if (xTaskGetCurrentTaskHandle() == state.taskHandle) {
        fn();
        return true;
    }

    auto msg  = std::make_shared<InternalWorkerMsg>();
    msg->fn   = std::move(fn);
    msg->done = xSemaphoreCreateBinary();
    if (!msg->done) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(state.queueMtx);
        if (state.queue.size() >= 16) {
            return false;
        }
        state.queue.push_back(msg);
    }
    xSemaphoreGive(state.workSem);

    const bool completed = (xSemaphoreTake(msg->done, pdMS_TO_TICKS(timeoutMs)) == pdTRUE);
    if (!completed) {
        msg->cancelled.store(true);
        ESP_LOGW(TAG, "Internal SRAM worker timed out after %u ms", static_cast<unsigned>(timeoutMs));
    }
    return completed;
#else
    (void)timeoutMs;
    fn();
    return true;
#endif
}

}  // namespace hal::config
