/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "app_voice.h"
#include "alarm_voice_skill.h"
#include "speaker_voice_skill.h"
#include "tv_voice_skill.h"

#include <apps/common/camera_capture.h>
#include <apps/common/common.h>
#include <apps/common/community_helpers.h>
#include <assets/assets.h>
#include <audio/audio_codec.h>
#include <board.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/board/config.h>
#include <hal/config/config_registry.h>
#include <hal/hal.h>
#include <mbedtls/base64.h>
#include <mooncake_log.h>
#include <network_interface.h>
#include <stackchan/avatar/skins/default/default.h>
#include <stackchan/stackchan.h>
#include <web_socket.h>
#include <wifi_manager.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace mooncake;
using namespace stackchan;
using namespace community;

namespace {

constexpr const char* TAG            = "VOICE";
constexpr uint32_t THEME_COL         = 0x7C3AED;
constexpr int W                      = 320;
constexpr int H                      = 240;
constexpr const char* DEFAULT_MODEL  = "gemini-3.8-live";
constexpr const char* DEFAULT_VOICE  = "Charon";
constexpr const char* DEFAULT_PHRASE = "Hi StackChan";
constexpr int MIN_PITCH_PCT          = 85;
constexpr int MAX_PITCH_PCT          = 130;

constexpr size_t CAPTURE_RING_SAMPLES = 16000 * 2;  // 2 s @ 16 kHz (PSRAM)
constexpr size_t PREROLL_SAMPLES      = 4800;       // 300 ms @ 16 kHz
constexpr size_t TTS_RING_SAMPLES     = 24000 * 8;  // 8 s @ 24 kHz (PSRAM — fits full conversational turns)
constexpr size_t B64_DECODE_CAP       = 32768;

constexpr int VAD_TRIG_RMS_MIN        = 650;   // Normal desk voice (~2500+) clears easily; room silence (~100..400) ignored
constexpr int VAD_HOLD_RMS_MIN        = 320;
constexpr int VAD_TRIG_HITS           = 2;     // Require 2 consecutive checks (~40-60 ms) to ignore clicks
constexpr uint32_t VAD_SILENCE_MS     = 1400;  // End turn after 1.4 s natural pause
constexpr uint32_t VAD_MAX_SPEECH_MS  = 12000;
constexpr uint32_t APP_RESUME_WAIT_MS = 6000;  // Quick 6 s cancel timeout if user tapped during music
constexpr uint32_t TOUCH_DEBOUNCE_MS  = 400;

constexpr int kTimeoutSteps[] = {30, 60, 120, 300};

int next_timeout_step(int cur)
{
    for (int v : kTimeoutSteps) {
        if (v > cur) return v;
    }
    return kTimeoutSteps[0];
}

int sanitize_timeout(int v)
{
    for (int s : kTimeoutSteps) {
        if (s == v) return s;
    }
    return 120;
}

}  // namespace

/* -------------------------------------------------------------------------- */
/*                             PSRAM PCM Ring                                 */
/* -------------------------------------------------------------------------- */

bool AppVoice::PcmRing::allocate(size_t samples)
{
    release();
    buf = static_cast<int16_t*>(heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) buf = static_cast<int16_t*>(heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_8BIT));
    if (!buf) return false;
    capacity = samples;
    head = tail = count = 0;
    return true;
}

void AppVoice::PcmRing::release()
{
    std::lock_guard<std::mutex> lk(mtx);
    if (buf) {
        heap_caps_free(buf);
        buf = nullptr;
    }
    capacity = head = tail = count = 0;
}

void AppVoice::PcmRing::clear()
{
    std::lock_guard<std::mutex> lk(mtx);
    head = tail = count = 0;
}

size_t AppVoice::PcmRing::push(const int16_t* data, size_t samples)
{
    std::lock_guard<std::mutex> lk(mtx);
    if (!buf || capacity == 0 || !data || samples == 0) return 0;
    size_t written = 0;
    while (written < samples) {
        if (count == capacity) {
            tail = (tail + 1) % capacity;
            --count;
        }
        buf[head] = data[written++];
        head      = (head + 1) % capacity;
        ++count;
    }
    return written;
}

size_t AppVoice::PcmRing::pop(int16_t* out, size_t max_samples)
{
    std::lock_guard<std::mutex> lk(mtx);
    if (!buf || count == 0 || !out || max_samples == 0) return 0;
    size_t n = std::min(count, max_samples);
    for (size_t i = 0; i < n; ++i) {
        out[i] = buf[tail];
        tail   = (tail + 1) % capacity;
    }
    count -= n;
    return n;
}

void AppVoice::PcmRing::trimToLatest(size_t keep_samples)
{
    std::lock_guard<std::mutex> lk(mtx);
    if (count <= keep_samples) return;
    size_t drop = count - keep_samples;
    tail        = (tail + drop) % capacity;
    count       = keep_samples;
}

size_t AppVoice::PcmRing::available() const
{
    std::lock_guard<std::mutex> lk(mtx);
    return count;
}

/* -------------------------------------------------------------------------- */
/*                             Mooncake Lifecycle                             */
/* -------------------------------------------------------------------------- */

AppVoice::AppVoice()
{
    setAppInfo().name = "VOICE";

    static lv_image_dsc_t icon_from_assets = assets::get_image("icon_gemini.bin");
    if (icon_from_assets.data != nullptr && icon_from_assets.data_size > 0) {
        setAppInfo().icon = (void*)&icon_from_assets;
    } else {
        static lv_image_dsc_t fallback = assets::get_image("icon_ai_agent.bin");
        if (fallback.data != nullptr && fallback.data_size > 0) {
            setAppInfo().icon = (void*)&fallback;
        }
    }

    static uint32_t theme_color = THEME_COL;
    setAppInfo().userData       = (void*)&theme_color;
}

AppVoice::~AppVoice()
{
    stop_tasks();
    _bridge.stopHttp();
    _bridge.detach();
    _wake_engine.stop();
    for (auto& sk : _skills) sk->stop();
    _skills.clear();
}

void AppVoice::onCreate()
{
    mclog::tagInfo(TAG, "on create");
}

