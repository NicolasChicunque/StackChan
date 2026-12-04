/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "voice_wake_engine.h"

#include <assets.h>
#include <audio/audio_codec.h>
#include <board.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_mn_models.h>
#include <esp_mn_speech_commands.h>
#include <esp_wn_models.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/hal.h>
#include <mooncake_log.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <sys/stat.h>
#include <vector>

namespace {

constexpr const char* TAG           = "VOICE_WK";
constexpr const char* SD_MN7_PATH   = "/sd/models/srmodels_mn7_en.bin";
constexpr size_t MAX_PHRASE_LEN     = 24;
constexpr uint32_t WAKE_COOLDOWN_MS = 1600;
constexpr int ADC_WARMUP_FRAMES     = 8;  // 8 * 20 ms = 160 ms anti-pop guard on ES7210 enable

struct DcBlocker {
    int32_t prev_x = 0;
    int32_t prev_y = 0;

    void reset() { prev_x = prev_y = 0; }

    int16_t process(int16_t x)
    {
        int32_t y = static_cast<int32_t>(x) - prev_x + ((prev_y * 254) >> 8);
        prev_x    = x;
        prev_y    = y;
        return static_cast<int16_t>(std::clamp<int32_t>(y, -32768, 32767));
    }
};

size_t extract_mono_16k(const int16_t* raw, int frames, int ch, int src_rate,
                        DcBlocker& dc, int16_t* out, int& out_rms)
{
    int64_t sum_sq = 0;
    size_t n       = 0;

    auto push = [&](int16_t raw_s) {
        int16_t s = dc.process(raw_s);
        out[n++]  = s;
        sum_sq += static_cast<int64_t>(s) * s;
    };

    if (src_rate == 24000) {
        const int groups = frames / 3;
        for (int g = 0; g < groups; ++g) {
            int32_t s0 = raw[(g * 3 + 0) * ch];
            int32_t s1 = raw[(g * 3 + 1) * ch];
            int32_t s2 = raw[(g * 3 + 2) * ch];
            push(static_cast<int16_t>(s0));
            push(static_cast<int16_t>((s1 + s2) / 2));
        }
    } else {
        for (int i = 0; i < frames; ++i) push(raw[i * ch]);
    }

    out_rms = n ? static_cast<int>(std::sqrt(static_cast<double>(sum_sq) / static_cast<double>(n))) : 0;
    return n;
}

}  // namespace

VoiceWakeEngine::~VoiceWakeEngine()
{
    stop();
}

/* -------------------------------------------------------------------------- */
/*                      Phrase Sanitization & Phonetics                       */
/* -------------------------------------------------------------------------- */

