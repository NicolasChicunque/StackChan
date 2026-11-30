/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "music_engine.h"

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include <apps/app_music_player/minimp3.h>

#include <audio/audio_codec.h>
#include <board.h>
#include <driver/sdspi_host.h>
#include <esp_aac_dec.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_vfs_fat.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/board/config.h>
#include <hal/hal.h>
#include <mooncake_log.h>
#include <sdmmc_cmd.h>
#include <settings.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <sys/stat.h>

namespace {

constexpr const char* TAG        = "MUSIC_ENG";
constexpr const char* TRACK_DIR  = "/sd";
constexpr int MAX_TRACKS         = 1000;
constexpr int MAX_SCAN_DEPTH     = 3;
constexpr const char* NVS_NS     = "music_player";
constexpr size_t PCM_RING_CAP    = 24000 * 2;  // 2.0 s @ 24 kHz in PSRAM (96 KB)
constexpr size_t PCM_PREBUF_MIN  = 6000;       // 250 ms pre-buffer before draining

uint16_t read_u16_le(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t read_u32_le(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0] | (p[1] << 8) | (p[2] << 16) | (p[3] << 24));
}

}  // namespace

MusicEngine& MusicEngine::instance()
{
    static MusicEngine s_inst;
    return s_inst;
}

MusicEngine::~MusicEngine()
{
    stop();
}

/* -------------------------------------------------------------------------- */
/*                                 PcmRing                                    */
/* -------------------------------------------------------------------------- */

bool MusicEngine::PcmRing::allocate(size_t samples)
{
    release();
    buf = static_cast<int16_t*>(heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!buf) {
        buf = static_cast<int16_t*>(heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_8BIT));
    }
    if (!buf) return false;
    capacity = samples;
    head = tail = count = 0;
    return true;
}

void MusicEngine::PcmRing::release()
{
    std::lock_guard<std::mutex> lk(mtx);
    if (buf) {
        heap_caps_free(buf);
        buf = nullptr;
    }
    capacity = head = tail = count = 0;
}

void MusicEngine::PcmRing::clear()
{
    std::lock_guard<std::mutex> lk(mtx);
    head = tail = count = 0;
}

size_t MusicEngine::PcmRing::push(const int16_t* data, size_t samples)
{
    std::lock_guard<std::mutex> lk(mtx);
    if (!buf || capacity == 0 || !data || samples == 0) return 0;
    size_t space = capacity - count;
    size_t n     = std::min(samples, space);
    for (size_t i = 0; i < n; ++i) {
        buf[head] = data[i];
        head      = (head + 1) % capacity;
    }
    count += n;
    return n;
}

size_t MusicEngine::PcmRing::pop(int16_t* out, size_t max_samples)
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

size_t MusicEngine::PcmRing::available() const
{
    std::lock_guard<std::mutex> lk(mtx);
    return count;
}

size_t MusicEngine::PcmRing::freeSpace() const
{
    std::lock_guard<std::mutex> lk(mtx);
    return capacity - count;
}

/* -------------------------------------------------------------------------- */
/*                                 Lifecycle                                  */
/* -------------------------------------------------------------------------- */

void MusicEngine::start()
{
    if (_task_running.load()) {
        return;
    }

    load_prefs();
    mount_sd();
    scan_tracks();
    _pcm_ring.allocate(PCM_RING_CAP);

    // Defer MusicWifiService (saves ~8 KB internal SRAM until Radio is actually requested)
    _started      = false;
    _playing      = false;
    _ducked       = false;
    _prebuffering = false;
    _cmd_reload   = false;
    _cmd_close    = false;
    _peak         = 0;
    _task_running = true;
    _task_exited  = false;

    // Low-priority decoder task on Core 0 (fills 2-second PSRAM ring; never touches I2S directly!)
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(audio_task_entry, "music_dec", 32768, this, 2, nullptr, 0,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        mclog::tagWarn(TAG, "PSRAM music_dec task failed, falling back to internal RAM (20KB)");
        ok = xTaskCreatePinnedToCore(audio_task_entry, "music_dec", 20480, this, 2, nullptr, 0);
    }
    if (ok != pdPASS) {
        mclog::tagError(TAG, "Failed to create music_eng task");
        _task_running = false;
        _task_exited  = true;
    }
}

void MusicEngine::stop()
{
    if (_task_running.load()) {
        _playing      = false;
        _ducked       = false;
        _cmd_close    = true;
        _task_running = false;
        for (int i = 0; i < 120 && !_task_exited.load(); ++i) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
        }
    }

    if (_wifi_svc) {
        _wifi_svc->stop_radio();
        _wifi_svc->shutdown();
        _wifi_svc.reset();
    }

    save_prefs();
    _pcm_ring.release();
    unmount_sd();
}

/* -------------------------------------------------------------------------- */
/*                               SD & Prefs                                   */
/* -------------------------------------------------------------------------- */