void AppVoice::onOpen()
{
    mclog::tagInfo(TAG, "on open");

    _closing         = false;
    _in_settings     = false;
    _setup_complete  = false;
    _touch_trigger   = false;
    _barge_in        = false;
    _speaker_allowed = false;
    _was_dancing     = false;
    _last_ui_ms      = 0;
    _last_anim_ms    = 0;
    _last_dance_ms   = 0;
    _last_rgb_ms     = 0;
    _last_rgb_r = _last_rgb_g = _last_rgb_b = -1;
    _capture_rms                            = 0;
    _tts_rms                                = 0;

    // 1. Pre-initialize AudioCodec DMA while free internal SRAM is maximum
    (void)Board::GetInstance().GetAudioCodec();
    GetHAL().setServoPowerEnabled(true);
    GetHAL().showRgbColor(0, 0, 0);
    auto& sc = GetStackChan();
    sc.clearModifiers();
    sc.motion().setAutoAngleSyncEnabled(false);
    sc.motion().setAutoTorqueReleaseEnabled(false);
    move_home(500);

    // 2. Load global custom avatar sprites & allocate PSRAM buffers
    _img_avatar_calm  = assets::get_image("avatar_calm_music.bin");
    _img_avatar_happy = assets::get_image("avatar_happy_music.bin");
    _full_imgs_loaded = false;
    _shown_full_idx   = -1;
    if (stackchan::avatar::getAvatarStyle() == stackchan::avatar::AvatarStyle::FullFace) {
        static constexpr const char* kFullNames[6] = {
            "avatar_calm.bin",   "avatar_thinking.bin", "avatar_happy.bin",
            "avatar_sleepy.bin", "avatar_shy.bin",      "avatar_pouty.bin",
        };
        for (int i = 0; i < 6; ++i) {
            _full_imgs[i] = assets::get_avatar_image(kFullNames[i], true, &_full_is_native[i]);
        }
        _full_imgs_loaded = true;
    }
    _capture_ring.allocate(CAPTURE_RING_SAMPLES);
    _tts_ring.allocate(TTS_RING_SAMPLES);
    _b64_decode_buf = static_cast<uint8_t*>(heap_caps_malloc(B64_DECODE_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    _b64_decode_cap = _b64_decode_buf ? B64_DECODE_CAP : 0;
    _mic_b64_buf    = static_cast<uint8_t*>(heap_caps_malloc(4400, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    // 3. Register skills in priority order (urgent Alarm/Timer > External Speaker > Music > Android TV > Robot)
    _skills.clear();
    _skills.push_back(std::make_unique<AlarmVoiceSkill>());
    _skills.push_back(std::make_unique<SpeakerVoiceSkill>(
        [this](bool en) { _dance_enabled.store(en); }, [this]() { return _dance_enabled.load(); },
        [this](bool claim) {
            if (claim) {
                _bridge.stopHttp();
            } else if (!_closing.load() && WifiManager::GetInstance().IsConnected()) {
                start_antigravity_http();
            }
        }));
    _skills.push_back(std::make_unique<MusicVoiceSkill>());
    _skills.push_back(std::make_unique<TvVoiceSkill>());
    _user_led_override.store(false);
    _skills.push_back(std::make_unique<RobotVoiceSkill>(
        [this](bool en) { _dance_enabled.store(en); },
        [this](bool ov, uint8_t r, uint8_t g, uint8_t b) {
            _user_led_r.store(r);
            _user_led_g.store(g);
            _user_led_b.store(b);
            _user_led_override.store(ov);
            if (ov) {
                GetHAL().showRgbColor(r, g, b);
            }
        },
        [this](std::string& out_err) { return capture_and_send_camera_frame(out_err); }));
    for (auto& sk : _skills) sk->start();

    // 4. Load configuration from NVS ConfigRegistry (microSD legacy files remain manual-import only)
    bool has_key = load_voice_config();

    // 5. Subscribe Si12T capacitive head sensor (Press + Swipes, just like AppAlarm)
    _head_pet_conn = GetHAL().onHeadPetGesture.connect([this](HeadPetGesture g) {
        if (g == HeadPetGesture::Press || g == HeadPetGesture::SwipeForward || g == HeadPetGesture::SwipeBackward) {
            on_user_touch("head");
        }
    });

    if (!has_key) {
        set_state(VoiceState::NeedKey);
        set_hint("Open SETUP > Web Setup");
    } else {
        set_state(VoiceState::ConnectingWifi);
        set_hint("Connecting Wi-Fi...");
    }

    // 6. Build LVGL UI + shared status bar
    {
        LvglLockGuard lock;
        build_ui();
        refresh_ui(GetHAL().millis());
        view::create_home_indicator([&]() { close(); }, THEME_COL, COL_BG);
        view::create_status_bar(THEME_COL, COL_BG);
    }

    // 7. Start background speaker + state-machine tasks
    start_tasks();
}

void AppVoice::onRunning()
{
    uint32_t now = GetHAL().millis();

    update_robot_feedback(now);
    GetStackChan().update();

    LvglLockGuard lock;
    view::update_home_indicator();
    view::update_status_bar();

    if (now - _last_anim_ms >= 50) {
        _last_anim_ms = now;
        refresh_avatar_anim(now);
    }
    if (now - _last_ui_ms >= 150) {
        _last_ui_ms = now;
        refresh_ui(now);
    }
}

void AppVoice::onClose()
{
    mclog::tagInfo(TAG, "on close");
    _closing = true;

    if (_head_pet_conn >= 0) {
        GetHAL().onHeadPetGesture.disconnect(_head_pet_conn);
        _head_pet_conn = -1;
    }

    _bridge.abortPlayback();
    stop_tasks();
    _bridge.stopHttp();
    _bridge.detach();
    _wake_engine.stop();
    for (auto& sk : _skills) sk->stop();
    _skills.clear();

    save_voice_config();
    move_home(500);
    GetHAL().showRgbColor(0, 0, 0);

    {
        LvglLockGuard lock;
        view::destroy_home_indicator();
        view::destroy_status_bar();
        destroy_ui();
    }

    _capture_ring.release();
    _tts_ring.release();
    if (_b64_decode_buf) {
        heap_caps_free(_b64_decode_buf);
        _b64_decode_buf = nullptr;
        _b64_decode_cap = 0;
    }
    if (_mic_b64_buf) {
        heap_caps_free(_mic_b64_buf);
        _mic_b64_buf = nullptr;
    }

    GetHAL().requestWarmRebootByName("VOICE");
}

/* -------------------------------------------------------------------------- */
/*                               Configuration                                */
/* -------------------------------------------------------------------------- */

bool AppVoice::load_voice_config()
{
    auto& reg = hal::config::ConfigRegistry::instance();
    reg.migrateLegacyGeminiToVoice();

    const auto cfg = reg.loadVoiceConfig();
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        _api_key    = cfg.apiKey;
        _model_name = cfg.model.empty() ? DEFAULT_MODEL : cfg.model;
        _voice_name = cfg.voice.empty() ? DEFAULT_VOICE : cfg.voice;
    }
    _pitch_pct        = std::clamp(cfg.pitchPct, MIN_PITCH_PCT, MAX_PITCH_PCT);
    _wake_phrase      = VoiceWakeEngine::sanitizePhrase(cfg.wakePhrase);
    if (_wake_phrase.empty()) _wake_phrase = DEFAULT_PHRASE;
    _sensitivity_pct  = std::clamp(cfg.wakeSens, 10, 95);
    _listen_timeout_s = sanitize_timeout(cfg.listenTimeoutS);
    _mic_sens         = std::clamp(cfg.micSens, 10, 100);
    _speak_move.store(cfg.speakMove);
    _dance_enabled.store(cfg.dance);
    _google_search.store(cfg.googleSearch);
    return !_api_key.empty();
}

void AppVoice::save_voice_config()
{
    auto& reg          = hal::config::ConfigRegistry::instance();
    auto cfg           = reg.loadVoiceConfig();
    cfg.wakePhrase     = _wake_phrase;
    cfg.wakeSens       = std::clamp(_sensitivity_pct, 10, 95);
    cfg.listenTimeoutS = sanitize_timeout(_listen_timeout_s);
    cfg.dance          = _dance_enabled.load();
    std::string err;
    if (!reg.saveVoiceConfig(cfg, false, false, err)) {
        mclog::tagWarn(TAG, "Failed saving voice config: {}", err);
    }
}

/* -------------------------------------------------------------------------- */
/*                           Skills & Touch Input                             */
/* -------------------------------------------------------------------------- */

int AppVoice::exclusive_skill_index() const
{
    for (size_t i = 0; i < _skills.size(); ++i) {
        if (_skills[i]->getStatus().needs_exclusive_speaker) return static_cast<int>(i);
    }
    return -1;
}

VoiceSkillStatus AppVoice::active_skill_status() const
{
    // Pass 1: exclusive-speaker skill wins (e.g. ringing Alarm > playing Music)
    for (const auto& sk : _skills) {
        VoiceSkillStatus st = sk->getStatus();
        if (st.needs_exclusive_speaker) return st;
    }
    // Pass 2: silent background skill telemetry (e.g. armed Alarm / running Timer)
    for (const auto& sk : _skills) {
        VoiceSkillStatus st = sk->getStatus();
        if (st.active) return st;
    }
    return VoiceSkillStatus{};
}

void AppVoice::tick_skills()
{
    for (auto& sk : _skills) sk->tick();
}

void AppVoice::pause_skills_for_voice(bool paused)
{
    for (auto& sk : _skills) sk->setPausedForVoice(paused);
}

void AppVoice::sync_skill_speaker_ownership()
{
    const int owner = exclusive_skill_index();
    for (size_t i = 0; i < _skills.size(); ++i) {
        _skills[i]->setPausedForVoice(owner >= 0 && static_cast<int>(i) != owner);
    }
}

void AppVoice::on_user_touch(const char* source)
{
    uint32_t now = GetHAL().millis();
    if ((now - _last_touch_ms.load()) < TOUCH_DEBOUNCE_MS) return;
    _last_touch_ms.store(now);

    VoiceState cur = static_cast<VoiceState>(_state.load());
    mclog::tagInfo(TAG, "Touch ({}) in state {}", source, static_cast<int>(cur));

    if (cur == VoiceState::Speaking || cur == VoiceState::Thinking) {
        _barge_in.store(true);
        return;
    }
    if (cur == VoiceState::AppRunning || cur == VoiceState::Sleep || cur == VoiceState::Error) {
        _touch_trigger.store(true);
    }
}

/* -------------------------------------------------------------------------- */
/*                          Tasks & Exclusive Speaker                         */
/* -------------------------------------------------------------------------- */

void AppVoice::start_tasks()
{
    if (!_spk_running.load()) {
        _spk_running = true;
        _spk_exited  = false;
        // Speaker task only pumps PSRAM PCM -> I2S DMA (zero NVS/flash), safe in PSRAM
        BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(spk_task_entry, "voice_spk", 6144, this, 5, nullptr, 0,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ok != pdPASS) ok = xTaskCreatePinnedToCore(spk_task_entry, "voice_spk", 4096, this, 5, nullptr, 0);
        if (ok != pdPASS) {
            _spk_running = false;
            _spk_exited  = true;
        }
    }

    if (!_net_running.load()) {
        _net_running = true;
        _net_exited  = false;
        BaseType_t ok = xTaskCreatePinnedToCore(net_task_entry, "voice_net", 7168, this, 4, nullptr, 0);
        if (ok != pdPASS) {
            _net_running = false;
            _net_exited  = true;
        }
    }
}

void AppVoice::stop_tasks()
{
    _speaker_allowed = false;
    _net_running     = false;
    _spk_running     = false;
    for (int i = 0; i < 160 && (!_net_exited.load() || !_spk_exited.load()); ++i) {
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(25)));
    }
    if (_net_exited.load()) {
        disconnect_live();
    }
}

void AppVoice::net_task_entry(void* arg)
{
    static_cast<AppVoice*>(arg)->net_task_loop();
    vTaskDelete(nullptr);
}

void AppVoice::spk_task_entry(void* arg)
{
    static_cast<AppVoice*>(arg)->spk_task_loop();
    vTaskDelete(nullptr);
}

void AppVoice::play_chime_and_settle()
{
    constexpr int sr = AUDIO_OUTPUT_SAMPLE_RATE;
    constexpr int n1 = sr * 55 / 1000;
    constexpr int n2 = sr * 70 / 1000;
    std::vector<int16_t> buf(n1 + n2);
    const float pi2 = 6.2831853f;
    for (int i = 0; i < n1; ++i) {
        float env = std::sin(3.1415926f * i / n1);
        buf[i]    = static_cast<int16_t>(env * 8500.0f * std::sin(pi2 * 523.25f * i / sr));
    }
    for (int i = 0; i < n2; ++i) {
        float env   = std::sin(3.1415926f * i / n2);
        buf[n1 + i] = static_cast<int16_t>(env * 9500.0f * std::sin(pi2 * 783.99f * i / sr));
    }

    _tts_ring.clear();
    _speaker_allowed.store(true);
    _tts_ring.push(buf.data(), buf.size());
    while (_tts_ring.available() > 0 && _net_running.load() && !_closing.load()) {
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
    }
    vTaskDelay(pdMS_TO_TICKS(140));
}

void AppVoice::spk_task_loop()
{
    auto* codec                  = Board::GetInstance().GetAudioCodec();
    constexpr size_t kOutSamples = 480;  // 20 ms @ 24 kHz
    std::vector<int16_t> resample_buf;
    resample_buf.reserve(1024);
    std::vector<int16_t> pull_buf(768);
    std::vector<int16_t> chunk(kOutSamples);
    double frac_pos     = 0.0;
    uint32_t idle_ticks = 0;

    while (_spk_running.load()) {
        if (!_speaker_allowed.load()) {
            _tts_rms.store(0);
            resample_buf.clear();
            frac_pos = 0.0;
            _tts_resampler_busy.store(false);
            idle_ticks = 0;
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            continue;
        }

        // Priority 1: Chime / Gemini TTS (supports optional pitch scaling during Speaking state)
        const bool is_speaking = (static_cast<VoiceState>(_state.load()) == VoiceState::Speaking);
        const int pitch_pct    = is_speaking ? std::clamp(_pitch_pct, MIN_PITCH_PCT, MAX_PITCH_PCT) : 100;
        const double ratio     = static_cast<double>(pitch_pct) / 100.0;
        const size_t need =
            (pitch_pct == 100) ? kOutSamples : static_cast<size_t>(std::ceil(kOutSamples * ratio)) + 2;

        if (resample_buf.size() < need) {
            size_t want = std::min(pull_buf.size(), need - resample_buf.size());
            size_t got  = _tts_ring.pop(pull_buf.data(), want);
            if (got > 0) {
                resample_buf.insert(resample_buf.end(), pull_buf.begin(), pull_buf.begin() + got);
            }
        }

        const bool has_enough = (resample_buf.size() >= need);
        const bool ring_empty = (_tts_ring.available() == 0);
        const bool draining =
            !resample_buf.empty() && ring_empty &&
            (pitch_pct == 100 || _server_turn_done.load() || !_accepting_reply.load());

        if (has_enough || draining) {
            idle_ticks = 0;
            if (pitch_pct == 100) {
                size_t copy_n = std::min(kOutSamples, resample_buf.size());
                std::memcpy(chunk.data(), resample_buf.data(), copy_n * sizeof(int16_t));
                if (copy_n < kOutSamples) {
                    std::fill(chunk.begin() + copy_n, chunk.end(), 0);
                }
                resample_buf.erase(resample_buf.begin(), resample_buf.begin() + copy_n);
                frac_pos = 0.0;
            } else {
                const bool was_padded_tail = (resample_buf.size() < need);
                if (was_padded_tail) {
                    resample_buf.resize(need, 0);
                }
                for (size_t i = 0; i < kOutSamples; ++i) {
                    size_t idx = static_cast<size_t>(frac_pos);
                    double f   = frac_pos - static_cast<double>(idx);
                    double s0  = static_cast<double>(resample_buf[idx]);
                    double s1  = static_cast<double>(resample_buf[idx + 1]);
                    chunk[i]   = static_cast<int16_t>(s0 + (s1 - s0) * f);
                    frac_pos += ratio;
                }
                size_t consumed = static_cast<size_t>(frac_pos);
                frac_pos -= static_cast<double>(consumed);
                if (was_padded_tail || consumed >= resample_buf.size()) {
                    resample_buf.clear();
                    frac_pos = 0.0;
                } else {
                    resample_buf.erase(resample_buf.begin(), resample_buf.begin() + consumed);
                }
            }
            _tts_resampler_busy.store(!resample_buf.empty());

            int64_t sum_sq = 0;
            for (size_t i = 0; i < kOutSamples; ++i) {
                sum_sq += static_cast<int64_t>(chunk[i]) * chunk[i];
            }
            _tts_rms.store(static_cast<int>(std::sqrt(static_cast<double>(sum_sq) / kOutSamples)));

            if (codec) {
                if (!codec->output_enabled()) codec->EnableOutput(true);
                codec->OutputData(chunk);
            }
            continue;
        }
        if (!resample_buf.empty() || !ring_empty) {
            _tts_resampler_busy.store(true);
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            continue;
        }
        _tts_resampler_busy.store(false);
        _tts_rms.store(0);

        // Priority 2: Active background skill audio (Alarm / Speaker / Music / Radio)
        size_t sgot = 0;
        for (auto& sk : _skills) {
            sgot = sk->popAudio24k(chunk.data(), chunk.size());
            if (sgot > 0) break;
        }
        if (sgot > 0) {
            idle_ticks = 0;
            if (sgot < chunk.size()) std::fill(chunk.begin() + sgot, chunk.end(), 0);
            if (codec) {
                if (!codec->output_enabled()) codec->EnableOutput(true);
                codec->OutputData(chunk);
            }
            continue;
        }

        if (codec && codec->output_enabled() && ++idle_ticks >= 40) {
            codec->EnableOutput(false);
            idle_ticks = 0;
        }
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
    }

    if (codec && codec->output_enabled()) codec->EnableOutput(false);
    _spk_exited = true;
}

/* -------------------------------------------------------------------------- */
/*                              Gemini Live WSS                               */
/* -------------------------------------------------------------------------- */

void AppVoice::disconnect_live()
{
    if (_ws) {
        _ws->Close();
        _ws.reset();
    }
    _setup_complete = false;
}

bool AppVoice::send_setup_message(bool include_search)
{
    if (!_ws || !_ws->IsConnected()) return false;

    cJSON* root  = cJSON_CreateObject();
    cJSON* setup = cJSON_AddObjectToObject(root, "setup");

    std::string model_path = _model_name;
    if (model_path.rfind("models/", 0) != 0) model_path = "models/" + model_path;
    cJSON_AddStringToObject(setup, "model", model_path.c_str());

    cJSON* gen_cfg    = cJSON_AddObjectToObject(setup, "generationConfig");
    cJSON* modalities = cJSON_AddArrayToObject(gen_cfg, "responseModalities");
    cJSON_AddItemToArray(modalities, cJSON_CreateString("AUDIO"));

    cJSON* speech_cfg = cJSON_AddObjectToObject(gen_cfg, "speechConfig");
    cJSON* voice_cfg  = cJSON_AddObjectToObject(speech_cfg, "voiceConfig");
    cJSON* prebuilt   = cJSON_AddObjectToObject(voice_cfg, "prebuiltVoiceConfig");
    cJSON_AddStringToObject(prebuilt, "voiceName", _voice_name.empty() ? DEFAULT_VOICE : _voice_name.c_str());

    cJSON* tools = cJSON_AddArrayToObject(setup, "tools");
    if (include_search) {
        cJSON* search_tool = cJSON_CreateObject();
        cJSON_AddObjectToObject(search_tool, "googleSearch");
        cJSON_AddItemToArray(tools, search_tool);
    }
    cJSON* fn_wrap = cJSON_CreateObject();
    cJSON* fns     = cJSON_AddArrayToObject(fn_wrap, "functionDeclarations");
    std::string skills_ctx;
    for (const auto& sk : _skills) {
        sk->appendToolsJson(fns);
        if (!skills_ctx.empty()) skills_ctx += "; ";
        skills_ctx += sk->promptSummary();
    }
    _bridge.appendToolsJson(fns);
    cJSON_AddItemToArray(tools, fn_wrap);

    cJSON* sys_inst = cJSON_AddObjectToObject(setup, "systemInstruction");
    cJSON* parts    = cJSON_AddArrayToObject(sys_inst, "parts");
    cJSON* part0    = cJSON_CreateObject();
    std::string sys = hal::config::ConfigRegistry::instance().buildEffectiveSystemInstruction(skills_ctx);
    if (include_search) {
        sys += " Live Google Search is enabled for current facts, news, weather, and dates.";
    }
    _bridge.appendSystemPrompt(sys);
    cJSON_AddStringToObject(part0, "text", sys.c_str());
    cJSON_AddItemToArray(parts, part0);

    cJSON* rt_cfg = cJSON_AddObjectToObject(setup, "realtimeInputConfig");
    cJSON* aad    = cJSON_AddObjectToObject(rt_cfg, "automaticActivityDetection");
    cJSON_AddBoolToObject(aad, "disabled", true);
    if (_bridge.isAttached()) {
        cJSON_AddObjectToObject(setup, "inputAudioTranscription");
    }
    cJSON_AddObjectToObject(setup, "outputAudioTranscription");

    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) return false;
    std::string payload(printed);
    cJSON_free(printed);
    return _ws->Send(payload);
}