std::string VoiceWakeEngine::sanitizePhrase(const std::string& raw)
{
    std::string out;
    out.reserve(MAX_PHRASE_LEN);
    bool last_space = true;

    for (unsigned char ch : raw) {
        if (ch == '\r' || ch == '\n') break;
        if (std::isalnum(ch) || ch == ':') {
            out.push_back(static_cast<char>(ch));
            last_space = false;
        } else if ((ch == ' ' || ch == '\t' || ch == '_' || ch == '-') && !last_space) {
            out.push_back(' ');
            last_space = true;
        }
        if (out.size() >= MAX_PHRASE_LEN) break;
    }

    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string VoiceWakeEngine::toPhoneticEn(const std::string& clean_phrase)
{
    if (clean_phrase.size() > 4 &&
        std::tolower(static_cast<unsigned char>(clean_phrase[0])) == 'r' &&
        std::tolower(static_cast<unsigned char>(clean_phrase[1])) == 'a' &&
        std::tolower(static_cast<unsigned char>(clean_phrase[2])) == 'w' &&
        clean_phrase[3] == ':') {
        std::string s = clean_phrase.substr(4);
        for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return s;
    }

    std::istringstream iss(clean_phrase);
    std::string tok, result;
    while (iss >> tok) {
        std::string low = tok;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        std::string mapped;
        if (low == "hola") mapped = "OH LAH";
        else if (low == "oye") mapped = "OH YEH";
        else if (low == "ey" || low == "hey") mapped = "HEY";
        else if (low == "amigo") mapped = "AH MEE GO";
        else {
            mapped = tok;
            for (char& c : mapped) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }

        if (!result.empty()) result.push_back(' ');
        result += mapped;
    }
    return result.empty() ? "HI STACKCHAN" : result;
}

/* -------------------------------------------------------------------------- */
/*                         On-Demand Model Loading                            */
/* -------------------------------------------------------------------------- */

bool VoiceWakeEngine::probe_sd_mn7()
{
    struct stat st = {};
    _has_sd_mn7    = (stat(SD_MN7_PATH, &st) == 0 && st.st_size > 64);
    return _has_sd_mn7;
}

bool VoiceWakeEngine::load_custom_mn7_models()
{
    if (!_has_sd_mn7) return false;

    // Cache the SD blob once in PSRAM so re-entering SLEEP is instant
    if (!_psram_model_blob) {
        struct stat st = {};
        if (stat(SD_MN7_PATH, &st) != 0 || st.st_size <= 64) return false;
        const size_t sz   = static_cast<size_t>(st.st_size);
        _psram_model_blob = static_cast<uint8_t*>(heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!_psram_model_blob) return false;

        FILE* f       = std::fopen(SD_MN7_PATH, "rb");
        const bool ok = f && (std::fread(_psram_model_blob, 1, sz, f) == sz);
        if (f) std::fclose(f);
        if (!ok) {
            heap_caps_free(_psram_model_blob);
            _psram_model_blob = nullptr;
            return false;
        }
        _psram_model_size = sz;
    }

    _models = srmodel_load(_psram_model_blob);
    if (!_models || _models->num <= 0) {
        if (_models) esp_srmodel_deinit(_models);
        _models = nullptr;
        return false;
    }
    return true;
}

bool VoiceWakeEngine::load_builtin_assets_models()
{
    auto& assets = Assets::GetInstance();
    void* ptr    = nullptr;
    size_t size  = 0;
    if (!assets.GetAssetData("index.json", ptr, size) || !ptr || size == 0) return false;

    cJSON* root = cJSON_ParseWithLength(static_cast<char*>(ptr), size);
    if (!root) return false;

    std::string sr_file;
    if (cJSON* j = cJSON_GetObjectItem(root, "srmodels"); j && cJSON_IsString(j) && j->valuestring) {
        sr_file = j->valuestring;
    }
    cJSON_Delete(root);
    if (sr_file.empty()) return false;

    void* sr_ptr   = nullptr;
    size_t sr_size = 0;
    if (!assets.GetAssetData(sr_file, sr_ptr, sr_size) || !sr_ptr || sr_size == 0) return false;

    _models = srmodel_load(static_cast<uint8_t*>(sr_ptr));
    if (!_models || _models->num <= 0) {
        if (_models) esp_srmodel_deinit(_models);
        _models = nullptr;
        return false;
    }
    return true;
}

void VoiceWakeEngine::apply_sensitivity_locked()
{
    const int sens = std::clamp(_cfg.sensitivity_pct, 10, 95);

    if (_backend == Backend::WakeNetBuiltin && _wn && _wn_data) {
        float th = std::clamp(0.57f - (static_cast<float>(sens) - 10.0f) * (0.17f / 85.0f), 0.40f, 0.57f);
        _wn->set_det_threshold(_wn_data, th, 1);
        mclog::tagInfo(TAG, "WakeNet9L threshold={:.2f} (sens={}%)", _wn->get_det_threshold(_wn_data, 1), sens);
        return;
    }

    if (_backend == Backend::CustomMultiNet && _mn && _mn_data) {
        float th = std::clamp(0.45f - (static_cast<float>(sens) - 10.0f) * (0.35f / 85.0f), 0.10f, 0.45f);
        _mn->set_det_threshold(_mn_data, th);
        std::string phonetic = toPhoneticEn(_cfg.wake_phrase);
        esp_mn_commands_clear();
        esp_mn_commands_add(1, phonetic.c_str());
        esp_mn_commands_update();
        _active_phrase = _cfg.wake_phrase;
        mclog::tagInfo(TAG, "MultiNet7 '{}' -> '{}' (th={:.2f})", _cfg.wake_phrase, phonetic, th);
    }
}

bool VoiceWakeEngine::load_detector()
{
    if (_detector_loaded.load()) return true;

    std::lock_guard<std::mutex> lk(_mtx);

    if (load_custom_mn7_models()) {
        char* mn_name = esp_srmodel_filter(_models, ESP_MN_PREFIX, "en");
        if (!mn_name) mn_name = esp_srmodel_filter(_models, ESP_MN_PREFIX, nullptr);
        _mn      = mn_name ? esp_mn_handle_from_name(mn_name) : nullptr;
        _mn_data = (_mn && mn_name) ? _mn->create(mn_name, 3000) : nullptr;
        if (_mn && _mn_data) {
            if (esp_mn_commands_alloc(_mn, _mn_data) == ESP_OK) {
                _chunk_samples = _mn->get_samp_chunksize(_mn_data);
                _backend       = Backend::CustomMultiNet;
                _active_phrase = _cfg.wake_phrase;
                _status_text   = "Custom MN7";
                apply_sensitivity_locked();
                _detector_loaded.store(true);
                return true;
            }
            _mn->destroy(_mn_data);
        }
        if (_models) esp_srmodel_deinit(_models);
        _models  = nullptr;
        _mn      = nullptr;
        _mn_data = nullptr;
    }

    if (!load_builtin_assets_models()) {
        _status_text = "No model";
        return false;
    }

    char* wn_name = esp_srmodel_filter(_models, ESP_WN_PREFIX, nullptr);
    _wn           = wn_name ? static_cast<const esp_wn_iface_t*>(esp_wn_handle_from_name(wn_name)) : nullptr;
    _wn_data      = (_wn && wn_name) ? _wn->create(wn_name, DET_MODE_95) : nullptr;
    if (!_wn || !_wn_data) {
        if (_models) esp_srmodel_deinit(_models);
        _models      = nullptr;
        _wn          = nullptr;
        _wn_data     = nullptr;
        _status_text = "WakeNet err";
        return false;
    }

    _chunk_samples = _wn->get_samp_chunksize(_wn_data);
    _backend       = Backend::WakeNetBuiltin;
    _active_phrase = "Hi StackChan";
    _status_text   = "Built-in WN9";
    apply_sensitivity_locked();
    _detector_loaded.store(true);
    mclog::tagInfo(TAG, "WakeNet9L loaded for SLEEP (free SRAM={} KB)",
                   heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    return true;
}

void VoiceWakeEngine::unload_detector()
{
    if (!_detector_loaded.load()) return;

    std::lock_guard<std::mutex> lk(_mtx);
    if (_wn && _wn_data) _wn->destroy(_wn_data);
    if (_mn && _mn_data) {
        esp_mn_commands_free();
        _mn->destroy(_mn_data);
    }
    if (_models) esp_srmodel_deinit(_models);

    _wn            = nullptr;
    _wn_data       = nullptr;
    _mn            = nullptr;
    _mn_data       = nullptr;
    _models        = nullptr;
    _chunk_samples = 0;
    _detector_loaded.store(false);
    mclog::tagInfo(TAG, "Wake detector unloaded (free SRAM={} KB)",
                   heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
}

/* -------------------------------------------------------------------------- */
/*                                 Lifecycle                                  */
/* -------------------------------------------------------------------------- */

bool VoiceWakeEngine::start(const Config& cfg,
                            std::function<void(const std::string& phrase)> on_wake,
                            std::function<void(const int16_t* pcm16k, size_t samples, int rms)> on_capture_pcm)
{
    stop();

    {
        std::lock_guard<std::mutex> lk(_mtx);
        _cfg             = cfg;
        std::string cln  = sanitizePhrase(_cfg.wake_phrase);
        _cfg.wake_phrase = cln.empty() ? "Hi StackChan" : cln;
        probe_sd_mn7();
        _backend       = _has_sd_mn7 ? Backend::CustomMultiNet : Backend::WakeNetBuiltin;
        _active_phrase = _has_sd_mn7 ? _cfg.wake_phrase : "Hi StackChan";
        _status_text   = _has_sd_mn7 ? "Custom MN7" : "Built-in WN9";
    }

    _on_wake    = std::move(on_wake);
    _on_capture = std::move(on_capture_pcm);
    _mode.store(static_cast<int>(Mode::Paused));
    _last_wake_ms.store(0);
    _running = true;
    _exited  = false;

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(mic_task_entry, "voice_mic", 8192, this, 4, nullptr, 1,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(mic_task_entry, "voice_mic", 5120, this, 4, nullptr, 1);
    }
    if (ok != pdPASS) {
        mclog::tagError(TAG, "Failed to create voice_mic task");
        _running = false;
        _exited  = true;
        return false;
    }
    return true;
}

void VoiceWakeEngine::stop()
{
    if (_running.load()) {
        _mode.store(static_cast<int>(Mode::Paused));
        _running = false;
        for (int i = 0; i < 100 && !_exited.load(); ++i) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
        }
    }
    unload_detector();
    if (_exited.load()) {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_psram_model_blob) {
            heap_caps_free(_psram_model_blob);
            _psram_model_blob = nullptr;
            _psram_model_size = 0;
        }
    }
}

void VoiceWakeEngine::setMode(Mode mode)
{
    _mode.store(static_cast<int>(mode));

    if (mode == Mode::Paused) {
        for (int i = 0; i < 30 && (_input_active.load() || _detector_loaded.load()); ++i) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
        }
        return;
    }

    if (mode == Mode::Capture) {
        for (int i = 0; i < 30 && _detector_loaded.load(); ++i) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
        }
        return;
    }

    if (mode == Mode::WakeWord) {
        _last_wake_ms.store(GetHAL().millis());
    }
}