bool MusicEngine::mount_sd()
{
    struct stat st = {};
    if (stat(TRACK_DIR, &st) == 0) {
        _sd_mounted = true;
        _sd_owned   = false;
        return true;
    }

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed           = false;
    mount_config.max_files                        = 2;
    mount_config.allocation_unit_size             = 16 * 1024;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot         = SPI3_HOST;
    host.max_freq_khz = 20000;

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs               = GPIO_NUM_4;
    slot_config.host_id               = SPI3_HOST;

    sdmmc_card_t* card = nullptr;
    esp_err_t ret      = esp_vfs_fat_sdspi_mount(TRACK_DIR, &host, &slot_config, &mount_config, &card);
    if (ret != ESP_OK) {
        mclog::tagWarn(TAG, "SD mount failed: {}", esp_err_to_name(ret));
        _sd_mounted = false;
        _sd_owned   = false;
        return false;
    }

    _sd_card_handle = card;
    _sd_mounted     = true;
    _sd_owned       = true;
    mclog::tagInfo(TAG, "SD mounted at /sd");
    return true;
}

void MusicEngine::unmount_sd()
{
    if (_sd_owned && _sd_card_handle != nullptr) {
        esp_vfs_fat_sdcard_unmount(TRACK_DIR, static_cast<sdmmc_card_t*>(_sd_card_handle));
        _sd_card_handle = nullptr;
        _sd_owned       = false;
    }
    _sd_mounted = false;
}

std::string MusicEngine::to_lower(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string MusicEngine::ext_of(const std::string& name)
{
    auto dot = name.find_last_of('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) {
        return "";
    }
    return to_lower(name.substr(dot));
}

std::string MusicEngine::base_title(const std::string& path)
{
    auto slash       = path.find_last_of('/');
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    if (name.size() > 4) {
        std::string ext = ext_of(name);
        if (ext == ".wav" || ext == ".mp3") {
            name = name.substr(0, name.size() - 4);
        }
    }
    for (char& c : name) {
        if (c == '_' || c == '-') {
            c = ' ';
        }
    }
    if (name.size() > 36) {
        name = name.substr(0, 36);
    }
    return name;
}

void MusicEngine::scan_tracks()
{
    std::vector<TrackItem, PsramAlloc<TrackItem>> found;
    if (!_sd_mounted) {
        std::lock_guard<std::mutex> lk(_mtx);
        _tracks.clear();
        return;
    }

    std::vector<std::pair<std::string, int>> stack;
    stack.push_back({TRACK_DIR, 0});

    while (!stack.empty() && static_cast<int>(found.size()) < MAX_TRACKS) {
        auto [dir_path, depth] = stack.back();
        stack.pop_back();

        DIR* dir = opendir(dir_path.c_str());
        if (!dir) {
            continue;
        }
        struct dirent* ent = nullptr;
        while ((ent = readdir(dir)) != nullptr) {
            const char* dname = ent->d_name;
            if (!dname || dname[0] == '\0' || dname[0] == '.') {
                continue;
            }
            std::string name(dname);
            std::string full_path = dir_path + "/" + name;
            std::string ext       = ext_of(name);
            if (ext == ".mp3" || ext == ".wav") {
                if (static_cast<int>(found.size()) < MAX_TRACKS) {
                    TrackItem ti;
                    ti.path.assign(full_path.c_str(), full_path.size());
                    std::string t = base_title(full_path);
                    ti.title.assign(t.c_str(), t.size());
                    ti.is_mp3 = (ext == ".mp3");
                    found.push_back(std::move(ti));
                }
                continue;
            }

            bool is_dir = (ent->d_type == DT_DIR);
            if (ent->d_type == DT_UNKNOWN) {
                struct stat st = {};
                if (stat(full_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                    is_dir = true;
                }
            }
            if (is_dir && depth < MAX_SCAN_DEPTH) {
                // Skip system/model/avatar folders
                std::string low = to_lower(name);
                if (low != "models" && low != "avatars" && low != "apps" && low != "config") {
                    stack.push_back({full_path, depth + 1});
                }
            }
        }
        closedir(dir);
    }

    std::sort(found.begin(), found.end(), [](const TrackItem& a, const TrackItem& b) {
        return a.path < b.path;
    });

    std::lock_guard<std::mutex> lk(_mtx);
    _tracks.swap(found);
    if (_track_idx < 0 || _track_idx >= static_cast<int>(_tracks.size())) {
        _track_idx = 0;
    }
    mclog::tagInfo(TAG, "Indexed {} SD tracks", _tracks.size());
}

void MusicEngine::load_prefs()
{
    Settings s(NVS_NS, false);
    int v      = std::clamp<int>(s.GetInt("volume", 60), 10, 100);
    _volume    = v;
    _track_idx = std::max<int>(0, s.GetInt("last_idx", 0));
    _radio_idx = std::max<int>(0, s.GetInt("radio_idx", 0));
}

void MusicEngine::save_prefs()
{
    Settings s(NVS_NS, true);
    s.SetInt("volume", _volume);
    s.SetInt("last_idx", _track_idx);
    s.SetInt("radio_idx", _radio_idx);
}

/* -------------------------------------------------------------------------- */
/*                              Probing Helpers                               */
/* -------------------------------------------------------------------------- */

MusicEngine::AudioProbe MusicEngine::probe_wav(const std::string& path)
{
    AudioProbe info;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        return info;
    }
    uint8_t head[12];
    if (std::fread(head, 1, 12, f) < 12 || std::memcmp(head, "RIFF", 4) != 0 || std::memcmp(head + 8, "WAVE", 4) != 0) {
        std::fclose(f);
        return info;
    }
    while (true) {
        uint8_t ch[8];
        if (std::fread(ch, 1, 8, f) < 8) {
            break;
        }
        uint32_t size = read_u32_le(ch + 4);
        if (std::memcmp(ch, "fmt ", 4) == 0) {
            uint8_t data[32] = {};
            size_t to_read   = std::min<size_t>(size, sizeof(data));
            if (std::fread(data, 1, to_read, f) >= 16) {
                info.format_tag  = read_u16_le(data + 0);
                info.channels    = read_u16_le(data + 2);
                info.sample_rate = read_u32_le(data + 4);
                info.byte_rate   = read_u32_le(data + 8);
                info.bits        = read_u16_le(data + 14);
            }
            if (size > to_read) {
                std::fseek(f, static_cast<long>(size - to_read), SEEK_CUR);
            }
            if (size % 2 != 0) {
                std::fseek(f, 1, SEEK_CUR);
            }
        } else if (std::memcmp(ch, "data", 4) == 0) {
            info.data_offset = static_cast<uint32_t>(std::ftell(f));
            info.data_size   = size;
            break;
        } else {
            std::fseek(f, static_cast<long>(size + (size % 2)), SEEK_CUR);
        }
    }
    std::fclose(f);

    if (info.byte_rate > 0 && info.data_size > 0 && info.format_tag == 1 && info.channels >= 1) {
        info.duration_ms = static_cast<uint32_t>((static_cast<uint64_t>(info.data_size) * 1000ULL) / info.byte_rate);
        info.valid       = true;
    }
    return info;
}

MusicEngine::AudioProbe MusicEngine::probe_mp3(const std::string& path)
{
    AudioProbe info;
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0) {
        return info;
    }
    uint32_t file_size = static_cast<uint32_t>(st.st_size);
    FILE* f            = std::fopen(path.c_str(), "rb");
    if (!f) {
        return info;
    }
    uint8_t head[10] = {};
    uint32_t start   = 0;
    if (std::fread(head, 1, 10, f) == 10 && std::memcmp(head, "ID3", 3) == 0) {
        uint32_t tag = ((head[6] & 0x7F) << 21) | ((head[7] & 0x7F) << 14) | ((head[8] & 0x7F) << 7) | (head[9] & 0x7F);
        start        = 10 + tag;
    }
    std::fclose(f);

    info.data_offset = start;
    info.data_size   = (file_size > start) ? (file_size - start) : file_size;
    info.valid       = true;
    return info;
}