bool AppVoice::ensure_live_connected()
{
    if (_ws && _ws->IsConnected() && _setup_complete.load()) return true;

    bool try_search = _google_search.load();
    for (int attempt = 0; attempt < 2; ++attempt) {
        disconnect_live();

        auto* network = Board::GetInstance().GetNetwork();
        if (!network) return false;

        _ws = network->CreateWebSocket(0);
        if (!_ws) return false;
        _ws->SetReceiveBufferSize(8192);
        _ws->OnData([this](const char* data, size_t len, bool /*binary*/) {
            if (!_closing.load() && data && len > 0) handle_server_json(data, len);
        });
        _ws->OnError([](const NetworkError& err) { ESP_LOGW(TAG, "WS error: %s", err.ToString().c_str()); });
        _ws->OnDisconnected([this]() { _setup_complete = false; });

        std::string url =
            "wss://generativelanguage.googleapis.com:443/ws/"
            "google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key=" +
            _api_key;

        if (!_ws->Connect(url.c_str()) || !send_setup_message(try_search)) {
            disconnect_live();
            return false;
        }

        uint32_t t0 = GetHAL().millis();
        while (_net_running.load() && !_closing.load() && !_setup_complete.load()) {
            if ((GetHAL().millis() - t0) > 6000 || !_ws || !_ws->IsConnected()) {
                disconnect_live();
                break;
            }
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
        }
        if (_setup_complete.load()) return true;
        if (try_search && _net_running.load() && !_closing.load()) {
            mclog::tagWarn(TAG, "Setup closed with googleSearch enabled; retrying without Search tool");
            try_search = false;
            continue;
        }
        return false;
    }
    return false;
}