bool VoiceWakeEngine::updatePhrase(const std::string& raw_phrase, int sensitivity_pct)
{
    {
        std::lock_guard<std::mutex> lk(_mtx);
        _cfg.sensitivity_pct = std::clamp(sensitivity_pct, 10, 95);
        std::string clean    = sanitizePhrase(raw_phrase);
        if (!clean.empty()) _cfg.wake_phrase = clean;
        if (_has_sd_mn7) _active_phrase = _cfg.wake_phrase;
    }
    _reapply_sens.store(true);
    return true;
}

std::string VoiceWakeEngine::activePhrase() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    return _active_phrase;
}

std::string VoiceWakeEngine::statusText() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    return _status_text;
}

/* -------------------------------------------------------------------------- */
/*                         Single-Task Half-Duplex Loop                       */
/* -------------------------------------------------------------------------- */

void VoiceWakeEngine::sync_codec_input(AudioCodec* codec, bool want_on, int& warmup_frames)
{
    if (_input_active.load() == want_on) return;

    if (!want_on) {
        if (codec->input_enabled()) codec->EnableInput(false);
        _input_active.store(false);
        warmup_frames = 0;
        return;
    }

    if (codec->output_enabled()) codec->EnableOutput(false);
    if (!codec->input_enabled()) codec->EnableInput(true);
    _input_active.store(true);
    warmup_frames = ADC_WARMUP_FRAMES;  // Discard ES7210 160 ms startup pop
}