/* -------------------------------------------------------------------------- */
/*                               Public Controls                              */
/* -------------------------------------------------------------------------- */

bool MusicEngine::start_track_locked(int idx)
{
    if (_tracks.empty()) {
        return false;
    }
    if (_wifi_svc) {
        _wifi_svc->stop_radio();
    }
    int n       = static_cast<int>(_tracks.size());
    _track_idx  = ((idx % n) + n) % n;
    const auto& tr = _tracks[_track_idx];
    std::string tr_path(tr.path.c_str(), tr.path.size());
    std::string tr_title(tr.title.c_str(), tr.title.size());
    AudioProbe info = tr.is_mp3 ? probe_mp3(tr_path) : probe_wav(tr_path);
    if (!info.valid) {
        return false;
    }

    _radio_mode      = false;
    _active_path     = tr_path;
    _active_is_mp3   = tr.is_mp3;
    _active_is_radio = false;
    _active_probe    = info;
    _now_playing     = tr_title;
    _pcm_ring.clear();
    _prebuffering    = true;
    _cmd_reload      = true;
    _started         = true;
    _playing         = true;
    return true;
}

bool MusicEngine::start_radio_locked(int station_idx)
{
    if (!_wifi_svc) {
        _wifi_svc = std::make_unique<MusicWifiService>();
        MusicWifiService::WebCallbacks empty_cbs;
        _wifi_svc->init(empty_cbs);
        _wifi_svc->load_stations(_sd_mounted);
    }
    auto stations = _wifi_svc->get_stations();
    if (stations.empty()) {
        return false;
    }
    int n            = static_cast<int>(stations.size());
    _radio_idx       = ((station_idx % n) + n) % n;
    _radio_mode      = true;
    _active_path     = stations[_radio_idx].url;
    _active_is_mp3   = true;
    _active_is_radio = true;
    _active_probe    = AudioProbe{};
    _now_playing     = stations[_radio_idx].name;
    _pcm_ring.clear();
    _prebuffering    = true;
    _cmd_reload      = true;
    _started         = true;
    _playing         = true;
    _wifi_svc->start_radio(stations[_radio_idx].url);
    return true;
}

int MusicEngine::pick_random_track_locked() const
{
    const int n = static_cast<int>(_tracks.size());
    if (n <= 1) return 0;
    int idx = static_cast<int>(esp_random() % static_cast<uint32_t>(n));
    if (idx == _track_idx) idx = (idx + 1) % n;
    return idx;
}

