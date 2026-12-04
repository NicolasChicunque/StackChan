/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "antigravity_bridge.h"

#include <apps/common/camera_capture.h>
#include <hal/hal.h>
#include <mooncake_log.h>
#include <stackchan/stackchan.h>
#include <wifi_manager.h>

#include <esp_crt_bundle.h>
#include <esp_heap_caps.h>
#include <esp_http_client.h>
#include <esp_http_server.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {

constexpr const char* TAG = "VOICE_MCP";

bool read_http_body(httpd_req_t* req, std::string& out, size_t max_len)
{
    out.clear();
    if (req->content_len <= 0) return true;
    if (static_cast<size_t>(req->content_len) > max_len) return false;
    out.resize(static_cast<size_t>(req->content_len));
    size_t got = 0;
    while (got < out.size()) {
        int r = httpd_req_recv(req, out.data() + got, out.size() - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            return false;
        }
        got += static_cast<size_t>(r);
    }
    return true;
}

void send_http_json(httpd_req_t* req, const char* json, const char* status = "200 OK")
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_sendstr(req, json ? json : "{}");
}

int deg_to_yaw(int deg) { return std::clamp(deg, -90, 90) * 10; }
int deg_to_pitch(int deg) { return std::clamp(deg, 0, 90) * 10; }

}  // namespace

AntigravityBridge::~AntigravityBridge()
{
    stopHttp();
}

bool AntigravityBridge::startHttp(StatusCallbacks cbs)
{
    if (_httpd) return true;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        _cbs = std::move(cbs);
    }

    httpd_config_t cfg    = HTTPD_DEFAULT_CONFIG();
    cfg.server_port       = 80;
    cfg.stack_size        = 6144;
    cfg.max_uri_handlers  = 20;
    cfg.max_open_sockets  = 6;
    cfg.lru_purge_enable  = true;
    cfg.recv_wait_timeout = 8;
    cfg.send_wait_timeout = 8;
    cfg.task_priority     = 4;

    httpd_handle_t srv = nullptr;
    if (httpd_start(&srv, &cfg) != ESP_OK) {
        mclog::tagWarn(TAG, "Failed to start Antigravity HTTP bridge on :80");
        return false;
    }

    const httpd_uri_t uris[] = {
        {"/audio/status",    HTTP_GET,  handle_audio_status,    this},
        {"/playback/status", HTTP_GET,  handle_playback_status, this},
        {"/play",            HTTP_POST, handle_play,            this},
        {"/mcp/attach",      HTTP_POST, handle_mcp_attach,      this},
        {"/mcp/detach",      HTTP_POST, handle_mcp_detach,      this},
        {"/mcp/escalation",  HTTP_GET,  handle_mcp_escalation,  this},
        {"/mcp/wait_reply",  HTTP_POST, handle_mcp_wait_reply,  this},
        {"/mcp/reply",       HTTP_GET,  handle_mcp_reply,       this},
        {"/agent_mode",      HTTP_POST, handle_agent_mode,      this},
        {"/listen/resume",   HTTP_POST, handle_listen_resume,   this},
        {"/move",            HTTP_POST, handle_move,            this},
        {"/nod",             HTTP_POST, handle_nod,             this},
        {"/shake",           HTTP_POST, handle_shake,           this},
        {"/home",            HTTP_POST, handle_home,            this},
        {"/face",            HTTP_POST, handle_face,            this},
        {"/snapshot",        HTTP_GET,  handle_snapshot,        this},
    };
    for (const auto& u : uris) {
        httpd_register_uri_handler(srv, &u);
    }

    _httpd = srv;
    mclog::tagInfo(TAG, "Antigravity HTTP bridge ready on :80 (with /snapshot)");
    return true;
}

void AntigravityBridge::stopHttp()
{
    _play_abort.store(true);
    if (_httpd) {
        httpd_stop(static_cast<httpd_handle_t>(_httpd));
        _httpd = nullptr;
    }
}