bool AppVoice::send_pcm16k_chunk(const int16_t* pcm, size_t samples)
{
    if (!_ws || !_ws->IsConnected() || !_mic_b64_buf || !pcm || samples == 0) return false;
    size_t b64_len = 0;
    if (mbedtls_base64_encode(_mic_b64_buf, 4399, &b64_len, reinterpret_cast<const unsigned char*>(pcm),
                              samples * sizeof(int16_t)) != 0) {
        return false;
    }
    _mic_b64_buf[b64_len] = '\0';
    std::string msg;
    msg.reserve(b64_len + 96);
    msg.append("{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"");
    msg.append(reinterpret_cast<const char*>(_mic_b64_buf), b64_len);
    msg.append("\"}}}");
    return _ws->Send(msg);
}

bool AppVoice::send_image_jpeg(const uint8_t* jpeg, size_t len)
{
    if (!_ws || !_ws->IsConnected() || !jpeg || len == 0) return false;
    const size_t b64_cap = ((len + 2) / 3) * 4 + 8;
    uint8_t* b64_buf     = static_cast<uint8_t*>(heap_caps_malloc(b64_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!b64_buf) return false;

    size_t b64_len = 0;
    const int rc   = mbedtls_base64_encode(b64_buf, b64_cap, &b64_len, jpeg, len);
    if (rc != 0 || b64_len == 0) {
        std::free(b64_buf);
        return false;
    }

    std::string msg;
    msg.reserve(b64_len + 96);
    msg.append("{\"realtimeInput\":{\"mediaChunks\":[{\"mimeType\":\"image/jpeg\",\"data\":\"");
    msg.append(reinterpret_cast<const char*>(b64_buf), b64_len);
    msg.append("\"}]}}");
    std::free(b64_buf);
    return _ws->Send(msg);
}

bool AppVoice::send_text_turn(const std::string& text)
{
    if (!_ws || !_ws->IsConnected() || text.empty()) return false;
    cJSON* root  = cJSON_CreateObject();
    cJSON* cc    = cJSON_AddObjectToObject(root, "clientContent");
    cJSON* turns = cJSON_AddArrayToObject(cc, "turns");
    cJSON* turn  = cJSON_CreateObject();
    cJSON_AddStringToObject(turn, "role", "user");
    cJSON* parts = cJSON_AddArrayToObject(turn, "parts");
    cJSON* p0    = cJSON_CreateObject();
    cJSON_AddStringToObject(p0, "text", text.c_str());
    cJSON_AddItemToArray(parts, p0);
    cJSON_AddItemToArray(turns, turn);
    cJSON_AddBoolToObject(cc, "turnComplete", true);

    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) return false;
    std::string payload(printed);
    cJSON_free(printed);
    return _ws->Send(payload);
}

bool AppVoice::capture_and_send_camera_frame(std::string& out_err)
{
    std::vector<uint8_t> jpeg;
    if (!camera_capture::capture_jpeg(jpeg, 70, &out_err)) {
        return false;
    }
    if (!send_image_jpeg(jpeg.data(), jpeg.size())) {
        out_err = "Failed to stream camera frame to Gemini";
        return false;
    }
    mclog::tagInfo(TAG, "Sent live camera frame ({} B JPEG) to Gemini Live", jpeg.size());
    return true;
}

void AppVoice::start_antigravity_http()
{
    AntigravityBridge::StatusCallbacks cbs;
    cbs.is_listening   = [this]() { return static_cast<VoiceState>(_state.load()) == VoiceState::Listening; };
    cbs.is_speaking    = [this]() { return static_cast<VoiceState>(_state.load()) == VoiceState::Speaking; };
    cbs.get_voice_name = [this]() {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        return _voice_name;
    };
    _bridge.startHttp(std::move(cbs));
}

void AppVoice::play_bridge_wav_turn()
{
    _barge_in.store(false);
    pause_skills_for_voice(true);
    _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
    _tts_ring.clear();
    _speaker_allowed.store(true);
    set_state(VoiceState::Speaking);

    bool wait_reply = false;
    std::string sub;
    const bool ok = _bridge.streamPendingWav(
        [this](const int16_t* pcm, size_t n) {
            while (_net_running.load() && !_closing.load() && _tts_ring.available() > (TTS_RING_SAMPLES - n - 1024)) {
                vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            }
            _tts_ring.push(pcm, n);
        },
        [this]() { return !_net_running.load() || _closing.load() || _barge_in.load(); }, wait_reply, sub);

    if (!sub.empty()) {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        _last_reply_text = sub.size() > 64 ? sub.substr(0, 61) + "..." : sub;
    }

    if (ok) {
        const uint32_t t0 = GetHAL().millis();
        while (_net_running.load() && !_closing.load() && !_barge_in.load() &&
               (_tts_ring.available() > 0 || _tts_resampler_busy.load())) {
            if ((GetHAL().millis() - t0) > 30000) break;
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
        }
    }
    _speaker_allowed.store(false);
    if (!wait_reply && active_skill_status().needs_exclusive_speaker) {
        enter_app_running();
    } else {
        pause_skills_for_voice(false);
        set_state(VoiceState::Listening);
    }
}

void AppVoice::handle_model_turn(const cJSON* model_turn)
{
    if (!_accepting_reply.load() || !_b64_decode_buf) return;
    cJSON* parts = cJSON_GetObjectItem(model_turn, "parts");
    if (!parts || !cJSON_IsArray(parts)) return;

    cJSON* part = nullptr;
    cJSON_ArrayForEach(part, parts)
    {
        cJSON* inl = cJSON_GetObjectItem(part, "inlineData");
        cJSON* b64 = (inl && cJSON_IsObject(inl)) ? cJSON_GetObjectItem(inl, "data") : nullptr;
        if (!b64 || !cJSON_IsString(b64) || !b64->valuestring) continue;

        size_t out_len = 0;
        int rc         = mbedtls_base64_decode(_b64_decode_buf, _b64_decode_cap, &out_len,
                                               reinterpret_cast<const unsigned char*>(b64->valuestring),
                                               std::strlen(b64->valuestring));
        if (rc != 0 || out_len < 2) continue;

        _server_turn_done   = false;
        _tool_reply_pending = false;
        _last_tts_rx_ms.store(GetHAL().millis());
        _tts_ring.push(reinterpret_cast<const int16_t*>(_b64_decode_buf), out_len / sizeof(int16_t));
        set_state(VoiceState::Speaking);
    }
}

void AppVoice::handle_tool_call(const cJSON* tool_call)
{
    if (!_accepting_reply.load()) return;
    cJSON* fcs = cJSON_GetObjectItem(tool_call, "functionCalls");
    if (!fcs || !cJSON_IsArray(fcs)) return;

    cJSON* fc = nullptr;
    cJSON_ArrayForEach(fc, fcs)
    {
        cJSON* jname = cJSON_GetObjectItem(fc, "name");
        if (!jname || !cJSON_IsString(jname) || !jname->valuestring) continue;

        PendingTool pt;
        pt.name = jname->valuestring;
        if (cJSON* jid = cJSON_GetObjectItem(fc, "id"); jid && cJSON_IsString(jid) && jid->valuestring) {
            pt.id = jid->valuestring;
        }
        if (cJSON* jargs = cJSON_GetObjectItem(fc, "args"); jargs && cJSON_IsObject(jargs)) {
            if (char* s = cJSON_PrintUnformatted(jargs)) {
                pt.args_json = s;
                cJSON_free(s);
            }
        }
        std::lock_guard<std::mutex> lk(_tool_mtx);
        _pending_tools.push_back(std::move(pt));
    }
}

void AppVoice::handle_server_json(const char* data, size_t len)
{
    cJSON* root = cJSON_ParseWithLength(data, len);
    if (!root) return;

    if (cJSON_GetObjectItem(root, "setupComplete") != nullptr) {
        _setup_complete = true;
    }

    if (cJSON* sc = cJSON_GetObjectItem(root, "serverContent"); sc && cJSON_IsObject(sc)) {
        if (cJSON* mt = cJSON_GetObjectItem(sc, "modelTurn"); mt && cJSON_IsObject(mt)) {
            handle_model_turn(mt);
        }
        if (cJSON* itr = cJSON_GetObjectItem(sc, "inputTranscription"); itr && cJSON_IsObject(itr)) {
            cJSON* txt = cJSON_GetObjectItem(itr, "text");
            if (txt && cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                _bridge.onUserTranscriptChunk(txt->valuestring);
            }
        }
        if (cJSON* tr = cJSON_GetObjectItem(sc, "outputTranscription"); tr && cJSON_IsObject(tr)) {
            cJSON* txt = cJSON_GetObjectItem(tr, "text");
            if (_accepting_reply.load() && txt && cJSON_IsString(txt) && txt->valuestring && txt->valuestring[0]) {
                _bridge.onBotTranscriptChunk(txt->valuestring);
                std::lock_guard<std::mutex> lk(_ui_mtx);
                _last_reply_text += txt->valuestring;
                if (_last_reply_text.size() > 64) {
                    _last_reply_text = _last_reply_text.substr(_last_reply_text.size() - 64);
                }
            }
        }
        if (cJSON* tc = cJSON_GetObjectItem(sc, "turnComplete"); tc && cJSON_IsTrue(tc)) {
            if (_accepting_reply.load()) {
                _server_turn_done = !(_tool_reply_pending.load() && _tts_ring.available() == 0);
            }
        }
    }

    if (cJSON* tc = cJSON_GetObjectItem(root, "toolCall"); tc && cJSON_IsObject(tc)) {
        handle_tool_call(tc);
    }

    cJSON_Delete(root);
}

bool AppVoice::execute_pending_tools()
{
    std::vector<PendingTool> batch;
    {
        std::lock_guard<std::mutex> lk(_tool_mtx);
        batch.swap(_pending_tools);
    }
    if (batch.empty() || !_ws || !_ws->IsConnected()) return false;

    cJSON* root  = cJSON_CreateObject();
    cJSON* tresp = cJSON_AddObjectToObject(root, "toolResponse");
    cJSON* fres  = cJSON_AddArrayToObject(tresp, "functionResponses");

    for (const auto& tc : batch) {
        cJSON* parsed_args = tc.args_json.empty() ? nullptr : cJSON_Parse(tc.args_json.c_str());
        std::string result = "Unsupported command";
        int handled_idx    = -1;
        bool was_exclusive = false;
        if (!_bridge.handleTool(tc.name, parsed_args, result)) {
            for (size_t i = 0; i < _skills.size(); ++i) {
                const bool prev_excl = _skills[i]->getStatus().needs_exclusive_speaker;
                if (_skills[i]->handleTool(tc.name, parsed_args, result)) {
                    handled_idx   = static_cast<int>(i);
                    was_exclusive = prev_excl;
                    break;
                }
            }
        }
        if (parsed_args) cJSON_Delete(parsed_args);

        // Generic audio handoff: if a skill just claimed exclusive speaker (e.g. Speaker <-> Music), stop peers cleanly
        if (handled_idx >= 0 && !was_exclusive && _skills[handled_idx]->getStatus().needs_exclusive_speaker) {
            for (size_t i = 0; i < _skills.size(); ++i) {
                if (static_cast<int>(i) != handled_idx) _skills[i]->deactivateAudio();
            }
        }

        mclog::tagInfo(TAG, "Tool {} -> {}", tc.name, result);
        cJSON* item = cJSON_CreateObject();
        if (!tc.id.empty()) cJSON_AddStringToObject(item, "id", tc.id.c_str());
        cJSON_AddStringToObject(item, "name", tc.name.c_str());
        cJSON* resp = cJSON_AddObjectToObject(item, "response");
        cJSON_AddStringToObject(resp, "result", result.c_str());
        cJSON_AddItemToArray(fres, item);
    }

    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!printed) return true;

    _server_turn_done   = false;
    _tool_reply_pending = true;
    _ws->Send(std::string(printed));
    cJSON_free(printed);
    return true;
}

/* -------------------------------------------------------------------------- */
/*                         v2 State Machine Helpers                           */
/* -------------------------------------------------------------------------- */

AppVoice::ListenResult AppVoice::run_listening_phase(bool app_was_paused)
{
    // Switch cleanly: Speaker OFF -> Mic Capture ON (160 ms ES7210 anti-pop handled by VoiceWakeEngine)
    _speaker_allowed.store(false);
    vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(30)));
    if (auto* codec = Board::GetInstance().GetAudioCodec(); codec && codec->output_enabled()) {
        codec->EnableOutput(false);
    }

    _capture_ring.clear();
    _capture_rms.store(0);
    _touch_trigger.store(false);
    _barge_in.store(false);
    set_state(VoiceState::Listening);
    set_hint(app_was_paused ? "Listening..." : "Speak naturally...");

    _wake_engine.setMode(VoiceWakeEngine::Mode::Capture);

    const uint32_t wait_limit_ms = app_was_paused
                                       ? APP_RESUME_WAIT_MS
                                       : static_cast<uint32_t>(sanitize_timeout(_listen_timeout_s)) * 1000U;
    const uint32_t t_wait0 = GetHAL().millis();
    const int prev_owner   = app_was_paused ? exclusive_skill_index() : -1;
    int noise_floor        = 120;
    int trig_hits          = 0;
    bool detected          = false;

    const float sens_scale =
        (_mic_sens <= 75) ? (1.0f + (75 - _mic_sens) * (0.80f / 65.0f))
                          : (1.0f - (_mic_sens - 75) * (0.35f / 25.0f));
    const int min_trig = static_cast<int>(VAD_TRIG_RMS_MIN * sens_scale);
    const int min_hold = static_cast<int>(VAD_HOLD_RMS_MIN * sens_scale);

    // Phase A: Local VAD wait (0 bytes sent to Gemini while silent; keeps 300 ms pre-roll)
    while (_net_running.load() && !_closing.load()) {
        tick_skills();
        _bridge.tick(GetHAL().millis());
        if (_bridge.hasPendingEvent()) {
            _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
            return ListenResult::BridgeEvent;
        }
        const int cur_owner = exclusive_skill_index();
        if (cur_owner >= 0 && (prev_owner < 0 || cur_owner < prev_owner)) {
            // Urgent higher-priority skill (e.g. Alarm/Timer ringing) interrupts listening
            _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
            return ListenResult::UrgentAudio;
        }

        _capture_ring.trimToLatest(PREROLL_SAMPLES);
        const int rms = _capture_rms.load();

        if (rms > 0) {
            const int trig_thresh = std::max(min_trig, static_cast<int>((noise_floor * 9) / 4 * sens_scale));
            if (rms >= trig_thresh) {
                if (++trig_hits >= VAD_TRIG_HITS) {
                    detected = true;
                    break;
                }
            } else {
                trig_hits   = 0;
                noise_floor = std::clamp((noise_floor * 15 + rms) / 16, 80, 420);
            }
        }

        if ((!_bridge.isAttached() || app_was_paused) && (GetHAL().millis() - t_wait0) >= wait_limit_ms) break;
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
    }

    if (!_net_running.load() || _closing.load()) {
        _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
        return ListenResult::Aborted;
    }
    if (!detected) {
        _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
        return app_was_paused ? ListenResult::TimeoutResumeApp : ListenResult::TimeoutNoApp;
    }

    // Phase B: Voice detected! Ensure WS connected, stream pre-roll + speech until silence
    if (!ensure_live_connected()) {
        _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
        set_state(VoiceState::Error);
        set_hint("Cloud offline (check Wi-Fi)");
        vTaskDelay(pdMS_TO_TICKS(1400));
        return app_was_paused ? ListenResult::TimeoutResumeApp : ListenResult::TimeoutNoApp;
    }

    _ws->Send("{\"realtimeInput\":{\"activityStart\":{}}}");

    std::vector<int16_t> chunk(1600);
    const uint32_t t_speech0 = GetHAL().millis();
    uint32_t last_speech_ms  = t_speech0;
    int max_rms              = 0;
    size_t total_sent        = 0;
    const int hold_thresh    = std::max(min_hold, static_cast<int>((noise_floor * 7) / 4 * sens_scale));

    while (_net_running.load() && !_closing.load()) {
        const uint32_t now = GetHAL().millis();
        const size_t avail = _capture_ring.available();
        if (avail >= 800) {
            size_t n = _capture_ring.pop(chunk.data(), std::min(avail, chunk.size()));
            if (n > 0) {
                send_pcm16k_chunk(chunk.data(), n);
                total_sent += n;
            }
        }

        const int rms = _capture_rms.load();
        if (rms > max_rms) max_rms = rms;
        if (rms >= hold_thresh) last_speech_ms = now;

        if ((now - last_speech_ms) >= VAD_SILENCE_MS) break;
        if ((now - t_speech0) >= VAD_MAX_SPEECH_MS) break;
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
    }

    _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);

    // Flush any tail samples from ring before activityEnd
    while (_capture_ring.available() > 0 && _ws && _ws->IsConnected()) {
        size_t n = _capture_ring.pop(chunk.data(), chunk.size());
        if (n == 0) break;
        send_pcm16k_chunk(chunk.data(), n);
        total_sent += n;
    }

    mclog::tagInfo(TAG, "Captured speech: max_rms={} floor={} sent={}", max_rms, noise_floor, total_sent);
    _bridge.onUserTurnFinished();
    return ListenResult::Spoke;
}

