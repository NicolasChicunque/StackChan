/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "config_registry.h"

#include <cJSON.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>

namespace hal::config {

namespace {

constexpr const char* kNsDevice     = "device";
constexpr const char* kNsSystem     = "system";
constexpr const char* kNsAppConfig  = "app_config";
constexpr const char* kNsWifi       = "wifi";
constexpr const char* kNsAppVoice   = "app_voice";
constexpr const char* kNsAppGemini  = "app_gemini";
constexpr const char* kNsGeminiLive = "gemini_live";
constexpr const char* kNsAppTv      = "app_tv";
constexpr const char* kNsMusic      = "music_player";
constexpr const char* kNsAppCenter  = "app_center";
constexpr const char* kNsToggles    = "feature_toggles";
constexpr const char* kKeyCfgV1     = "cfg_v1";
constexpr const char* kKeyApiKey    = "api_key";
constexpr const char* kKeyVisible   = "visible_mask_v4";

std::string trimCopy(std::string_view sv)
{
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    return std::string(sv);
}

bool isValidCleanText(std::string_view s, size_t maxBytes)
{
    if (s.empty() || s.size() > maxBytes) {
        return false;
    }
    for (unsigned char c : s) {
        if (c == '\0' || (c < 0x20 && c != '\n' && c != '\t')) {
            return false;
        }
    }
    return true;
}

std::string makeKeyIndexed(const char* prefix, int idx)
{
    return (idx <= 0) ? std::string(prefix) : (std::string(prefix) + std::to_string(idx));
}

std::string sanitizePipeField(std::string s)
{
    for (char& c : s) {
        if (c == '|' || c == '\r' || c == '\n') {
            c = ' ';
        }
    }
    return trimCopy(s);
}

bool isValidHttpUrl(std::string_view url)
{
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

std::string maskSecretPreview(const std::string& secret)
{
    if (secret.empty()) {
        return "";
    }
    if (secret.size() <= 8) {
        return "****";
    }
    return secret.substr(0, 4) + "..." + secret.substr(secret.size() - 4);
}

bool jsonGetInt(const cJSON* obj, const char* key, int& out)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNumber(item)) {
        out = item->valueint;
        return true;
    }
    return false;
}

bool jsonGetBool(const cJSON* obj, const char* key, bool& out)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsBool(item)) {
        out = cJSON_IsTrue(item);
        return true;
    }
    return false;
}

bool jsonGetString(const cJSON* obj, const char* key, std::string& out)
{
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(item) && item->valuestring) {
        out = item->valuestring;
        return true;
    }
    return false;
}

cJSON* readJsonObjectFromNvs(const char* ns, const char* key)
{
    std::string raw;
    if (SafeNvs::instance().getString(ns, key, raw) != kNvsOk || raw.empty()) {
        return nullptr;
    }
    cJSON* root = cJSON_Parse(raw.c_str());
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return nullptr;
    }
    return root;
}

bool writeJsonObjectToNvs(const char* ns, const char* key, const cJSON* obj, std::string& outErr)
{
    char* printed = cJSON_PrintUnformatted(obj);
    if (!printed) {
        outErr = "invalid_json: Failed to serialize configuration";
        return false;
    }
    std::string payload(printed);
    cJSON_free(printed);
    const NvsStatus st = SafeNvs::instance().setString(ns, key, payload);
    if (st == kNvsNoSpace) {
        outErr = "nvs_full: NVS partition full";
        return false;
    }
    if (st != kNvsOk) {
        outErr = "nvs_error: Failed to write configuration";
        return false;
    }
    return true;
}

struct WifiEntry {
    std::string ssid;
    std::string password;
    uint8_t channel = 0;
};

std::vector<WifiEntry> readWifiEntriesFromNvs()
{
    std::vector<WifiEntry> list;
    auto& nvs = SafeNvs::instance();
    for (int i = 0; i < static_cast<int>(kMaxWifiNetworks); ++i) {
        std::string ssid;
        std::string pw;
        if (nvs.getString(kNsWifi, makeKeyIndexed("ssid", i).c_str(), ssid) != kNvsOk || ssid.empty()) {
            continue;
        }
        if (nvs.getString(kNsWifi, makeKeyIndexed("password", i).c_str(), pw) != kNvsOk) {
            pw.clear();
        }
        uint8_t ch = 0;
        nvs.getU8(kNsWifi, makeKeyIndexed("channel", i).c_str(), ch, 0);
        list.push_back({std::move(ssid), std::move(pw), ch});
    }
    return list;
}

bool writeWifiEntriesToNvs(const std::vector<WifiEntry>& list, std::string& outErr)
{
    auto& nvs = SafeNvs::instance();
    // Estimate ~7 entries per added network before mutating to keep partial failure out.
    if (!nvs.hasRoomFor(8)) {
        NvsStats st{};
        nvs.getUsageStats(st);
        if (st.freeEntries < 6) {
            outErr = "nvs_full: Insufficient NVS entries for Wi-Fi network";
            return false;
        }
    }

    const size_t count = std::min(list.size(), kMaxWifiNetworks);
    for (int i = 0; i < 10; ++i) {
        const std::string ssidK = makeKeyIndexed("ssid", i);
        const std::string pwK   = makeKeyIndexed("password", i);
        const std::string chK   = makeKeyIndexed("channel", i);
        if (i < static_cast<int>(count)) {
            NvsStatus err = nvs.setString(kNsWifi, ssidK.c_str(), list[i].ssid);
            if (err == kNvsOk) err = nvs.setString(kNsWifi, pwK.c_str(), list[i].password);
            if (err == kNvsOk) err = nvs.setU8(kNsWifi, chK.c_str(), list[i].channel);
            if (err == kNvsNoSpace) {
                outErr = "nvs_full: NVS partition full while saving Wi-Fi";
                return false;
            }
            if (err != kNvsOk) {
                outErr = "nvs_error: Failed saving Wi-Fi entry";
                return false;
            }
        } else {
            nvs.eraseKey(kNsWifi, ssidK.c_str());
            nvs.eraseKey(kNsWifi, pwK.c_str());
            nvs.eraseKey(kNsWifi, chK.c_str());
        }
    }
    return true;
}

int sanitizeVoiceTimeout(int v)
{
    constexpr int kSteps[] = {30, 60, 120, 300};
    for (int s : kSteps) {
        if (v == s) return s;
    }
    return 120;
}

const char* personalityPresetText(int preset)
{
    switch (preset) {
        case 1:  // Playful
            return "You are playful, witty, upbeat, and enjoy short clever remarks while remaining helpful.";
        case 2:  // Concise
            return "You are ultra-concise and direct. Answer in one crisp sentence unless the user asks for detail.";
        case 3:  // Tutor
            return "You are a patient, encouraging tutor who explains concepts step by step in clear plain language.";
        case 4:  // Custom
            return "";
        case 0:
        default:  // Companion
            return "You are a warm, witty, helpful desktop robot assistant.";
    }
}

/* -------------------------------------------------------------------------- */
/*                               Section Impls                                */
/* -------------------------------------------------------------------------- */

class DeviceSection final : public IConfigSection {
public:
    const char* id() const override { return "device"; }
    const char* title() const override { return "Device"; }

    void readJson(cJSON* out, bool /*maskSecrets*/) const override
    {
        const DeviceConfigData cfg = ConfigRegistry::instance().loadDeviceConfig();
        cJSON_AddStringToObject(out, "robot_name", cfg.robotName.c_str());
        cJSON_AddNumberToObject(out, "avatar_style", cfg.avatarStyle);
        cJSON_AddNumberToObject(out, "status_bar_mode", cfg.statusBarMode);
        cJSON_AddNumberToObject(out, "brightness", cfg.brightness);
        cJSON_AddNumberToObject(out, "volume", cfg.volume);
        cJSON_AddStringToObject(out, "timezone", cfg.timezone.c_str());
    }