void AntigravityBridge::detach()
{
    const bool was = _attached.exchange(false);
    _agent_active.store(false);
    _wait_reply_mode.store(false);
    _escalation_ready.store(false);
    _reply_ready.store(false);
    _lease_until_ms.store(0);
    if (was) {
        _just_detached.store(true);
        _need_reconnect.store(true);
    }
}

void AntigravityBridge::tick(uint32_t now_ms)
{
    if (_attached.load()) {
        const uint32_t lease = _lease_until_ms.load();
        if (lease != 0 && static_cast<int32_t>(now_ms - lease) >= 0) {
            mclog::tagInfo(TAG, "MCP heartbeat lease expired; returning to standalone VOICE");
            detach();
        }
    }
}

std::string AntigravityBridge::getSubtitle()
{
    std::lock_guard<std::mutex> lk(_mtx);
    return _active_subtitle;
}

void AntigravityBridge::appendToolsJson(cJSON* fn_array) const
{
    if (!_attached.load() || !fn_array) return;

    // escalate_to_engineer(task)
    cJSON* fn_esc = cJSON_CreateObject();
    cJSON_AddStringToObject(fn_esc, "name", "escalate_to_engineer");
    cJSON_AddStringToObject(
        fn_esc, "description",
        "Hand off a coding, repository, file, git, build, flash, project architecture, or "
        "relay-to-engineer request to the PC lead engineer agent (Antigravity).");
    cJSON* params = cJSON_AddObjectToObject(fn_esc, "parameters");
    cJSON_AddStringToObject(params, "type", "OBJECT");
    cJSON* props  = cJSON_AddObjectToObject(params, "properties");
    cJSON* p_task = cJSON_AddObjectToObject(props, "task");
    cJSON_AddStringToObject(p_task, "type", "STRING");
    cJSON_AddStringToObject(p_task, "description", "Concise English summary of the task for the coding agent.");
    cJSON* req = cJSON_AddArrayToObject(params, "required");
    cJSON_AddItemToArray(req, cJSON_CreateString("task"));
    cJSON_AddItemToArray(fn_array, fn_esc);

    // end_chat()
    cJSON* fn_end = cJSON_CreateObject();
    cJSON_AddStringToObject(fn_end, "name", "end_chat");
    cJSON_AddStringToObject(
        fn_end, "description",
        "Detach or suspend Antigravity MCP mode when the user says goodbye, terminamos, chao, end chat, "
        "or asks to suspend/disconnect Antigravity (e.g. to watch TV or listen to music).");
    cJSON* end_params = cJSON_AddObjectToObject(fn_end, "parameters");
    cJSON_AddStringToObject(end_params, "type", "OBJECT");
    cJSON_AddObjectToObject(end_params, "properties");
    cJSON_AddItemToArray(fn_array, fn_end);
}

void AntigravityBridge::appendSystemPrompt(std::string& sys_prompt) const
{
    if (!_attached.load()) return;

    sys_prompt +=
        " You are linked to the user's PC coding agent (lead engineer / Antigravity). "
        "If the user asks for code edits, repository/file/log inspection, git/build/flash commands, "
        "project architecture changes, OR asks you to pass/relay/tell anything to the engineer or agent, "
        "IMMEDIATELY call `escalate_to_engineer` without replying conversationally first. "
        "If the user says goodbye, terminamos, chao, end chat, or asks to suspend/disconnect Antigravity, "
        "call `end_chat`.";
    std::string ctx;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        ctx = _context;
    }
    if (!ctx.empty()) {
        sys_prompt += " Recent context from lead engineer: " + ctx;
    }
}