bool AppVoice::run_thinking_and_speaking()
{
    _barge_in.store(false);
    _tts_ring.clear();
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        _last_reply_text.clear();
    }

    _speaker_allowed.store(true);
    set_state(VoiceState::Thinking);
    set_hint("Thinking...");
    _server_turn_done   = false;
    _tool_reply_pending = false;
    _last_tts_rx_ms.store(0);
    _accepting_reply.store(true);
    if (!_ws || !_ws->IsConnected()) {
        _accepting_reply.store(false);
        return false;
    }
    _ws->Send("{\"realtimeInput\":{\"activityEnd\":{}}}");

    uint32_t wait_t0  = GetHAL().millis();
    bool saw_any_tool = false;
    bool interrupted  = false;

    while (_net_running.load() && !_closing.load()) {
        if (_barge_in.exchange(false)) {
            mclog::tagInfo(TAG, "Barge-in interrupt -> LISTENING");
            interrupted = true;
            break;
        }

        if (execute_pending_tools()) {
            saw_any_tool = true;
            wait_t0      = GetHAL().millis();
        }

        const uint32_t now     = GetHAL().millis();
        const uint32_t last_rx = _last_tts_rx_ms.load();
        const bool tts_empty   = (_tts_ring.available() == 0 && !_tts_resampler_busy.load());

        if (_server_turn_done.load() && !_tool_reply_pending.load() && tts_empty) break;
        if (last_rx != 0 && tts_empty && (now - last_rx) > 1500U) break;
        if (last_rx == 0 && (now - wait_t0) > (saw_any_tool ? 6500U : 11000U)) break;
        if ((now - wait_t0) > 60000U) break;
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
    }

    _accepting_reply.store(false);
    _tool_reply_pending.store(false);
    _tts_ring.clear();
    if (interrupted) {
        std::lock_guard<std::mutex> lk(_tool_mtx);
        _pending_tools.clear();
    }
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        _last_reply_text.clear();
    }
    return interrupted;
}

void AppVoice::enter_app_running()
{
    _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
    sync_skill_speaker_ownership();
    _speaker_allowed.store(true);
    _touch_trigger.store(false);
    set_state(VoiceState::AppRunning);
    mclog::tagInfo(TAG, "State -> APP_RUNNING (free SRAM={} KB)",
                   heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
}

void AppVoice::enter_sleep_mode()
{
    // Close WS first so WakeNet9L loads into clean SRAM (zero RAM contention!)
    _speaker_allowed.store(false);
    vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(30)));
    if (auto* codec = Board::GetInstance().GetAudioCodec(); codec && codec->output_enabled()) {
        codec->EnableOutput(false);
    }

    disconnect_live();
    _touch_trigger.store(false);
    set_state(VoiceState::Sleep);
    set_hint("");
    _wake_engine.setMode(VoiceWakeEngine::Mode::WakeWord);
    mclog::tagInfo(TAG, "State -> SLEEP / Wake Word (free SRAM={} KB)",
                   heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
}

void AppVoice::wake_from_sleep()
{
    // Unload WakeNet9L first (+20 KB internal DMA SRAM free) before reconnecting TLS!
    _wake_engine.setMode(VoiceWakeEngine::Mode::Paused);
    set_state(VoiceState::Thinking);
    set_hint("Waking up...");
    ensure_live_connected();
    play_chime_and_settle();
}

void AppVoice::sync_after_turn(bool& next_app_paused)
{
    if (active_skill_status().needs_exclusive_speaker) {
        next_app_paused = false;
        enter_app_running();
        return;
    }
    pause_skills_for_voice(false);
    next_app_paused = false;
    set_state(VoiceState::Listening);
}

void AppVoice::net_task_loop()
{
    while (_net_running.load() && !_closing.load()) {
        bool has_key = false;
        {
            std::lock_guard<std::mutex> lk(_ui_mtx);
            has_key = !_api_key.empty();
        }
        if (has_key) break;
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    if (!_net_running.load() || _closing.load()) {
        _net_exited = true;
        return;
    }

    GetHAL().startNetwork([this](std::string_view msg) { set_hint(std::string(msg)); });
    if (_closing.load()) {
        _net_exited = true;
        return;
    }
    if (!WifiManager::GetInstance().IsConnected()) {
        set_state(VoiceState::Error);
        set_hint("Wi-Fi offline (Open SETUP)");
        while (_net_running.load() && !_closing.load()) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(100)));
        }
        _net_exited = true;
        return;
    }

    if (!_net_running.load() || _closing.load()) {
        _net_exited = true;
        return;
    }
    // Start lightweight mic task (WakeNet9L stays UNLOADED until SLEEP -> +40 KB SRAM for TLS!)
    VoiceWakeEngine::Config wcfg;
    wcfg.wake_phrase     = _wake_phrase;
    wcfg.sensitivity_pct = _sensitivity_pct;
    _wake_engine.start(
        wcfg,
        [this](const std::string& /*phrase*/) {
            if (static_cast<VoiceState>(_state.load()) == VoiceState::Sleep) {
                _touch_trigger.store(true);
            }
        },
        [this](const int16_t* pcm16k, size_t samples, int rms) {
            _capture_rms.store(rms);
            _capture_ring.push(pcm16k, samples);
        });

    if (!_net_running.load() || _closing.load()) {
        _net_exited = true;
        return;
    }
    start_antigravity_http();

    set_hint("Connecting Gemini...");
    mclog::tagInfo(TAG, "Pre-TLS SRAM: free={} KB, max_dma={} KB",
                   heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024,
                   heap_caps_get_largest_free_block(MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL) / 1024);
    ensure_live_connected();
    play_chime_and_settle();

    // Open directly into LISTENING (no initial Standby!)
    bool app_was_paused = false;
    set_state(VoiceState::Listening);

    while (_net_running.load() && !_closing.load()) {
        tick_skills();
        _bridge.tick(GetHAL().millis());

        if (_bridge.hasPendingPlay()) {
            play_bridge_wav_turn();
            continue;
        }
        if (_bridge.consumeJustAttached()) {
            if (static_cast<VoiceState>(_state.load()) == VoiceState::Sleep) {
                wake_from_sleep();
            }
            set_hint("Antigravity connected!");
            disconnect_live();
            if (ensure_live_connected()) {
                play_chime_and_settle();
                if (send_text_turn("Antigravity coding agent just connected. Announce briefly in 1 very short "
                                   "friendly sentence in the user's language that Antigravity is connected and ready.")) {
                    run_thinking_and_speaking();
                }
            }
            app_was_paused = false;
            set_state(VoiceState::Listening);
            continue;
        }
        if (_bridge.consumeEndRequested()) {
            _bridge.detach();
            _bridge.consumeJustDetached();
            _bridge.consumeNeedReconnect();
            set_hint("Antigravity suspended");
            app_was_paused = false;
            if (active_skill_status().needs_exclusive_speaker) {
                enter_app_running();
            } else {
                enter_sleep_mode();
            }
            continue;
        }
        if (_bridge.consumeJustDetached()) {
            _bridge.detach();
            set_hint("Antigravity disconnected");
            disconnect_live();
            set_state(VoiceState::Listening);
            continue;
        }
        if (_bridge.consumeNeedReconnect()) {
            disconnect_live();
            ensure_live_connected();
        }
        if (_bridge.consumeWantArmListen()) {
            if (static_cast<VoiceState>(_state.load()) == VoiceState::Sleep) {
                wake_from_sleep();
            }
            set_state(VoiceState::Listening);
        }

        const VoiceState cur = static_cast<VoiceState>(_state.load());

        if (cur == VoiceState::Listening) {
            ListenResult res = run_listening_phase(app_was_paused);
            if (res == ListenResult::Aborted) break;
            if (res == ListenResult::BridgeEvent) continue;
            if (res == ListenResult::TimeoutResumeApp || res == ListenResult::UrgentAudio) {
                app_was_paused = false;
                enter_app_running();
                continue;
            }
            if (res == ListenResult::TimeoutNoApp) {
                app_was_paused = false;
                enter_sleep_mode();
                continue;
            }

            bool barged_in = run_thinking_and_speaking();
            if (barged_in) {
                set_state(VoiceState::Listening);
                continue;
            }
            sync_after_turn(app_was_paused);
            continue;
        }

        if (cur == VoiceState::AppRunning) {
            sync_skill_speaker_ownership();
            if (_touch_trigger.exchange(false)) {
                const int owner = exclusive_skill_index();
                if (owner >= 0 && _skills[owner]->onPhysicalDismiss()) {
                    // Urgent skill (e.g. Alarm/Timer) dismissed cleanly by 1 tap -> run SYNC
                    sync_after_turn(app_was_paused);
                    continue;
                }
                pause_skills_for_voice(true);
                play_chime_and_settle();
                app_was_paused = true;
                set_state(VoiceState::Listening);
                continue;
            }
            if (exclusive_skill_index() < 0) {
                app_was_paused = false;
                set_state(VoiceState::Listening);
                continue;
            }
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(25)));
            continue;
        }

        if (cur == VoiceState::Sleep) {
            if (exclusive_skill_index() >= 0) {
                // Alarm/Timer started ringing while asleep -> take over speaker immediately
                app_was_paused = false;
                enter_app_running();
                continue;
            }
            if (_touch_trigger.exchange(false)) {
                wake_from_sleep();
                app_was_paused = false;
                set_state(VoiceState::Listening);
                continue;
            }
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(25)));
            continue;
        }

        // Error or transient state -> tap recovers into Listening
        if (_touch_trigger.exchange(false)) {
            app_was_paused = false;
            set_state(VoiceState::Listening);
            continue;
        }
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(40)));
    }

    disconnect_live();
    _net_exited = true;
}

/* -------------------------------------------------------------------------- */
/*                          Robot Motion & RGB LEDs                           */
/* -------------------------------------------------------------------------- */

void AppVoice::set_state(VoiceState st)
{
    int prev = _state.exchange(static_cast<int>(st));
    if (prev != static_cast<int>(st)) {
        mclog::tagInfo(TAG, "State {} -> {}", prev, static_cast<int>(st));
    }
}

void AppVoice::set_hint(const std::string& msg)
{
    std::lock_guard<std::mutex> lk(_ui_mtx);
    _hint_text = msg;
}

void AppVoice::move_home(int speed)
{
    GetStackChan().motion().moveWithSpeed(0, 0, speed);
}

