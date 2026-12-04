/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include <cJSON.h>
#include <hal/config/config_registry.h>
#include <hal/config/safe_nvs.h>
#include <hal/storage/sd_storage_service.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

using hal::config::ConfigRegistry;
using hal::config::DeviceApplyHooks;
using hal::config::InMemoryNvsBackend;
using hal::config::NvsStats;
using hal::config::SafeNvs;
using hal::storage::MountResult;
using hal::storage::SdStorageService;

void expect(bool cond, const char* msg)
{
    if (!cond) {
        std::cerr << "FAILED: " << msg << '\n';
        std::exit(1);
    }
}

void resetAll(InMemoryNvsBackend& backend)
{
    backend.clear();
    SafeNvs::setBackendForTesting(&backend);
    SdStorageService::setHostRootForTesting("");
    auto& reg = ConfigRegistry::instance();
    reg.setDeviceHooks({});
    reg.registerDefaultSections();
}

void testSafeNvsSparseAndNoSpace(InMemoryNvsBackend& backend)
{
    resetAll(backend);
    auto& nvs = SafeNvs::instance();

    expect(nvs.setString("device", "sample", "hello") == hal::config::kNvsOk, "setString succeeds");
    expect(nvs.exists("device", "sample"), "exists after setString");
    expect(nvs.writeStringSparse("device", "sample", "def", "def") == hal::config::kNvsOk,
           "writeStringSparse deletes default");
    expect(!nvs.exists("device", "sample"), "default key removed cleanly");

    backend.setReservedEntries(375);
    expect(nvs.setString("device", "too_big", std::string(120, 'x')) == hal::config::kNvsNoSpace,
           "setString returns kNvsNoSpace without crash");
    backend.setReservedEntries(0);
}