std::string MusicEngine::play(const std::string& query)
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_tracks.empty()) {
        if (_wifi_svc && !_wifi_svc->get_stations().empty() && start_radio_locked(_radio_idx)) {
            return "No SD tracks found, playing radio: " + _now_playing;
        }
        return "No music tracks found on microSD card";
    }

    if (!query.empty()) {
        // Multi-word token match (every word in query must appear in title or path)
        std::vector<std::string> tokens;
        std::string cur;
        for (char ch : to_lower(query)) {
            if (std::isalnum(static_cast<unsigned char>(ch))) {
                cur.push_back(ch);
            } else if (!cur.empty()) {
                tokens.push_back(std::move(cur));
                cur.clear();
            }
        }
        if (!cur.empty()) tokens.push_back(std::move(cur));

        std::vector<int> matches;
        for (int i = 0; i < static_cast<int>(_tracks.size()); ++i) {
            std::string hay = to_lower(std::string(_tracks[i].title.c_str(), _tracks[i].title.size()) + " " +
                                       std::string(_tracks[i].path.c_str(), _tracks[i].path.size()));
            bool ok = !tokens.empty();
            for (const auto& tok : tokens) {
                if (hay.find(tok) == std::string::npos) {
                    ok = false;
                    break;
                }
            }
            if (ok) matches.push_back(i);
        }

        if (matches.empty()) return "No track matching '" + query + "' found on SD card";

        int chosen = matches[0];
        if (matches.size() > 1) {
            chosen = matches[esp_random() % matches.size()];
            if (chosen == _track_idx) chosen = matches[(0 + 1) % matches.size()];
        }
        return start_track_locked(chosen) ? ("Playing track: " + _now_playing) : "Unable to play matching track";
    }

    if (_started.load() && !_radio_mode.load() && !_playing.load()) {
        _playing = true;
        return "Resumed track: " + _now_playing;
    }

    int idx = _shuffle.load() ? pick_random_track_locked() : _track_idx;
    return start_track_locked(idx) ? ("Playing track: " + _now_playing) : "Unable to play SD track";
}

std::string MusicEngine::playRandom()
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_tracks.empty()) return "No music tracks found on microSD card";
    int idx = pick_random_track_locked();
    return start_track_locked(idx) ? ("Playing random track: " + _now_playing) : "Unable to play random track";
}

std::string MusicEngine::playRadio(const std::string& station_query)
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (!_wifi_svc) {
        _wifi_svc = std::make_unique<MusicWifiService>();
        MusicWifiService::WebCallbacks empty_cbs;
        _wifi_svc->init(empty_cbs);
        _wifi_svc->load_stations(_sd_mounted);
    }
    auto stations = _wifi_svc->get_stations();
    if (stations.empty()) {
        return "No radio stations configured";
    }

    int target = _radio_idx;
    if (!station_query.empty()) {
        // Check 1-based numeric index first
        char* endp = nullptr;
        long num   = std::strtol(station_query.c_str(), &endp, 10);
        if (endp && *endp == '\0' && num >= 1 && num <= static_cast<long>(stations.size())) {
            target = static_cast<int>(num - 1);
        } else {
            std::string q = to_lower(station_query);
            for (int i = 0; i < static_cast<int>(stations.size()); ++i) {
                if (to_lower(stations[i].name).find(q) != std::string::npos) {
                    target = i;
                    break;
                }
            }
        }
    }

    if (start_radio_locked(target)) {
        return "Tuning radio station: " + _now_playing;
    }
    return "Failed to start radio";
}

std::string MusicEngine::pause()
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (!_playing.load()) {
        return "Music is already paused";
    }
    _playing = false;
    if (_radio_mode.load() && _wifi_svc) {
        _wifi_svc->stop_radio();
    }
    _peak = 0;
    return "Music paused";
}

std::string MusicEngine::resume()
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_playing.load()) {
        return "Music is already playing: " + _now_playing;
    }
    if (_radio_mode.load()) {
        if (start_radio_locked(_radio_idx)) {
            return "Resumed radio: " + _now_playing;
        }
    }
    if (_started.load() && !_tracks.empty()) {
        _playing = true;
        return "Resumed track: " + _now_playing;
    }
    if (!_tracks.empty() && start_track_locked(_track_idx)) {
        return "Playing track: " + _now_playing;
    }
    return "Nothing to resume";
}

std::string MusicEngine::stopPlayback()
{
    std::lock_guard<std::mutex> lk(_mtx);
    _playing   = false;
    _started   = false;
    _cmd_close = true;
    _pcm_ring.clear();
    _peak      = 0;
    if (_wifi_svc) {
        _wifi_svc->stop_radio();
    }
    _now_playing.clear();
    return "Music stopped";
}

std::string MusicEngine::nextTrack()
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_radio_mode.load()) {
        return start_radio_locked(_radio_idx + 1) ? ("Switched to radio: " + _now_playing)
                                                  : "No radio stations available";
    }
    if (_tracks.empty()) return "No tracks on microSD";
    int idx = _shuffle.load() ? pick_random_track_locked() : (_track_idx + 1);
    return start_track_locked(idx) ? ("Playing next track: " + _now_playing) : "Could not advance track";
}