    bool applyJson(const cJSON* in, std::string& outErr) override
    {
        DeviceConfigData cfg = ConfigRegistry::instance().loadDeviceConfig();
        std::string s;
        if (jsonGetString(in, "robot_name", s)) {
            s = trimCopy(s);
            if (s.size() > kMaxRobotNameBytes) {
                outErr = "field_limit: robot_name exceeds 24 UTF-8 bytes";
                return false;
            }
            cfg.robotName = s.empty() ? "StackChan" : s;
        }
        int num = 0;
        if (jsonGetInt(in, "avatar_style", num)) {
            cfg.avatarStyle = static_cast<uint8_t>(std::clamp(num, 0, 2));
        }
        if (jsonGetInt(in, "status_bar_mode", num)) {
            cfg.statusBarMode = static_cast<uint8_t>(std::clamp(num, 0, 1));
        }
        if (jsonGetInt(in, "brightness", num)) {
            cfg.brightness = static_cast<uint8_t>(std::clamp(num, 1, 100));
        }
        if (jsonGetInt(in, "volume", num)) {
            cfg.volume = static_cast<uint8_t>(std::clamp(num, 0, 100));
        }
        if (jsonGetString(in, "timezone", s)) {
            s = trimCopy(s);
            if (s.size() > 48) {
                outErr = "field_limit: timezone exceeds 48 bytes";
                return false;
            }
            if (!s.empty()) {
                cfg.timezone = s;
            }
        }
        return ConfigRegistry::instance().saveDeviceConfig(cfg, outErr);
    }
};

class WifiSection final : public IConfigSection {
public:
    const char* id() const override { return "wifi"; }
    const char* title() const override { return "Wi-Fi"; }

    void readJson(cJSON* out, bool maskSecrets) const override
    {
        cJSON_AddBoolToObject(out, "offline_mode", ConfigRegistry::instance().isOfflineMode());
        cJSON* nets         = cJSON_AddArrayToObject(out, "networks");
        const auto entries  = readWifiEntriesFromNvs();
        for (const auto& e : entries) {
            cJSON* obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "ssid", e.ssid.c_str());
            cJSON_AddBoolToObject(obj, "password_set", !e.password.empty());
            if (!maskSecrets) {
                cJSON_AddStringToObject(obj, "password", e.password.c_str());
            }
            cJSON_AddNumberToObject(obj, "channel", e.channel);
            cJSON_AddItemToArray(nets, obj);
        }
    }

    bool applyJson(const cJSON* in, std::string& outErr) override
    {
        bool b = false;
        if (jsonGetBool(in, "offline_mode", b)) {
            if (!ConfigRegistry::instance().setOfflineMode(b)) {
                outErr = "nvs_full: Unable to update offline_mode";
                return false;
            }
        }

        std::string target;
        if (jsonGetString(in, "remove_ssid", target) && !target.empty()) {
            auto entries = readWifiEntriesFromNvs();
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].ssid == target) {
                    entries.erase(entries.begin() + static_cast<ptrdiff_t>(i));
                    return writeWifiEntriesToNvs(entries, outErr);
                }
            }
            return true;
        }
        if (jsonGetString(in, "default_ssid", target) && !target.empty()) {
            auto entries = readWifiEntriesFromNvs();
            for (size_t i = 0; i < entries.size(); ++i) {
                if (entries[i].ssid == target) {
                    WifiEntry chosen = std::move(entries[i]);
                    entries.erase(entries.begin() + static_cast<ptrdiff_t>(i));
                    entries.insert(entries.begin(), std::move(chosen));
                    return writeWifiEntriesToNvs(entries, outErr);
                }
            }
            return true;
        }

        const cJSON* nets = cJSON_GetObjectItemCaseSensitive(in, "networks");
        if (!cJSON_IsArray(nets)) {
            return true;
        }

        const auto existing = readWifiEntriesFromNvs();
        std::vector<WifiEntry> next;
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, nets)
        {
            if (next.size() >= kMaxWifiNetworks) break;
            if (!cJSON_IsObject(item)) continue;
            std::string ssid;
            if (!jsonGetString(item, "ssid", ssid)) continue;
            ssid = trimCopy(ssid);
            if (ssid.empty() || ssid.size() > 32) {
                outErr = "field_limit: Wi-Fi SSID must be 1..32 bytes";
                return false;
            }
            std::string pw;
            const bool hasPw = jsonGetString(item, "password", pw);
            if (pw.size() > 64) {
                outErr = "field_limit: Wi-Fi password exceeds 64 bytes";
                return false;
            }
            if (!hasPw || pw.empty()) {
                for (const auto& prev : existing) {
                    if (prev.ssid == ssid) {
                        pw = prev.password;
                        break;
                    }
                }
            }
            int ch = 0;
            jsonGetInt(item, "channel", ch);
            next.push_back({std::move(ssid), std::move(pw), static_cast<uint8_t>(std::clamp(ch, 0, 177))});
        }
        return writeWifiEntriesToNvs(next, outErr);
    }
};

class VoiceSection final : public IConfigSection {
public:
    const char* id() const override { return "voice"; }
    const char* title() const override { return "Voice & Gemini"; }

    void readJson(cJSON* out, bool maskSecrets) const override
    {
        const VoiceConfigData cfg = ConfigRegistry::instance().loadVoiceConfig();
        cJSON_AddBoolToObject(out, "api_key_set", !cfg.apiKey.empty());
        if (maskSecrets) {
            cJSON_AddStringToObject(out, "api_key_preview", maskSecretPreview(cfg.apiKey).c_str());
        } else if (!cfg.apiKey.empty()) {
            cJSON_AddStringToObject(out, "api_key", cfg.apiKey.c_str());
        }
        cJSON_AddStringToObject(out, "model", cfg.model.c_str());
        cJSON_AddStringToObject(out, "voice", cfg.voice.c_str());
        cJSON_AddNumberToObject(out, "pitch_pct", cfg.pitchPct);
        cJSON_AddNumberToObject(out, "personality_preset", cfg.personalityPreset);
        cJSON_AddStringToObject(out, "system_prompt", cfg.systemPrompt.c_str());
        cJSON_AddBoolToObject(out, "ext_prompt", cfg.extPrompt);
        cJSON_AddStringToObject(out, "wake_phrase", cfg.wakePhrase.c_str());
        cJSON_AddNumberToObject(out, "wake_sens", cfg.wakeSens);
        cJSON_AddNumberToObject(out, "listen_timeout_s", cfg.listenTimeoutS);
        cJSON_AddNumberToObject(out, "mic_sens", cfg.micSens);
        cJSON_AddBoolToObject(out, "speak_move", cfg.speakMove);
        cJSON_AddBoolToObject(out, "dance", cfg.dance);
        cJSON_AddBoolToObject(out, "google_search", cfg.googleSearch);
    }