void testUtf8BoundariesAndOverflowUx(InMemoryNvsBackend& backend)
{
    resetAll(backend);
    auto& reg = ConfigRegistry::instance();

    // 3-byte UTF-8 sequence repeated cleanly inside 24 bytes without mid-codepoint split.
    const std::string emojiName = "Stack\xE2\x9C\xA8\xE2\x9C\xA8\xE2\x9C\xA8\xE2\x9C\xA8\xE2\x9C\xA8\xE2\x9C\xA8\xE2\x9C\xA8";
    const std::string truncated = hal::config::truncateUtf8Bytes(emojiName, 24);
    expect(truncated.size() <= 24, "truncated name <= 24 bytes");
    expect((truncated.size() - 5) % 3 == 0, "UTF-8 boundary preserved");

    const std::string sanitized = hal::config::sanitizeApPrefix("  Mi Robot \xF0\x9F\xA4\x96  ");
    expect(sanitized == "Mi-Robot", "AP prefix sanitized to ASCII");
    expect(hal::config::sanitizeApPrefix("🤖🤖") == "StackChan", "All-non-ASCII falls back cleanly");

    std::vector<std::string> applied;
    std::string err, errCode;
    const std::string tooLongName =
        R"({"sections":{"device":{"robot_name":"1234567890123456789012345"}}})";
    expect(!reg.applyCanonicalJsonString(tooLongName, applied, err, errCode), "rejects >24B robot_name");
    expect(errCode == "field_limit", "errCode field_limit on robot_name");

    const std::string longPrompt(420, 'A');
    const std::string promptJson = std::string(R"({"sections":{"voice":{"system_prompt":")") + longPrompt + R"("}}})";
    expect(!reg.applyCanonicalJsonString(promptJson, applied, err, errCode), "rejects >400B prompt without SD");
    expect(errCode == "prompt_too_long", "errCode prompt_too_long");

    // With SD active, >400B saves extended prompt to SD hook and stores <= 400B fallback in NVS.
    std::string storedExt;
    DeviceApplyHooks hooks;
    hooks.onCheckSdFat32 = []() { return true; };
    hooks.onWriteExtPromptSd = [&](const std::string& p, std::string&) {
        storedExt = p;
        return true;
    };
    reg.setDeviceHooks(std::move(hooks));
    expect(reg.applyCanonicalJsonString(promptJson, applied, err, errCode), "accepts >400B prompt with SD");
    expect(storedExt.size() == 420, "extended prompt written to SD");
    const auto v = reg.loadVoiceConfig();
    expect(v.extPrompt && v.systemPrompt.size() == 400, "ext_prompt set with 400B NVS fallback");
}

void testCapsAndSecretMaskingPreservation(InMemoryNvsBackend& backend)
{
    resetAll(backend);
    auto& reg = ConfigRegistry::instance();
    std::string err;

    // 5 SSID cap: adding 6th evicts oldest while inserting newest at index 0.
    for (int i = 1; i <= 6; ++i) {
        expect(reg.addOrSelectWifiNetwork("Net" + std::to_string(i), "pass" + std::to_string(i), i, err),
               "addOrSelectWifiNetwork");
    }
    const std::string masked = reg.exportCanonicalJsonString(true);
    cJSON* parsed            = cJSON_Parse(masked.c_str());
    expect(parsed != nullptr, "masked JSON valid");
    cJSON* secs = cJSON_GetObjectItemCaseSensitive(parsed, "sections");
    cJSON* wifi = cJSON_GetObjectItemCaseSensitive(secs, "wifi");
    cJSON* nets = cJSON_GetObjectItemCaseSensitive(wifi, "networks");
    expect(cJSON_GetArraySize(nets) == 5, "Wi-Fi capped at 5 networks");
    expect(std::string(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(nets, 0), "ssid"))) ==
               "Net6",
           "newest Wi-Fi at index 0");
    expect(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(nets, 0), "password") == nullptr,
           "Wi-Fi password omitted when masked");
    cJSON_Delete(parsed);

    // Preserve existing API key & Wi-Fi password when re-importing masked/empty fields.
    std::vector<std::string> applied;
    std::string errCode;
    expect(reg.applyCanonicalJsonString(
               R"({"sections":{"voice":{"api_key":"AIzaSecretKey7890","voice":"Puck"}}})", applied, err, errCode),
           "set initial secret");

    const std::string exported = reg.exportCanonicalJsonString(true);
    expect(exported.find("AIzaSecretKey7890") == std::string::npos, "api_key omitted in export");
    expect(exported.find("AIza...7890") != std::string::npos, "api_key_preview present");

    // Re-import exported JSON + change voice -> secret must stay intact.
    cJSON* reimport = cJSON_Parse(exported.c_str());
    cJSON* rSecs    = cJSON_GetObjectItemCaseSensitive(reimport, "sections");
    cJSON* rVoice   = cJSON_GetObjectItemCaseSensitive(rSecs, "voice");
    cJSON_ReplaceItemInObjectCaseSensitive(rVoice, "voice", cJSON_CreateString("Aoede"));
    char* strReimp = cJSON_PrintUnformatted(reimport);
    cJSON_Delete(reimport);
    expect(reg.applyCanonicalJsonString(strReimp, applied, err, errCode), "re-import masked backup");
    cJSON_free(strReimp);

    auto vc = reg.loadVoiceConfig();
    expect(vc.apiKey == "AIzaSecretKey7890" && vc.voice == "Aoede", "secret preserved across masked import");

    expect(reg.applyCanonicalJsonString(R"({"sections":{"voice":{"clear_api_key":true}}})", applied, err, errCode),
           "clear_api_key works");
    expect(reg.loadVoiceConfig().apiKey.empty(), "api_key cleared explicitly");

    // Music > 8 stations rejected.
    std::string stationsJson = R"({"sections":{"music":{"stations":[)";
    for (int i = 0; i < 9; ++i) {
        if (i > 0) stationsJson += ",";
        stationsJson += R"({"name":"R)" + std::to_string(i) + R"(","url":"https://example.com/)" + std::to_string(i) +
                        R"("})";
    }
    stationsJson += "]}}}";
    expect(!reg.applyCanonicalJsonString(stationsJson, applied, err, errCode), "rejects 9 radio stations");
    expect(errCode == "field_limit", "music station cap returns field_limit");
}