void AppVoice::update_robot_feedback(uint32_t now)
{
    if ((now - _last_rgb_ms) < 150) return;
    _last_rgb_ms = now;

    auto set_rgb = [&](uint8_t r, uint8_t g, uint8_t b) {
        if (_user_led_override.load()) {
            r = _user_led_r.load();
            g = _user_led_g.load();
            b = _user_led_b.load();
        }
        if (static_cast<int>(r) == _last_rgb_r && static_cast<int>(g) == _last_rgb_g &&
            static_cast<int>(b) == _last_rgb_b) {
            return;
        }
        _last_rgb_r = r;
        _last_rgb_g = g;
        _last_rgb_b = b;
        GetHAL().showRgbColor(r, g, b);
    };

    VoiceState st = static_cast<VoiceState>(_state.load());
    if (st == VoiceState::Listening) {
        set_rgb(0, 180, 220);
        if (_was_dancing || _speak_moving) {
            move_home(500);
            _was_dancing  = false;
            _speak_moving = false;
        }
        return;
    }
    if (st == VoiceState::Thinking) {
        set_rgb(200, 130, 0);
        return;
    }
    if (st == VoiceState::Speaking) {
        int b = std::clamp(_tts_rms.load() / 25, 40, 200);
        set_rgb(20, 90, static_cast<uint8_t>(b));
        if (_speak_move.load()) {
            if (!_speak_moving) {
                _speak_moving    = true;
                _speak_move_step = 0;
                _speak_move_next = now;
            }
            if (static_cast<int32_t>(now - _speak_move_next) >= 0) {
                if (_tts_rms.load() > 260) {
                    static constexpr int dx_pat[4] = {-80, 0, 80, 0};
                    static constexpr int dy_pat[4] = {40, -20, 40, 10};
                    GetStackChan().motion().moveWithSpeed(dx_pat[_speak_move_step & 3],
                                                          dy_pat[_speak_move_step & 3], 360);
                    ++_speak_move_step;
                    _speak_move_next = now + 420;
                } else {
                    _speak_move_next = now + 140;
                }
            }
        } else if (_speak_moving) {
            move_home(380);
            _speak_moving = false;
        }
        return;
    }

    auto sk = active_skill_status();
    if (st == VoiceState::AppRunning && sk.has_audio_energy) {
        if (sk.leds_enabled) {
            uint8_t br = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(sk.audio_level * 180.0f) + 25, 25, 200));
            if (sk.urgent) {
                set_rgb(br, br / 2, 0);
            } else if (sk.accent_color != 0) {
                set_rgb(0, br, br);
            } else {
                set_rgb(br / 2, 20, br);
            }
        } else {
            set_rgb(0, 0, 0);
        }

        if (_dance_enabled.load()) {
            if ((now - _last_dance_ms) >= 580) {
                _last_dance_ms = now;
                _sway_side     = -_sway_side;
                GetStackChan().motion().moveWithSpeed(_sway_side * 70, (_sway_side > 0) ? 45 : -25, 450);
                _was_dancing = true;
            }
        } else if (_was_dancing) {
            move_home(500);
            _was_dancing = false;
        }
        return;
    }

    set_rgb(0, 0, 0);
    if (_was_dancing) {
        move_home(500);
        _was_dancing = false;
    }
}

/* -------------------------------------------------------------------------- */
/*                                 LVGL UI                                    */
/* -------------------------------------------------------------------------- */