std::string MusicEngine::prevTrack()
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_radio_mode.load()) {
        return start_radio_locked(_radio_idx - 1) ? ("Switched to radio: " + _now_playing)
                                                  : "No radio stations available";
    }
    if (_tracks.empty()) return "No tracks on microSD";
    return start_track_locked(_track_idx - 1) ? ("Playing previous track: " + _now_playing)
                                              : "Could not go to previous track";
}

std::string MusicEngine::restartTrack()
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_radio_mode.load()) {
        return start_radio_locked(_radio_idx) ? ("Reconnecting radio: " + _now_playing) : "Failed to restart radio";
    }
    if (_tracks.empty()) return "No tracks on microSD";
    return start_track_locked(_track_idx) ? ("Restarted track: " + _now_playing) : "Could not restart track";
}

std::string MusicEngine::setShuffle(bool enabled)
{
    _shuffle.store(enabled);
    return enabled ? "Shuffle mode enabled" : "Shuffle mode disabled";
}

std::string MusicEngine::setRepeat(bool enabled)
{
    _repeat.store(enabled);
    return enabled ? "Repeat track enabled" : "Repeat track disabled";
}

std::string MusicEngine::nowPlayingInfo() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (!_playing.load() && !_started.load()) {
        return "Nothing playing. SD library has " + std::to_string(_tracks.size()) + " tracks.";
    }
    std::string mode = _radio_mode.load()
                           ? "Internet Radio"
                           : ("SD track " + std::to_string(_track_idx + 1) + " of " + std::to_string(_tracks.size()));
    return (_playing.load() ? "Playing: " : "Paused: ") + _now_playing + " (" + mode +
           ", vol " + std::to_string(GetHAL().getSpeakerVolume()) + "%" +
           (_shuffle.load() ? ", shuffle ON" : "") + (_repeat.load() ? ", repeat ON" : "") + ")";
}

std::string MusicEngine::setVolume(int vol)
{
    vol     = std::clamp(vol, 10, 100);
    _volume = vol;
    GetHAL().setSpeakerVolume(static_cast<uint8_t>(vol), false);
    save_prefs();
    return "Volume set to " + std::to_string(vol) + "%";
}

std::string MusicEngine::changeVolume(int delta)
{
    int cur = static_cast<int>(GetHAL().getSpeakerVolume());
    if (cur <= 0) {
        cur = _volume;
    }
    return setVolume(cur + delta);
}

std::string MusicEngine::listStations() const
{
    std::vector<MusicWifiService::RadioStation> stations;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_wifi_svc) {
            stations = _wifi_svc->get_stations();
        } else {
            MusicWifiService tmp;
            tmp.load_stations(_sd_mounted);
            stations = tmp.get_stations();
        }
    }
    if (stations.empty()) return "No radio stations configured";

    std::string out = "Radio stations: ";
    for (size_t i = 0; i < stations.size(); ++i) {
        if (i > 0) out += ", ";
        out += std::to_string(i + 1) + ". " + stations[i].name;
    }
    return out;
}

std::string MusicEngine::listSummary() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    int st_n = _wifi_svc ? _wifi_svc->station_count() : 0;
    return "SD tracks: " + std::to_string(_tracks.size()) + ", Radio stations: " + std::to_string(st_n);
}

void MusicEngine::setDucking(bool ducked)
{
    _ducked.store(ducked);
    if (ducked) {
        _peak = 0;
    }
}

size_t MusicEngine::popPcm24k(int16_t* out, size_t max_samples)
{
    if (!_playing.load() || _ducked.load() || !out || max_samples == 0) {
        return 0;
    }
    if (_prebuffering.load()) {
        if (_pcm_ring.available() < PCM_PREBUF_MIN) {
            return 0;
        }
        _prebuffering.store(false);
    }
    size_t got = _pcm_ring.pop(out, max_samples);
    if (got > 0) {
        int frame_peak = 0;
        for (size_t i = 0; i < got; ++i) {
            int a = std::abs(static_cast<int>(out[i]));
            if (a > frame_peak) frame_peak = a;
        }
        _peak.store(frame_peak);
        if (frame_peak > 150) {
            _last_sound_ms.store(GetHAL().millis());
        }
    } else {
        _prebuffering.store(true);
    }
    return got;
}

size_t MusicEngine::pcmAvailable() const
{
    return _pcm_ring.available();
}

MusicEngine::Snapshot MusicEngine::getSnapshot() const
{
    Snapshot s;
    std::lock_guard<std::mutex> lk(_mtx);
    s.started       = _started.load();
    s.playing       = _playing.load();
    s.ducked        = _ducked.load();
    s.is_radio      = _radio_mode.load();
    s.sd_mounted    = _sd_mounted;
    s.track_count   = static_cast<int>(_tracks.size());
    s.station_count = _wifi_svc ? _wifi_svc->station_count() : 0;
    s.track_index   = _track_idx;
    s.station_index = _radio_idx;
    s.volume        = static_cast<int>(GetHAL().getSpeakerVolume());
    s.peak          = _peak.load();
    s.level         = std::min(1.0f, static_cast<float>(s.peak) / 14000.0f);
    uint32_t now    = GetHAL().millis();
    uint32_t last   = _last_sound_ms.load();
    s.has_sound     = s.playing && !s.ducked && (last != 0) && ((now - last) < 350);
    s.title         = _now_playing;
    return s;
}