    bool applyJson(const cJSON* in, std::string& outErr) override
    {
        VoiceConfigData cfg = ConfigRegistry::instance().loadVoiceConfig();
        bool applySecret    = false;
        bool clearApiKey    = false;

        jsonGetBool(in, "clear_api_key", clearApiKey);
        std::string s;
        if (jsonGetString(in, "api_key", s)) {
            s = trimCopy(s);
            if (!s.empty()) {
                if (s.size() > 128) {
                    outErr = "field_limit: api_key exceeds 128 bytes";
                    return false;
                }
                cfg.apiKey  = s;
                applySecret = true;
            }
        }
        if (jsonGetString(in, "model", s)) {
            s = trimCopy(s);
            if (!s.empty()) cfg.model = truncateUtf8Bytes(s, 64);
        }
        if (jsonGetString(in, "voice", s)) {
            s = trimCopy(s);
            if (!s.empty()) cfg.voice = truncateUtf8Bytes(s, 24);
        }
        int num = 0;
        if (jsonGetInt(in, "pitch_pct", num)) cfg.pitchPct = std::clamp(num, 85, 130);
        if (jsonGetInt(in, "personality_preset", num)) cfg.personalityPreset = std::clamp(num, 0, 4);
        if (jsonGetString(in, "wake_phrase", s)) {
            s = trimCopy(s);
            if (!s.empty()) cfg.wakePhrase = truncateUtf8Bytes(s, 48);
        }
        if (jsonGetInt(in, "wake_sens", num)) cfg.wakeSens = std::clamp(num, 10, 95);
        if (jsonGetInt(in, "listen_timeout_s", num)) cfg.listenTimeoutS = sanitizeVoiceTimeout(num);
        if (jsonGetInt(in, "mic_sens", num)) cfg.micSens = std::clamp(num, 10, 100);
        bool b = false;
        if (jsonGetBool(in, "speak_move", b)) cfg.speakMove = b;
        if (jsonGetBool(in, "dance", b)) cfg.dance = b;
        if (jsonGetBool(in, "google_search", b)) cfg.googleSearch = b;
        if (jsonGetBool(in, "ext_prompt", b)) cfg.extPrompt = b;

        if (jsonGetString(in, "system_prompt", s)) {
            if (s.size() > kMaxSystemPromptBytes) {
                const auto& hooks  = ConfigRegistry::instance().deviceHooks();
                const bool sdReady = hooks.onCheckSdFat32 && hooks.onCheckSdFat32();
                if (!sdReady || !hooks.onWriteExtPromptSd) {
                    outErr = "prompt_too_long: System prompt exceeds 400 UTF-8 bytes without FAT32 microSD";
                    return false;
                }
                if (s.size() > 4096) {
                    outErr = "field_limit: Extended prompt exceeds 4096 bytes";
                    return false;
                }
                if (!hooks.onWriteExtPromptSd(s, outErr)) {
                    return false;
                }
                cfg.extPrompt    = true;
                cfg.systemPrompt = truncateUtf8Bytes(s, kMaxSystemPromptBytes);
            } else {
                cfg.systemPrompt = s;
                if (!jsonGetBool(in, "ext_prompt", b)) {
                    cfg.extPrompt = false;
                }
            }
        }

        return ConfigRegistry::instance().saveVoiceConfig(cfg, applySecret, clearApiKey, outErr);
    }
};

class TvSection final : public IConfigSection {
public:
    const char* id() const override { return "tv"; }
    const char* title() const override { return "Android TV"; }

    void readJson(cJSON* out, bool /*maskSecrets*/) const override
    {
        auto& nvs = SafeNvs::instance();
        int32_t activeIdx = 0;
        nvs.getInt(kNsAppTv, "active_idx", activeIdx, 0);
        cJSON_AddNumberToObject(out, "active_idx", activeIdx);

        std::string rawTvs;
        nvs.getString(kNsAppTv, "tv_list", rawTvs, "");
        cJSON* tvArr = cJSON_AddArrayToObject(out, "tv_list");
        parseDelimitedLines(rawTvs, kMaxTvSavedDevices, [&](const std::vector<std::string>& cols) {
            if (cols.empty() || cols[0].empty()) return;
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "ip", cols[0].c_str());
            cJSON_AddStringToObject(item, "name", cols.size() >= 2 ? cols[1].c_str() : "TV");
            cJSON_AddBoolToObject(item, "paired", cols.size() >= 3 && cols[2] == "1");
            if (cols.size() >= 4 && !cols[3].empty()) {
                cJSON_AddStringToObject(item, "mac", cols[3].c_str());
            }
            cJSON_AddItemToArray(tvArr, item);
        });

        std::string rawApps;
        nvs.getString(kNsAppTv, "learned_apps", rawApps, "");
        cJSON* appArr = cJSON_AddArrayToObject(out, "learned_apps");
        parseDelimitedLines(rawApps, kMaxTvLearnedApps, [&](const std::vector<std::string>& cols) {
            if (cols.empty() || cols[0].empty()) return;
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "package", cols[0].c_str());
            cJSON_AddStringToObject(item, "label", cols.size() >= 2 ? cols[1].c_str() : cols[0].c_str());
            cJSON_AddBoolToObject(item, "pinned", cols.size() >= 3 && cols[2] == "1");
            cJSON_AddItemToArray(appArr, item);
        });
    }

    bool applyJson(const cJSON* in, std::string& outErr) override
    {
        auto& nvs = SafeNvs::instance();

        const cJSON* tvArr = cJSON_GetObjectItemCaseSensitive(in, "tv_list");
        if (cJSON_IsArray(tvArr)) {
            std::string serialized;
            std::string firstIp, firstName;
            bool firstPaired = false;
            int count        = 0;
            const cJSON* el  = nullptr;
            cJSON_ArrayForEach(el, tvArr)
            {
                if (count >= static_cast<int>(kMaxTvSavedDevices)) break;
                if (!cJSON_IsObject(el)) continue;
                std::string ip, name, mac;
                bool paired = false;
                if (!jsonGetString(el, "ip", ip)) continue;
                ip = sanitizePipeField(ip);
                if (ip.empty()) continue;
                jsonGetString(el, "name", name);
                name = sanitizePipeField(name);
                if (name.empty()) name = "TV " + std::to_string(count + 1);
                jsonGetBool(el, "paired", paired);
                if (jsonGetString(el, "mac", mac)) {
                    mac = sanitizePipeField(mac);
                    if (mac.size() > 17) mac.resize(17);
                }
                if (!serialized.empty()) serialized.push_back('\n');
                serialized += ip + "|" + name + "|" + (paired ? "1" : "0");
                if (!mac.empty()) serialized += "|" + mac;
                if (count == 0) {
                    firstIp     = ip;
                    firstName   = name;
                    firstPaired = paired;
                }
                ++count;
            }
            const NvsStatus st = nvs.writeStringSparse(kNsAppTv, "tv_list", serialized);
            if (st != kNvsOk) {
                outErr = (st == kNvsNoSpace) ? "nvs_full: NVS full" : "nvs_error: Failed saving TV list";
                return false;
            }
            int activeIdx = 0;
            jsonGetInt(in, "active_idx", activeIdx);
            if (count == 0) activeIdx = -1;
            else activeIdx = std::clamp(activeIdx, 0, count - 1);
            nvs.setInt(kNsAppTv, "active_idx", activeIdx);
            nvs.writeStringSparse(kNsAppTv, "tv_ip", firstIp);
            nvs.writeStringSparse(kNsAppTv, "tv_name", firstName);
            nvs.setInt(kNsAppTv, "paired", firstPaired ? 1 : 0);
        } else {
            int activeIdx = 0;
            if (jsonGetInt(in, "active_idx", activeIdx)) {
                nvs.setInt(kNsAppTv, "active_idx", std::max(-1, activeIdx));
            }
        }

        const cJSON* appArr = cJSON_GetObjectItemCaseSensitive(in, "learned_apps");
        if (cJSON_IsArray(appArr)) {
            std::string serialized;
            int count       = 0;
            const cJSON* el = nullptr;
            cJSON_ArrayForEach(el, appArr)
            {
                if (count >= static_cast<int>(kMaxTvLearnedApps)) break;
                if (!cJSON_IsObject(el)) continue;
                std::string pkg, label;
                bool pinned = false;
                if (!jsonGetString(el, "package", pkg)) continue;
                pkg = sanitizePipeField(pkg);
                if (pkg.empty()) continue;
                jsonGetString(el, "label", label);
                label = sanitizePipeField(label);
                if (label.empty()) label = pkg;
                jsonGetBool(el, "pinned", pinned);
                if (!serialized.empty()) serialized.push_back('\n');
                serialized += pkg + "|" + label + "|" + (pinned ? "1" : "0");
                ++count;
            }
            const NvsStatus st = nvs.writeStringSparse(kNsAppTv, "learned_apps", serialized);
            if (st != kNvsOk) {
                outErr = (st == kNvsNoSpace) ? "nvs_full: NVS full" : "nvs_error: Failed saving learned TV apps";
                return false;
            }
        }

        const auto& hooks = ConfigRegistry::instance().deviceHooks();
        if (hooks.onTvChanged) hooks.onTvChanged();
        return true;
    }