void AppVoice::build_ui()
{
    const int top_y   = view::get_status_bar_top_offset();
    const int stage_y = top_y + 4;
    const int bar_y   = 198;
    const int bar_h   = 36;
    const int stage_h = (bar_y - 6) - stage_y;

    _root_screen = lv_obj_create(nullptr);
    style_box(_root_screen, COL_BG, 0);
    lv_screen_load(_root_screen);

    _main_cont = lv_obj_create(_root_screen);
    lv_obj_set_pos(_main_cont, 0, 0);
    lv_obj_set_size(_main_cont, W, H);
    style_box(_main_cont, COL_BG, 0);

    // Full-screen Avatar Stage (tap interrupts SPEAKING, pauses MUSIC, or wakes SLEEP)
    _stage = lv_button_create(_main_cont);
    lv_obj_set_pos(_stage, 8, stage_y);
    lv_obj_set_size(_stage, 304, stage_h);
    style_box(_stage, COL_CARD, 16);
    lv_obj_set_style_border_width(_stage, 2, 0);
    lv_obj_set_style_border_color(_stage, lv_color_hex(COL_TEAL_DK), 0);
    lv_obj_set_style_clip_corner(_stage, true, 0);
    lv_obj_add_event_cb(
        _stage,
        [](lv_event_t* e) { static_cast<AppVoice*>(lv_event_get_user_data(e))->on_user_touch("screen"); },
        LV_EVENT_CLICKED, this);

    _avatar_img = lv_image_create(_stage);
    lv_obj_center(_avatar_img);
    lv_obj_remove_flag(_avatar_img, LV_OBJ_FLAG_CLICKABLE);
    if (_img_avatar_calm.data != nullptr) {
        lv_image_set_src(_avatar_img, &_img_avatar_calm);
        int target_h = stage_h - 14;
        if (_img_avatar_calm.header.h > 0 && target_h > 0) {
            uint32_t scale = static_cast<uint32_t>((target_h * 256) / _img_avatar_calm.header.h);
            lv_image_set_scale(_avatar_img, std::clamp<uint32_t>(scale, 128, 320));
        }
    }

    const int cy = stage_h / 2;
    _face_eye_l  = lv_obj_create(_stage);
    lv_obj_set_size(_face_eye_l, 22, 22);
    lv_obj_set_pos(_face_eye_l, 96, cy - 22);
    style_box(_face_eye_l, COL_WHITE, 11);
    lv_obj_remove_flag(_face_eye_l, LV_OBJ_FLAG_CLICKABLE);

    _face_eye_r = lv_obj_create(_stage);
    lv_obj_set_size(_face_eye_r, 22, 22);
    lv_obj_set_pos(_face_eye_r, 186, cy - 22);
    style_box(_face_eye_r, COL_WHITE, 11);
    lv_obj_remove_flag(_face_eye_r, LV_OBJ_FLAG_CLICKABLE);

    _face_mouth = lv_obj_create(_stage);
    lv_obj_set_size(_face_mouth, 46, 10);
    lv_obj_set_pos(_face_mouth, 129, cy + 20);
    style_box(_face_mouth, COL_WHITE, 5);
    lv_obj_remove_flag(_face_mouth, LV_OBJ_FLAG_CLICKABLE);

    // Dynamic Dual-Avatar Stage (hidden in normal VOICE mode; shown automatically when Antigravity attaches)
    _dual_wrap = lv_obj_create(_stage);
    lv_obj_set_pos(_dual_wrap, 0, 0);
    lv_obj_set_size(_dual_wrap, 300, stage_h);
    style_box(_dual_wrap, COL_BG, 14);
    lv_obj_set_style_bg_opa(_dual_wrap, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(_dual_wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_dual_wrap, LV_OBJ_FLAG_HIDDEN);

    static constexpr const char* kDualLabels[2] = {"STACKCHAN", "ANTIGRAVITY"};
    const int card_w                            = 142;
    const int card_h                            = std::max<int>(92, stage_h - 14);
    for (int i = 0; i < 2; ++i) {
        _dual_card[i] = lv_obj_create(_dual_wrap);
        lv_obj_set_pos(_dual_card[i], i == 0 ? 5 : 153, 7);
        lv_obj_set_size(_dual_card[i], card_w, card_h);
        style_box(_dual_card[i], COL_CARD, 12);
        lv_obj_set_style_border_width(_dual_card[i], 2, 0);
        lv_obj_set_style_border_color(_dual_card[i], lv_color_hex(i == 0 ? COL_TEAL_DK : 0x334155), 0);
        lv_obj_remove_flag(_dual_card[i], LV_OBJ_FLAG_CLICKABLE);

        _dual_dot[i] = lv_obj_create(_dual_card[i]);
        lv_obj_set_size(_dual_dot[i], 7, 7);
        lv_obj_set_pos(_dual_dot[i], 7, 7);
        style_box(_dual_dot[i], i == 0 ? COL_TEAL : 0x60A5FA, LV_RADIUS_CIRCLE);
        lv_obj_remove_flag(_dual_dot[i], LV_OBJ_FLAG_CLICKABLE);

        _dual_lbl[i] = lv_label_create(_dual_card[i]);
        lv_obj_set_pos(_dual_lbl[i], 18, 4);
        lv_obj_set_style_text_font(_dual_lbl[i], &lv_font_montserrat_12, 0);
        lv_obj_set_style_text_color(_dual_lbl[i], lv_color_hex(COL_TEXT), 0);
        lv_label_set_text(_dual_lbl[i], kDualLabels[i]);
        lv_obj_remove_flag(_dual_lbl[i], LV_OBJ_FLAG_CLICKABLE);

        _dual_img[i] = lv_image_create(_dual_card[i]);
        if (_img_avatar_calm.data != nullptr) {
            lv_image_set_src(_dual_img[i], &_img_avatar_calm);
            const int th     = std::max<int>(56, card_h - 22);
            const uint16_t s = (_img_avatar_calm.header.h > 0)
                                   ? static_cast<uint16_t>((th * 256) / _img_avatar_calm.header.h)
                                   : 120;
            lv_image_set_scale(_dual_img[i], s);
        }
        lv_obj_align(_dual_img[i], LV_ALIGN_CENTER, 0, 8);
        lv_obj_remove_flag(_dual_img[i], LV_OBJ_FLAG_CLICKABLE);

        _dual_face[i] = lv_obj_create(_dual_card[i]);
        lv_obj_set_size(_dual_face[i], 112, std::max<int>(52, card_h - 26));
        lv_obj_align(_dual_face[i], LV_ALIGN_CENTER, 0, 8);
        style_box(_dual_face[i], COL_BG, 10);
        lv_obj_remove_flag(_dual_face[i], LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* el = lv_obj_create(_dual_face[i]);
        lv_obj_set_size(el, 14, 14);
        lv_obj_align(el, LV_ALIGN_CENTER, -22, -6);
        style_box(el, COL_WHITE, LV_RADIUS_CIRCLE);
        lv_obj_remove_flag(el, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t* er = lv_obj_create(_dual_face[i]);
        lv_obj_set_size(er, 14, 14);
        lv_obj_align(er, LV_ALIGN_CENTER, 22, -6);
        style_box(er, COL_WHITE, LV_RADIUS_CIRCLE);
        lv_obj_remove_flag(er, LV_OBJ_FLAG_CLICKABLE);

        _dual_mouth[i] = lv_obj_create(_dual_face[i]);
        lv_obj_set_size(_dual_mouth[i], 30, 7);
        lv_obj_align(_dual_mouth[i], LV_ALIGN_CENTER, 0, 14);
        style_box(_dual_mouth[i], COL_WHITE, 4);
        lv_obj_remove_flag(_dual_mouth[i], LV_OBJ_FLAG_CLICKABLE);
    }

    _badge_box = lv_obj_create(_stage);
    lv_obj_set_pos(_badge_box, 206, 8);
    lv_obj_set_size(_badge_box, 90, 22);
    style_box(_badge_box, COL_TEAL_DK, 11);
    lv_obj_remove_flag(_badge_box, LV_OBJ_FLAG_CLICKABLE);

    _lbl_badge = lv_label_create(_badge_box);
    lv_obj_center(_lbl_badge);
    lv_obj_set_style_text_font(_lbl_badge, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_badge, lv_color_hex(COL_WHITE), 0);

    _halo_bar = lv_obj_create(_stage);
    lv_obj_set_size(_halo_bar, 180, 5);
    lv_obj_set_pos(_halo_bar, 62, stage_h - 10);
    style_box(_halo_bar, COL_TEAL, 3);
    lv_obj_remove_flag(_halo_bar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(_halo_bar, LV_OBJ_FLAG_HIDDEN);

    _ctx_pill = lv_obj_create(_main_cont);
    lv_obj_set_pos(_ctx_pill, 8, bar_y);
    lv_obj_set_size(_ctx_pill, 248, bar_h);
    style_box(_ctx_pill, COL_CARD, 12);

    _lbl_ctx = lv_label_create(_ctx_pill);
    lv_obj_align(_lbl_ctx, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_set_width(_lbl_ctx, 224);
    lv_label_set_long_mode(_lbl_ctx, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(_lbl_ctx, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_ctx, lv_color_hex(COL_TEXT), 0);

    _btn_set = make_btn(_main_cont, 262, bar_y, 50, bar_h, LV_SYMBOL_SETTINGS, COL_CARD_HI, COL_TEXT,
                        &lv_font_montserrat_16);
    lv_obj_add_event_cb(
        _btn_set,
        [](lv_event_t* e) {
            auto* self         = static_cast<AppVoice*>(lv_event_get_user_data(e));
            self->_in_settings = true;
            self->refresh_settings_ui();
        },
        LV_EVENT_CLICKED, this);

    apply_stage_layout(stackchan::avatar::getAvatarStyle() == stackchan::avatar::AvatarStyle::FullFace);

    // Settings Sub-View (fits 320x240 cleanly below status bar)
    _set_cont = lv_obj_create(_root_screen);
    lv_obj_set_pos(_set_cont, 0, 0);
    lv_obj_set_size(_set_cont, W, H);
    style_box(_set_cont, COL_BG, 0);
    lv_obj_add_flag(_set_cont, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* btn_back = make_btn(_set_cont, 8, top_y + 4, 156, 26, "< VOICE SETTINGS", COL_BG, COL_TEAL,
                                  &lv_font_montserrat_14);
    lv_obj_add_event_cb(
        btn_back,
        [](lv_event_t* e) {
            auto* self         = static_cast<AppVoice*>(lv_event_get_user_data(e));
            self->_in_settings = false;
            self->refresh_settings_ui();
        },
        LV_EVENT_CLICKED, this);

    lv_obj_t* card_wk = lv_obj_create(_set_cont);
    lv_obj_set_pos(card_wk, 8, top_y + 34);
    lv_obj_set_size(card_wk, 304, 48);
    style_box(card_wk, COL_CARD, 10);

    _lbl_set_backend = lv_label_create(card_wk);
    lv_obj_set_pos(_lbl_set_backend, 12, 5);
    lv_obj_set_style_text_font(_lbl_set_backend, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(_lbl_set_backend, lv_color_hex(COL_DIM), 0);

    _lbl_set_phrase = lv_label_create(card_wk);
    lv_obj_set_pos(_lbl_set_phrase, 12, 23);
    lv_obj_set_style_text_font(_lbl_set_phrase, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(_lbl_set_phrase, lv_color_hex(COL_WHITE), 0);

    lv_obj_t* card_sn = lv_obj_create(_set_cont);
    lv_obj_set_pos(card_sn, 8, top_y + 86);
    lv_obj_set_size(card_sn, 304, 40);
    style_box(card_sn, COL_CARD, 10);

    lv_obj_t* ls = lv_label_create(card_sn);
    lv_obj_align(ls, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_set_style_text_font(ls, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(ls, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(ls, "Wake Sens");

    lv_obj_t* b_min = make_btn(card_sn, 168, 5, 36, 30, "-", COL_CARD_HI);
    lv_obj_add_event_cb(
        b_min,
        [](lv_event_t* e) {
            auto* self             = static_cast<AppVoice*>(lv_event_get_user_data(e));
            self->_sensitivity_pct = std::max(10, self->_sensitivity_pct - 5);
            self->_wake_engine.updatePhrase(self->_wake_phrase, self->_sensitivity_pct);
            self->save_voice_config();
            self->refresh_settings_ui();
        },
        LV_EVENT_CLICKED, this);

    _lbl_set_sens = lv_label_create(card_sn);
    lv_obj_set_pos(_lbl_set_sens, 210, 11);
    lv_obj_set_style_text_font(_lbl_set_sens, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(_lbl_set_sens, lv_color_hex(COL_TEAL), 0);

    lv_obj_t* b_pls = make_btn(card_sn, 258, 5, 36, 30, "+", COL_CARD_HI);
    lv_obj_add_event_cb(
        b_pls,
        [](lv_event_t* e) {
            auto* self             = static_cast<AppVoice*>(lv_event_get_user_data(e));
            self->_sensitivity_pct = std::min(95, self->_sensitivity_pct + 5);
            self->_wake_engine.updatePhrase(self->_wake_phrase, self->_sensitivity_pct);
            self->save_voice_config();
            self->refresh_settings_ui();
        },
        LV_EVENT_CLICKED, this);

    lv_obj_t* card_to = lv_obj_create(_set_cont);
    lv_obj_set_pos(card_to, 8, top_y + 130);
    lv_obj_set_size(card_to, 304, 40);
    style_box(card_to, COL_CARD, 10);

    lv_obj_t* lt = lv_label_create(card_to);
    lv_obj_align(lt, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_set_style_text_font(lt, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(lt, lv_color_hex(COL_TEXT), 0);
    lv_label_set_text(lt, "Sleep Timeout");

    lv_obj_t* btn_to = make_btn(card_to, 194, 5, 100, 30, "120s", COL_CARD_HI, COL_TEAL);
    _lbl_set_timeout = lv_obj_get_child(btn_to, 0);
    lv_obj_add_event_cb(
        btn_to,
        [](lv_event_t* e) {
            auto* self              = static_cast<AppVoice*>(lv_event_get_user_data(e));
            self->_listen_timeout_s = next_timeout_step(self->_listen_timeout_s);
            self->save_voice_config();
            self->refresh_settings_ui();
        },
        LV_EVENT_CLICKED, this);

    _btn_set_dance = make_btn(_set_cont, 8, top_y + 174, 148, 32, "DANCE: ON", COL_TEAL_DK);
    _lbl_set_dance = lv_obj_get_child(_btn_set_dance, 0);
    lv_obj_add_event_cb(
        _btn_set_dance,
        [](lv_event_t* e) {
            auto* self = static_cast<AppVoice*>(lv_event_get_user_data(e));
            self->_dance_enabled.store(!self->_dance_enabled.load());
            self->save_voice_config();
            self->refresh_settings_ui();
        },
        LV_EVENT_CLICKED, this);

    lv_obj_t* btn_reload = make_btn(_set_cont, 164, top_y + 174, 148, 32, "RELOAD CFG", COL_BLUE);
    lv_obj_add_event_cb(
        btn_reload,
        [](lv_event_t* e) {
            auto* self = static_cast<AppVoice*>(lv_event_get_user_data(e));
            self->load_voice_config();
            self->_wake_engine.updatePhrase(self->_wake_phrase, self->_sensitivity_pct);
            self->refresh_settings_ui();
        },
        LV_EVENT_CLICKED, this);
}

void AppVoice::apply_stage_layout(bool full_face)
{
    _full_face_layout = full_face;
    if (!_stage) return;

    const int top_y   = view::get_status_bar_top_offset();
    const int stage_y = top_y + 4;
    const int bar_y   = 198;
    const int bar_h   = 36;
    const int stage_h = (bar_y - 6) - stage_y;

    if (full_face) {
        lv_obj_set_pos(_stage, 0, 0);
        lv_obj_set_size(_stage, W, H);
        lv_obj_set_style_radius(_stage, 0, 0);
        lv_obj_set_style_bg_color(_stage, lv_color_hex(COL_BG), 0);
        _shown_full_idx = -1;
        if (_badge_box) {
            lv_obj_set_pos(_badge_box, W - 96, top_y + 4);
            lv_obj_set_style_bg_opa(_badge_box, 205, 0);
        }
        if (_halo_bar) lv_obj_set_pos(_halo_bar, 70, 197);
        if (_ctx_pill) {
            lv_obj_set_pos(_ctx_pill, 8, 204);
            lv_obj_set_size(_ctx_pill, 248, 30);
            lv_obj_set_style_bg_opa(_ctx_pill, 195, 0);
            lv_obj_set_style_border_width(_ctx_pill, 1, 0);
            lv_obj_set_style_border_color(_ctx_pill, lv_color_hex(0x334155), 0);
        }
        if (_btn_set) {
            lv_obj_set_pos(_btn_set, 262, 204);
            lv_obj_set_size(_btn_set, 50, 30);
            lv_obj_set_style_bg_opa(_btn_set, 195, 0);
        }
        return;
    }

    lv_obj_set_pos(_stage, 8, stage_y);
    lv_obj_set_size(_stage, 304, stage_h);
    lv_obj_set_style_radius(_stage, 16, 0);
    lv_obj_set_style_bg_color(_stage, lv_color_hex(COL_CARD), 0);
    _shown_full_idx = -1;
    if (_avatar_img && _img_avatar_calm.data != nullptr) {
        stackchan::avatar::apply_avatar_fit(_avatar_img, &_img_avatar_calm, 304, stage_h - 14, false, false);
        _avatar_happy = false;
    }
    if (_badge_box) {
        lv_obj_set_pos(_badge_box, 206, 8);
        lv_obj_set_style_bg_opa(_badge_box, LV_OPA_COVER, 0);
    }
    if (_halo_bar) lv_obj_set_pos(_halo_bar, 62, stage_h - 10);
    if (_ctx_pill) {
        lv_obj_set_pos(_ctx_pill, 8, bar_y);
        lv_obj_set_size(_ctx_pill, 248, bar_h);
        lv_obj_set_style_bg_opa(_ctx_pill, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(_ctx_pill, 0, 0);
    }
    if (_btn_set) {
        lv_obj_set_pos(_btn_set, 262, bar_y);
        lv_obj_set_size(_btn_set, 50, bar_h);
        lv_obj_set_style_bg_opa(_btn_set, LV_OPA_COVER, 0);
    }
}

void AppVoice::destroy_ui()
{
    if (_root_screen) {
        lv_obj_delete(_root_screen);
        _root_screen = nullptr;
    }
    _main_cont = _set_cont = _stage = _badge_box = _lbl_badge = nullptr;
    _avatar_img = _face_eye_l = _face_eye_r = _face_mouth = _halo_bar = nullptr;
    _dual_wrap = nullptr;
    for (int i = 0; i < 2; ++i) {
        _dual_card[i] = _dual_dot[i] = _dual_lbl[i] = _dual_img[i] = _dual_face[i] = _dual_mouth[i] = nullptr;
        _dual_happy[i] = false;
    }
    _ctx_pill = _lbl_ctx = _btn_set = nullptr;
    _lbl_set_phrase = _lbl_set_backend = _lbl_set_sens = _lbl_set_timeout = nullptr;
    _btn_set_dance = _lbl_set_dance = nullptr;
}

void AppVoice::refresh_settings_ui()
{
    if (!_root_screen) return;
    if (_main_cont) {
        if (_in_settings) lv_obj_add_flag(_main_cont, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(_main_cont, LV_OBJ_FLAG_HIDDEN);
    }
    if (_set_cont) {
        if (_in_settings) lv_obj_remove_flag(_set_cont, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(_set_cont, LV_OBJ_FLAG_HIDDEN);
    }
    if (_lbl_set_backend) {
        std::string hdr = "WAKE WORD  (" + _wake_engine.statusText() + ")";
        lv_label_set_text(_lbl_set_backend, hdr.c_str());
    }
    if (_lbl_set_phrase) {
        std::string ph = "\"" + _wake_engine.activePhrase() + "\"";
        lv_label_set_text(_lbl_set_phrase, ph.c_str());
    }
    if (_lbl_set_sens) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%d%%", _sensitivity_pct);
        lv_label_set_text(_lbl_set_sens, buf);
    }
    if (_lbl_set_timeout) {
        char buf[16];
        if (_listen_timeout_s >= 60 && (_listen_timeout_s % 60) == 0) {
            std::snprintf(buf, sizeof(buf), "%d min", _listen_timeout_s / 60);
        } else {
            std::snprintf(buf, sizeof(buf), "%ds", _listen_timeout_s);
        }
        lv_label_set_text(_lbl_set_timeout, buf);
    }
    const bool dance_on = _dance_enabled.load();
    if (_btn_set_dance) {
        lv_obj_set_style_bg_color(_btn_set_dance, lv_color_hex(dance_on ? COL_TEAL_DK : COL_CARD_HI), 0);
    }
    if (_lbl_set_dance) {
        lv_label_set_text(_lbl_set_dance, dance_on ? "DANCE: ON" : "DANCE: OFF");
    }
}

void AppVoice::refresh_ui(uint32_t /*now*/)
{
    if (!_root_screen || _in_settings) return;

    const VoiceState st = static_cast<VoiceState>(_state.load());
    const auto sk       = active_skill_status();

    std::string hint, reply;
    {
        std::lock_guard<std::mutex> lk(_ui_mtx);
        hint  = _hint_text;
        reply = _last_reply_text;
    }

    uint32_t border_col = COL_TEAL;
    int border_w        = 2;
    std::string badge   = "LISTENING";
    uint32_t badge_bg   = COL_TEAL_DK;
    uint32_t badge_fg   = COL_WHITE;
    std::string ctx_txt;

    switch (st) {
        case VoiceState::NeedKey:
            border_col = COL_RED;
            badge      = "NO KEY";
            badge_bg   = 0x7F1D1D;
            ctx_txt    = "Open SETUP > Web Setup";
            break;
        case VoiceState::ConnectingWifi:
            border_col = COL_AMBER;
            badge      = "WI-FI";
            badge_bg   = 0x78350F;
            badge_fg   = COL_AMBER;
            ctx_txt    = hint.empty() ? "Connecting Wi-Fi..." : hint;
            break;
        case VoiceState::Listening:
            border_col = COL_TEAL;
            border_w   = 4;
            badge      = "LISTENING";
            badge_bg   = COL_TEAL_DK;
            if (sk.active && !sk.needs_exclusive_speaker && !sk.bar_text.empty()) {
                ctx_txt = std::string(LV_SYMBOL_BELL "  ") + sk.bar_text;
            } else {
                ctx_txt = LV_SYMBOL_VOLUME_MAX "  " + (hint.empty() ? "Speak naturally..." : hint);
            }
            break;
        case VoiceState::Thinking:
            border_col = COL_AMBER;
            border_w   = 3;
            badge      = "THINKING";
            badge_bg   = 0x78350F;
            badge_fg   = COL_AMBER;
            ctx_txt    = LV_SYMBOL_REFRESH "  " + (hint.empty() ? "Thinking..." : hint);
            break;
        case VoiceState::Speaking:
            border_col = COL_BLUE;
            border_w   = 3;
            badge      = "SPEAKING";
            badge_bg   = 0x1E3A8A;
            ctx_txt    = reply.empty() ? (LV_SYMBOL_VOLUME_MAX "  Speaking... (tap to stop)") : reply;
            break;
        case VoiceState::AppRunning: {
            const uint32_t acc = sk.accent_color ? sk.accent_color : COL_GREEN;
            const bool is_usb  = (sk.badge.rfind("USB", 0) == 0);
            const char* sym    = sk.urgent ? LV_SYMBOL_BELL
                                           : (is_usb ? LV_SYMBOL_USB : (sk.accent_color ? LV_SYMBOL_WIFI : LV_SYMBOL_AUDIO));
            border_col         = acc;
            border_w           = sk.urgent ? 4 : 2;
            badge              = sk.badge.empty() ? "ACTIVE" : sk.badge;
            badge_bg           = sk.badge_bg ? sk.badge_bg : 0x14532D;
            badge_fg           = acc;
            ctx_txt            = std::string(sym) + "  " + sk.bar_text;
            break;
        }
        case VoiceState::Sleep: {
            border_col     = COL_CARD_HI;
            border_w       = _full_face_layout ? 0 : 2;
            badge          = "SLEEP";
            badge_bg       = COL_CARD_HI;
            badge_fg       = COL_DIM;
            if (sk.active && !sk.needs_exclusive_speaker && !sk.bar_text.empty()) {
                ctx_txt = std::string(LV_SYMBOL_BELL "  ") + sk.bar_text;
            } else {
                std::string ph = _wake_engine.activePhrase();
                if (ph.empty()) ph = _wake_phrase;
                ctx_txt = std::string(LV_SYMBOL_VOLUME_MAX "  Say \"") + ph + "\" or tap";
            }
            break;
        }
        case VoiceState::Error:
            border_col = COL_RED;
            badge      = "OFFLINE";
            badge_bg   = 0x7F1D1D;
            ctx_txt    = hint.empty() ? "Tap to retry" : hint;
            break;
    }

    if (_stage) {
        lv_obj_set_style_border_color(_stage, lv_color_hex(border_col), 0);
        lv_obj_set_style_border_width(_stage, border_w, 0);
    }
    if (_badge_box) lv_obj_set_style_bg_color(_badge_box, lv_color_hex(badge_bg), 0);
    if (_lbl_badge) {
        lv_label_set_text(_lbl_badge, badge.c_str());
        lv_obj_set_style_text_color(_lbl_badge, lv_color_hex(badge_fg), 0);
    }
    if (_lbl_ctx) lv_label_set_text(_lbl_ctx, ctx_txt.c_str());
    if (_halo_bar) {
        if (st == VoiceState::Listening || st == VoiceState::Speaking) {
            lv_obj_remove_flag(_halo_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(_halo_bar, lv_color_hex(st == VoiceState::Listening ? COL_TEAL : COL_BLUE), 0);
        } else {
            lv_obj_add_flag(_halo_bar, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void AppVoice::refresh_avatar_anim(uint32_t now)
{
    if (!_root_screen || _in_settings) return;

    const auto style = stackchan::avatar::getAvatarStyle();
    if (style == stackchan::avatar::AvatarStyle::FullFace && !_full_imgs_loaded) {
        static constexpr const char* kFullNames[6] = {
            "avatar_calm.bin",   "avatar_thinking.bin", "avatar_happy.bin",
            "avatar_sleepy.bin", "avatar_shy.bin",      "avatar_pouty.bin",
        };
        for (int i = 0; i < 6; ++i) {
            _full_imgs[i] = assets::get_avatar_image(kFullNames[i], true, &_full_is_native[i]);
        }
        _full_imgs_loaded = true;
    }

    const bool dual_mode   = _bridge.isAttached();
    const bool show_full   = (!dual_mode && style == stackchan::avatar::AvatarStyle::FullFace &&
                              _full_imgs[0].data != nullptr);
    const bool show_custom = (!dual_mode && !show_full && style == stackchan::avatar::AvatarStyle::Custom &&
                              _img_avatar_calm.data != nullptr);

    if (show_full != _full_face_layout) {
        apply_stage_layout(show_full);
    }

    auto set_vis = [](lv_obj_t* o, bool show) {
        if (!o) return;
        if (show) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    };
    set_vis(_dual_wrap, dual_mode);
    set_vis(_avatar_img, !dual_mode && (show_full || show_custom));
    set_vis(_face_eye_l, !dual_mode && !show_full && !show_custom);
    set_vis(_face_eye_r, !dual_mode && !show_full && !show_custom);
    set_vis(_face_mouth, !dual_mode && !show_full && !show_custom);

    const VoiceState st = static_cast<VoiceState>(_state.load());
    const auto sk       = active_skill_status();

    if (dual_mode && _dual_wrap) {
        const bool agent_turn = _bridge.isAgentActive() || _bridge.isPlayingWav();
        const bool use_img    = (style != stackchan::avatar::AvatarStyle::Classic && _img_avatar_calm.data != nullptr);
        for (int i = 0; i < 2; ++i) {
            const bool active = (i == 0) ? !agent_turn : agent_turn;
            if (_dual_card[i]) {
                lv_obj_set_style_border_color(
                    _dual_card[i], lv_color_hex(active ? (i == 0 ? COL_TEAL : 0x60A5FA) : 0x24314F), 0);
            }
            if (_dual_dot[i]) {
                lv_obj_set_style_bg_color(_dual_dot[i],
                                          lv_color_hex(active ? (i == 0 ? COL_TEAL : 0x60A5FA) : 0x475569), 0);
            }
            set_vis(_dual_img[i], use_img);
            set_vis(_dual_face[i], !use_img);
            if (use_img && _dual_img[i]) {
                const bool happy = active && (st == VoiceState::Speaking || st == VoiceState::Listening) &&
                                   ((now / 320) % 2 == 0) && (_img_avatar_happy.data != nullptr);
                if (happy != _dual_happy[i]) {
                    _dual_happy[i] = happy;
                    lv_image_set_src(_dual_img[i], happy ? &_img_avatar_happy : &_img_avatar_calm);
                }
            } else if (_dual_mouth[i]) {
                const int mh = (active && st == VoiceState::Speaking)
                                   ? (8 + std::clamp(_tts_rms.load() / 200, 0, 14))
                                   : 7;
                lv_obj_set_height(_dual_mouth[i], mh);
            }
        }
    } else if (show_full && _avatar_img) {
        // 0:calm, 1:thinking, 2:happy, 3:sleepy, 4:shy, 5:pouty
        int idx = 0;
        if (st == VoiceState::Sleep) {
            idx = 3;
        } else if (st == VoiceState::Thinking || st == VoiceState::ConnectingWifi) {
            idx = 1;
        } else if (st == VoiceState::Speaking) {
            idx = (_tts_rms.load() > 450 && ((now / 260) % 2 == 0)) ? 2 : 0;
        } else if (st == VoiceState::Listening) {
            idx = (_capture_rms.load() > 800) ? 2 : 0;
        } else if (st == VoiceState::AppRunning) {
            if (sk.urgent) {
                idx = ((now / 360) % 2 == 0) ? 5 : 2;
            } else if (sk.has_audio_energy) {
                idx = ((now / 320) % 2 == 0) ? 2 : 0;
            }
        } else if (st == VoiceState::Error || st == VoiceState::NeedKey) {
            idx = 4;
        }
        if (_full_imgs[idx].data == nullptr) idx = 0;
        if (idx != _shown_full_idx) {
            _shown_full_idx = idx;
            stackchan::avatar::apply_avatar_fit(_avatar_img, &_full_imgs[idx], W, H, true, _full_is_native[idx]);
        }
    } else if (show_custom && _avatar_img) {
        bool want_happy = (st == VoiceState::Listening || st == VoiceState::Speaking ||
                           (st == VoiceState::AppRunning && sk.has_audio_energy)) &&
                          ((now / 320) % 2 == 0) && (_img_avatar_happy.data != nullptr);
        if (want_happy != _avatar_happy) {
            _avatar_happy = want_happy;
            lv_image_set_src(_avatar_img, want_happy ? &_img_avatar_happy : &_img_avatar_calm);
        }
    } else if (_face_mouth) {
        int mh = 8;
        if (st == VoiceState::Speaking) mh = 10 + std::clamp(_tts_rms.load() / 160, 0, 20);
        else if (st == VoiceState::Listening) mh = 10 + std::clamp(_capture_rms.load() / 140, 0, 14);
        else if (st == VoiceState::AppRunning && sk.has_audio_energy) mh = 10 + static_cast<int>(sk.audio_level * 14.0f);
        lv_obj_set_height(_face_mouth, mh);
    }

    if (_halo_bar && !lv_obj_has_flag(_halo_bar, LV_OBJ_FLAG_HIDDEN)) {
        const int stage_w = show_full ? W : 304;
        float t           = static_cast<float>(now) * 0.008f;
        int w             = 110 + static_cast<int>((std::sin(t) * 0.5f + 0.5f) * 150.0f);
        lv_obj_set_width(_halo_bar, w);
        lv_obj_set_x(_halo_bar, (stage_w - w) / 2);
    }
}