void testLegacyMigrationAndCorruptionGuard(InMemoryNvsBackend& backend)
{
    resetAll(backend);
    auto& nvs = SafeNvs::instance();
    auto& reg = ConfigRegistry::instance();

    // Seed legacy keys including a corrupted non-printable model string.
    nvs.setString("app_gemini", "api_key", "AIzaLegacy12345");
    nvs.setString("app_gemini", "model", std::string("bad\x01model", 9));
    nvs.setString("gemini_live", "voice", "Fenrir");
    nvs.setInt("gemini_live", "pitch_pct", 115);
    nvs.setInt("gemini_live", "mic_sens", 90);
    nvs.setBool("gemini_live", "speak_move", false);
    nvs.setBool("gemini_live", "google_search", false);
    nvs.setString("app_voice", "wake_phrase", "Hey Stack");
    nvs.setInt("app_voice", "wake_sens", 65);
    nvs.setInt("app_voice", "listen_s", 60);
    nvs.setInt("app_voice", "dance", 0);

    // Failure case first: if NVS is full, migration fails without deleting legacy keys.
    backend.setReservedEntries(370);
    expect(!reg.migrateLegacyGeminiToVoice(), "migration fails gracefully on full NVS");
    expect(nvs.exists("app_gemini", "api_key"), "legacy api_key preserved on failed migration");
    backend.setReservedEntries(0);

    // Now migrate cleanly.
    expect(reg.migrateLegacyGeminiToVoice(), "migration succeeds");
    const auto v = reg.loadVoiceConfig();
    expect(v.apiKey == "AIzaLegacy12345", "api_key migrated");
    expect(v.model == "gemini-3.8-live", "corrupted model ignored keeping safe default");
    expect(v.voice == "Fenrir", "voice migrated from gemini_live");
    expect(v.pitchPct == 115 && v.micSens == 90 && !v.speakMove && !v.googleSearch, "Gemini tuning migrated");
    expect(v.wakePhrase == "Hey Stack" && v.wakeSens == 65 && v.listenTimeoutS == 60 && !v.dance,
           "Voice settings migrated");
    expect(!nvs.exists("app_gemini", "api_key"), "legacy app_gemini erased after commit");
    expect(!nvs.exists("gemini_live", "voice"), "legacy gemini_live erased after commit");

    // Second invocation is an idempotent no-op.
    expect(reg.migrateLegacyGeminiToVoice(), "second migration call is no-op");
}

void testWorstCaseNvsEntryBudgetUnderCeiling(InMemoryNvsBackend& backend)
{
    resetAll(backend);
    auto& nvs = SafeNvs::instance();
    auto& reg = ConfigRegistry::instance();

    // Simulated worst-case ESP-IDF PHY + Wi-Fi RF + alarm baseline overhead (~68 entries).
    backend.setReservedEntries(60);
    nvs.setString("alarm_clock", "alarms", std::string(120, 'a'));  // ~6 entries

    // Populate worst-case device, app_config, warm_boot, feature_toggles, wifi (5 nets), voice (400B), tv (12), music (8), app_center.
    std::string err;
    for (int i = 0; i < 5; ++i) {
        expect(reg.addOrSelectWifiNetwork(std::string(28, 'S') + std::to_string(i), std::string(60, 'P'), i + 1, err),
               "worst-case wifi entry");
    }
    nvs.setBool("app_config", "is_configed", true);
    nvs.setBool("app_config", "offline_mode", false);
    nvs.setString("warm_boot", "app_name", "ESPNOW.REMOTE");
    nvs.setU8("warm_boot", "setup_mode", 0);
    nvs.setInt("warm_boot", "app_index", -1);
    nvs.setU16("feature_toggles", "visible_mask_v4", 0x3FF);

    std::string json = "{ \"version\": 1, \"sections\": {";
    json += R"("device":{"robot_name":"StackChan_Unit_01234567","avatar_style":2,"status_bar_mode":1,"brightness":85,"volume":75,"timezone":"America/Bogota_EST5EDT,M3.2.0"},)";
    json += std::string(R"("voice":{"api_key":")") + std::string(48, 'K') +
            R"(","model":"gemini-3.8-live","voice":"Charon","pitch_pct":110,"personality_preset":4,"system_prompt":")" +
            std::string(400, 'X') + R"(","wake_phrase":"Hey StackChan Friend","wake_sens":80,"listen_timeout_s":120,"mic_sens":80,"speak_move":true,"dance":true,"google_search":true},)";

    json += R"("tv":{"active_idx":0,"tv_list":[)";
    for (int i = 0; i < 5; ++i) {
        if (i > 0) json += ",";
        json += R"({"ip":"192.168.1.10)" + std::to_string(i) + R"(","name":"LivingRoomTV)" + std::to_string(i) +
                R"(","paired":true})";
    }
    json += R"(],"learned_apps":[)";
    for (int i = 0; i < 12; ++i) {
        if (i > 0) json += ",";
        json += R"({"package":"com.example.tvapp)" + std::to_string(i) + R"(","label":"App)" + std::to_string(i) +
                R"(","pinned":true})";
    }
    json += R"(]},)";

    json += R"("music":{"stations":[)";
    for (int i = 0; i < 8; ++i) {
        if (i > 0) json += ",";
        json += R"({"name":"Station )" + std::to_string(i) +
                R"(","url":"https://stream.example.org/radio/channel)" + std::to_string(i) + R"(.mp3"})";
    }
    json += R"(],"loop_mode":1,"shuffle":true,"lights":true,"move":true},)";
    json += R"("app_center":{"source":"Community","custom_url":"https://raw.githubusercontent.com/NicolasChicunque/StackChan/main/store/apps.json"},)";
    json += R"("apps":{"visible_mask":1023}}})";

    std::vector<std::string> applied;
    std::string errCode;
    const bool appliedOk = reg.applyCanonicalJsonString(json, applied, err, errCode);
    if (!appliedOk) {
        std::cerr << "applyCanonicalJsonString error [" << errCode << "]: " << err << '\n';
    }
    expect(appliedOk, "apply worst-case suite payload");

    NvsStats stats{};
    expect(nvs.getUsageStats(stats) == hal::config::kNvsOk, "getUsageStats succeeds");
    std::cout << "Worst-case NVS budget used: " << stats.usedEntries << " / " << stats.totalEntries << " entries\n";
    expect(stats.usedEntries <= 210, "Worst-case suite NVS footprint stays <= 210 / 378 entries");
}