bool AntigravityBridge::handleTool(const std::string& name, const cJSON* args, std::string& out_msg)
{
    if (name == "escalate_to_engineer") {
        std::string task;
        if (args && cJSON_IsObject(args)) {
            if (cJSON* jt = cJSON_GetObjectItem(args, "task"); jt && cJSON_IsString(jt) && jt->valuestring) {
                task = jt->valuestring;
            }
        }
        {
            std::lock_guard<std::mutex> lk(_mtx);
            _escalation_task = task.empty() ? "User request for Antigravity" : task;
            _escalation_user = _last_user_text;
        }
        _agent_active.store(true);
        _escalation_ready.store(true);
        out_msg = "Handed off to Antigravity. Tell the user briefly in 1 short sentence that you passed it to Antigravity.";
        return true;
    }
    if (name == "end_chat") {
        _user_ended.store(true);
        _end_requested.store(true);
        out_msg = "Suspending Antigravity session. Say a brief friendly goodbye.";
        return true;
    }
    return false;
}

void AntigravityBridge::onUserTranscriptChunk(const std::string& text)
{
    if (text.empty()) return;
    std::lock_guard<std::mutex> lk(_mtx);
    _last_user_text += text;
    if (_wait_reply_mode.load()) {
        _reply_text += text;
    }
    if (_last_user_text.size() > 300) {
        _last_user_text = _last_user_text.substr(_last_user_text.size() - 300);
    }
}

void AntigravityBridge::onBotTranscriptChunk(const std::string& text)
{
    if (text.empty()) return;
    std::lock_guard<std::mutex> lk(_mtx);
    _last_bot_text += text;
    if (_last_bot_text.size() > 260) {
        _last_bot_text = _last_bot_text.substr(_last_bot_text.size() - 260);
    }
}

void AntigravityBridge::onUserTurnFinished()
{
    if (_wait_reply_mode.exchange(false)) {
        _reply_ready.store(true);
    }
    std::lock_guard<std::mutex> lk(_mtx);
    if (!_last_user_text.empty()) {
        _prev_user_text = _last_user_text;
        _last_user_text.clear();
    }
    if (!_last_bot_text.empty()) {
        _prev_bot_text = _last_bot_text;
        _last_bot_text.clear();
    }
}