private:
    template <typename Fn>
    static void parseDelimitedLines(const std::string& raw, size_t maxItems, Fn&& cb)
    {
        size_t pos   = 0;
        size_t count = 0;
        while (pos < raw.size() && count < maxItems) {
            size_t nl = raw.find('\n', pos);
            if (nl == std::string::npos) nl = raw.size();
            std::string line = trimCopy(raw.substr(pos, nl - pos));
            pos              = nl + 1;
            if (line.empty()) continue;

            std::vector<std::string> cols;
            size_t start = 0;
            while (start <= line.size()) {
                size_t bar = line.find('|', start);
                if (bar == std::string::npos) {
                    cols.push_back(trimCopy(line.substr(start)));
                    break;
                }
                cols.push_back(trimCopy(line.substr(start, bar - start)));
                start = bar + 1;
            }
            cb(cols);
            ++count;
        }
    }
};

class MusicSection final : public IConfigSection {
public:
    const char* id() const override { return "music"; }
    const char* title() const override { return "Music & Radio"; }

    void readJson(cJSON* out, bool /*maskSecrets*/) const override
    {
        const MusicConfigData cfg = ConfigRegistry::instance().loadMusicConfig();
        cJSON* arr                = cJSON_AddArrayToObject(out, "stations");
        for (const auto& entry : cfg.stations) {
            const size_t sep = entry.find('|');
            if (sep == std::string::npos) continue;
            cJSON* obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "name", entry.substr(0, sep).c_str());
            cJSON_AddStringToObject(obj, "url", entry.substr(sep + 1).c_str());
            cJSON_AddItemToArray(arr, obj);
        }
        cJSON_AddNumberToObject(out, "loop_mode", cfg.loopMode);
        cJSON_AddBoolToObject(out, "shuffle", cfg.shuffle);
        cJSON_AddBoolToObject(out, "lights", cfg.lights);
        cJSON_AddBoolToObject(out, "move", cfg.move);
    }

    bool applyJson(const cJSON* in, std::string& outErr) override
    {
        MusicConfigData cfg = ConfigRegistry::instance().loadMusicConfig();
        int num             = 0;
        bool b              = false;
        if (jsonGetInt(in, "loop_mode", num)) cfg.loopMode = std::clamp(num, 0, 2);
        if (jsonGetBool(in, "shuffle", b)) cfg.shuffle = b;
        if (jsonGetBool(in, "lights", b)) cfg.lights = b;
        if (jsonGetBool(in, "move", b)) cfg.move = b;

        const cJSON* arr = cJSON_GetObjectItemCaseSensitive(in, "stations");
        if (cJSON_IsArray(arr)) {
            cfg.stations.clear();
            const cJSON* el = nullptr;
            cJSON_ArrayForEach(el, arr)
            {
                if (cfg.stations.size() >= kMaxRadioStations) {
                    outErr = "field_limit: Maximum 8 NVS radio stations supported";
                    return false;
                }
                std::string name, url;
                if (cJSON_IsString(el) && el->valuestring) {
                    std::string s = el->valuestring;
                    size_t bar    = s.find('|');
                    if (bar != std::string::npos) {
                        name = sanitizePipeField(s.substr(0, bar));
                        url  = trimCopy(s.substr(bar + 1));
                    }
                } else if (cJSON_IsObject(el)) {
                    jsonGetString(el, "name", name);
                    jsonGetString(el, "url", url);
                    name = sanitizePipeField(name);
                    url  = trimCopy(url);
                }
                if (name.empty() || !isValidHttpUrl(url)) {
                    outErr = "invalid_json: Each station requires non-empty name and http(s) URL";
                    return false;
                }
                cfg.stations.push_back(name + "|" + url);
            }
        }
        return ConfigRegistry::instance().saveMusicConfig(cfg, outErr);
    }
};

class AppCenterSection final : public IConfigSection {
public:
    const char* id() const override { return "app_center"; }
    const char* title() const override { return "App Center"; }

    void readJson(cJSON* out, bool /*maskSecrets*/) const override
    {
        const AppCenterConfigData cfg = ConfigRegistry::instance().loadAppCenterConfig();
        cJSON_AddStringToObject(out, "source", cfg.source.c_str());
        cJSON_AddStringToObject(out, "custom_url", cfg.customUrl.c_str());
    }

    bool applyJson(const cJSON* in, std::string& outErr) override
    {
        AppCenterConfigData cfg = ConfigRegistry::instance().loadAppCenterConfig();
        std::string s;
        if (jsonGetString(in, "source", s)) {
            if (s == "Official" || s == "Community" || s == "SD") {
                cfg.source = s;
            } else {
                outErr = "invalid_json: Invalid app_center source";
                return false;
            }
        }
        if (jsonGetString(in, "custom_url", s)) {
            s = trimCopy(s);
            if (!s.empty() && !isValidHttpUrl(s)) {
                outErr = "invalid_json: custom_url must begin with http:// or https://";
                return false;
            }
            if (s.size() > kMaxCustomUrlBytes) {
                outErr = "field_limit: custom_url exceeds 192 bytes";
                return false;
            }
            if (!s.empty()) cfg.customUrl = s;
        }
        return ConfigRegistry::instance().saveAppCenterConfig(cfg, outErr);
    }
};

class AppsSection final : public IConfigSection {
public:
    const char* id() const override { return "apps"; }
    const char* title() const override { return "Launcher Apps"; }

    void readJson(cJSON* out, bool /*maskSecrets*/) const override
    {
        uint16_t mask = 0x3FF;
        SafeNvs::instance().getU16(kNsToggles, kKeyVisible, mask, 0x3FF);
        cJSON_AddNumberToObject(out, "visible_mask", mask);
    }

    bool applyJson(const cJSON* in, std::string& outErr) override
    {
        int mask = 0x3FF;
        if (!jsonGetInt(in, "visible_mask", mask)) {
            return true;
        }
        const uint16_t clipped = static_cast<uint16_t>(mask) & 0x3FFu;
        const NvsStatus st     = SafeNvs::instance().setU16(kNsToggles, kKeyVisible, clipped);
        if (st == kNvsNoSpace) {
            outErr = "nvs_full: NVS partition full";
            return false;
        }
        if (st != kNvsOk) {
            outErr = "nvs_error: Failed saving launcher toggles";
            return false;
        }
        const auto& hooks = ConfigRegistry::instance().deviceHooks();
        if (hooks.onAppsVisibilityChanged) hooks.onAppsVisibilityChanged();
        return true;
    }
};

std::string extractErrorCode(const std::string& err)
{
    const size_t colon = err.find(':');
    if (colon != std::string::npos && colon > 0 && colon <= 24) {
        return err.substr(0, colon);
    }
    return "invalid_json";
}

}  // namespace

std::string truncateUtf8Bytes(std::string_view input, size_t maxBytes)
{
    if (input.size() <= maxBytes) {
        return std::string(input);
    }
    size_t len = maxBytes;
    // Back up across any UTF-8 continuation bytes (10xxxxxx) before a multi-byte sequence start.
    while (len > 0 && (static_cast<unsigned char>(input[len]) & 0xC0) == 0x80) {
        --len;
    }
    return std::string(input.substr(0, len));
}