/* -------------------------------------------------------------------------- */
/*                              Audio Task Loop                               */
/* -------------------------------------------------------------------------- */

void MusicEngine::audio_task_entry(void* arg)
{
    static_cast<MusicEngine*>(arg)->audio_task_loop();
    vTaskDelete(nullptr);
}

void MusicEngine::audio_task_loop()
{
    FILE* file           = nullptr;
    AudioProbe probe     = {};
    bool is_mp3          = false;
    bool is_radio        = false;
    bool radio_buffering = false;
    int radio_codec      = 0;
    void* aac_dec        = nullptr;
    uint32_t decoded_b   = 0;

    mp3dec_t* mp3d = static_cast<mp3dec_t*>(heap_caps_malloc(sizeof(mp3dec_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!mp3d) {
        mp3d = static_cast<mp3dec_t*>(std::malloc(sizeof(mp3dec_t)));
    }
    if (mp3d) {
        mp3dec_init(mp3d);
    }

    constexpr size_t MP3_BUF_SIZE  = 16384;
    constexpr size_t AAC_PCM_BYTES = 16384;
    uint8_t* mp3_buf = static_cast<uint8_t*>(heap_caps_malloc(MP3_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    int16_t* mp3_pcm = static_cast<int16_t*>(
        heap_caps_malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    int16_t* aac_pcm = static_cast<int16_t*>(heap_caps_malloc(AAC_PCM_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    uint8_t* wav_raw = static_cast<uint8_t*>(heap_caps_malloc(512 * 4, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    int16_t* wav_pcm = static_cast<int16_t*>(heap_caps_malloc(512 * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    size_t mp3_buf_filled = 0;

    std::vector<int16_t> out_24k;
    out_24k.reserve(2048);

    auto close_file = [&]() {
        if (file) {
            std::fclose(file);
            file = nullptr;
        }
        mp3_buf_filled = 0;
        decoded_b      = 0;
    };

    auto resample_and_output = [&](const int16_t* pcm, int frames, int channels, uint32_t src_rate) {
        if (frames <= 0 || src_rate == 0) {
            return;
        }

        const uint32_t dst_rate = AUDIO_OUTPUT_SAMPLE_RATE;
        int out_frames          = static_cast<int>((static_cast<uint64_t>(frames) * dst_rate) / src_rate);
        if (out_frames <= 0) {
            return;
        }
        out_24k.resize(out_frames);

        for (int i = 0; i < out_frames; ++i) {
            uint64_t src_pos_fp = (static_cast<uint64_t>(i) * src_rate << 12) / dst_rate;
            int idx0            = static_cast<int>(src_pos_fp >> 12);
            int frac            = static_cast<int>(src_pos_fp & 0xFFF);
            if (idx0 >= frames) {
                idx0 = frames - 1;
            }
            int idx1   = (idx0 + 1 < frames) ? (idx0 + 1) : idx0;
            int32_t s0 = (channels >= 2)
                             ? (static_cast<int32_t>(pcm[idx0 * channels]) + static_cast<int32_t>(pcm[idx0 * channels + 1])) / 2
                             : pcm[idx0];
            int32_t s1 = (channels >= 2)
                             ? (static_cast<int32_t>(pcm[idx1 * channels]) + static_cast<int32_t>(pcm[idx1 * channels + 1])) / 2
                             : pcm[idx1];
            int32_t interp = s0 + (((s1 - s0) * frac) >> 12);
            out_24k[i]     = static_cast<int16_t>(std::clamp<int32_t>(interp, -32768, 32767));
        }

        // Push into decoupled 2-second PSRAM PCM ring (blocking gently when full)
        size_t offset = 0;
        while (offset < out_24k.size() && _task_running.load() && _playing.load() && !_cmd_reload.load() && !_cmd_close.load()) {
            size_t pushed = _pcm_ring.push(out_24k.data() + offset, out_24k.size() - offset);
            offset += pushed;
            if (offset < out_24k.size()) {
                vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            }
        }
    };

    auto auto_advance_sd = [&]() {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_tracks.empty()) {
            _playing = false;
            return;
        }
        int next_idx = _repeat.load() ? _track_idx : (_shuffle.load() ? pick_random_track_locked() : (_track_idx + 1));
        start_track_locked(next_idx);
    };

    while (_task_running.load()) {
        if (_cmd_close.exchange(false)) {
            close_file();
        }

        if (_cmd_reload.exchange(false)) {
            close_file();
            std::string path;
            {
                std::lock_guard<std::mutex> lk(_mtx);
                path     = _active_path;
                is_mp3   = _active_is_mp3;
                is_radio = _active_is_radio;
                probe    = _active_probe;
            }
            if (is_radio) {
                is_mp3          = true;
                radio_buffering = true;
                radio_codec     = 0;
                if (mp3d) {
                    mp3dec_init(mp3d);
                }
                if (aac_dec) {
                    esp_aac_dec_reset(aac_dec);
                }
            } else if (!path.empty() && probe.valid) {
                file = std::fopen(path.c_str(), "rb");
                if (file) {
                    std::fseek(file, static_cast<long>(probe.data_offset), SEEK_SET);
                    if (mp3d) {
                        mp3dec_init(mp3d);
                    }
                }
            }
        }

        if (!_playing.load() || _ducked.load()) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            continue;
        }

        if (is_radio) {
            if (!_wifi_svc || !mp3d || !mp3_buf || !mp3_pcm) {
                _playing = false;
                continue;
            }
            if (radio_buffering) {
                if (_wifi_svc->radio_buffered_bytes() < 6144 && !_wifi_svc->is_radio_eof()) {
                    vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
                    continue;
                }
                radio_buffering = false;
            }
            if (mp3_buf_filled < 4096) {
                size_t got = _wifi_svc->pop_radio_bytes(mp3_buf + mp3_buf_filled, MP3_BUF_SIZE - mp3_buf_filled);
                mp3_buf_filled += got;
            }
            if (mp3_buf_filled == 0) {
                if (_wifi_svc->is_radio_eof()) {
                    _playing = false;
                    continue;
                }
                radio_buffering = true;
                vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
                continue;
            }
            if (radio_codec == 0) {
                if (_wifi_svc->is_radio_aac()) {
                    radio_codec = 2;
                } else {
                    size_t scan_lim = std::min<size_t>(mp3_buf_filled, 512);
                    for (size_t i = 0; i + 2 <= scan_lim; ++i) {
                        if (mp3_buf[i] == 0xFF && (mp3_buf[i + 1] & 0xF6) == 0xF0) {
                            radio_codec = 2;
                            break;
                        }
                        if (mp3_buf[i] == 0xFF && (mp3_buf[i + 1] & 0xE0) == 0xE0 && (mp3_buf[i + 1] & 0x06) != 0) {
                            radio_codec = 1;
                            break;
                        }
                    }
                    if (radio_codec == 0) {
                        radio_codec = 1;
                    }
                }
            }

            if (radio_codec == 2) {
                if (!aac_dec) {
                    esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
                    aac_cfg.aac_plus_enable   = true;
                    if (esp_aac_dec_open(&aac_cfg, sizeof(aac_cfg), &aac_dec) != ESP_AUDIO_ERR_OK) {
                        _playing = false;
                        continue;
                    }
                }
                if (!aac_pcm) {
                    _playing = false;
                    continue;
                }
                if (mp3_buf_filled >= 2 && !(mp3_buf[0] == 0xFF && (mp3_buf[1] & 0xF6) == 0xF0)) {
                    size_t sync_pos = mp3_buf_filled;
                    for (size_t i = 1; i + 2 <= mp3_buf_filled; ++i) {
                        if (mp3_buf[i] == 0xFF && (mp3_buf[i + 1] & 0xF6) == 0xF0) {
                            sync_pos = i;
                            break;
                        }
                    }
                    if (sync_pos < mp3_buf_filled) {
                        std::memmove(mp3_buf, mp3_buf + sync_pos, mp3_buf_filled - sync_pos);
                        mp3_buf_filled -= sync_pos;
                    } else {
                        mp3_buf_filled = 0;
                        continue;
                    }
                }
                esp_audio_dec_in_raw_t raw      = {};
                raw.buffer                      = mp3_buf;
                raw.len                         = static_cast<uint32_t>(mp3_buf_filled);
                esp_audio_dec_out_frame_t frame = {};
                frame.buffer                    = reinterpret_cast<uint8_t*>(aac_pcm);
                frame.len                       = AAC_PCM_BYTES;
                esp_audio_dec_info_t dec_info   = {};
                esp_audio_err_t ret             = esp_aac_dec_decode(aac_dec, &raw, &frame, &dec_info);
                if (raw.consumed > 0) {
                    size_t consumed = std::min<size_t>(raw.consumed, mp3_buf_filled);
                    if (consumed < mp3_buf_filled) {
                        std::memmove(mp3_buf, mp3_buf + consumed, mp3_buf_filled - consumed);
                        mp3_buf_filled -= consumed;
                    } else {
                        mp3_buf_filled = 0;
                    }
                }
                if (ret == ESP_AUDIO_ERR_OK && frame.decoded_size > 0) {
                    int ch       = (dec_info.channel > 0) ? dec_info.channel : 2;
                    uint32_t sr  = (dec_info.sample_rate > 0) ? dec_info.sample_rate : 44100;
                    int out_frms = static_cast<int>(frame.decoded_size / (ch * sizeof(int16_t)));
                    if (out_frms > 0) {
                        resample_and_output(aac_pcm, out_frms, ch, sr);
                    }
                } else if (raw.consumed == 0) {
                    size_t got = _wifi_svc->pop_radio_bytes(mp3_buf + mp3_buf_filled, MP3_BUF_SIZE - mp3_buf_filled);
                    mp3_buf_filled += got;
                    if (got == 0) {
                        if (mp3_buf_filled >= 2048) {
                            std::memmove(mp3_buf, mp3_buf + 1, --mp3_buf_filled);
                        } else {
                            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
                        }
                    }
                }
                continue;
            }

            mp3dec_frame_info_t fi = {};
            int samples            = mp3dec_decode_frame(mp3d, mp3_buf, static_cast<int>(mp3_buf_filled), mp3_pcm, &fi);
            if (fi.frame_bytes > 0) {
                size_t consumed = static_cast<size_t>(fi.frame_bytes);
                if (consumed < mp3_buf_filled) {
                    std::memmove(mp3_buf, mp3_buf + consumed, mp3_buf_filled - consumed);
                    mp3_buf_filled -= consumed;
                } else {
                    mp3_buf_filled = 0;
                }
            } else {
                if (_wifi_svc->is_radio_eof()) {
                    mp3_buf_filled = 0;
                    _playing       = false;
                    continue;
                }
                if (mp3_buf_filled >= MP3_BUF_SIZE) {
                    mp3_buf_filled = 0;
                } else {
                    size_t got = _wifi_svc->pop_radio_bytes(mp3_buf + mp3_buf_filled, MP3_BUF_SIZE - mp3_buf_filled);
                    mp3_buf_filled += got;
                    if (got == 0) {
                        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
                    }
                }
                continue;
            }
            if (samples > 0 && fi.hz > 0 && fi.channels > 0) {
                resample_and_output(mp3_pcm, samples, fi.channels, static_cast<uint32_t>(fi.hz));
            }
            continue;
        }

        // MicroSD file playback
        if (!file) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
            continue;
        }

        if (!is_mp3) {
            int bps         = std::max<int>(1, probe.bits / 8);
            int frame_bytes = bps * std::max<int>(1, probe.channels);
            if (decoded_b >= probe.data_size) {
                close_file();
                auto_advance_sd();
                continue;
            }
            size_t to_read = std::min<size_t>(512 * frame_bytes, probe.data_size - decoded_b);
            to_read        = std::min<size_t>(to_read, 512 * 4);
            if (!wav_raw || !wav_pcm) {
                close_file();
                _playing = false;
                continue;
            }
            size_t n = std::fread(wav_raw, 1, to_read, file);
            if (n < static_cast<size_t>(frame_bytes)) {
                close_file();
                auto_advance_sd();
                continue;
            }
            decoded_b += static_cast<uint32_t>(n);
            int frames_read = static_cast<int>(n / frame_bytes);
            if (probe.bits == 16) {
                std::memcpy(wav_pcm, wav_raw, frames_read * frame_bytes);
            } else if (probe.bits == 8) {
                int total_samples = frames_read * probe.channels;
                for (int i = 0; i < total_samples; ++i) {
                    wav_pcm[i] = static_cast<int16_t>((static_cast<int>(wav_raw[i]) - 128) << 8);
                }
            } else {
                close_file();
                auto_advance_sd();
                continue;
            }
            resample_and_output(wav_pcm, frames_read, probe.channels, probe.sample_rate);
        } else {
            if (!mp3d || !mp3_buf || !mp3_pcm) {
                close_file();
                _playing = false;
                continue;
            }
            if (mp3_buf_filled < 4096) {
                size_t n = std::fread(mp3_buf + mp3_buf_filled, 1, MP3_BUF_SIZE - mp3_buf_filled, file);
                mp3_buf_filled += n;
            }
            if (mp3_buf_filled == 0) {
                close_file();
                auto_advance_sd();
                continue;
            }
            mp3dec_frame_info_t fi = {};
            int samples            = mp3dec_decode_frame(mp3d, mp3_buf, static_cast<int>(mp3_buf_filled), mp3_pcm, &fi);
            if (fi.frame_bytes > 0) {
                size_t consumed = static_cast<size_t>(fi.frame_bytes);
                if (consumed < mp3_buf_filled) {
                    std::memmove(mp3_buf, mp3_buf + consumed, mp3_buf_filled - consumed);
                    mp3_buf_filled -= consumed;
                } else {
                    mp3_buf_filled = 0;
                }
            } else {
                if (std::feof(file)) {
                    close_file();
                    auto_advance_sd();
                    continue;
                }
                mp3_buf_filled = 0;
                continue;
            }
            if (samples > 0 && fi.hz > 0 && fi.channels > 0) {
                resample_and_output(mp3_pcm, samples, fi.channels, static_cast<uint32_t>(fi.hz));
            }
        }
    }

    close_file();
    if (aac_dec) {
        esp_aac_dec_close(aac_dec);
    }
    if (aac_pcm) heap_caps_free(aac_pcm);
    if (mp3d) heap_caps_free(mp3d);
    if (mp3_buf) heap_caps_free(mp3_buf);
    if (mp3_pcm) heap_caps_free(mp3_pcm);
    if (wav_raw) heap_caps_free(wav_raw);
    if (wav_pcm) heap_caps_free(wav_pcm);
    _task_exited = true;
}