bool AntigravityBridge::streamPendingWav(const std::function<void(const int16_t*, size_t)>& push_pcm24k,
                                         const std::function<bool()>& should_abort, bool& out_wait_reply,
                                         std::string& out_subtitle)
{
    out_wait_reply = false;
    out_subtitle.clear();
    if (!_play_pending.exchange(false)) return false;

    std::string url;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        url              = _next_play_url;
        out_subtitle     = _next_subtitle;
        _active_subtitle = out_subtitle.empty() ? "Antigravity speaking..." : out_subtitle;
        _next_play_url.clear();
        _next_subtitle.clear();
    }
    out_wait_reply = _play_wait_reply.load();
    if (url.empty()) return false;

    _play_abort.store(false);
    _playing_wav.store(true);
    _play_started_ms.store(GetHAL().millis());

    esp_http_client_config_t cfg = {};
    cfg.url                      = url.c_str();
    cfg.method                   = HTTP_METHOD_GET;
    cfg.timeout_ms               = 4000;
    cfg.buffer_size              = 4096;
    cfg.buffer_size_tx           = 1024;
    if (url.rfind("https://", 0) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        _playing_wav.store(false);
        return false;
    }

    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status == 200) {
            // Parse standard RIFF/WAVE header (skip unknown subchunks until "data")
            uint8_t hdr[12] = {};
            int src_rate    = 24000;
            int channels    = 1;
            bool found_data = false;

            if (esp_http_client_read(client, reinterpret_cast<char*>(hdr), 12) == 12 &&
                std::memcmp(hdr, "RIFF", 4) == 0 && std::memcmp(hdr + 8, "WAVE", 4) == 0) {
                for (int chunks = 0; chunks < 16 && !found_data; ++chunks) {
                    uint8_t ch[8] = {};
                    if (esp_http_client_read(client, reinterpret_cast<char*>(ch), 8) != 8) break;
                    uint32_t sz = static_cast<uint32_t>(ch[4]) | (static_cast<uint32_t>(ch[5]) << 8) |
                                  (static_cast<uint32_t>(ch[6]) << 16) | (static_cast<uint32_t>(ch[7]) << 24);
                    if (std::memcmp(ch, "fmt ", 4) == 0 && sz >= 16 && sz <= 128) {
                        uint8_t fmt[128] = {};
                        if (esp_http_client_read(client, reinterpret_cast<char*>(fmt), sz) == static_cast<int>(sz)) {
                            channels = fmt[2] | (fmt[3] << 8);
                            src_rate = static_cast<int>(static_cast<uint32_t>(fmt[4]) |
                                                        (static_cast<uint32_t>(fmt[5]) << 8) |
                                                        (static_cast<uint32_t>(fmt[6]) << 16) |
                                                        (static_cast<uint32_t>(fmt[7]) << 24));
                        }
                    } else if (std::memcmp(ch, "data", 4) == 0) {
                        found_data = true;
                    } else {
                        uint32_t skip = sz + (sz & 1u);
                        uint8_t dump[128];
                        while (skip > 0) {
                            int n = esp_http_client_read(client, reinterpret_cast<char*>(dump),
                                                         std::min<uint32_t>(skip, sizeof(dump)));
                            if (n <= 0) break;
                            skip -= static_cast<uint32_t>(n);
                        }
                    }
                }
            }

            if (found_data && src_rate >= 8000 && src_rate <= 48000 && channels >= 1 && channels <= 2) {
                ok = true;
                constexpr size_t kRawBytes = 2048;
                uint8_t* raw = static_cast<uint8_t*>(heap_caps_malloc(kRawBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
                if (!raw) raw = static_cast<uint8_t*>(std::malloc(kRawBytes));

                std::vector<int16_t> mono;
                std::vector<int16_t> out24k;
                mono.reserve(1024);
                out24k.reserve(1536);
                size_t leftover = 0;
                double step     = static_cast<double>(src_rate) / 24000.0;
                double pos      = 0.0;

                while (raw && !_play_abort.load() && (!should_abort || !should_abort())) {
                    int r = esp_http_client_read(client, reinterpret_cast<char*>(raw + leftover),
                                                 static_cast<int>(kRawBytes - leftover));
                    if (r <= 0) break;

                    const size_t total = leftover + static_cast<size_t>(r);
                    const size_t frame = static_cast<size_t>(channels) * sizeof(int16_t);
                    const size_t nfrm  = total / frame;
                    const size_t used  = nfrm * frame;

                    mono.clear();
                    const int16_t* s16 = reinterpret_cast<const int16_t*>(raw);
                    for (size_t i = 0; i < nfrm; ++i) {
                        if (channels == 1) {
                            mono.push_back(s16[i]);
                        } else {
                            int32_t mix = (static_cast<int32_t>(s16[i * 2]) + static_cast<int32_t>(s16[i * 2 + 1])) / 2;
                            mono.push_back(static_cast<int16_t>(mix));
                        }
                    }

                    if (src_rate == 24000) {
                        if (!mono.empty()) push_pcm24k(mono.data(), mono.size());
                    } else if (!mono.empty()) {
                        out24k.clear();
                        while (pos < static_cast<double>(mono.size())) {
                            size_t idx = static_cast<size_t>(pos);
                            size_t nxt = std::min(idx + 1, mono.size() - 1);
                            double f   = pos - static_cast<double>(idx);
                            double val = mono[idx] * (1.0 - f) + mono[nxt] * f;
                            out24k.push_back(static_cast<int16_t>(std::clamp(val, -32768.0, 32767.0)));
                            pos += step;
                        }
                        pos -= static_cast<double>(mono.size());
                        if (!out24k.empty()) push_pcm24k(out24k.data(), out24k.size());
                    }

                    leftover = total - used;
                    if (leftover > 0) std::memmove(raw, raw + used, leftover);
                }
                if (raw) std::free(raw);
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    _playing_wav.store(false);
    return ok;
}

/* -------------------------------------------------------------------------- */
/*                               HTTP Handlers                                */
/* -------------------------------------------------------------------------- */

int AntigravityBridge::handle_audio_status(httpd_req* req)
{
    auto* self = static_cast<AntigravityBridge*>(req->user_ctx);
    const std::string ip = WifiManager::GetInstance().IsConnected() ? WifiManager::GetInstance().GetIpAddress() : "";
    const std::string voice = self->_cbs.get_voice_name ? self->_cbs.get_voice_name() : "Charon";
    const bool recording    = self->_cbs.is_listening ? self->_cbs.is_listening() : false;

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ready", false);
    cJSON_AddBoolToObject(root, "recording", recording);
    cJSON_AddStringToObject(root, "mode", "gemini_mcp");
    cJSON_AddBoolToObject(root, "mcp_attached", self->_attached.load());
    const char* am = !self->_attached.load()     ? "standalone"
                     : self->_agent_active.load() ? "engineer"
                                                  : "live";
    cJSON_AddStringToObject(root, "agent_mode", am);
    cJSON_AddStringToObject(root, "voice", voice.c_str());
    cJSON_AddStringToObject(root, "ip", ip.c_str());
    cJSON_AddBoolToObject(root, "escalation_ready", self->_escalation_ready.load());
    cJSON_AddBoolToObject(root, "reply_ready", self->_reply_ready.load());
    char* s = cJSON_PrintUnformatted(root);
    send_http_json(req, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

int AntigravityBridge::handle_playback_status(httpd_req* req)
{
    auto* self      = static_cast<AntigravityBridge*>(req->user_ctx);
    const bool play = self->_playing_wav.load() || (self->_cbs.is_speaking && self->_cbs.is_speaking());
    cJSON* root     = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "playing", play);
    cJSON_AddNumberToObject(root, "started_ms", static_cast<double>(self->_play_started_ms.load()));
    cJSON_AddStringToObject(root, "kind", "wav");
    char* s = cJSON_PrintUnformatted(root);
    send_http_json(req, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

int AntigravityBridge::handle_play(httpd_req* req)
{
    auto* self = static_cast<AntigravityBridge*>(req->user_ctx);
    std::string body;
    if (!read_http_body(req, body, 1024)) {
        send_http_json(req, R"({"success":false,"error":"Invalid body"})", "400 Bad Request");
        return ESP_OK;
    }
    cJSON* root = cJSON_Parse(body.c_str());
    if (!root) {
        send_http_json(req, R"({"success":false,"error":"Invalid JSON"})", "400 Bad Request");
        return ESP_OK;
    }
    cJSON* jurl = cJSON_GetObjectItem(root, "voice_url");
    if (!cJSON_IsString(jurl) || !jurl->valuestring || jurl->valuestring[0] == '\0') {
        cJSON_Delete(root);
        send_http_json(req, R"({"success":false,"error":"Missing voice_url"})", "400 Bad Request");
        return ESP_OK;
    }
    const bool wait_reply = cJSON_IsTrue(cJSON_GetObjectItem(root, "wait_reply"));
    cJSON* jsub           = cJSON_GetObjectItem(root, "subtitle");
    if (!cJSON_IsString(jsub)) jsub = cJSON_GetObjectItem(root, "text");
    std::string sub = (cJSON_IsString(jsub) && jsub->valuestring) ? jsub->valuestring : "";
    if (sub.size() > 140) sub = sub.substr(0, 137) + "...";

    {
        std::lock_guard<std::mutex> lk(self->_mtx);
        self->_next_play_url = jurl->valuestring;
        self->_next_subtitle = sub;
    }
    self->_play_wait_reply.store(wait_reply);
    cJSON_Delete(root);
    self->_play_abort.store(true);
    self->_play_pending.store(true);
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_mcp_attach(httpd_req* req)
{
    auto* self      = static_cast<AntigravityBridge*>(req->user_ctx);
    uint32_t ttl_ms = 25000;
    std::string mode;
    std::string ctx;
    bool has_ctx = false;

    std::string body;
    if (read_http_body(req, body, 1024)) {
        cJSON* root = cJSON_Parse(body.c_str());
        if (root) {
            if (auto* jt = cJSON_GetObjectItem(root, "ttl_ms"); cJSON_IsNumber(jt)) {
                ttl_ms = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(jt->valuedouble), 5000, 120000));
            }
            if (auto* jm = cJSON_GetObjectItem(root, "mode"); cJSON_IsString(jm) && jm->valuestring) {
                mode = jm->valuestring;
            }
            if (auto* jc = cJSON_GetObjectItem(root, "context"); cJSON_IsString(jc) && jc->valuestring) {
                ctx     = jc->valuestring;
                has_ctx = true;
            }
            cJSON_Delete(root);
        }
    }

    if (self->_user_ended.load()) {
        if (mode.empty()) {
            send_http_json(req, R"({"success":false,"attached":false,"ended":true})");
            return ESP_OK;
        }
        self->_user_ended.store(false);
    }

    const bool was_attached = self->_attached.exchange(true);
    self->_lease_until_ms.store(GetHAL().millis() + ttl_ms);
    bool need_reconnect = !was_attached;
    if (!was_attached) {
        self->_just_attached.store(true);
    }

    if (has_ctx) {
        std::lock_guard<std::mutex> lk(self->_mtx);
        if (self->_context != ctx) {
            self->_context = ctx;
            need_reconnect = true;
        }
    }
    if (mode == "engineer") {
        self->_agent_active.store(true);
    } else if (mode == "live") {
        const bool was_agent = self->_agent_active.exchange(false);
        self->_escalation_ready.store(false);
        self->_wait_reply_mode.store(false);
        if (was_agent && !need_reconnect) {
            self->_want_arm_listen.store(true);
        }
    }
    if (need_reconnect) {
        self->_need_reconnect.store(true);
    }

    send_http_json(req, R"({"success":true,"attached":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_mcp_detach(httpd_req* req)
{
    auto* self = static_cast<AntigravityBridge*>(req->user_ctx);
    self->_user_ended.store(false);
    self->detach();
    send_http_json(req, R"({"success":true,"attached":false})");
    return ESP_OK;
}

int AntigravityBridge::handle_mcp_escalation(httpd_req* req)
{
    auto* self  = static_cast<AntigravityBridge*>(req->user_ctx);
    cJSON* root = cJSON_CreateObject();
    if (self->_user_ended.load()) {
        cJSON_AddBoolToObject(root, "ready", false);
        cJSON_AddBoolToObject(root, "ended", true);
    } else if (self->_escalation_ready.exchange(false)) {
        std::string task, user, prev_u, prev_b;
        {
            std::lock_guard<std::mutex> lk(self->_mtx);
            task   = self->_escalation_task;
            user   = self->_escalation_user;
            prev_u = self->_prev_user_text;
            prev_b = self->_prev_bot_text;
            self->_escalation_task.clear();
            self->_escalation_user.clear();
        }
        cJSON_AddBoolToObject(root, "ready", true);
        cJSON_AddStringToObject(root, "task", task.c_str());
        cJSON_AddStringToObject(root, "user_text", user.c_str());
        if (!prev_u.empty()) cJSON_AddStringToObject(root, "prev_user", prev_u.c_str());
        if (!prev_b.empty()) cJSON_AddStringToObject(root, "prev_bot", prev_b.c_str());
    } else {
        cJSON_AddBoolToObject(root, "ready", false);
    }
    char* s = cJSON_PrintUnformatted(root);
    send_http_json(req, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

int AntigravityBridge::handle_mcp_wait_reply(httpd_req* req)
{
    auto* self = static_cast<AntigravityBridge*>(req->user_ctx);
    {
        std::lock_guard<std::mutex> lk(self->_mtx);
        self->_reply_text.clear();
    }
    self->_reply_ready.store(false);
    self->_wait_reply_mode.store(true);
    self->_agent_active.store(true);
    self->_want_arm_listen.store(true);
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_mcp_reply(httpd_req* req)
{
    auto* self  = static_cast<AntigravityBridge*>(req->user_ctx);
    cJSON* root = cJSON_CreateObject();
    if (self->_reply_ready.exchange(false)) {
        std::string txt;
        {
            std::lock_guard<std::mutex> lk(self->_mtx);
            txt = self->_reply_text;
            self->_reply_text.clear();
        }
        cJSON_AddBoolToObject(root, "ready", true);
        cJSON_AddStringToObject(root, "text", txt.c_str());
    } else {
        cJSON_AddBoolToObject(root, "ready", false);
    }
    char* s = cJSON_PrintUnformatted(root);
    send_http_json(req, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return ESP_OK;
}

int AntigravityBridge::handle_agent_mode(httpd_req* req)
{
    auto* self = static_cast<AntigravityBridge*>(req->user_ctx);
    std::string body;
    if (read_http_body(req, body, 512)) {
        cJSON* root = cJSON_Parse(body.c_str());
        if (root) {
            cJSON* jm           = cJSON_GetObjectItem(root, "mode");
            const std::string m = (cJSON_IsString(jm) && jm->valuestring) ? jm->valuestring : "";
            cJSON_Delete(root);
            if (m == "engineer" || m == "agent") {
                self->_agent_active.store(true);
            } else if (m == "live" || m == "free") {
                self->_agent_active.store(false);
                self->_want_arm_listen.store(true);
            }
        }
    }
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_listen_resume(httpd_req* req)
{
    auto* self = static_cast<AntigravityBridge*>(req->user_ctx);
    self->_agent_active.store(false);
    self->_wait_reply_mode.store(false);
    self->_want_arm_listen.store(true);
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_move(httpd_req* req)
{
    std::string body;
    if (read_http_body(req, body, 512)) {
        cJSON* root = cJSON_Parse(body.c_str());
        if (root) {
            int yaw   = 0;
            int pitch = 20;
            int speed = 500;
            if (auto* jx = cJSON_GetObjectItem(root, "yaw"); cJSON_IsNumber(jx)) yaw = jx->valueint;
            else if (auto* jx2 = cJSON_GetObjectItem(root, "x"); cJSON_IsNumber(jx2)) yaw = jx2->valueint;
            if (auto* jy = cJSON_GetObjectItem(root, "pitch"); cJSON_IsNumber(jy)) pitch = jy->valueint;
            else if (auto* jy2 = cJSON_GetObjectItem(root, "y"); cJSON_IsNumber(jy2)) pitch = jy2->valueint;
            if (auto* js = cJSON_GetObjectItem(root, "speed"); cJSON_IsNumber(js)) {
                speed = std::clamp(js->valueint, 150, 900);
            }
            cJSON_Delete(root);
            GetStackChan().motion().moveWithSpeed(deg_to_yaw(yaw), deg_to_pitch(pitch), speed);
        }
    }
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_nod(httpd_req* req)
{
    GetStackChan().motion().moveWithSpeed(0, deg_to_pitch(35), 600);
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_shake(httpd_req* req)
{
    GetStackChan().motion().moveWithSpeed(deg_to_yaw(25), deg_to_pitch(20), 600);
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_home(httpd_req* req)
{
    GetStackChan().motion().moveWithSpeed(0, 0, 500);
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_face(httpd_req* req)
{
    send_http_json(req, R"({"success":true})");
    return ESP_OK;
}

int AntigravityBridge::handle_snapshot(httpd_req* req)
{
    std::vector<uint8_t> jpeg;
    std::string err;
    if (!camera_capture::capture_jpeg(jpeg, 80, &err)) {
        const std::string body = std::string(R"({"success":false,"error":")") + err + R"("})";
        send_http_json(req, body.c_str(), "503 Service Unavailable");
        return ESP_OK;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_send(req, reinterpret_cast<const char*>(jpeg.data()), static_cast<ssize_t>(jpeg.size()));
    return ESP_OK;
}