std::string sanitizeApPrefix(std::string_view robotName)
{
    std::string out;
    out.reserve(kMaxRobotNameBytes);
    for (unsigned char c : robotName) {
        if (out.size() >= kMaxRobotNameBytes) break;
        if (std::isalnum(c) || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ' && !out.empty() && out.back() != '-') {
            out.push_back('-');
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    return out.empty() ? std::string("StackChan") : out;
}

ConfigRegistry& ConfigRegistry::instance()
{
    static ConfigRegistry inst;
    return inst;
}

void ConfigRegistry::registerDefaultSections()
{
    std::lock_guard<std::mutex> lock(_mtx);
    _sections.clear();
    _sections.push_back(std::make_unique<DeviceSection>());
    _sections.push_back(std::make_unique<WifiSection>());
#if STACKCHAN_ENABLE_APP_VOICE || defined(STACKCHAN_HOST_TEST)
    _sections.push_back(std::make_unique<VoiceSection>());
#endif
#if STACKCHAN_ENABLE_APP_TV || STACKCHAN_ENABLE_APP_VOICE || defined(STACKCHAN_HOST_TEST)
    _sections.push_back(std::make_unique<TvSection>());
#endif
#if STACKCHAN_ENABLE_APP_MUSIC || STACKCHAN_ENABLE_APP_VOICE || defined(STACKCHAN_HOST_TEST)
    _sections.push_back(std::make_unique<MusicSection>());
#endif
    _sections.push_back(std::make_unique<AppCenterSection>());
    _sections.push_back(std::make_unique<AppsSection>());
}

void ConfigRegistry::registerSection(std::unique_ptr<IConfigSection> section)
{
    if (!section) return;
    std::lock_guard<std::mutex> lock(_mtx);
    _sections.push_back(std::move(section));
}

void ConfigRegistry::clearSectionsForTesting()
{
    std::lock_guard<std::mutex> lock(_mtx);
    _sections.clear();
}

void ConfigRegistry::setDeviceHooks(DeviceApplyHooks hooks)
{
    std::lock_guard<std::mutex> lock(_mtx);
    _hooks = std::move(hooks);
}

const DeviceApplyHooks& ConfigRegistry::deviceHooks() const
{
    return _hooks;
}

const IConfigSection* ConfigRegistry::findSection(std::string_view id) const
{
    for (const auto& s : _sections) {
        if (id == s->id()) return s.get();
    }
    return nullptr;
}

IConfigSection* ConfigRegistry::findSection(std::string_view id)
{
    for (auto& s : _sections) {
        if (id == s->id()) return s.get();
    }
    return nullptr;
}

bool ConfigRegistry::migrateLegacyGeminiToVoice()
{
    auto& nvs = SafeNvs::instance();
    const bool hasCfgV1 = nvs.exists(kNsAppVoice, kKeyCfgV1);
    const bool hasLegacy = nvs.exists(kNsAppGemini, kKeyApiKey) || nvs.exists(kNsGeminiLive, kKeyApiKey) ||
                           nvs.exists(kNsAppVoice, "wake_phrase");
    if (hasCfgV1 || !hasLegacy) {
        return true;
    }

    VoiceConfigData cfg = loadVoiceConfig();

    std::string tmp;
    if (nvs.getString(kNsAppGemini, kKeyApiKey, tmp) == kNvsOk && isValidCleanText(tmp, 128)) {
        cfg.apiKey = tmp;
    } else if (nvs.getString(kNsGeminiLive, kKeyApiKey, tmp) == kNvsOk && isValidCleanText(tmp, 128)) {
        cfg.apiKey = tmp;
    }

    if (nvs.getString(kNsAppGemini, "model", tmp) == kNvsOk && isValidCleanText(tmp, 64)) {
        cfg.model = tmp;
    } else if (nvs.getString(kNsGeminiLive, "model", tmp) == kNvsOk && isValidCleanText(tmp, 64)) {
        cfg.model = tmp;
    }

    if (nvs.getString(kNsGeminiLive, "voice", tmp) == kNvsOk && isValidCleanText(tmp, 24)) {
        cfg.voice = tmp;
    } else if (nvs.getString(kNsAppGemini, "voice", tmp) == kNvsOk && isValidCleanText(tmp, 24)) {
        cfg.voice = tmp;
    }

    int32_t iVal = 0;
    if (nvs.getInt(kNsGeminiLive, "pitch_pct", iVal) == kNvsOk) cfg.pitchPct = std::clamp<int>(iVal, 85, 130);
    if (nvs.getInt(kNsGeminiLive, "mic_sens", iVal) == kNvsOk) cfg.micSens = std::clamp<int>(iVal, 10, 100);
    bool bVal = true;
    if (nvs.getBool(kNsGeminiLive, "speak_move", bVal) == kNvsOk) cfg.speakMove = bVal;
    if (nvs.getBool(kNsGeminiLive, "google_search", bVal) == kNvsOk) cfg.googleSearch = bVal;

    if (nvs.getString(kNsAppVoice, "wake_phrase", tmp) == kNvsOk && isValidCleanText(tmp, 48)) {
        cfg.wakePhrase = tmp;
    }
    if (nvs.getInt(kNsAppVoice, "wake_sens", iVal) == kNvsOk) cfg.wakeSens = std::clamp<int>(iVal, 10, 95);
    if (nvs.getInt(kNsAppVoice, "listen_s", iVal) == kNvsOk) cfg.listenTimeoutS = sanitizeVoiceTimeout(iVal);
    if (nvs.getInt(kNsAppVoice, "dance", iVal) == kNvsOk) cfg.dance = (iVal != 0);

    std::string err;
    if (!saveVoiceConfig(cfg, !cfg.apiKey.empty(), false, err)) {
        // Keep legacy namespaces untouched on failure so no credentials are lost.
        return false;
    }

    // Erase legacy duplicates only after target commit succeeds.
    nvs.eraseNamespace(kNsAppGemini);
    nvs.eraseNamespace(kNsGeminiLive);
    nvs.eraseKey(kNsAppVoice, "wake_phrase");
    nvs.eraseKey(kNsAppVoice, "wake_sens");
    nvs.eraseKey(kNsAppVoice, "listen_s");
    nvs.eraseKey(kNsAppVoice, "dance");
    return true;
}

cJSON* ConfigRegistry::exportCanonicalJson(bool maskSecrets) const
{
    std::lock_guard<std::mutex> lock(_mtx);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON* secs = cJSON_AddObjectToObject(root, "sections");
    for (const auto& s : _sections) {
        cJSON* obj = cJSON_AddObjectToObject(secs, s->id());
        s->readJson(obj, maskSecrets);
    }
    return root;
}

std::string ConfigRegistry::exportCanonicalJsonString(bool maskSecrets, bool pretty) const
{
    cJSON* root = exportCanonicalJson(maskSecrets);
    if (!root) return "{}";
    char* raw = pretty ? cJSON_Print(root) : cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) return "{}";
    std::string out(raw);
    cJSON_free(raw);
    return out;
}

bool ConfigRegistry::applyCanonicalJson(const cJSON* root, std::vector<std::string>& outApplied, std::string& outErr,
                                        std::string& outErrCode)
{
    outApplied.clear();
    outErr.clear();
    outErrCode.clear();

    if (!root || !cJSON_IsObject(root)) {
        outErrCode = "invalid_json";
        outErr     = "Root JSON must be an object";
        return false;
    }

    const cJSON* secs = cJSON_GetObjectItemCaseSensitive(root, "sections");
    if (!cJSON_IsObject(secs)) {
        outErrCode = "invalid_json";
        outErr     = "Missing 'sections' JSON object";
        return false;
    }

    const cJSON* child = nullptr;
    cJSON_ArrayForEach(child, secs)
    {
        if (!child->string || !cJSON_IsObject(child)) {
            outErrCode = "invalid_json";
            outErr     = "Section payload must be a JSON object";
            return false;
        }
        IConfigSection* sec = findSection(child->string);
        if (!sec) {
            continue;  // Ignore sections disabled in this modular build cleanly.
        }
        std::string err;
        if (!sec->applyJson(child, err)) {
            outErrCode = extractErrorCode(err);
            outErr     = err;
            return false;
        }
        outApplied.emplace_back(child->string);
    }
    return true;
}

bool ConfigRegistry::applyCanonicalJsonString(const std::string& jsonStr, std::vector<std::string>& outApplied,
                                              std::string& outErr, std::string& outErrCode)
{
    cJSON* root = cJSON_Parse(jsonStr.c_str());
    if (!root) {
        outErrCode = "invalid_json";
        outErr     = "Malformed JSON payload";
        return false;
    }
    const bool ok = applyCanonicalJson(root, outApplied, outErr, outErrCode);
    cJSON_Delete(root);
    return ok;
}

bool ConfigRegistry::importLegacyTxtBundle(const LegacyTxtBundle& bundle, std::vector<std::string>& outApplied,
                                           std::string& outErr)
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON* secs = cJSON_AddObjectToObject(root, "sections");

    if (!bundle.geminiLines.empty() || !bundle.voiceLines.empty() || !bundle.personalityLines.empty()) {
        cJSON* voice = cJSON_AddObjectToObject(secs, "voice");
        if (!bundle.geminiLines.empty()) {
            const std::string key = trimCopy(bundle.geminiLines[0]);
            if (key.size() >= 10) cJSON_AddStringToObject(voice, "api_key", key.c_str());
            if (bundle.geminiLines.size() >= 2 && !trimCopy(bundle.geminiLines[1]).empty()) {
                cJSON_AddStringToObject(voice, "model", trimCopy(bundle.geminiLines[1]).c_str());
            }
            if (bundle.geminiLines.size() >= 3 && !trimCopy(bundle.geminiLines[2]).empty()) {
                cJSON_AddStringToObject(voice, "voice", trimCopy(bundle.geminiLines[2]).c_str());
            }
        }
        if (!bundle.voiceLines.empty()) {
            const std::string phrase = trimCopy(bundle.voiceLines[0]);
            if (!phrase.empty()) cJSON_AddStringToObject(voice, "wake_phrase", phrase.c_str());
            if (bundle.voiceLines.size() >= 2) {
                const int sens = std::atoi(bundle.voiceLines[1].c_str());
                if (sens >= 10 && sens <= 95) cJSON_AddNumberToObject(voice, "wake_sens", sens);
            }
        }
        if (!bundle.personalityLines.empty()) {
            std::string merged;
            for (const auto& l : bundle.personalityLines) {
                if (!merged.empty()) merged.push_back(' ');
                merged += trimCopy(l);
            }
            if (!merged.empty()) {
                cJSON_AddStringToObject(voice, "system_prompt", merged.c_str());
                cJSON_AddNumberToObject(voice, "personality_preset", 4);
            }
        }
    }

    if (!bundle.radioLines.empty()) {
        cJSON* music = cJSON_AddObjectToObject(secs, "music");
        cJSON* arr   = cJSON_AddArrayToObject(music, "stations");
        for (const auto& line : bundle.radioLines) {
            if (cJSON_GetArraySize(arr) >= static_cast<int>(kMaxRadioStations)) break;
            const size_t bar = line.find('|');
            if (bar == std::string::npos) continue;
            const std::string name = sanitizePipeField(line.substr(0, bar));
            const std::string url  = trimCopy(line.substr(bar + 1));
            if (name.empty() || !isValidHttpUrl(url)) continue;
            cJSON* st = cJSON_CreateObject();
            cJSON_AddStringToObject(st, "name", name.c_str());
            cJSON_AddStringToObject(st, "url", url.c_str());
            cJSON_AddItemToArray(arr, st);
        }
    }

    if (!bundle.tvLines.empty() || !bundle.tvAppsLines.empty()) {
        cJSON* tv = cJSON_AddObjectToObject(secs, "tv");
        if (!bundle.tvLines.empty()) {
            cJSON* arr = cJSON_AddArrayToObject(tv, "tv_list");
            for (const auto& l : bundle.tvLines) {
                if (cJSON_GetArraySize(arr) >= static_cast<int>(kMaxTvSavedDevices)) break;
                const size_t bar       = l.find('|');
                const std::string ip   = trimCopy(bar == std::string::npos ? l : l.substr(0, bar));
                const std::string name = (bar == std::string::npos) ? "" : trimCopy(l.substr(bar + 1));
                if (ip.empty()) continue;
                cJSON* dev = cJSON_CreateObject();
                cJSON_AddStringToObject(dev, "ip", ip.c_str());
                cJSON_AddStringToObject(dev, "name",
                                        name.empty() ? ("TV " + std::to_string(cJSON_GetArraySize(arr) + 1)).c_str()
                                                     : name.c_str());
                cJSON_AddBoolToObject(dev, "paired", false);
                cJSON_AddItemToArray(arr, dev);
            }
        }
        if (!bundle.tvAppsLines.empty()) {
            cJSON* arr = cJSON_AddArrayToObject(tv, "learned_apps");
            for (const auto& l : bundle.tvAppsLines) {
                if (cJSON_GetArraySize(arr) >= static_cast<int>(kMaxTvLearnedApps)) break;
                const size_t bar = l.find('|');
                if (bar == std::string::npos) continue;
                const std::string label = trimCopy(l.substr(0, bar));
                const std::string pkg   = trimCopy(l.substr(bar + 1));
                if (label.empty() || pkg.empty()) continue;
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "package", pkg.c_str());
                cJSON_AddStringToObject(item, "label", label.c_str());
                cJSON_AddBoolToObject(item, "pinned", true);
                cJSON_AddItemToArray(arr, item);
            }
        }
    }

    if (!bundle.storeLines.empty()) {
        const std::string url = trimCopy(bundle.storeLines[0]);
        if (isValidHttpUrl(url)) {
            cJSON* ac = cJSON_AddObjectToObject(secs, "app_center");
            cJSON_AddStringToObject(ac, "source", "Community");
            cJSON_AddStringToObject(ac, "custom_url", truncateUtf8Bytes(url, kMaxCustomUrlBytes).c_str());
        }
    }

    std::string errCode;
    const bool ok = applyCanonicalJson(root, outApplied, outErr, errCode);
    cJSON_Delete(root);
    return ok;
}