bool VoiceWakeEngine::detect_chunk_locked(int16_t* pcm16k)
{
    if (_backend == Backend::WakeNetBuiltin && _wn && _wn_data) {
        return _wn->detect(_wn_data, pcm16k) > 0;
    }
    if (_backend == Backend::CustomMultiNet && _mn && _mn_data) {
        esp_mn_state_t st = _mn->detect(_mn_data, pcm16k);
        if (st == ESP_MN_STATE_DETECTED) {
            _mn->clean(_mn_data);
            return true;
        }
        if (st == ESP_MN_STATE_TIMEOUT) _mn->clean(_mn_data);
    }
    return false;
}

void VoiceWakeEngine::fire_wake_if_ready()
{
    uint32_t now = GetHAL().millis();
    if ((now - _last_wake_ms.load()) < WAKE_COOLDOWN_MS) return;

    _last_wake_ms.store(now);
    std::string phrase = activePhrase();
    mclog::tagInfo(TAG, "Wake detected: '{}'", phrase);
    if (_on_wake) _on_wake(phrase);
}

void VoiceWakeEngine::mic_task_entry(void* arg)
{
    static_cast<VoiceWakeEngine*>(arg)->mic_task_loop();
    vTaskDelete(nullptr);
}

void VoiceWakeEngine::mic_task_loop()
{
    auto* codec = Board::GetInstance().GetAudioCodec();
    if (!codec) {
        _exited = true;
        return;
    }

    const int in_ch       = std::max(1, codec->input_channels());
    const int src_rate    = codec->input_sample_rate();
    const int read_frames = (src_rate == 24000) ? 480 : 320;

    std::vector<int16_t> raw_in(static_cast<size_t>(read_frames) * in_ch);
    std::vector<int16_t> pcm16k(read_frames);
    std::vector<int16_t> det_accum;
    det_accum.reserve(1024);

    DcBlocker dc;
    int warmup_frames = 0;

    while (_running.load()) {
        const Mode cur = static_cast<Mode>(_mode.load());

        if (cur == Mode::Paused) {
            sync_codec_input(codec, false, warmup_frames);
            unload_detector();
            det_accum.clear();
            dc.reset();
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(30)));
            continue;
        }

        if (cur == Mode::Capture) {
            unload_detector();
        } else if (cur == Mode::WakeWord) {
            if (!load_detector()) {
                vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(100)));
                continue;
            }
            if (_reapply_sens.exchange(false)) {
                std::lock_guard<std::mutex> lk(_mtx);
                apply_sensitivity_locked();
            }
        }

        const bool just_opened = !_input_active.load();
        sync_codec_input(codec, true, warmup_frames);
        if (just_opened) {
            det_accum.clear();
            dc.reset();
        }

        if (!codec->InputData(raw_in)) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            continue;
        }

        int rms          = 0;
        const size_t n16 = extract_mono_16k(raw_in.data(), read_frames, in_ch, src_rate, dc, pcm16k.data(), rms);
        if (n16 == 0) continue;

        // Discard initial ES7210 ADC pop frames while letting DcBlocker settle cleanly
        if (warmup_frames > 0) {
            --warmup_frames;
            continue;
        }

        if (cur == Mode::Capture) {
            if (_on_capture) _on_capture(pcm16k.data(), n16, rms);
            continue;
        }

        if (_chunk_samples <= 0) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            continue;
        }

        det_accum.insert(det_accum.end(), pcm16k.data(), pcm16k.data() + n16);
        while (static_cast<int>(det_accum.size()) >= _chunk_samples &&
               static_cast<Mode>(_mode.load()) == Mode::WakeWord) {
            bool triggered = false;
            {
                std::lock_guard<std::mutex> lk(_mtx);
                triggered = detect_chunk_locked(det_accum.data());
            }
            det_accum.erase(det_accum.begin(), det_accum.begin() + _chunk_samples);

            if (triggered) {
                det_accum.clear();
                fire_wake_if_ready();
                break;
            }
        }
    }

    sync_codec_input(codec, false, warmup_frames);
    unload_detector();
    _exited = true;
}