void testSdBackupAndLegacyTxtImport(InMemoryNvsBackend& backend)
{
    resetAll(backend);
    auto& reg = ConfigRegistry::instance();
    auto& sd  = SdStorageService::instance();

    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path() / "stackchan_sd_test";
    std::error_code ec;
    std::filesystem::remove_all(tempRoot, ec);
    std::filesystem::create_directories(tempRoot / "config", ec);
    SdStorageService::setHostRootForTesting(tempRoot.string());

    std::vector<std::string> applied;
    std::string err, errCode;
    expect(reg.applyCanonicalJsonString(R"({"sections":{"device":{"robot_name":"Athena"}}})", applied, err, errCode),
           "set Athena");
    expect(sd.exportBackupJson(reg) == MountResult::Ok, "exportBackupJson succeeds");
    expect(std::filesystem::exists(tempRoot / "config" / "backup.json"), "backup.json written");

    expect(reg.applyCanonicalJsonString(R"({"sections":{"device":{"robot_name":"Temporary"}}})", applied, err, errCode),
           "change name");
    std::string source;
    expect(sd.importFromSd(reg, source, err) == MountResult::Ok && source == "backup_json",
           "importFromSd restores backup_json");
    expect(reg.loadDeviceConfig().robotName == "Athena", "robot_name restored from backup.json");

    // Legacy .txt import when backup.json absent
    std::filesystem::remove(tempRoot / "config" / "backup.json", ec);
    sd.writeTextFileAtomic("/sd/config/gemini.txt", "AIzaLegacySdKey999\ngemini-3.8-live\nKore\n");
    sd.writeTextFileAtomic("/sd/config/voice.txt", "Hello Buddy\n82\n");
    std::string radio;
    for (int i = 0; i < 10; ++i) {
        radio += "Radio " + std::to_string(i) + "|https://stream.test/" + std::to_string(i) + "\n";
    }
    sd.writeTextFileAtomic("/sd/config/radio.txt", radio);
    sd.writeTextFileAtomic("/sd/config/store.txt", "https://example.org/apps.json\n");

    expect(sd.importFromSd(reg, source, err) == MountResult::Ok && source == "legacy_txt",
           "importFromSd parses legacy_txt");
    const auto v = reg.loadVoiceConfig();
    const auto m = reg.loadMusicConfig();
    const auto a = reg.loadAppCenterConfig();
    expect(v.apiKey == "AIzaLegacySdKey999" && v.voice == "Kore" && v.wakePhrase == "Hello Buddy" && v.wakeSens == 82,
           "legacy gemini.txt + voice.txt imported");
    expect(m.stations.size() == 8, "legacy radio.txt capped cleanly to 8 NVS stations");
    expect(a.source == "Community" && a.customUrl == "https://example.org/apps.json", "legacy store.txt imported");

    SdStorageService::setHostRootForTesting("");
    std::filesystem::remove_all(tempRoot, ec);
}

}  // namespace

int main()
{
    InMemoryNvsBackend backend(hal::config::kNvsUsableEntries);
    testSafeNvsSparseAndNoSpace(backend);
    testUtf8BoundariesAndOverflowUx(backend);
    testCapsAndSecretMaskingPreservation(backend);
    testLegacyMigrationAndCorruptionGuard(backend);
    testWorstCaseNvsEntryBudgetUnderCeiling(backend);
    testSdBackupAndLegacyTxtImport(backend);
    std::cout << "All config_registry_test checks passed.\n";
    return 0;
}