DeviceConfigData ConfigRegistry::loadDeviceConfig() const
{
    DeviceConfigData cfg;
    auto& nvs = SafeNvs::instance();
    if (cJSON* obj = readJsonObjectFromNvs(kNsDevice, kKeyCfgV1)) {
        std::string name;
        if (jsonGetString(obj, "name", name) && !name.empty()) {
            cfg.robotName = truncateUtf8Bytes(name, kMaxRobotNameBytes);
        }
        int v = 0;
        if (jsonGetInt(obj, "av", v)) cfg.avatarStyle = static_cast<uint8_t>(std::clamp(v, 0, 2));
        if (jsonGetInt(obj, "sb", v)) cfg.statusBarMode = static_cast<uint8_t>(std::clamp(v, 0, 1));
        if (jsonGetInt(obj, "br", v)) cfg.brightness = static_cast<uint8_t>(std::clamp(v, 1, 100));
        if (jsonGetInt(obj, "vol", v)) cfg.volume = static_cast<uint8_t>(std::clamp(v, 0, 100));
        cJSON_Delete(obj);
    } else {
        // Hydrate defaults from legacy HAL keys if cfg_v1 is not created yet.
        int32_t iVal = 0;
        if (nvs.getInt("display", "brightness", iVal) == kNvsOk) {
            cfg.brightness = static_cast<uint8_t>(std::clamp<int>(iVal, 1, 100));
        }
        if (nvs.getInt("audio", "output_volume", iVal) == kNvsOk) {
            cfg.volume = static_cast<uint8_t>(std::clamp<int>(iVal, 0, 100));
        }
    }
    nvs.getString(kNsSystem, "tz", cfg.timezone, "GMT0");
    if (cfg.timezone.empty()) cfg.timezone = "GMT0";
    return cfg;
}

