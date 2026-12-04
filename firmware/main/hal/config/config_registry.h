/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "safe_nvs.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct cJSON;

namespace hal::config {

inline constexpr size_t kMaxRobotNameBytes    = 24;
inline constexpr size_t kMaxSystemPromptBytes = 400;
inline constexpr size_t kMaxWifiNetworks      = 5;
inline constexpr size_t kMaxRadioStations     = 8;
inline constexpr size_t kMaxTvLearnedApps     = 12;
inline constexpr size_t kMaxTvSavedDevices    = 6;
inline constexpr size_t kMaxCustomUrlBytes    = 192;

/**
 * @brief UTF-8 safe helpers and identifier sanitization.
 */
std::string truncateUtf8Bytes(std::string_view input, size_t maxBytes);
std::string sanitizeApPrefix(std::string_view robotName);

/**
 * @brief Minimalist section descriptor registered in ConfigRegistry.
 */
class IConfigSection {
public:
    virtual ~IConfigSection() = default;

    virtual const char* id() const                                         = 0;
    virtual const char* title() const                                      = 0;
    virtual void readJson(cJSON* out, bool maskSecrets) const              = 0;
    virtual bool applyJson(const cJSON* in, std::string& outErr)           = 0;
};

struct DeviceApplyHooks {
    std::function<void(uint8_t)> onBrightness;
    std::function<void(uint8_t)> onVolume;
    std::function<void(std::string_view)> onTimezone;
    std::function<void(uint8_t)> onAvatarStyle;
    std::function<void(uint8_t)> onStatusBarMode;
    std::function<void()> onTvChanged;
    std::function<void()> onAppsVisibilityChanged;
    std::function<bool(std::string& outPrompt, size_t maxBytes)> onReadExtPromptSd;
    std::function<bool(const std::string& prompt, std::string& outErr)> onWriteExtPromptSd;
    std::function<bool()> onCheckSdFat32;
};

struct DeviceConfigData {
    std::string robotName   = "StackChan";
    uint8_t avatarStyle     = 2;  // AvatarStyle::FullFace (matches existing default when unset)
    uint8_t statusBarMode   = 0;  // StatusBarMode::Fixed
    uint8_t brightness      = 80;
    uint8_t volume          = 70;
    std::string timezone    = "GMT0";
};

struct VoiceConfigData {
    std::string apiKey;
    std::string model         = "gemini-3.8-live";
    std::string voice         = "Charon";
    int pitchPct              = 100;
    int personalityPreset     = 0;  // 0=Companion,1=Playful,2=Concise,3=Tutor,4=Custom
    std::string systemPrompt;       // <= 400 UTF-8 bytes stored in NVS
    bool extPrompt            = false;
    std::string wakePhrase    = "Hi StackChan";
    int wakeSens              = 75;
    int listenTimeoutS        = 120;
    int micSens               = 75;
    bool speakMove            = true;
    bool dance                = true;
    bool googleSearch         = true;
};

struct MusicConfigData {
    std::vector<std::string> stations;  // "Name|URL" entries, <= 8 in NVS
    int loopMode = 0;
    bool shuffle = false;
    bool lights  = true;
    bool move    = true;
};

struct AppCenterConfigData {
    std::string source    = "Official";  // "Official", "Community", "SD"
    std::string customUrl = "https://raw.githubusercontent.com/NicolasChicunque/StackChan/main/store/apps.json";
};

struct LegacyTxtBundle {
    std::vector<std::string> geminiLines;
    std::vector<std::string> voiceLines;
    std::vector<std::string> radioLines;
    std::vector<std::string> tvLines;
    std::vector<std::string> tvAppsLines;
    std::vector<std::string> storeLines;
    std::vector<std::string> personalityLines;
};

/**
 * @brief Central NVS configuration registry and canonical JSON import/export engine.
 */
class ConfigRegistry {
public:
    static ConfigRegistry& instance();

    void registerDefaultSections();
    void registerSection(std::unique_ptr<IConfigSection> section);
    void clearSectionsForTesting();

    void setDeviceHooks(DeviceApplyHooks hooks);
    const DeviceApplyHooks& deviceHooks() const;

    const IConfigSection* findSection(std::string_view id) const;
    IConfigSection* findSection(std::string_view id);
    const std::vector<std::unique_ptr<IConfigSection>>& sections() const { return _sections; }

    /**
     * @brief Idempotent one-time migration from legacy app_gemini / gemini_live namespaces to app_voice.
     */
    bool migrateLegacyGeminiToVoice();

    /**
     * @brief Emits canonical backup/state JSON: {"version":1,"sections":{...}}. Caller frees cJSON.
     */
    cJSON* exportCanonicalJson(bool maskSecrets = true) const;
    std::string exportCanonicalJsonString(bool maskSecrets = true, bool pretty = false) const;

    /**
     * @brief Applies canonical JSON (either {"version":1,"sections":{...}} or {"sections":{...}}).
     *        Empty/omitted secrets preserve existing NVS secrets.
     */
    bool applyCanonicalJson(const cJSON* root, std::vector<std::string>& outApplied, std::string& outErr,
                            std::string& outErrCode);
    bool applyCanonicalJsonString(const std::string& jsonStr, std::vector<std::string>& outApplied,
                                  std::string& outErr, std::string& outErrCode);

    /**
     * @brief Converts legacy .txt lines under /sd/config/ into canonical JSON and applies via applyCanonicalJson.
     */
    bool importLegacyTxtBundle(const LegacyTxtBundle& bundle, std::vector<std::string>& outApplied,
                               std::string& outErr);

    /* ---------------------------- Typed Helpers --------------------------- */
    DeviceConfigData loadDeviceConfig() const;
    bool saveDeviceConfig(const DeviceConfigData& cfg, std::string& outErr);

    VoiceConfigData loadVoiceConfig() const;
    bool saveVoiceConfig(const VoiceConfigData& cfg, bool applySecret, bool clearApiKey, std::string& outErr);
    std::string buildEffectiveSystemInstruction(const std::string& skillsContext) const;

    MusicConfigData loadMusicConfig() const;
    bool saveMusicConfig(const MusicConfigData& cfg, std::string& outErr);

    AppCenterConfigData loadAppCenterConfig() const;
    bool saveAppCenterConfig(const AppCenterConfigData& cfg, std::string& outErr);

    bool isOfflineMode() const;
    bool setOfflineMode(bool offline);

    bool isAppConfiged() const;
    bool setAppConfiged(bool configed);

    bool addOrSelectWifiNetwork(const std::string& ssid, const std::string& password, uint8_t channel,
                                std::string& outErr);
    bool removeWifiNetwork(int index, std::string& outErr);
    bool setDefaultWifiNetwork(int index, std::string& outErr);

private:
    ConfigRegistry() = default;

    std::vector<std::unique_ptr<IConfigSection>> _sections;
    DeviceApplyHooks _hooks;
    mutable std::mutex _mtx;
};

}  // namespace hal::config