bool ConfigRegistry::saveDeviceConfig(const DeviceConfigData& cfg, std::string& outErr)
{
    cJSON* obj            = cJSON_CreateObject();
    const std::string nm  = cfg.robotName.empty() ? "StackChan" : truncateUtf8Bytes(cfg.robotName, kMaxRobotNameBytes);
    cJSON_AddStringToObject(obj, "name", nm.c_str());
    cJSON_AddNumberToObject(obj, "av", std::clamp<int>(cfg.avatarStyle, 0, 2));
    cJSON_AddNumberToObject(obj, "sb", std::clamp<int>(cfg.statusBarMode, 0, 1));
    cJSON_AddNumberToObject(obj, "br", std::clamp<int>(cfg.brightness, 1, 100));
    cJSON_AddNumberToObject(obj, "vol", std::clamp<int>(cfg.volume, 0, 100));

    const bool ok = writeJsonObjectToNvs(kNsDevice, kKeyCfgV1, obj, outErr);
    cJSON_Delete(obj);
    if (!ok) return false;

    const std::string tz = cfg.timezone.empty() ? "GMT0" : truncateUtf8Bytes(cfg.timezone, 48);
    if (SafeNvs::instance().setString(kNsSystem, "tz", tz) == kNvsNoSpace) {
        outErr = "nvs_full: Unable to save timezone";
        return false;
    }

    if (_hooks.onBrightness) _hooks.onBrightness(cfg.brightness);
    if (_hooks.onVolume) _hooks.onVolume(cfg.volume);
    if (_hooks.onTimezone) _hooks.onTimezone(tz);
    if (_hooks.onAvatarStyle) _hooks.onAvatarStyle(cfg.avatarStyle);
    if (_hooks.onStatusBarMode) _hooks.onStatusBarMode(cfg.statusBarMode);
    return true;
}

VoiceConfigData ConfigRegistry::loadVoiceConfig() const
{
    VoiceConfigData cfg;
    auto& nvs = SafeNvs::instance();
    nvs.getString(kNsAppVoice, kKeyApiKey, cfg.apiKey, "");

    if (cJSON* obj = readJsonObjectFromNvs(kNsAppVoice, kKeyCfgV1)) {
        std::string s;
        if (jsonGetString(obj, "model", s) && !s.empty()) cfg.model = s;
        if (jsonGetString(obj, "voice", s) && !s.empty()) cfg.voice = s;
        if (jsonGetString(obj, "prompt", s)) cfg.systemPrompt = truncateUtf8Bytes(s, kMaxSystemPromptBytes);
        if (jsonGetString(obj, "wake", s) && !s.empty()) cfg.wakePhrase = s;
        int v = 0;
        if (jsonGetInt(obj, "pitch", v)) cfg.pitchPct = std::clamp(v, 85, 130);
        if (jsonGetInt(obj, "preset", v)) cfg.personalityPreset = std::clamp(v, 0, 4);
        if (jsonGetInt(obj, "wake_s", v)) cfg.wakeSens = std::clamp(v, 10, 95);
        if (jsonGetInt(obj, "to", v)) cfg.listenTimeoutS = sanitizeVoiceTimeout(v);
        if (jsonGetInt(obj, "mic", v)) cfg.micSens = std::clamp(v, 10, 100);
        bool b = false;
        if (jsonGetBool(obj, "ext", b)) cfg.extPrompt = b;
        if (jsonGetBool(obj, "spk_mv", b)) cfg.speakMove = b;
        if (jsonGetBool(obj, "dance", b)) cfg.dance = b;
        if (jsonGetBool(obj, "gsearch", b)) cfg.googleSearch = b;
        cJSON_Delete(obj);
    }
    return cfg;
}

bool ConfigRegistry::saveVoiceConfig(const VoiceConfigData& cfg, bool applySecret, bool clearApiKey, std::string& outErr)
{
    auto& nvs = SafeNvs::instance();
    if (clearApiKey) {
        if (nvs.eraseKey(kNsAppVoice, kKeyApiKey) != kNvsOk) {
            outErr = "nvs_error: Failed clearing API key";
            return false;
        }
    } else if (applySecret && !cfg.apiKey.empty()) {
        const NvsStatus st = nvs.setString(kNsAppVoice, kKeyApiKey, cfg.apiKey);
        if (st == kNvsNoSpace) {
            outErr = "nvs_full: NVS partition full";
            return false;
        }
        if (st != kNvsOk) {
            outErr = "nvs_error: Failed saving API key";
            return false;
        }
    }

    cJSON* obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "model", cfg.model.empty() ? "gemini-3.8-live" : cfg.model.c_str());
    cJSON_AddStringToObject(obj, "voice", cfg.voice.empty() ? "Charon" : cfg.voice.c_str());
    cJSON_AddNumberToObject(obj, "pitch", std::clamp(cfg.pitchPct, 85, 130));
    cJSON_AddNumberToObject(obj, "preset", std::clamp(cfg.personalityPreset, 0, 4));
    cJSON_AddBoolToObject(obj, "ext", cfg.extPrompt);
    cJSON_AddStringToObject(obj, "wake", cfg.wakePhrase.empty() ? "Hi StackChan" : cfg.wakePhrase.c_str());
    cJSON_AddNumberToObject(obj, "wake_s", std::clamp(cfg.wakeSens, 10, 95));
    cJSON_AddNumberToObject(obj, "to", sanitizeVoiceTimeout(cfg.listenTimeoutS));
    cJSON_AddNumberToObject(obj, "mic", std::clamp(cfg.micSens, 10, 100));
    cJSON_AddBoolToObject(obj, "spk_mv", cfg.speakMove);
    cJSON_AddBoolToObject(obj, "dance", cfg.dance);
    cJSON_AddBoolToObject(obj, "gsearch", cfg.googleSearch);
    cJSON_AddStringToObject(obj, "prompt", truncateUtf8Bytes(cfg.systemPrompt, kMaxSystemPromptBytes).c_str());

    const bool ok = writeJsonObjectToNvs(kNsAppVoice, kKeyCfgV1, obj, outErr);
    cJSON_Delete(obj);
    return ok;
}

std::string ConfigRegistry::buildEffectiveSystemInstruction(const std::string& skillsContext) const
{
    const DeviceConfigData dev = loadDeviceConfig();
    const VoiceConfigData v    = loadVoiceConfig();
    const std::string name     = dev.robotName.empty() ? "StackChan" : dev.robotName;

    std::string personality;
    if (v.extPrompt && _hooks.onReadExtPromptSd) {
        std::string sdPrompt;
        if (_hooks.onReadExtPromptSd(sdPrompt, 4096) && !trimCopy(sdPrompt).empty()) {
            personality = trimCopy(sdPrompt);
        }
    }
    if (personality.empty()) {
        const std::string custom = trimCopy(v.systemPrompt);
        const char* basePreset   = personalityPresetText(v.personalityPreset);
        if (v.personalityPreset == 4 && !custom.empty()) {
            personality = custom;
        } else if (!custom.empty()) {
            personality = std::string(basePreset) + " Additional user traits: " + custom;
        } else {
            personality = (basePreset && basePreset[0] != '\0')
                              ? std::string(basePreset)
                              : "You are a warm, witty, helpful desktop robot assistant.";
        }
    }

    std::string sys = "Your name is " + name + ". " + personality +
                      " Always reply in the user's spoken language. "
                      "For general questions, advice, explanations, jokes, or casual chat, converse naturally "
                      "and helpfully in 2 to 4 concise spoken sentences. "
                      "When the user asks to control music, radio, stations, random/shuffle/repeat, playback, "
                      "volume, external speaker, Android TV / television, alarms, timers, stopwatch, local time, "
                      "device settings, or robot movement/dance, IMMEDIATELY call the matching tool and confirm in "
                      "ONE short sentence.";
    if (!skillsContext.empty()) {
        sys += " Available services: " + skillsContext + ".";
    }
    return sys;
}

MusicConfigData ConfigRegistry::loadMusicConfig() const
{
    MusicConfigData cfg;
    if (cJSON* obj = readJsonObjectFromNvs(kNsMusic, kKeyCfgV1)) {
        int v = 0;
        if (jsonGetInt(obj, "loop", v)) cfg.loopMode = std::clamp(v, 0, 2);
        bool b = false;
        if (jsonGetBool(obj, "shuffle", b)) cfg.shuffle = b;
        if (jsonGetBool(obj, "lights", b)) cfg.lights = b;
        if (jsonGetBool(obj, "move", b)) cfg.move = b;
        const cJSON* arr = cJSON_GetObjectItemCaseSensitive(obj, "stations");
        if (cJSON_IsArray(arr)) {
            const cJSON* el = nullptr;
            cJSON_ArrayForEach(el, arr)
            {
                if (cfg.stations.size() >= kMaxRadioStations) break;
                if (cJSON_IsString(el) && el->valuestring) cfg.stations.emplace_back(el->valuestring);
            }
        }
        cJSON_Delete(obj);
    } else {
        auto& nvs    = SafeNvs::instance();
        int32_t iVal = 0;
        if (nvs.getInt(kNsMusic, "loop_mode", iVal) == kNvsOk) cfg.loopMode = std::clamp<int>(iVal, 0, 2);
        if (nvs.getInt(kNsMusic, "shuffle", iVal) == kNvsOk) cfg.shuffle = (iVal != 0);
        if (nvs.getInt(kNsMusic, "lights", iVal) == kNvsOk) cfg.lights = (iVal != 0);
        if (nvs.getInt(kNsMusic, "move", iVal) == kNvsOk) cfg.move = (iVal != 0);
    }
    return cfg;
}

bool ConfigRegistry::saveMusicConfig(const MusicConfigData& cfg, std::string& outErr)
{
    cJSON* obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "loop", std::clamp(cfg.loopMode, 0, 2));
    cJSON_AddBoolToObject(obj, "shuffle", cfg.shuffle);
    cJSON_AddBoolToObject(obj, "lights", cfg.lights);
    cJSON_AddBoolToObject(obj, "move", cfg.move);
    cJSON* arr = cJSON_AddArrayToObject(obj, "stations");
    for (size_t i = 0; i < std::min(cfg.stations.size(), kMaxRadioStations); ++i) {
        cJSON_AddItemToArray(arr, cJSON_CreateString(cfg.stations[i].c_str()));
    }
    const bool ok = writeJsonObjectToNvs(kNsMusic, kKeyCfgV1, obj, outErr);
    cJSON_Delete(obj);
    return ok;
}

AppCenterConfigData ConfigRegistry::loadAppCenterConfig() const
{
    AppCenterConfigData cfg;
    if (cJSON* obj = readJsonObjectFromNvs(kNsAppCenter, kKeyCfgV1)) {
        std::string s;
        if (jsonGetString(obj, "source", s) && (s == "Official" || s == "Community" || s == "SD")) cfg.source = s;
        if (jsonGetString(obj, "custom_url", s) && !s.empty()) cfg.customUrl = s;
        cJSON_Delete(obj);
    } else {
        auto& nvs    = SafeNvs::instance();
        int32_t src  = -1;
        nvs.getInt(kNsAppCenter, "store_src", src, -1);
        if (src == 0) cfg.source = "Official";
        else if (src == 1) cfg.source = "Community";
        else if (src == 2) cfg.source = "SD";
        std::string url;
        if (nvs.getString(kNsAppCenter, "custom_url", url) == kNvsOk && !url.empty()) {
            cfg.customUrl = url;
        }
    }
    return cfg;
}

bool ConfigRegistry::saveAppCenterConfig(const AppCenterConfigData& cfg, std::string& outErr)
{
    cJSON* obj = cJSON_CreateObject();
    const std::string src =
        (cfg.source == "Community" || cfg.source == "SD") ? cfg.source : std::string("Official");
    cJSON_AddStringToObject(obj, "source", src.c_str());
    cJSON_AddStringToObject(obj, "custom_url", truncateUtf8Bytes(cfg.customUrl, kMaxCustomUrlBytes).c_str());
    const bool ok = writeJsonObjectToNvs(kNsAppCenter, kKeyCfgV1, obj, outErr);
    cJSON_Delete(obj);
    return ok;
}

bool ConfigRegistry::isOfflineMode() const
{
    bool off = false;
    SafeNvs::instance().getBool(kNsAppConfig, "offline_mode", off, false);
    return off;
}

bool ConfigRegistry::setOfflineMode(bool offline)
{
    return SafeNvs::instance().setBool(kNsAppConfig, "offline_mode", offline) == kNvsOk;
}

bool ConfigRegistry::isAppConfiged() const
{
    bool v = false;
    SafeNvs::instance().getBool(kNsAppConfig, "is_configed", v, false);
    return v;
}

bool ConfigRegistry::setAppConfiged(bool configed)
{
    return SafeNvs::instance().setBool(kNsAppConfig, "is_configed", configed) == kNvsOk;
}

bool ConfigRegistry::addOrSelectWifiNetwork(const std::string& ssid, const std::string& password, uint8_t channel,
                                            std::string& outErr)
{
    const std::string cleanSsid = trimCopy(ssid);
    if (cleanSsid.empty() || cleanSsid.size() > 32) {
        outErr = "field_limit: Wi-Fi SSID must be 1..32 bytes";
        return false;
    }
    if (password.size() > 64) {
        outErr = "field_limit: Wi-Fi password exceeds 64 bytes";
        return false;
    }

    auto list = readWifiEntriesFromNvs();
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].ssid == cleanSsid) {
            WifiEntry updated = list[i];
            if (!password.empty()) updated.password = password;
            if (channel != 0) updated.channel = channel;
            list.erase(list.begin() + static_cast<ptrdiff_t>(i));
            list.insert(list.begin(), std::move(updated));
            return writeWifiEntriesToNvs(list, outErr);
        }
    }

    while (list.size() >= kMaxWifiNetworks) {
        list.pop_back();
    }
    list.insert(list.begin(), {cleanSsid, password, channel});
    return writeWifiEntriesToNvs(list, outErr);
}

bool ConfigRegistry::removeWifiNetwork(int index, std::string& outErr)
{
    auto list = readWifiEntriesFromNvs();
    if (index < 0 || index >= static_cast<int>(list.size())) {
        return true;
    }
    list.erase(list.begin() + index);
    return writeWifiEntriesToNvs(list, outErr);
}

bool ConfigRegistry::setDefaultWifiNetwork(int index, std::string& outErr)
{
    auto list = readWifiEntriesFromNvs();
    if (index <= 0 || index >= static_cast<int>(list.size())) {
        return true;
    }
    WifiEntry chosen = std::move(list[index]);
    list.erase(list.begin() + index);
    list.insert(list.begin(), std::move(chosen));
    return writeWifiEntriesToNvs(list, outErr);
}

}  // namespace hal::config
