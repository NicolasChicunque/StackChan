/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "tv_remote_service.h"
#include "tv_adb_client.h"

#include <apps/common/community_helpers.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/config/config_registry.h>
#include <hal/config/safe_nvs.h>
#include <hal/hal.h>
#include <lwip/etharp.h>
#include <lwip/inet.h>
#include <lwip/netif.h>
#include <lwip/sockets.h>
#include <lwip/tcpip.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <mooncake_log.h>
#include <nvs.h>
#include <psa/crypto.h>
#include <settings.h>
#include <wifi_manager.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>

namespace {

constexpr const char* TAG        = "TV_REM";
constexpr const char* NVS_NS     = "app_tv";
constexpr uint32_t IDLE_CLOSE_MS = 25000;

// Android TV Remote v2 feature flags (from androidtvremote2/remote.py)
constexpr int FEAT_PING     = 1 << 0;
constexpr int FEAT_KEY      = 1 << 1;
constexpr int FEAT_IME      = 1 << 2;
constexpr int FEAT_POWER    = 1 << 5;
constexpr int FEAT_VOLUME   = 1 << 6;
constexpr int FEAT_APP_LINK = 1 << 9;
constexpr int WANT_FEATURES = FEAT_PING | FEAT_KEY | FEAT_IME | FEAT_POWER | FEAT_VOLUME | FEAT_APP_LINK;

std::string to_lower_str(const std::string& s)
{
    std::string out = s;
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string sanitize_field(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '|' || c == '\n' || c == '\r') out.push_back(' ');
        else out.push_back(c);
    }
    return community::trim(out);
}

struct KnownTvApp {
    const char* label;
    const char* pkg_match;
    const char* pkg_default;
    const char* link;
    uint32_t color;
    const char* aliases;  // Pipe-delimited lowercase aliases
    bool show_in_defaults;
};

constexpr KnownTvApp kKnownApps[] = {
    {"YouTube", "youtube", "com.google.android.youtube.tv", "https://www.youtube.com", 0xDC2626, "youtube|yt", true},
    {"Netflix", "netflix", "com.netflix.ninja", "https://www.netflix.com/title", 0xB91C1C, "netflix", true},
    {"Prime", "amazonvideo", "com.amazon.amazonvideo.livingroom", "https://app.primevideo.com", 0x0284C7,
     "prime|primevideo|prime video|amazon", true},
    {"Disney+", "disney", "com.disney.disneyplus", "https://www.disneyplus.com", 0x1D4ED8,
     "disney|disney+|disneyplus|disney plus", true},
    {"Spotify", "spotify", "com.spotify.tv.android", "https://open.spotify.com", 0x16A34A, "spotify", true},
    {"Max", "wbd.stream", "com.wbd.stream", "https://play.max.com", 0x6D28D9, "max|hbo|hbo max", true},
    {"Twitch", "twitch", "tv.twitch.android.app", "https://www.twitch.tv", 0x7C3AED, "twitch", true},
    {"Plex", "plex", "com.plexapp.android", "https://app.plex.tv", 0xD97706, "plex", true},
    {"Crunchyroll", "crunchyroll", "com.crunchyroll.crunchyroid", "https://www.crunchyroll.com", 0xEA580C, "crunchyroll",
     true},
    {"Apple TV", "appletv", "com.apple.atve.androidtv.appletv", "https://tv.apple.com", 0x334155, "appletv|apple tv",
     true},
    {"Stremio", "stremio", "com.stremio.one", "stremio://", 0x6366F1, "stremio", true},
    {"Kodi", "xbmc.kodi", "org.xbmc.kodi", "market://launch?id=org.xbmc.kodi", 0x0284C7, "kodi", true},
    {"Streamflix", "streamflix", "com.tanasi.streamflix", "market://launch?id=com.tanasi.streamflix", 0xE11D48,
     "streamflix", false},
    {"SmartTube", "smarttube", "com.teamsmart.videomanager.tv", "market://launch?id=com.teamsmart.videomanager.tv",
     0xDC2626, "smarttube|smarttubenext", false},
    {"SmartTube", "teamsmart.videomanager", "com.teamsmart.videomanager.tv",
     "market://launch?id=com.teamsmart.videomanager.tv", 0xDC2626, "smarttube", false},
    {"Paramount+", "paramount", "com.cbs.ca", "https://www.paramountplus.com", 0x1D4ED8, "paramount|paramount+", false},
    {"ViX", "vix", "com.univision.prendetv", "https://www.vix.com", 0xEA580C, "vix", false},
    {"Pluto TV", "pluto", "tv.pluto.android", "https://pluto.tv", 0xCA8A04, "pluto|pluto tv", false},
    {"Mercado Play", "mercadoli", "com.mercadolibre.play", "https://play.mercadolibre.com", 0xCA8A04,
     "mercado play|mercadolibre|mercadoplay", false},
    {"Claro Video", "clarovideo", "com.clarovideo.android", "https://www.clarovideo.com", 0xB91C1C, "claro|claro video",
     false},
    {"Jellyfin", "jellyfin", "org.jellyfin.androidtv", "market://launch?id=org.jellyfin.androidtv", 0x7C3AED, "jellyfin",
     false},
    {"VLC", "videolan.vlc", "org.videolan.vlc", "market://launch?id=org.videolan.vlc", 0xEA580C, "vlc", false},
    {"DAZN", "dazn", "com.dazn", "https://www.dazn.com", 0x334155, "dazn", false},
    {"Play Store", "android.vending", "com.android.vending", "https://play.google.com/store", 0x0F766E,
     "play store|playstore|google play", false},
};

const KnownTvApp* find_known_by_pkg(const std::string& pkg)
{
    std::string p = to_lower_str(pkg);
    if (p.find("hbo") != std::string::npos) {
        for (const auto& k : kKnownApps) {
            if (std::strcmp(k.label, "Max") == 0) return &k;
        }
    }
    for (const auto& k : kKnownApps) {
        if (p.find(k.pkg_match) != std::string::npos) return &k;
    }
    return nullptr;
}

bool alias_matches(const char* aliases, const std::string& lower_q)
{
    if (!aliases || lower_q.empty()) return false;
    const char* cur = aliases;
    while (*cur) {
        const char* bar = std::strchr(cur, '|');
        size_t len      = bar ? static_cast<size_t>(bar - cur) : std::strlen(cur);
        if (lower_q.size() == len && std::memcmp(cur, lower_q.data(), len) == 0) return true;
        if (!bar) break;
        cur = bar + 1;
    }
    return false;
}

bool is_ignored_system_pkg(const std::string& pkg)
{
    if (pkg.empty()) return true;
    std::string p = to_lower_str(pkg);
    static constexpr const char* kSkip[] = {
        "launcher",    "systemui",    "katniss",       "inputmethod", "gboard",    "screensaver",
        "backdrop",    "tv.settings", "tvsettings",    "permission",  "installer", "tvsetup",
        "android.tv.remote",          "leanback.ime",  "keyguard",    "setupwraith",
    };
    for (const char* s : kSkip) {
        if (p.find(s) != std::string::npos) return true;
    }
    return false;
}

std::string derive_label_from_pkg(const std::string& pkg)
{
    if (const auto* k = find_known_by_pkg(pkg)) return k->label;
    // Split package by '.' and pick the most descriptive segment (skip generic prefixes/suffixes)
    std::vector<std::string> parts;
    size_t start = 0;
    while (start < pkg.size()) {
        size_t dot = pkg.find('.', start);
        if (dot == std::string::npos) dot = pkg.size();
        if (dot > start) parts.push_back(pkg.substr(start, dot - start));
        start = dot + 1;
    }
    std::string best = pkg;
    for (int i = static_cast<int>(parts.size()) - 1; i >= 0; --i) {
        std::string lo = to_lower_str(parts[i]);
        if (lo == "tv" || lo == "android" || lo == "androidtv" || lo == "app" || lo == "one" || lo == "livingroom" ||
            lo == "client" || lo == "mobile" || lo == "com" || lo == "org" || lo == "net" || lo == "google") {
            continue;
        }
        best = parts[i];
        break;
    }
    if (!best.empty()) best[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(best[0])));
    if (best.size() > 14) best.resize(14);
    return best;
}

uint32_t color_for_pkg_or_label(const std::string& pkg, const std::string& label)
{
    if (!pkg.empty()) {
        if (const auto* k = find_known_by_pkg(pkg)) return k->color;
    }
    std::string lo = to_lower_str(label);
    for (const auto& k : kKnownApps) {
        if (to_lower_str(k.label) == lo || alias_matches(k.aliases, lo)) return k.color;
    }
    static constexpr uint32_t kPalette[] = {0x0F766E, 0x1D4ED8, 0x6D28D9, 0x0284C7, 0xD97706, 0x16A34A};
    uint32_t h                           = 5381;
    const std::string& seed              = !pkg.empty() ? pkg : label;
    for (unsigned char c : seed) h = ((h << 5) + h) ^ c;
    return kPalette[h % (sizeof(kPalette) / sizeof(kPalette[0]))];
}

std::string link_for_pkg(const std::string& pkg)
{
    if (const auto* k = find_known_by_pkg(pkg)) return k->link;
    return "market://launch?id=" + pkg;
}

std::string url_encode(const std::string& s)
{
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

bool parse_hex_bytes(const std::string& hex, std::vector<uint8_t>& out)
{
    if (hex.empty() || (hex.size() % 2) != 0) return false;
    out.clear();
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int hi = hex_val(hex[i]);
        int lo = hex_val(hex[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

/* -------------------------------------------------------------------------- */
/*                      Minimal Protobuf Wire Helpers                         */
/* -------------------------------------------------------------------------- */

void pb_varint(std::vector<uint8_t>& out, uint64_t v)
{
    while (v >= 0x80) {
        out.push_back(static_cast<uint8_t>((v & 0x7F) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<uint8_t>(v));
}

void pb_tag_varint(std::vector<uint8_t>& out, uint32_t field, uint64_t v)
{
    pb_varint(out, (static_cast<uint64_t>(field) << 3) | 0ULL);
    pb_varint(out, v);
}

void pb_tag_bytes(std::vector<uint8_t>& out, uint32_t field, const uint8_t* data, size_t len)
{
    pb_varint(out, (static_cast<uint64_t>(field) << 3) | 2ULL);
    pb_varint(out, len);
    if (len > 0) out.insert(out.end(), data, data + len);
}

void pb_tag_str(std::vector<uint8_t>& out, uint32_t field, const std::string& s)
{
    pb_tag_bytes(out, field, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

void pb_tag_msg(std::vector<uint8_t>& out, uint32_t field, const std::vector<uint8_t>& sub)
{
    pb_tag_bytes(out, field, sub.data(), sub.size());
}

bool pb_read_varint(const uint8_t* p, size_t len, size_t& pos, uint64_t& val)
{
    val       = 0;
    int shift = 0;
    while (pos < len && shift < 64) {
        uint8_t b = p[pos++];
        val |= static_cast<uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
    }
    return false;
}

struct PbField {
    uint32_t num         = 0;
    uint32_t wire        = 0;
    uint64_t varint_val  = 0;
    const uint8_t* bytes = nullptr;
    size_t bytes_len     = 0;
};

bool pb_next(const uint8_t* p, size_t len, size_t& pos, PbField& f)
{
    if (pos >= len) return false;
    uint64_t tag = 0;
    if (!pb_read_varint(p, len, pos, tag)) return false;
    f.num        = static_cast<uint32_t>(tag >> 3);
    f.wire       = static_cast<uint32_t>(tag & 0x7);
    f.varint_val = 0;
    f.bytes      = nullptr;
    f.bytes_len  = 0;

    if (f.wire == 0) {
        return pb_read_varint(p, len, pos, f.varint_val);
    }
    if (f.wire == 1) {
        if (pos + 8 > len) return false;
        pos += 8;
        return true;
    }
    if (f.wire == 2) {
        uint64_t slen = 0;
        if (!pb_read_varint(p, len, pos, slen) || pos + slen > len) return false;
        f.bytes     = p + pos;
        f.bytes_len = static_cast<size_t>(slen);
        pos += f.bytes_len;
        return true;
    }
    if (f.wire == 5) {
        if (pos + 4 > len) return false;
        pos += 4;
        return true;
    }
    return false;
}

/* -------------------------------------------------------------------------- */
/*                    ASN.1 DER Helpers (X.509 & RSA SPKI)                    */
/* -------------------------------------------------------------------------- */

std::vector<uint8_t> der_tlv(uint8_t tag, const uint8_t* data, size_t len)
{
    std::vector<uint8_t> out;
    out.reserve(len + 6);
    out.push_back(tag);
    if (len < 0x80) {
        out.push_back(static_cast<uint8_t>(len));
    } else if (len <= 0xFF) {
        out.push_back(0x81);
        out.push_back(static_cast<uint8_t>(len));
    } else {
        out.push_back(0x82);
        out.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>(len & 0xFF));
    }
    if (len > 0) out.insert(out.end(), data, data + len);
    return out;
}

std::vector<uint8_t> der_tlv(uint8_t tag, const std::vector<uint8_t>& body)
{
    return der_tlv(tag, body.data(), body.size());
}

void der_append(std::vector<uint8_t>& dst, const std::vector<uint8_t>& src)
{
    dst.insert(dst.end(), src.begin(), src.end());
}

std::vector<uint8_t> der_bitstring(const uint8_t* data, size_t len)
{
    std::vector<uint8_t> body;
    body.reserve(len + 1);
    body.push_back(0x00);  // 0 unused bits
    body.insert(body.end(), data, data + len);
    return der_tlv(0x03, body);
}

bool der_read_tlv(const uint8_t* p, size_t len, size_t& pos, uint8_t& tag, const uint8_t*& val, size_t& vlen)
{
    if (pos + 2 > len) return false;
    tag          = p[pos++];
    uint8_t l0   = p[pos++];
    size_t blen  = 0;
    if ((l0 & 0x80) == 0) {
        blen = l0;
    } else {
        int nbytes = l0 & 0x7F;
        if (nbytes <= 0 || nbytes > 3 || pos + nbytes > len) return false;
        for (int i = 0; i < nbytes; ++i) blen = (blen << 8) | p[pos++];
    }
    if (pos + blen > len) return false;
    val  = p + pos;
    vlen = blen;
    pos += blen;
    return true;
}

// Extract big-endian unsigned RSA (modulus, exponent) directly from X.509 SubjectPublicKeyInfo (`pk_raw`)
bool extract_rsa_from_spki(const uint8_t* spki, size_t spki_len, std::vector<uint8_t>& out_n,
                           std::vector<uint8_t>& out_e)
{
    size_t pos         = 0;
    uint8_t tag        = 0;
    const uint8_t* seq = nullptr;
    size_t seq_len     = 0;
    if (!der_read_tlv(spki, spki_len, pos, tag, seq, seq_len) || tag != 0x30) return false;

    size_t spos        = 0;
    const uint8_t* alg = nullptr;
    size_t alg_len     = 0;
    if (!der_read_tlv(seq, seq_len, spos, tag, alg, alg_len) || tag != 0x30) return false;

    const uint8_t* bs = nullptr;
    size_t bs_len     = 0;
    if (!der_read_tlv(seq, seq_len, spos, tag, bs, bs_len) || tag != 0x03 || bs_len < 4) return false;

    // Skip unused-bits byte (bs[0]) and parse inner RSAPublicKey SEQUENCE { INTEGER n, INTEGER e }
    size_t rpos        = 1;
    const uint8_t* rsa = nullptr;
    size_t rsa_len     = 0;
    if (!der_read_tlv(bs, bs_len, rpos, tag, rsa, rsa_len) || tag != 0x30) return false;

    size_t kpos          = 0;
    const uint8_t* n_ptr = nullptr;
    const uint8_t* e_ptr = nullptr;
    size_t n_len = 0, e_len = 0;
    if (!der_read_tlv(rsa, rsa_len, kpos, tag, n_ptr, n_len) || tag != 0x02) return false;
    if (!der_read_tlv(rsa, rsa_len, kpos, tag, e_ptr, e_len) || tag != 0x02) return false;

    while (n_len > 1 && *n_ptr == 0x00) {
        ++n_ptr;
        --n_len;
    }
    while (e_len > 1 && *e_ptr == 0x00) {
        ++e_ptr;
        --e_len;
    }

    out_n.assign(n_ptr, n_ptr + n_len);
    out_e.assign(e_ptr, e_ptr + e_len);
    return !out_n.empty() && !out_e.empty();
}

/* -------------------------------------------------------------------------- */
/*                     Custom LWIP BIO for MbedTLS 4.0                        */
/* -------------------------------------------------------------------------- */

int lwip_bio_send(void* ctx, const unsigned char* buf, size_t len)
{
    int fd = *static_cast<int*>(ctx);
    int r  = send(fd, buf, len, 0);
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_WRITE;
        return -1;
    }
    return r;
}

int lwip_bio_recv(void* ctx, unsigned char* buf, size_t len)
{
    int fd = *static_cast<int*>(ctx);
    int r  = recv(fd, buf, len, 0);
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return MBEDTLS_ERR_SSL_WANT_READ;
        return -1;
    }
    return r;
}

int lwip_bio_recv_timeout(void* ctx, unsigned char* buf, size_t len, uint32_t timeout_ms)
{
    int fd = *static_cast<int*>(ctx);
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);

    struct timeval tv = {};
    tv.tv_sec         = static_cast<long>(timeout_ms / 1000U);
    tv.tv_usec        = static_cast<long>((timeout_ms % 1000U) * 1000U);

    int sel = select(fd + 1, &rfds, nullptr, nullptr, (timeout_ms == 0) ? nullptr : &tv);
    if (sel == 0) return MBEDTLS_ERR_SSL_TIMEOUT;
    if (sel < 0) return -1;
    return lwip_bio_recv(ctx, buf, len);
}

// Capture leaf server SPKI during TLS handshake (works even when MBEDTLS_SSL_KEEP_PEER_CERTIFICATE is disabled)
int capture_peer_pk_cb(void* ctx, mbedtls_x509_crt* crt, int depth, uint32_t* flags)
{
    if (depth == 0 && crt && crt->pk_raw.p && crt->pk_raw.len > 0 && ctx) {
        auto* out = static_cast<std::vector<uint8_t>*>(ctx);
        out->assign(crt->pk_raw.p, crt->pk_raw.p + crt->pk_raw.len);
    }
    if (flags) *flags = 0;  // Self-signed LAN TV certificate verified later via Polo PIN hash
    return 0;
}

/* -------------------------------------------------------------------------- */
/*                     mDNS Discovery Helper (RFC 6762)                       */
/* -------------------------------------------------------------------------- */

bool dns_read_name(const uint8_t* pkt, size_t len, size_t& pos, std::string& out)
{
    out.clear();
    size_t cur   = pos;
    bool jumped  = false;
    int max_hops = 12;

    while (cur < len && max_hops-- > 0) {
        uint8_t l = pkt[cur];
        if (l == 0) {
            if (!jumped) pos = cur + 1;
            return true;
        }
        if ((l & 0xC0) == 0xC0) {
            if (cur + 1 >= len) return false;
            size_t ptr = ((l & 0x3F) << 8) | pkt[cur + 1];
            if (!jumped) pos = cur + 2;
            jumped = true;
            cur    = ptr;
            continue;
        }
        ++cur;
        if (cur + l > len) return false;
        if (!out.empty()) out.push_back('.');
        out.append(reinterpret_cast<const char*>(pkt + cur), l);
        cur += l;
        if (!jumped) pos = cur;
    }
    return false;
}

}  // namespace

/* -------------------------------------------------------------------------- */
/*                              TLS Session Struct                            */
/* -------------------------------------------------------------------------- */

struct TvRemoteService::TlsSession {
    int fd = -1;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt client_crt;
    mbedtls_pk_context client_key;
    std::vector<uint8_t> peer_pk_raw;
    bool initialized = false;

    TlsSession()
    {
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_x509_crt_init(&client_crt);
        mbedtls_pk_init(&client_key);
    }

    ~TlsSession() { close(); }

    void close()
    {
        if (initialized) {
            mbedtls_ssl_close_notify(&ssl);
            initialized = false;
        }
        peer_pk_raw.clear();
        mbedtls_ssl_free(&ssl);
        mbedtls_ssl_config_free(&conf);
        mbedtls_x509_crt_free(&client_crt);
        mbedtls_pk_free(&client_key);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
            ::close(fd);
            fd = -1;
        }
        mbedtls_ssl_init(&ssl);
        mbedtls_ssl_config_init(&conf);
        mbedtls_x509_crt_init(&client_crt);
        mbedtls_pk_init(&client_key);
    }
};

/* -------------------------------------------------------------------------- */
/*                              Singleton & Config                            */
/* -------------------------------------------------------------------------- */

TvRemoteService& TvRemoteService::instance()
{
    static TvRemoteService s_inst;
    return s_inst;
}

TvRemoteService::~TvRemoteService()
{
    cancelPairing();
    disconnect();
}

void TvRemoteService::sync_active_fields_locked()
{
    if (_tvs.empty()) {
        _active_tv_idx = -1;
        _tv_ip.clear();
        _tv_name.clear();
        _paired = false;
        return;
    }
    if (_active_tv_idx < 0 || _active_tv_idx >= static_cast<int>(_tvs.size())) {
        _active_tv_idx = 0;
    }
    _tv_ip   = _tvs[_active_tv_idx].ip;
    _tv_name = _tvs[_active_tv_idx].name;
    _paired  = _tvs[_active_tv_idx].paired;
}

void TvRemoteService::save_tvs_nvs_locked()
{
    sync_active_fields_locked();
    std::string serialized;
    for (const auto& d : _tvs) {
        if (!serialized.empty()) serialized.push_back('\n');
        serialized += sanitize_field(d.ip) + "|" + sanitize_field(d.name) + "|" + (d.paired ? "1" : "0");
        if (!d.mac.empty()) serialized += "|" + sanitize_field(d.mac);
    }
    const int active_idx    = _active_tv_idx;
    const std::string ip    = _tv_ip;
    const std::string name  = _tv_name;
    const int paired_int    = _paired ? 1 : 0;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        auto& nvs = hal::config::SafeNvs::instance();
        nvs.writeStringSparse(NVS_NS, "tv_list", serialized);
        nvs.setInt(NVS_NS, "active_idx", active_idx);
        // Keep legacy keys synced for backward compatibility
        nvs.writeStringSparse(NVS_NS, "tv_ip", ip);
        nvs.writeStringSparse(NVS_NS, "tv_name", name);
        nvs.setInt(NVS_NS, "paired", paired_int);
    });
}

void TvRemoteService::load_tvs_nvs_locked()
{
    _tvs.clear();
    _active_tv_idx = -1;
    std::string raw_list, legacy_ip, legacy_name;
    bool legacy_paired = false;
    {
        auto& nvs      = hal::config::SafeNvs::instance();
        int32_t tmpIdx = 0;
        int32_t tmpPrd = 0;
        nvs.getString(NVS_NS, "tv_list", raw_list, "");
        nvs.getInt(NVS_NS, "active_idx", tmpIdx, 0);
        _active_tv_idx = tmpIdx;
        nvs.getString(NVS_NS, "tv_ip", legacy_ip, "");
        nvs.getString(NVS_NS, "tv_name", legacy_name, "");
        nvs.getInt(NVS_NS, "paired", tmpPrd, 0);
        legacy_ip      = community::trim(legacy_ip);
        legacy_name    = community::trim(legacy_name);
        legacy_paired  = (tmpPrd != 0);
    }

    // Parse multi-TV list (`ip|name|paired` per line)
    size_t pos = 0;
    while (pos < raw_list.size() && _tvs.size() < kMaxSavedTvs) {
        size_t nl = raw_list.find('\n', pos);
        if (nl == std::string::npos) nl = raw_list.size();
        std::string line = community::trim(raw_list.substr(pos, nl - pos));
        pos              = nl + 1;
        if (line.empty()) continue;

        size_t p1 = line.find('|');
        if (p1 == std::string::npos) continue;
        size_t p2 = line.find('|', p1 + 1);

        TvDevice dev;
        dev.ip = community::trim(line.substr(0, p1));
        if (p2 != std::string::npos) {
            dev.name  = community::trim(line.substr(p1 + 1, p2 - p1 - 1));
            size_t p3 = line.find('|', p2 + 1);
            if (p3 != std::string::npos) {
                dev.paired = (community::trim(line.substr(p2 + 1, p3 - p2 - 1)) == "1");
                dev.mac    = community::trim(line.substr(p3 + 1));
            } else {
                dev.paired = (community::trim(line.substr(p2 + 1)) == "1");
            }
        } else {
            dev.name = community::trim(line.substr(p1 + 1));
        }
        if (!dev.ip.empty()) _tvs.push_back(std::move(dev));
    }

    // Migrate legacy single-TV config seamlessly (preserves user's already-paired TV!)
    if (_tvs.empty() && !legacy_ip.empty()) {
        _tvs.push_back({legacy_ip, legacy_name.empty() ? "TV 1" : legacy_name, legacy_paired});
        _active_tv_idx = 0;
    }

    sync_active_fields_locked();
}

void TvRemoteService::load_apps_nvs_and_sd_locked()
{
    _learned_apps.clear();
    _sd_apps.clear();

    std::string raw;
    hal::config::SafeNvs::instance().getString(NVS_NS, "learned_apps", raw, "");
    size_t pos = 0;
    while (pos < raw.size() && _learned_apps.size() < kMaxLearned) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        std::string line = community::trim(raw.substr(pos, nl - pos));
        pos              = nl + 1;
        if (line.empty()) continue;

        size_t p1 = line.find('|');
        if (p1 == std::string::npos) continue;
        size_t p2 = line.find('|', p1 + 1);

        LearnedApp la;
        la.package = community::trim(line.substr(0, p1));
        if (p2 != std::string::npos) {
            la.label  = community::trim(line.substr(p1 + 1, p2 - p1 - 1));
            la.pinned = (community::trim(line.substr(p2 + 1)) == "1");
        } else {
            la.label = community::trim(line.substr(p1 + 1));
        }
        if (la.label.empty()) la.label = derive_label_from_pkg(la.package);
        if (!la.package.empty()) _learned_apps.push_back(std::move(la));
    }
}

void TvRemoteService::save_learned_apps_nvs_locked()
{
    std::string serialized;
    for (const auto& la : _learned_apps) {
        if (!serialized.empty()) serialized.push_back('\n');
        serialized += sanitize_field(la.package) + "|" + sanitize_field(la.label) + "|" + (la.pinned ? "1" : "0");
    }
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        hal::config::SafeNvs::instance().writeStringSparse(NVS_NS, "learned_apps", serialized);
    });
    _apps_dirty_nvs.store(false);
}

void TvRemoteService::note_foreground_app_locked(const std::string& pkg)
{
    if (is_ignored_system_pkg(pkg)) return;

    // Check if already tracked
    for (size_t i = 0; i < _learned_apps.size(); ++i) {
        if (_learned_apps[i].package == pkg) {
            if (_learned_apps[i].pinned) return;  // Keep pinned order stable
            // Promote non-pinned app right after pinned items
            size_t insert_at = 0;
            while (insert_at < _learned_apps.size() && _learned_apps[insert_at].pinned) ++insert_at;
            if (i == insert_at) return;
            LearnedApp item = std::move(_learned_apps[i]);
            _learned_apps.erase(_learned_apps.begin() + static_cast<ptrdiff_t>(i));
            _learned_apps.insert(_learned_apps.begin() + static_cast<ptrdiff_t>(insert_at), std::move(item));
            _apps_dirty_nvs.store(true);
            _apps_version.fetch_add(1);
            return;
        }
    }

    LearnedApp la;
    la.package = pkg;
    la.label   = derive_label_from_pkg(pkg);
    la.pinned  = false;

    size_t insert_at = 0;
    while (insert_at < _learned_apps.size() && _learned_apps[insert_at].pinned) ++insert_at;
    _learned_apps.insert(_learned_apps.begin() + static_cast<ptrdiff_t>(insert_at), std::move(la));
    if (_learned_apps.size() > kMaxLearned) _learned_apps.pop_back();
    _apps_dirty_nvs.store(true);
    _apps_version.fetch_add(1);
}

void TvRemoteService::loadConfig()
{
    std::lock_guard<std::mutex> lk(_mtx);
    load_tvs_nvs_locked();
    load_apps_nvs_and_sd_locked();
    load_identity_from_nvs_locked();
    _apps_version.fetch_add(1);
}

void TvRemoteService::setTvIp(const std::string& ip, const std::string& name)
{
    addOrSelectTv(ip, name);
}

int TvRemoteService::addOrSelectTv(const std::string& ip, const std::string& name)
{
    std::string clean = community::trim(ip);
    if (clean.empty()) return -1;

    requestDisconnect();
    std::lock_guard<std::mutex> lk(_mtx);

    for (size_t i = 0; i < _tvs.size(); ++i) {
        if (_tvs[i].ip == clean) {
            if (!name.empty()) _tvs[i].name = sanitize_field(name);
            _active_tv_idx = static_cast<int>(i);
            _tv_power_on   = false;
            _tv_muted      = false;
            _tv_volume     = -1;
            _tv_volume_max = -1;
            _current_app.clear();
            save_tvs_nvs_locked();
            return _active_tv_idx;
        }
    }

    if (_tvs.size() >= kMaxSavedTvs) {
        // Replace oldest unpaired slot if full, otherwise replace last slot
        size_t victim = _tvs.size() - 1;
        for (size_t i = 0; i < _tvs.size(); ++i) {
            if (!_tvs[i].paired) {
                victim = i;
                break;
            }
        }
        _tvs.erase(_tvs.begin() + static_cast<ptrdiff_t>(victim));
    }

    TvDevice dev;
    dev.ip     = clean;
    dev.name   = name.empty() ? ("TV " + std::to_string(_tvs.size() + 1)) : sanitize_field(name);
    dev.paired = false;
    _tvs.push_back(std::move(dev));
    _active_tv_idx = static_cast<int>(_tvs.size()) - 1;
    _tv_power_on   = false;
    _tv_muted      = false;
    _tv_volume     = -1;
    _tv_volume_max = -1;
    _current_app.clear();
    save_tvs_nvs_locked();
    return _active_tv_idx;
}

bool TvRemoteService::renameActiveTv(const std::string& name)
{
    std::string clean = sanitize_field(name);
    if (clean.empty()) return false;
    std::lock_guard<std::mutex> lk(_mtx);
    if (_active_tv_idx < 0 || static_cast<size_t>(_active_tv_idx) >= _tvs.size()) return false;
    _tvs[_active_tv_idx].name = clean;
    save_tvs_nvs_locked();
    return true;
}

std::vector<TvRemoteService::TvDevice> TvRemoteService::getSavedTvs() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    return _tvs;
}

int TvRemoteService::getActiveTvIndex() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    return _active_tv_idx;
}

bool TvRemoteService::selectTv(int index)
{
    requestDisconnect();
    std::lock_guard<std::mutex> lk(_mtx);
    if (index < 0 || index >= static_cast<int>(_tvs.size())) return false;
    if (_active_tv_idx == index) return true;
    _active_tv_idx = index;
    _tv_power_on   = false;
    _tv_muted      = false;
    _tv_volume     = -1;
    _tv_volume_max = -1;
    _current_app.clear();
    save_tvs_nvs_locked();
    return true;
}

bool TvRemoteService::cycleNextTv(bool paired_only)
{
    int next_idx = -1;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_tvs.size() <= 1) return false;
        const int n = static_cast<int>(_tvs.size());
        for (int step = 1; step <= n; ++step) {
            int cand = (_active_tv_idx + step) % n;
            if (!paired_only || _tvs[cand].paired) {
                next_idx = cand;
                break;
            }
        }
    }
    return (next_idx >= 0) ? selectTv(next_idx) : false;
}

bool TvRemoteService::selectTvByQuery(const std::string& query, std::string& out_msg)
{
    std::string q = to_lower_str(community::trim(query));
    if (q.empty()) {
        out_msg = "Specify a TV name or number";
        return false;
    }

    int match_idx = -1;
    std::string match_label;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_tvs.empty()) {
            out_msg = "No TVs configured yet";
            return false;
        }
        // Check 1-based number ("1", "2", "3", "tv 2", "tv2")
        std::string digits;
        for (char c : q) {
            if (std::isdigit(static_cast<unsigned char>(c))) digits.push_back(c);
        }
        if (q.size() <= 5 && digits.size() == 1) {
            int idx = (digits[0] - '1');
            if (idx >= 0 && idx < static_cast<int>(_tvs.size())) {
                match_idx   = idx;
                match_label = _tvs[idx].name;
            }
        }
        if (match_idx < 0) {
            for (size_t i = 0; i < _tvs.size(); ++i) {
                std::string nm = to_lower_str(_tvs[i].name);
                if (nm == q || nm.find(q) != std::string::npos || _tvs[i].ip == q) {
                    match_idx   = static_cast<int>(i);
                    match_label = _tvs[i].name;
                    break;
                }
            }
        }
    }

    if (match_idx < 0) {
        out_msg = "TV '" + query + "' not found. " + listTvsSummary();
        return false;
    }
    selectTv(match_idx);
    out_msg = "Selected TV: " + match_label;
    return true;
}

bool TvRemoteService::removeTv(int index)
{
    cancelPairing();
    requestDisconnect();
    std::lock_guard<std::mutex> lk(_mtx);
    if (index < 0 || index >= static_cast<int>(_tvs.size())) return false;
    _tvs.erase(_tvs.begin() + index);
    if (_tvs.empty()) {
        _active_tv_idx = -1;
    } else if (_active_tv_idx >= static_cast<int>(_tvs.size())) {
        _active_tv_idx = static_cast<int>(_tvs.size()) - 1;
    }
    _tv_power_on   = false;
    _tv_muted      = false;
    _tv_volume     = -1;
    _tv_volume_max = -1;
    _current_app.clear();
    save_tvs_nvs_locked();
    return true;
}

std::string TvRemoteService::listTvsSummary() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_tvs.empty()) return "No TVs saved yet (open TV app -> SETUP)";
    std::string out = "Saved TVs: ";
    for (size_t i = 0; i < _tvs.size(); ++i) {
        if (i > 0) out += ", ";
        out += std::to_string(i + 1) + ") " + _tvs[i].name;
        if (static_cast<int>(i) == _active_tv_idx) out += " [active]";
        out += _tvs[i].paired ? " (paired)" : " (unpaired)";
    }
    return out;
}

std::vector<TvRemoteService::TvAppEntry> TvRemoteService::getAppCatalog() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    std::vector<TvAppEntry> out;
    std::vector<std::string> seen;

    auto is_seen = [&](const std::string& key) {
        std::string lo = to_lower_str(key);
        for (const auto& s : seen) {
            if (s == lo) return true;
        }
        return false;
    };
    auto mark_seen = [&](const std::string& a, const std::string& b) {
        if (!a.empty()) seen.push_back(to_lower_str(a));
        if (!b.empty()) seen.push_back(to_lower_str(b));
    };

    // 1. Manually imported or custom pinned apps (if present)
    for (const auto& e : _sd_apps) {
        if (is_seen(e.label) || (!e.package.empty() && is_seen(e.package))) continue;
        out.push_back(e);
        mark_seen(e.label, e.package);
    }

    // 2. Pinned + Auto-learned apps actually seen running on the user's TV
    for (const auto& la : _learned_apps) {
        if (is_seen(la.package) || is_seen(la.label)) continue;
        TvAppEntry e;
        e.label     = la.label;
        e.package   = la.package;
        e.link      = link_for_pkg(la.package);
        e.color     = color_for_pkg_or_label(la.package, la.label);
        e.installed = true;
        e.pinned    = la.pinned;
        out.push_back(std::move(e));
        mark_seen(la.label, la.package);
    }

    // 3. Built-in defaults underneath (deduplicated)
    for (const auto& k : kKnownApps) {
        if (!k.show_in_defaults) continue;
        if (is_seen(k.label) || is_seen(k.pkg_default)) continue;
        TvAppEntry e;
        e.label     = k.label;
        e.package   = k.pkg_default;
        e.link      = k.link;
        e.color     = k.color;
        e.installed = false;
        e.pinned    = false;
        out.push_back(std::move(e));
        mark_seen(k.label, k.pkg_default);
    }
    return out;
}

bool TvRemoteService::pinCurrentApp(std::string& out_msg)
{
    std::lock_guard<std::mutex> lk(_mtx);
    if (_current_app.empty() || is_ignored_system_pkg(_current_app)) {
        out_msg = "Open an app on TV first to pin it";
        return false;
    }

    const std::string pkg   = _current_app;
    const std::string label = derive_label_from_pkg(pkg);

    // Move or insert at the very front as pinned
    for (size_t i = 0; i < _learned_apps.size(); ++i) {
        if (_learned_apps[i].package == pkg) {
            _learned_apps.erase(_learned_apps.begin() + static_cast<ptrdiff_t>(i));
            break;
        }
    }
    _learned_apps.insert(_learned_apps.begin(), {pkg, label, true});
    if (_learned_apps.size() > kMaxLearned) _learned_apps.pop_back();
    save_learned_apps_nvs_locked();
    _apps_version.fetch_add(1);
    out_msg = "Pinned " + label + " to top of APPS";
    return true;
}

uint32_t TvRemoteService::getAppsVersion() const
{
    return _apps_version.load();
}

void TvRemoteService::flushLearnedApps()
{
    if (!_apps_dirty_nvs.load()) return;
    std::lock_guard<std::mutex> lk(_mtx);
    if (_apps_dirty_nvs.load()) {
        save_learned_apps_nvs_locked();
    }
}

std::string TvRemoteService::getTvIp() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    return _tv_ip;
}

bool TvRemoteService::isPaired() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    return _paired && !_tv_ip.empty() && !_cert_der.empty() && !_key_der.empty();
}

void TvRemoteService::clearPairing()
{
    cancelPairing();
    disconnect();
    std::lock_guard<std::mutex> lk(_mtx);
    if (_active_tv_idx >= 0 && _active_tv_idx < static_cast<int>(_tvs.size())) {
        _tvs[_active_tv_idx].paired = false;
    }
    save_tvs_nvs_locked();
}

/* -------------------------------------------------------------------------- */
/*                     Client RSA-2048 X.509 Identity                         */
/* -------------------------------------------------------------------------- */

bool TvRemoteService::load_identity_from_nvs_locked()
{
    if (!_cert_der.empty() && !_key_der.empty()) return true;

    bool ok = false;
    std::vector<uint8_t> cbuf, kbuf;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        nvs_handle_t h{};
        if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return;

        size_t clen = 0, klen = 0;
        if (nvs_get_blob(h, "cert_der", nullptr, &clen) == ESP_OK && clen > 200 && clen < 4096 &&
            nvs_get_blob(h, "key_der", nullptr, &klen) == ESP_OK && klen > 200 && klen < 4096) {
            cbuf.resize(clen);
            kbuf.resize(klen);
            if (nvs_get_blob(h, "cert_der", cbuf.data(), &clen) == ESP_OK &&
                nvs_get_blob(h, "key_der", kbuf.data(), &klen) == ESP_OK) {
                ok = true;
            }
        }
        nvs_close(h);
    });
    if (ok) {
        _cert_der.swap(cbuf);
        _key_der.swap(kbuf);
    }
    return ok;
}

bool TvRemoteService::generate_and_save_identity(std::vector<uint8_t>& out_cert, std::vector<uint8_t>& out_key,
                                                 std::string& out_err)
{
    mclog::tagInfo(TAG, "Generating RSA-2048 client cert for Android TV pairing...");

    psa_status_t st = psa_crypto_init();
    if (st != PSA_SUCCESS) {
        out_err = "PSA crypto init failed";
        return false;
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
    psa_set_key_bits(&attr, 2048);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_EXPORT | PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256));

    psa_key_id_t kid = 0;
    st               = psa_generate_key(&attr, &kid);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) {
        out_err = "RSA-2048 keygen failed (" + std::to_string(static_cast<int>(st)) + ")";
        return false;
    }

    std::vector<uint8_t> key_der(1600), pub_der(512);
    size_t key_len = 0, pub_len = 0;
    st = psa_export_key(kid, key_der.data(), key_der.size(), &key_len);
    if (st == PSA_SUCCESS) st = psa_export_public_key(kid, pub_der.data(), pub_der.size(), &pub_len);
    if (st != PSA_SUCCESS) {
        psa_destroy_key(kid);
        out_err = "RSA export failed";
        return false;
    }
    key_der.resize(key_len);
    pub_der.resize(pub_len);

    // Build ASN.1 DER X.509 v3 TBSCertificate (CN=StackChan, valid 2025..2045)
    static constexpr uint8_t kVerV3[] = {0xA0, 0x03, 0x02, 0x01, 0x02};
    static constexpr uint8_t kAlgSha256Rsa[] = {
        0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x0B, 0x05, 0x00};
    static constexpr uint8_t kAlgRsaEnc[] = {
        0x30, 0x0D, 0x06, 0x09, 0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01, 0x05, 0x00};
    static constexpr uint8_t kOidCn[] = {0x06, 0x03, 0x55, 0x04, 0x03};

    uint32_t rnd    = esp_random() & 0x7FFFFFFFU;
    uint8_t ser[4]  = {static_cast<uint8_t>((rnd >> 24) | 0x01), static_cast<uint8_t>(rnd >> 16),
                       static_cast<uint8_t>(rnd >> 8), static_cast<uint8_t>(rnd)};
    auto ser_der    = der_tlv(0x02, ser, 4);

    // Subject & Issuer: SEQUENCE { SET { SEQUENCE { OID CN, UTF8String "StackChan" } } }
    std::vector<uint8_t> atv(kOidCn, kOidCn + sizeof(kOidCn));
    const char* cn = "StackChan";
    der_append(atv, der_tlv(0x0C, reinterpret_cast<const uint8_t*>(cn), std::strlen(cn)));
    auto name_der = der_tlv(0x30, der_tlv(0x31, der_tlv(0x30, atv)));

    // Validity: 2025-01-01 to 2045-01-01 (UTCTime)
    const char* t0 = "250101000000Z";
    const char* t1 = "450101000000Z";
    std::vector<uint8_t> val_body;
    der_append(val_body, der_tlv(0x17, reinterpret_cast<const uint8_t*>(t0), std::strlen(t0)));
    der_append(val_body, der_tlv(0x17, reinterpret_cast<const uint8_t*>(t1), std::strlen(t1)));
    auto validity_der = der_tlv(0x30, val_body);

    // SubjectPublicKeyInfo: SEQUENCE { algRsaEnc, BIT STRING (pub_der) }
    std::vector<uint8_t> spki_body(kAlgRsaEnc, kAlgRsaEnc + sizeof(kAlgRsaEnc));
    der_append(spki_body, der_bitstring(pub_der.data(), pub_der.size()));
    auto spki_der = der_tlv(0x30, spki_body);

    std::vector<uint8_t> tbs_body;
    tbs_body.insert(tbs_body.end(), kVerV3, kVerV3 + sizeof(kVerV3));
    der_append(tbs_body, ser_der);
    tbs_body.insert(tbs_body.end(), kAlgSha256Rsa, kAlgSha256Rsa + sizeof(kAlgSha256Rsa));
    der_append(tbs_body, name_der);
    der_append(tbs_body, validity_der);
    der_append(tbs_body, name_der);
    der_append(tbs_body, spki_der);
    auto tbs_der = der_tlv(0x30, tbs_body);

    uint8_t sig[256] = {};
    size_t sig_len   = 0;
    st = psa_sign_message(kid, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_256), tbs_der.data(), tbs_der.size(), sig,
                          sizeof(sig), &sig_len);
    psa_destroy_key(kid);
    if (st != PSA_SUCCESS) {
        out_err = "Cert signing failed";
        return false;
    }

    std::vector<uint8_t> cert_body;
    der_append(cert_body, tbs_der);
    cert_body.insert(cert_body.end(), kAlgSha256Rsa, kAlgSha256Rsa + sizeof(kAlgSha256Rsa));
    der_append(cert_body, der_bitstring(sig, sig_len));
    auto cert_der = der_tlv(0x30, cert_body);

    // Self-verify both cert & key with MbedTLS before saving
    mbedtls_x509_crt chk_crt;
    mbedtls_pk_context chk_pk;
    mbedtls_x509_crt_init(&chk_crt);
    mbedtls_pk_init(&chk_pk);
    int r1 = mbedtls_x509_crt_parse_der(&chk_crt, cert_der.data(), cert_der.size());
    int r2 = mbedtls_pk_parse_key(&chk_pk, key_der.data(), key_der.size(), nullptr, 0);
    mbedtls_x509_crt_free(&chk_crt);
    mbedtls_pk_free(&chk_pk);
    if (r1 != 0 || r2 != 0) {
        out_err = "Self-cert parse check failed";
        return false;
    }

    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        nvs_handle_t h{};
        if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_blob(h, "cert_der", cert_der.data(), cert_der.size());
            nvs_set_blob(h, "key_der", key_der.data(), key_der.size());
            nvs_commit(h);
            nvs_close(h);
        }
    });

    out_cert.swap(cert_der);
    out_key.swap(key_der);
    mclog::tagInfo(TAG, "Generated client cert ({} B) and key ({} B)", out_cert.size(), out_key.size());
    return true;
}

bool TvRemoteService::ensure_client_identity(std::string& out_err)
{
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (load_identity_from_nvs_locked()) return true;
    }

    // Generate RSA-2048 identity without holding _mtx so UI getStatus() never stalls
    std::vector<uint8_t> new_cert, new_key;
    if (!generate_and_save_identity(new_cert, new_key, out_err)) return false;

    std::lock_guard<std::mutex> lk(_mtx);
    _cert_der.swap(new_cert);
    _key_der.swap(new_key);
    return true;
}

/* -------------------------------------------------------------------------- */
/*                           TLS Transport Helpers                            */
/* -------------------------------------------------------------------------- */

bool TvRemoteService::tls_connect(TlsSession& sess, const std::string& ip, uint16_t port, int timeout_ms,
                                  std::string& out_err)
{
    sess.close();
    if (!WifiManager::GetInstance().IsConnected()) {
        out_err = "Wi-Fi not connected";
        return false;
    }
    if (ip.empty()) {
        out_err = "TV IP not configured";
        return false;
    }

    std::vector<uint8_t> cert_copy, key_copy;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        cert_copy = _cert_der;
        key_copy  = _key_der;
    }
    if (cert_copy.empty() || key_copy.empty()) {
        out_err = "Client certificate missing";
        return false;
    }

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) {
        out_err = "Socket create failed";
        return false;
    }

    // Non-blocking connect with timeout so unreachable TV never stalls UI/voice
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    sockaddr_in addr = {};
    addr.sin_family  = AF_INET;
    addr.sin_port    = htons(port);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        out_err = "Invalid TV IP address";
        return false;
    }

    int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        ::close(fd);
        out_err = "TV unreachable (port " + std::to_string(port) + ")";
        return false;
    }
    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {.tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000};
        int sel           = select(fd + 1, nullptr, &wfds, nullptr, &tv);
        int so_err        = 0;
        socklen_t slen    = sizeof(so_err);
        if (sel <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
            ::close(fd);
            out_err = "TV connection timed out (" + ip + ":" + std::to_string(port) + ")";
            return false;
        }
    }

    // Restore blocking mode + TCP_NODELAY + send timeout
    fcntl(fd, F_SETFL, flags);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval stv = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    sess.fd = fd;

    if (mbedtls_x509_crt_parse_der(&sess.client_crt, cert_copy.data(), cert_copy.size()) != 0 ||
        mbedtls_pk_parse_key(&sess.client_key, key_copy.data(), key_copy.size(), nullptr, 0) != 0) {
        sess.close();
        out_err = "Client cert/key load failed";
        return false;
    }

    if (mbedtls_ssl_config_defaults(&sess.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        sess.close();
        out_err = "TLS config failed";
        return false;
    }

    mbedtls_ssl_conf_authmode(&sess.conf, MBEDTLS_SSL_VERIFY_OPTIONAL);
    mbedtls_ssl_conf_verify(&sess.conf, capture_peer_pk_cb, &sess.peer_pk_raw);
    mbedtls_ssl_conf_read_timeout(&sess.conf, static_cast<uint32_t>(timeout_ms));
    if (mbedtls_ssl_conf_own_cert(&sess.conf, &sess.client_crt, &sess.client_key) != 0 ||
        mbedtls_ssl_setup(&sess.ssl, &sess.conf) != 0) {
        sess.close();
        out_err = "TLS setup failed";
        return false;
    }

    mbedtls_ssl_set_bio(&sess.ssl, &sess.fd, lwip_bio_send, lwip_bio_recv, lwip_bio_recv_timeout);

    int ret = 0;
    while ((ret = mbedtls_ssl_handshake(&sess.ssl)) != 0) {
        if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        mclog::tagWarn(TAG, "TLS handshake failed on {}:{} (-0x{:04X})", ip, port, -ret);
        sess.close();
        out_err = (port == kRemotePort) ? "TV rejected cert (pair TV again)" : "TLS handshake failed";
        return false;
    }

    sess.initialized = true;
    return true;
}

void TvRemoteService::tls_close(TlsSession& sess)
{
    sess.close();
}

bool TvRemoteService::tls_send_pb(TlsSession& sess, const std::vector<uint8_t>& payload)
{
    if (!sess.initialized) return false;
    std::vector<uint8_t> framed;
    framed.reserve(payload.size() + 5);
    pb_varint(framed, payload.size());
    framed.insert(framed.end(), payload.begin(), payload.end());

    size_t sent = 0;
    while (sent < framed.size()) {
        int r = mbedtls_ssl_write(&sess.ssl, framed.data() + sent, framed.size() - sent);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (r <= 0) return false;
        sent += static_cast<size_t>(r);
    }
    return true;
}

TvRemoteService::RecvResult TvRemoteService::tls_recv_pb(TlsSession& sess, std::vector<uint8_t>& out_payload,
                                                         int timeout_ms)
{
    if (!sess.initialized) return RecvResult::Error;
    mbedtls_ssl_conf_read_timeout(&sess.conf, static_cast<uint32_t>(timeout_ms));

    // Read varint length prefix (1..4 bytes)
    uint64_t msg_len = 0;
    int shift        = 0;
    while (shift < 28) {
        uint8_t b = 0;
        int r     = mbedtls_ssl_read(&sess.ssl, &b, 1);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (r == MBEDTLS_ERR_SSL_TIMEOUT) return (shift == 0) ? RecvResult::Timeout : RecvResult::Error;
        if (r <= 0) return RecvResult::Error;  // EOF (0), PEER_CLOSE_NOTIFY, or fatal TLS/socket error
        msg_len |= static_cast<uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) break;
        shift += 7;
    }
    if (msg_len == 0 || msg_len > 32768) return RecvResult::Error;

    out_payload.resize(static_cast<size_t>(msg_len));
    size_t got = 0;
    while (got < out_payload.size()) {
        int r = mbedtls_ssl_read(&sess.ssl, out_payload.data() + got, out_payload.size() - got);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (r <= 0) return RecvResult::Error;
        got += static_cast<size_t>(r);
    }
    return RecvResult::Ok;
}

/* -------------------------------------------------------------------------- */
/*                     mDNS Discovery (_androidtvremote2)                     */
/* -------------------------------------------------------------------------- */

std::vector<TvRemoteService::DiscoveredTv> TvRemoteService::discoverTvs(int timeout_ms)
{
    std::vector<DiscoveredTv> found;
    if (!WifiManager::GetInstance().IsConnected()) return found;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) return found;

    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    // RFC 6762 PTR query for `_androidtvremote2._tcp.local` with QU (unicast reply = 0x8001)
    static constexpr uint8_t kMdnsQuery[] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        17,   '_',  'a',  'n',  'd',  'r',  'o',  'i',  'd',  't',  'v',  'r',  'e',  'm', 'o', 't', 'e', '2',
        4,    '_',  't',  'c',  'p',
        5,    'l',  'o',  'c',  'a',  'l',
        0x00, 0x00, 0x0C, 0x80, 0x01,  // TYPE=PTR(12), CLASS=IN|QU(0x8001)
    };

    sockaddr_in mcast      = {};
    mcast.sin_family       = AF_INET;
    mcast.sin_port         = htons(5353);
    mcast.sin_addr.s_addr  = inet_addr("224.0.0.251");

    sendto(sock, kMdnsQuery, sizeof(kMdnsQuery), 0, reinterpret_cast<sockaddr*>(&mcast), sizeof(mcast));

    std::vector<uint8_t> rx(1500);
    std::map<std::string, std::string> ip_to_name;
    uint32_t t0       = GetHAL().millis();
    bool resent_query = false;

    while (static_cast<int>(GetHAL().millis() - t0) < timeout_ms) {
        if (!resent_query && static_cast<int>(GetHAL().millis() - t0) >= 450) {
            resent_query = true;
            sendto(sock, kMdnsQuery, sizeof(kMdnsQuery), 0, reinterpret_cast<sockaddr*>(&mcast), sizeof(mcast));
        }
        sockaddr_in src = {};
        socklen_t slen  = sizeof(src);
        int n           = recvfrom(sock, rx.data(), rx.size(), 0, reinterpret_cast<sockaddr*>(&src), &slen);
        if (n < 12) continue;

        char sender_ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &src.sin_addr, sender_ip, sizeof(sender_ip));
        std::string ip_str(sender_ip);

        uint16_t qd = (rx[4] << 8) | rx[5];
        uint16_t an = (rx[6] << 8) | rx[7];
        uint16_t ns = (rx[8] << 8) | rx[9];
        uint16_t ar = (rx[10] << 8) | rx[11];

        size_t pos = 12;
        std::string nm;
        for (uint16_t i = 0; i < qd; ++i) {
            if (!dns_read_name(rx.data(), n, pos, nm) || pos + 4 > static_cast<size_t>(n)) break;
            pos += 4;
        }

        std::string best_name;
        std::string rec_ip = ip_str;
        uint32_t total_rr  = an + ns + ar;
        for (uint32_t i = 0; i < total_rr && pos < static_cast<size_t>(n); ++i) {
            if (!dns_read_name(rx.data(), n, pos, nm) || pos + 10 > static_cast<size_t>(n)) break;
            uint16_t rtype = (rx[pos] << 8) | rx[pos + 1];
            uint16_t rdlen = (rx[pos + 8] << 8) | rx[pos + 9];
            pos += 10;
            if (pos + rdlen > static_cast<size_t>(n)) break;

            if (rtype == 12) {  // PTR -> instance name before ._androidtvremote2
                size_t p2 = pos;
                std::string target;
                if (dns_read_name(rx.data(), n, p2, target)) {
                    auto dot = target.find("._androidtvremote2");
                    if (dot != std::string::npos && dot > 0) best_name = target.substr(0, dot);
                }
            } else if (rtype == 1 && rdlen == 4) {  // A record
                char buf[INET_ADDRSTRLEN];
                std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u", rx[pos], rx[pos + 1], rx[pos + 2], rx[pos + 3]);
                rec_ip = buf;
            }
            pos += rdlen;
        }

        if (!rec_ip.empty() && rec_ip != "0.0.0.0") {
            if (ip_to_name.find(rec_ip) == ip_to_name.end() || !best_name.empty()) {
                ip_to_name[rec_ip] = best_name.empty() ? ("Android TV " + rec_ip) : best_name;
            }
        }
    }

    ::close(sock);
    for (const auto& kv : ip_to_name) {
        found.push_back({kv.second, kv.first});
    }
    mclog::tagInfo(TAG, "mDNS discovered {} Android TV(s)", found.size());
    return found;
}

/* -------------------------------------------------------------------------- */
/*                     Polo Pairing Protocol v2 (Port 6467)                   */
/* -------------------------------------------------------------------------- */

bool TvRemoteService::startPairing(const std::string& ip, std::string& out_msg)
{
    cancelPairing();
    disconnect();

    std::string target = community::trim(ip);
    if (target.empty()) target = getTvIp();
    if (target.empty()) {
        out_msg = "Enter TV IP first";
        return false;
    }

    if (!ensure_client_identity(out_msg)) return false;

    auto* sess = new TlsSession();
    if (!tls_connect(*sess, target, kPairPort, 5000, out_msg)) {
        delete sess;
        return false;
    }

    // Save server's SubjectPublicKeyInfo (`pk_raw`) captured during TLS handshake for SHA-256 PIN verification
    std::vector<uint8_t> server_pk = sess->peer_pk_raw;
    if (server_pk.empty()) {
        if (const mbedtls_x509_crt* peer = mbedtls_ssl_get_peer_cert(&sess->ssl);
            peer && peer->pk_raw.p && peer->pk_raw.len > 0) {
            server_pk.assign(peer->pk_raw.p, peer->pk_raw.p + peer->pk_raw.len);
        }
    }
    if (server_pk.empty()) {
        delete sess;
        out_msg = "No server certificate from TV";
        return false;
    }

    // 1. Send OuterMessage { protocol_version=2, status=200, pairing_request={ "atvremote", "StackChan" } }
    std::vector<uint8_t> req, outer;
    pb_tag_str(req, 1, "atvremote");
    pb_tag_str(req, 2, "StackChan");
    pb_tag_varint(outer, 1, 2);
    pb_tag_varint(outer, 2, 200);
    pb_tag_msg(outer, 10, req);
    if (!tls_send_pb(*sess, outer)) {
        delete sess;
        out_msg = "Failed to send pairing request";
        return false;
    }

    // Drive handshake: PairingRequestAck(11) -> Options(20) -> Options(20) -> Configuration(30) -> ConfigurationAck(31)
    bool config_acked = false;
    std::vector<uint8_t> rx;
    for (int step = 0; step < 6 && !config_acked; ++step) {
        if (tls_recv_pb(*sess, rx, 6000) != RecvResult::Ok) {
            delete sess;
            out_msg = "TV did not respond to pairing";
            return false;
        }
        size_t pos      = 0;
        uint64_t status = 0;
        bool has_ack11 = false, has_opt20 = false, has_ack31 = false;
        PbField f;
        while (pb_next(rx.data(), rx.size(), pos, f)) {
            if (f.num == 2) status = f.varint_val;
            else if (f.num == 11) has_ack11 = true;
            else if (f.num == 20) has_opt20 = true;
            else if (f.num == 31) has_ack31 = true;
        }
        if (status != 200) {
            delete sess;
            out_msg = "TV pairing error status " + std::to_string(status);
            return false;
        }

        if (has_ack11) {
            std::vector<uint8_t> enc, opts, msg;
            pb_tag_varint(enc, 1, 3);  // ENCODING_TYPE_HEXADECIMAL
            pb_tag_varint(enc, 2, 6);  // 6 hex symbols
            pb_tag_msg(opts, 1, enc);
            pb_tag_varint(opts, 3, 1);  // ROLE_TYPE_INPUT
            pb_tag_varint(msg, 1, 2);
            pb_tag_varint(msg, 2, 200);
            pb_tag_msg(msg, 20, opts);
            if (!tls_send_pb(*sess, msg)) {
                delete sess;
                out_msg = "Failed to send pairing options";
                return false;
            }
        } else if (has_opt20) {
            std::vector<uint8_t> enc, cfg, msg;
            pb_tag_varint(enc, 1, 3);
            pb_tag_varint(enc, 2, 6);
            pb_tag_msg(cfg, 1, enc);
            pb_tag_varint(cfg, 2, 1);  // ROLE_TYPE_INPUT
            pb_tag_varint(msg, 1, 2);
            pb_tag_varint(msg, 2, 200);
            pb_tag_msg(msg, 30, cfg);
            if (!tls_send_pb(*sess, msg)) {
                delete sess;
                out_msg = "Failed to send pairing config";
                return false;
            }
        } else if (has_ack31) {
            config_acked = true;
        }
    }

    if (!config_acked) {
        delete sess;
        out_msg = "Pairing handshake incomplete";
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(_mtx);
        _pair_sess          = sess;
        _pair_server_pk_raw = std::move(server_pk);
        _tv_ip              = target;
    }

    out_msg = "Enter 6-char PIN shown on TV";
    mclog::tagInfo(TAG, "Pairing PIN displayed on TV {}", target);
    return true;
}

bool TvRemoteService::finishPairing(const std::string& pin_hex, std::string& out_msg)
{
    std::string pin = community::trim(pin_hex);
    if (pin.size() != 6) {
        out_msg = "PIN must be 6 hex characters";
        return false;
    }
    std::vector<uint8_t> pin_bytes;
    if (!parse_hex_bytes(pin, pin_bytes) || pin_bytes.size() != 3) {
        out_msg = "PIN must contain 0-9 / A-F only";
        return false;
    }

    TlsSession* sess = nullptr;
    std::vector<uint8_t> server_pk, client_cert_der;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        sess            = _pair_sess;
        server_pk       = _pair_server_pk_raw;
        client_cert_der = _cert_der;
    }
    if (!sess || !sess->initialized) {
        out_msg = "Pairing session expired; tap PAIR TV again";
        return false;
    }

    // Extract client & server RSA (modulus, exponent)
    mbedtls_x509_crt cli_crt;
    mbedtls_x509_crt_init(&cli_crt);
    bool cli_ok = (mbedtls_x509_crt_parse_der(&cli_crt, client_cert_der.data(), client_cert_der.size()) == 0);
    std::vector<uint8_t> cn, ce, sn, se;
    bool rsa_ok = cli_ok && extract_rsa_from_spki(cli_crt.pk_raw.p, cli_crt.pk_raw.len, cn, ce) &&
                  extract_rsa_from_spki(server_pk.data(), server_pk.size(), sn, se);
    mbedtls_x509_crt_free(&cli_crt);
    if (!rsa_ok) {
        cancelPairing();
        out_msg = "Failed to extract RSA public keys";
        return false;
    }

    // SHA-256(client_n || client_e || server_n || server_e || pin_bytes[1..2])
    std::vector<uint8_t> pre;
    pre.reserve(cn.size() + ce.size() + sn.size() + se.size() + 2);
    pre.insert(pre.end(), cn.begin(), cn.end());
    pre.insert(pre.end(), ce.begin(), ce.end());
    pre.insert(pre.end(), sn.begin(), sn.end());
    pre.insert(pre.end(), se.begin(), se.end());
    pre.push_back(pin_bytes[1]);
    pre.push_back(pin_bytes[2]);

    uint8_t hash[32] = {};
    size_t hash_len  = 0;
    if (psa_hash_compute(PSA_ALG_SHA_256, pre.data(), pre.size(), hash, sizeof(hash), &hash_len) != PSA_SUCCESS ||
        hash_len != 32) {
        cancelPairing();
        out_msg = "SHA-256 computation failed";
        return false;
    }

    if (hash[0] != pin_bytes[0]) {
        out_msg = "Wrong PIN! Check code on TV and retry";
        return false;
    }

    std::vector<uint8_t> sec, outer;
    pb_tag_bytes(sec, 1, hash, 32);
    pb_tag_varint(outer, 1, 2);
    pb_tag_varint(outer, 2, 200);
    pb_tag_msg(outer, 40, sec);

    bool ok = tls_send_pb(*sess, outer);
    std::vector<uint8_t> rx;
    if (ok) ok = (tls_recv_pb(*sess, rx, 6000) == RecvResult::Ok);

    bool secret_acked = false;
    if (ok) {
        size_t pos      = 0;
        uint64_t status = 0;
        PbField f;
        while (pb_next(rx.data(), rx.size(), pos, f)) {
            if (f.num == 2) status = f.varint_val;
            else if (f.num == 41) secret_acked = true;
        }
        secret_acked = secret_acked && (status == 200);
    }

    cancelPairing();
    if (!secret_acked) {
        out_msg = "TV rejected pairing secret";
        return false;
    }

    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_active_tv_idx >= 0 && _active_tv_idx < static_cast<int>(_tvs.size()) && _tvs[_active_tv_idx].ip == _tv_ip) {
            _tvs[_active_tv_idx].paired = true;
        } else if (!_tv_ip.empty()) {
            bool matched = false;
            for (size_t i = 0; i < _tvs.size(); ++i) {
                if (_tvs[i].ip == _tv_ip) {
                    _tvs[i].paired = true;
                    _active_tv_idx = static_cast<int>(i);
                    matched        = true;
                    break;
                }
            }
            if (!matched && _tvs.size() < kMaxSavedTvs) {
                _tvs.push_back({_tv_ip, _tv_name.empty() ? ("TV " + std::to_string(_tvs.size() + 1)) : _tv_name, true});
                _active_tv_idx = static_cast<int>(_tvs.size()) - 1;
            }
        }
        save_tvs_nvs_locked();
    }

    out_msg = "TV paired successfully!";
    mclog::tagInfo(TAG, "Android TV paired and saved in NVS");
    return true;
}

void TvRemoteService::cancelPairing()
{
    TlsSession* sess = nullptr;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        sess       = _pair_sess;
        _pair_sess = nullptr;
        _pair_server_pk_raw.clear();
    }
    delete sess;
}

/* -------------------------------------------------------------------------- */
/*                   Remote Control Protocol v2 (Port 6466)                   */
/* -------------------------------------------------------------------------- */

void TvRemoteService::requestDisconnect()
{
    _remote_running.store(false);
    _remote_ready.store(false);
}

void TvRemoteService::disconnect()
{
    std::lock_guard<std::mutex> iolk(_io_mtx);
    stop_remote_session_locked();
    flushLearnedApps();
}

void TvRemoteService::stop_remote_session_locked()
{
    _remote_running.store(false);
    _remote_ready.store(false);
    for (int i = 0; i < 80 && !_remote_exited.load(); ++i) {
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(25)));
    }
    std::lock_guard<std::mutex> txlk(_tx_mtx);
    _tx_queue.clear();
}

bool TvRemoteService::ensure_remote_connected(std::string& out_err)
{
    if (_remote_running.load() && _remote_ready.load() && !_remote_exited.load()) {
        _last_activity_ms.store(GetHAL().millis());
        return true;
    }

    stop_remote_session_locked();

    std::string ip;
    bool paired = false;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        ip     = _tv_ip;
        paired = _paired;
    }
    if (ip.empty()) {
        out_err = "TV not configured (open TV app -> SETUP)";
        return false;
    }
    if (!paired) {
        out_err = "TV not paired yet (open TV app -> SETUP -> PAIR TV)";
        return false;
    }
    if (!ensure_client_identity(out_err)) return false;

    {
        std::lock_guard<std::mutex> lk(_mtx);
        _connect_ip = ip;
        _connect_err.clear();
    }
    {
        std::lock_guard<std::mutex> txlk(_tx_mtx);
        _tx_queue.clear();
    }
    _active_features  = WANT_FEATURES;
    _remote_ready     = false;
    _tx_failed        = false;
    _remote_running   = true;
    _remote_exited    = false;
    _last_activity_ms = GetHAL().millis();

    // Single-owner task for entire TLS lifecycle (connect + RX + TX) on 8 KB PSRAM stack
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(remote_rx_task_entry, "tv_rx", 8192, this, 3, nullptr, 0,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) ok = xTaskCreatePinnedToCore(remote_rx_task_entry, "tv_rx", 6144, this, 3, nullptr, 0);
    if (ok != pdPASS) {
        _remote_running = false;
        _remote_exited  = true;
        out_err         = "Failed to start TV task";
        return false;
    }

    // Wait up to 6.5 s for TCP + TLS handshake + RemoteConfigure/SetActive/Start
    uint32_t t0 = GetHAL().millis();
    while (_remote_running.load() && !_remote_ready.load() && !_remote_exited.load() && (GetHAL().millis() - t0) < 6500U) {
        vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
    }

    if (!_remote_ready.load()) {
        stop_remote_session_locked();
        std::lock_guard<std::mutex> lk(_mtx);
        out_err     = _connect_err.empty() ? "TV handshake timed out (is TV awake/paired?)" : _connect_err;
        _last_error = out_err;
        return false;
    }

    _last_activity_ms.store(GetHAL().millis());
    try_learn_active_mac_from_arp();
    return true;
}

void TvRemoteService::try_learn_active_mac_from_arp()
{
    std::string ip;
    int idx = -1;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_active_tv_idx < 0 || static_cast<size_t>(_active_tv_idx) >= _tvs.size()) return;
        if (!_tvs[_active_tv_idx].mac.empty()) return;
        ip  = _tvs[_active_tv_idx].ip;
        idx = _active_tv_idx;
    }
    if (ip.empty()) return;

    ip4_addr_t target_ip{};
    if (!ip4addr_aton(ip.c_str(), &target_ip)) return;

    uint8_t mac_bytes[6] = {};
    bool found           = false;
    LOCK_TCPIP_CORE();
    for (struct netif* nf = netif_list; nf != nullptr && !found; nf = nf->next) {
        struct eth_addr* eth_ret = nullptr;
        const ip4_addr_t* ip_ret = nullptr;
        if (etharp_find_addr(nf, &target_ip, &eth_ret, &ip_ret) >= 0 && eth_ret != nullptr) {
            std::memcpy(mac_bytes, eth_ret->addr, 6);
            found = true;
        }
    }
    UNLOCK_TCPIP_CORE();

    if (!found) return;
    char mac_buf[20];
    std::snprintf(mac_buf, sizeof(mac_buf), "%02X:%02X:%02X:%02X:%02X:%02X", mac_bytes[0], mac_bytes[1], mac_bytes[2],
                  mac_bytes[3], mac_bytes[4], mac_bytes[5]);

    std::lock_guard<std::mutex> lk(_mtx);
    if (idx >= 0 && static_cast<size_t>(idx) < _tvs.size() && _tvs[idx].ip == ip && _tvs[idx].mac.empty()) {
        _tvs[idx].mac = mac_buf;
        save_tvs_nvs_locked();
        mclog::tagInfo(TAG, "Auto-learned TV MAC via ARP: {} -> {}", ip, mac_buf);
    }
}

bool TvRemoteService::enqueue_tx_and_wait(std::vector<TxItem>&& items, std::string& out_err)
{
    if (items.empty()) return true;

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (!ensure_remote_connected(out_err)) return false;

        uint32_t target_seq = 0;
        {
            std::lock_guard<std::mutex> txlk(_tx_mtx);
            for (const auto& it : items) {
                TxItem copy = it;
                copy.seq    = ++_tx_next_seq;
                target_seq  = copy.seq;
                _tx_queue.push_back(std::move(copy));
            }
        }
        _last_activity_ms.store(GetHAL().millis());

        uint32_t t0 = GetHAL().millis();
        while (_remote_running.load() && !_remote_exited.load() && !_tx_failed.load() &&
               _tx_done_seq.load() < target_seq && (GetHAL().millis() - t0) < 3500U) {
            vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(20)));
        }

        if (_tx_done_seq.load() >= target_seq && !_tx_failed.load()) {
            return true;
        }

        // Session dropped mid-flight (e.g., TV closed idle TCP); reconnect cleanly and retry once
        stop_remote_session_locked();
        if (attempt == 1) {
            out_err = "TV connection lost";
            return false;
        }
    }
    return false;
}

void TvRemoteService::remote_rx_task_entry(void* arg)
{
    static_cast<TvRemoteService*>(arg)->remote_rx_task_loop();
    vTaskDelete(nullptr);
}

void TvRemoteService::remote_rx_task_loop()
{
    std::string ip;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        ip = _connect_ip;
    }

    auto sess = std::make_unique<TlsSession>();
    std::string conn_err;
    if (!_remote_running.load() || !tls_connect(*sess, ip, kRemotePort, 4000, conn_err)) {
        {
            std::lock_guard<std::mutex> lk(_mtx);
            _connect_err = conn_err;
        }
        _remote_running.store(false);
        _remote_ready.store(false);
        _remote_exited.store(true);
        return;
    }

    std::vector<uint8_t> rx;
    while (_remote_running.load() && sess && sess->initialized && sess->fd >= 0) {
        if ((GetHAL().millis() - _last_activity_ms.load()) >= IDLE_CLOSE_MS) {
            mclog::tagInfo(TAG, "Auto-closing idle TV TLS session");
            break;
        }

        // 1. Drain one queued outbound frame (single-threaded MbedTLS write!)
        TxItem tx_item;
        bool has_tx = false;
        {
            std::lock_guard<std::mutex> txlk(_tx_mtx);
            if (!_tx_queue.empty()) {
                tx_item = std::move(_tx_queue.front());
                _tx_queue.pop_front();
                has_tx = true;
            }
        }
        if (has_tx) {
            if (!tls_send_pb(*sess, tx_item.payload)) {
                mclog::tagWarn(TAG, "TV TLS write failed; closing session");
                _tx_failed.store(true);
                break;
            }
            _last_activity_ms.store(GetHAL().millis());
            _tx_done_seq.store(tx_item.seq);
            if (tx_item.delay_after_ms > 0) {
                vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(tx_item.delay_after_ms)));
            }
            continue;
        }

        // 2. Poll socket cleanly (25 ms) so TX stays snappy and FreeRTOS never starves
        bool readable = (mbedtls_ssl_get_bytes_avail(&sess->ssl) > 0);
        if (!readable) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(sess->fd, &rfds);
            struct timeval tv = {.tv_sec = 0, .tv_usec = 25000};
            int sel           = select(sess->fd + 1, &rfds, nullptr, nullptr, &tv);
            if (sel < 0) {
                mclog::tagWarn(TAG, "TV socket select error ({})", errno);
                break;
            }
            readable = (sel > 0);
        }

        if (!readable) continue;

        // 3. Read one Protobuf frame (immediately break on EOF / peer close / TLS error!)
        RecvResult rr = tls_recv_pb(*sess, rx, 1000);
        if (rr == RecvResult::Ok) {
            handle_remote_message(*sess, rx.data(), rx.size());
        } else if (rr == RecvResult::Error) {
            mclog::tagInfo(TAG, "TV closed remote TLS session");
            break;
        }
    }

    _remote_running.store(false);
    _remote_ready.store(false);
    {
        std::lock_guard<std::mutex> txlk(_tx_mtx);
        _tx_queue.clear();
    }
    sess.reset();
    _remote_exited.store(true);
}

void TvRemoteService::handle_remote_message(TlsSession& sess, const uint8_t* data, size_t len)
{
    size_t pos = 0;
    PbField f;
    while (pb_next(data, len, pos, f)) {
        if (f.num == 1 && f.wire == 2) {  // remote_configure
            size_t p2   = 0;
            int tv_feat = WANT_FEATURES;
            PbField cf;
            while (pb_next(f.bytes, f.bytes_len, p2, cf)) {
                if (cf.num == 1) tv_feat = static_cast<int>(cf.varint_val);
            }
            _active_features = WANT_FEATURES & tv_feat;

            std::vector<uint8_t> dinfo, cfg, reply;
            pb_tag_varint(dinfo, 3, 1);
            pb_tag_str(dinfo, 4, "1");
            pb_tag_str(dinfo, 5, "atvremote");
            pb_tag_str(dinfo, 6, "1.0.0");
            pb_tag_varint(cfg, 1, static_cast<uint64_t>(_active_features));
            pb_tag_msg(cfg, 2, dinfo);
            pb_tag_msg(reply, 1, cfg);
            tls_send_pb(sess, reply);
        } else if (f.num == 2 && f.wire == 2) {  // remote_set_active
            std::vector<uint8_t> act, reply;
            pb_tag_varint(act, 1, static_cast<uint64_t>(_active_features));
            pb_tag_msg(reply, 2, act);
            tls_send_pb(sess, reply);
        } else if (f.num == 8 && f.wire == 2) {  // remote_ping_request -> reply 9
            size_t p2     = 0;
            uint64_t val1 = 0;
            PbField pf;
            while (pb_next(f.bytes, f.bytes_len, p2, pf)) {
                if (pf.num == 1) val1 = pf.varint_val;
            }
            std::vector<uint8_t> resp, reply;
            pb_tag_varint(resp, 1, val1);
            pb_tag_msg(reply, 9, resp);
            tls_send_pb(sess, reply);
        } else if (f.num == 40 && f.wire == 2) {  // remote_start
            size_t p2   = 0;
            bool on     = true;
            PbField sf;
            while (pb_next(f.bytes, f.bytes_len, p2, sf)) {
                if (sf.num == 1) on = (sf.varint_val != 0);
            }
            {
                std::lock_guard<std::mutex> lk(_mtx);
                _tv_power_on = on;
            }
            _remote_ready.store(true);
        } else if (f.num == 50 && f.wire == 2) {  // remote_set_volume_level
            size_t p2  = 0;
            int vmax   = -1;
            int vlevel = -1;
            bool muted = false;
            PbField vf;
            while (pb_next(f.bytes, f.bytes_len, p2, vf)) {
                if (vf.num == 6) vmax = static_cast<int>(vf.varint_val);
                else if (vf.num == 7) vlevel = static_cast<int>(vf.varint_val);
                else if (vf.num == 8) muted = (vf.varint_val != 0);
            }
            std::lock_guard<std::mutex> lk(_mtx);
            if (vmax >= 0) _tv_volume_max = vmax;
            if (vlevel >= 0) _tv_volume = vlevel;
            _tv_muted = muted;
        } else if (f.num == 20 && f.wire == 2) {  // remote_ime_key_inject (gives foreground package & IME counters!)
            size_t p2 = 0;
            PbField mf;
            while (pb_next(f.bytes, f.bytes_len, p2, mf)) {
                if (mf.num == 1 && mf.wire == 2) {  // app_info
                    size_t p3 = 0;
                    PbField af;
                    while (pb_next(mf.bytes, mf.bytes_len, p3, af)) {
                        if (af.num == 1) _ime_counter = static_cast<int>(af.varint_val);
                        else if (af.num == 12 && af.wire == 2) {
                            std::lock_guard<std::mutex> lk(_mtx);
                            _current_app.assign(reinterpret_cast<const char*>(af.bytes), af.bytes_len);
                            note_foreground_app_locked(_current_app);
                        }
                    }
                } else if (mf.num == 2 && mf.wire == 2) {  // text_field_status
                    size_t p3 = 0;
                    PbField tf;
                    while (pb_next(mf.bytes, mf.bytes_len, p3, tf)) {
                        if (tf.num == 1) _ime_field_ctr = static_cast<int>(tf.varint_val);
                    }
                }
            }
        } else if (f.num == 22 && f.wire == 2) {  // remote_ime_show_request
            size_t p2 = 0;
            PbField mf;
            while (pb_next(f.bytes, f.bytes_len, p2, mf)) {
                if (mf.num == 2 && mf.wire == 2) {
                    size_t p3 = 0;
                    PbField tf;
                    while (pb_next(mf.bytes, mf.bytes_len, p3, tf)) {
                        if (tf.num == 1) _ime_field_ctr = static_cast<int>(tf.varint_val);
                    }
                }
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/*                           Public Control Commands                          */
/* -------------------------------------------------------------------------- */

bool TvRemoteService::sendKey(int keycode, int count, std::string* out_err)
{
    if (keycode <= 0) {
        if (out_err) *out_err = "Unknown TV key";
        return false;
    }
    count = std::clamp(count, 1, 15);

    std::vector<uint8_t> ki, msg;
    pb_tag_varint(ki, 1, static_cast<uint64_t>(keycode));
    pb_tag_varint(ki, 2, 3);  // SHORT press
    pb_tag_msg(msg, 10, ki);

    std::vector<TxItem> items;
    items.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        items.push_back({msg, 0, (i + 1 < count) ? 90U : 0U});
    }

    std::lock_guard<std::mutex> iolk(_io_mtx);
    std::string err;
    if (!enqueue_tx_and_wait(std::move(items), err)) {
        if (out_err) *out_err = err;
        return false;
    }
    return true;
}

bool TvRemoteService::sendWakeOnLan(std::string& out_msg)
{
    std::string mac_str, tv_ip, tv_name;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_active_tv_idx < 0 || static_cast<size_t>(_active_tv_idx) >= _tvs.size()) {
            out_msg = "No TV configured";
            return false;
        }
        mac_str = _tvs[_active_tv_idx].mac;
        tv_ip   = _tvs[_active_tv_idx].ip;
        tv_name = _tvs[_active_tv_idx].name;
    }

    // Parse "AA:BB:CC:DD:EE:FF" or "AA-BB-CC-DD-EE-FF"
    uint8_t mac[6] = {};
    int parsed     = 0;
    size_t i       = 0;
    while (i < mac_str.size() && parsed < 6) {
        while (i < mac_str.size() && (mac_str[i] == ':' || mac_str[i] == '-' || mac_str[i] == ' ')) ++i;
        if (i + 1 >= mac_str.size()) break;
        auto hex_val = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
            if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
            return -1;
        };
        int hi = hex_val(mac_str[i]);
        int lo = hex_val(mac_str[i + 1]);
        if (hi < 0 || lo < 0) break;
        mac[parsed++] = static_cast<uint8_t>((hi << 4) | lo);
        i += 2;
    }
    if (parsed != 6) {
        out_msg = "TV MAC address not saved yet (connect once while TV is on to auto-learn, or add MAC in Web Setup)";
        return false;
    }

    uint8_t pkt[102];
    std::memset(pkt, 0xFF, 6);
    for (int rep = 0; rep < 16; ++rep) {
        std::memcpy(pkt + 6 + rep * 6, mac, 6);
    }

    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) {
        out_msg = "Failed creating UDP socket for Wake-on-LAN";
        return false;
    }
    int bcast = 1;
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    sockaddr_in dst_global{};
    dst_global.sin_family      = AF_INET;
    dst_global.sin_port        = htons(9);
    dst_global.sin_addr.s_addr = htonl(INADDR_BROADCAST);

    sockaddr_in dst_subnet{};
    bool has_subnet = false;
    in_addr parsed_ip{};
    if (!tv_ip.empty() && inet_aton(tv_ip.c_str(), &parsed_ip)) {
        dst_subnet.sin_family      = AF_INET;
        dst_subnet.sin_port        = htons(9);
        dst_subnet.sin_addr.s_addr = (parsed_ip.s_addr & htonl(0xFFFFFF00u)) | htonl(0x000000FFu);
        has_subnet                 = true;
    }

    for (int burst = 0; burst < 3; ++burst) {
        sendto(fd, pkt, sizeof(pkt), 0, reinterpret_cast<const sockaddr*>(&dst_global), sizeof(dst_global));
        if (has_subnet) {
            sendto(fd, pkt, sizeof(pkt), 0, reinterpret_cast<const sockaddr*>(&dst_subnet), sizeof(dst_subnet));
        }
        if (burst < 2) vTaskDelay(std::max<TickType_t>(2, pdMS_TO_TICKS(40)));
    }
    close(fd);

    mclog::tagInfo(TAG, "Sent Wake-on-LAN magic packet to {} ({})", tv_name, mac_str);
    out_msg = "Sent Wake-on-LAN magic packet to " + tv_name + " (" + mac_str + ")";
    return true;
}

bool TvRemoteService::sendKeyByName(const std::string& action, int count, std::string& out_msg)
{
    const std::string act_lo = to_lower_str(community::trim(action));
    if (act_lo == "wol" || act_lo == "wake_on_lan") {
        return sendWakeOnLan(out_msg);
    }

    const bool explicit_wake = (act_lo == "wakeup" || act_lo == "wake" || act_lo == "power_on" || act_lo == "on");
    const bool power_toggle  = (act_lo == "power" || act_lo == "toggle_power");
    std::string wol_msg;
    bool wol_sent = explicit_wake ? sendWakeOnLan(wol_msg) : false;

    int kc = keycodeFromAction(action);
    if (kc <= 0) {
        if (wol_sent) {
            out_msg = wol_msg;
            return true;
        }
        out_msg = "Unknown TV action: " + action;
        return false;
    }
    std::string err;
    if (!sendKey(kc, count, &err)) {
        if (!wol_sent && power_toggle) {
            wol_sent = sendWakeOnLan(wol_msg);
        }
        if (wol_sent) {
            out_msg = wol_msg + " (TV waking up from standby)";
            return true;
        }
        out_msg = err;
        return false;
    }
    out_msg = wol_sent ? (wol_msg + " and sent " + action)
                       : ("Sent TV " + action + (count > 1 ? (" x" + std::to_string(count)) : ""));
    return true;
}

std::string TvRemoteService::resolve_app_link_locked(const std::string& app_or_url) const
{
    std::string raw = community::trim(app_or_url);
    if (raw.empty()) return "";
    if (raw.find("://") != std::string::npos) return raw;

    std::string lo = to_lower_str(raw);

    // 1. Check custom SD apps first
    for (const auto& e : _sd_apps) {
        if (to_lower_str(e.label) == lo || (!e.package.empty() && to_lower_str(e.package) == lo)) {
            return e.link;
        }
    }
    // 2. Check pinned & auto-learned apps actually seen on the user's TV
    for (const auto& la : _learned_apps) {
        if (to_lower_str(la.label) == lo || to_lower_str(la.package) == lo) {
            return link_for_pkg(la.package);
        }
    }
    // 3. Built-in known app catalog (exact aliases + package names)
    std::string known = appLinkFromName(raw);
    if (!known.empty()) return known;

    // 4. Fuzzy substring match on learned/SD app labels (e.g., "tube" -> SmartTube)
    for (const auto& e : _sd_apps) {
        if (to_lower_str(e.label).find(lo) != std::string::npos) return e.link;
    }
    for (const auto& la : _learned_apps) {
        if (to_lower_str(la.label).find(lo) != std::string::npos) return link_for_pkg(la.package);
    }

    // 5. Raw Android package name fallback (e.g. "com.example.tvapp")
    if (raw.find('.') != std::string::npos && raw.find(' ') == std::string::npos) {
        return "market://launch?id=" + raw;
    }
    return "";
}

std::string sanitize_pkg_name(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '.' || c == '_' || c == '-') out.push_back(static_cast<char>(c));
    }
    return out;
}

bool TvRemoteService::adb_run_shell_for_active_tv(const std::string& cmd, std::string& out_stdout, std::string& out_err,
                                                  int allow_timeout_ms)
{
    if (!ensure_client_identity(out_err)) return false;

    std::string ip;
    std::vector<uint8_t> cert_der, key_der;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        ip       = _tv_ip;
        cert_der = _cert_der;
        key_der  = _key_der;
    }
    if (ip.empty()) {
        out_err = "No TV IP configured";
        return false;
    }

    mbedtls_x509_crt cli_crt;
    mbedtls_x509_crt_init(&cli_crt);
    bool ok_crt = (mbedtls_x509_crt_parse_der(&cli_crt, cert_der.data(), cert_der.size()) == 0);
    std::vector<uint8_t> cn, ce;
    bool ok_rsa = ok_crt && extract_rsa_from_spki(cli_crt.pk_raw.p, cli_crt.pk_raw.len, cn, ce);
    mbedtls_x509_crt_free(&cli_crt);
    if (!ok_rsa) {
        out_err = "Failed reading client RSA key";
        return false;
    }
    // Left-pad modulus to 256 bytes if needed
    if (cn.size() < 256) cn.insert(cn.begin(), 256 - cn.size(), 0x00);

    return tv_adb::run_shell(ip, key_der, cn, ce, cmd, out_stdout, out_err, 1200, allow_timeout_ms);
}

bool TvRemoteService::adb_launch_package(const std::string& pkg, std::string& out_err)
{
    std::string clean = sanitize_pkg_name(pkg);
    if (clean.empty()) {
        out_err = "Invalid package name";
        return false;
    }
    std::string cmd =
        "monkey -p " + clean + " -c android.intent.category.LEANBACK_LAUNCHER 1 || monkey -p " + clean + " 1";
    std::string out;
    if (!adb_run_shell_for_active_tv(cmd, out, out_err, 12000)) return false;
    if (out.find("No activities found") != std::string::npos && out.find("Events injected") == std::string::npos) {
        out_err = "App not launchable on TV: " + clean;
        return false;
    }
    mclog::tagInfo(TAG, "ADB launched package {}", clean);
    return true;
}

bool TvRemoteService::syncInstalledApps(std::string& out_msg)
{
    std::string out, err;
    const std::string cmd =
        "cmd package query-activities --brief -a android.intent.action.MAIN -c android.intent.category.LEANBACK_LAUNCHER "
        "2>/dev/null; pm list packages -3 2>/dev/null";
    if (!adb_run_shell_for_active_tv(cmd, out, err, 15000)) {
        out_msg = err;
        return false;
    }

    std::vector<std::string> pkgs;
    auto push_unique = [&](const std::string& raw_pkg) {
        std::string p = sanitize_pkg_name(raw_pkg);
        if (p.empty() || p.find('.') == std::string::npos || is_ignored_system_pkg(p)) return;
        for (const auto& existing : pkgs) {
            if (existing == p) return;
        }
        pkgs.push_back(std::move(p));
    };

    size_t pos = 0;
    while (pos < out.size()) {
        size_t nl = out.find('\n', pos);
        if (nl == std::string::npos) nl = out.size();
        std::string line = community::trim(out.substr(pos, nl - pos));
        pos              = nl + 1;
        if (line.empty()) continue;

        if (line.rfind("package:", 0) == 0) {
            push_unique(line.substr(8));
        } else {
            size_t slash = line.find('/');
            if (slash != std::string::npos && line.find(' ') == std::string::npos) {
                push_unique(line.substr(0, slash));
            }
        }
    }

    if (pkgs.empty()) {
        out_msg = "No user TV apps found via ADB";
        return false;
    }

    int added = 0;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        // Keep existing pinned apps at the very top, then merge discovered real installed apps
        for (const auto& pkg : pkgs) {
            bool exists = false;
            for (const auto& la : _learned_apps) {
                if (la.package == pkg) {
                    exists = true;
                    break;
                }
            }
            if (!exists && _learned_apps.size() < kMaxLearned) {
                _learned_apps.push_back({pkg, derive_label_from_pkg(pkg), false});
                ++added;
            }
        }
        save_learned_apps_nvs_locked();
        _apps_version.fetch_add(1);
    }

    out_msg = "Synced " + std::to_string(pkgs.size()) + " TV apps (" + std::to_string(added) + " new)";
    mclog::tagInfo(TAG, "{}", out_msg);
    return true;
}

bool TvRemoteService::launchApp(const std::string& app_or_url, std::string& out_msg)
{
    std::string link;
    {
        std::lock_guard<std::mutex> lk(_mtx);
        link = resolve_app_link_locked(app_or_url);
    }
    if (link.empty()) {
        out_msg = "Unknown TV app: " + app_or_url;
        return false;
    }

    // For package-based apps (e.g. sideloaded APKs like Streamflix, Kodi, SmartTube), launch via ADB Wi-Fi first!
    static constexpr const char* kMarketPrefix = "market://launch?id=";
    if (link.rfind(kMarketPrefix, 0) == 0) {
        std::string pkg = link.substr(std::strlen(kMarketPrefix));
        std::string adb_err;
        if (adb_launch_package(pkg, adb_err)) {
            out_msg = "Opened " + derive_label_from_pkg(pkg) + " on TV";
            return true;
        }
        mclog::tagWarn(TAG, "ADB launch failed for {} ({}); falling back to APP_LINK", pkg, adb_err);
        // Fallback to Android TV Remote v2 APP_LINK (works on older Play Store builds for store apps)
        std::vector<uint8_t> req, msg;
        pb_tag_str(req, 1, link);
        pb_tag_msg(msg, 90, req);
        std::vector<TxItem> items;
        items.push_back({std::move(msg), 0, 0});
        std::lock_guard<std::mutex> iolk(_io_mtx);
        std::string rem_err;
        if (!enqueue_tx_and_wait(std::move(items), rem_err)) {
            out_msg = adb_err;
            return false;
        }
        out_msg = "ADB off: enable USB Debugging on TV for " + derive_label_from_pkg(pkg);
        return true;
    }

    std::vector<uint8_t> req, msg;
    pb_tag_str(req, 1, link);
    pb_tag_msg(msg, 90, req);

    std::vector<TxItem> items;
    items.push_back({std::move(msg), 0, 0});

    std::lock_guard<std::mutex> iolk(_io_mtx);
    std::string err;
    if (!enqueue_tx_and_wait(std::move(items), err)) {
        out_msg = err;
        return false;
    }
    out_msg = "Opening " + app_or_url + " on TV";
    return true;
}

bool TvRemoteService::searchYouTube(const std::string& query, std::string& out_msg)
{
    std::string q = community::trim(query);
    if (q.empty()) {
        out_msg = "Specify what to search on YouTube";
        return false;
    }
    std::string url = "https://www.youtube.com/results?search_query=" + url_encode(q);
    std::string tmp;
    if (!launchApp(url, tmp)) {
        out_msg = tmp;
        return false;
    }
    out_msg = "Searching YouTube on TV for: " + q;
    return true;
}

bool TvRemoteService::sendText(const std::string& text, std::string& out_msg)
{
    if (text.empty()) {
        out_msg = "Specify text to type on TV";
        return false;
    }

    std::lock_guard<std::mutex> iolk(_io_mtx);
    std::string err;
    if (!ensure_remote_connected(err)) {
        out_msg = err;
        return false;
    }

    std::vector<uint8_t> ime_obj, edit_info, batch, msg;
    pb_tag_varint(ime_obj, 1, text.size());
    pb_tag_varint(ime_obj, 2, text.size());
    pb_tag_str(ime_obj, 3, text);
    pb_tag_varint(edit_info, 1, 1);  // insert = 1
    pb_tag_msg(edit_info, 2, ime_obj);
    pb_tag_varint(batch, 1, static_cast<uint64_t>(_ime_counter));
    pb_tag_varint(batch, 2, static_cast<uint64_t>(_ime_field_ctr));
    pb_tag_msg(batch, 3, edit_info);
    pb_tag_msg(msg, 21, batch);

    std::vector<TxItem> items;
    items.push_back({std::move(msg), 0, 0});
    if (!enqueue_tx_and_wait(std::move(items), err)) {
        out_msg = err;
        return false;
    }
    out_msg = "Typed on TV: " + text;
    return true;
}

bool TvRemoteService::refreshStatus(std::string& out_msg)
{
    std::lock_guard<std::mutex> iolk(_io_mtx);
    std::string err;
    if (!ensure_remote_connected(err)) {
        out_msg = err;
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(150));
    auto st = getStatus();
    out_msg = std::string("TV is ") + (st.tv_power_on ? "ON" : "OFF (standby)");
    if (!st.current_app.empty()) out_msg += ", app: " + friendlyAppName(st.current_app);
    if (st.tv_volume >= 0) {
        out_msg += ", volume " + std::to_string(st.tv_volume);
        if (st.tv_volume_max > 0) out_msg += "/" + std::to_string(st.tv_volume_max);
    }
    if (st.tv_muted) out_msg += " (muted)";
    return true;
}

TvRemoteService::Status TvRemoteService::getStatus() const
{
    std::lock_guard<std::mutex> lk(_mtx);
    Status st;
    st.tv_ip          = _tv_ip;
    st.tv_name        = _tv_name;
    st.configured     = !_tv_ip.empty();
    st.paired         = _paired && !_tv_ip.empty() && !_cert_der.empty() && !_key_der.empty();
    st.connected      = _remote_ready.load();
    st.pairing_active = (_pair_sess != nullptr);
    st.tv_power_on    = _tv_power_on;
    st.tv_muted       = _tv_muted;
    st.tv_volume       = _tv_volume;
    st.tv_volume_max   = _tv_volume_max;
    st.active_tv_index = _active_tv_idx;
    st.saved_tv_count  = static_cast<int>(_tvs.size());
    st.current_app     = _current_app;
    st.last_error      = _last_error;
    return st;
}

/* -------------------------------------------------------------------------- */
/*                       Keycodes & App Link Mappings                         */
/* -------------------------------------------------------------------------- */

int TvRemoteService::keycodeFromAction(const std::string& action)
{
    const std::string a = to_lower_str(action);
    if (a == "home") return 3;
    if (a == "back") return 4;
    if (a == "up" || a == "dpad_up") return 19;
    if (a == "down" || a == "dpad_down") return 20;
    if (a == "left" || a == "dpad_left") return 21;
    if (a == "right" || a == "dpad_right") return 22;
    if (a == "ok" || a == "select" || a == "enter" || a == "center") return 23;
    if (a == "vol_up" || a == "volume_up") return 24;
    if (a == "vol_down" || a == "volume_down") return 25;
    if (a == "power" || a == "toggle_power") return 26;
    if (a == "menu") return 82;
    if (a == "search") return 84;
    if (a == "play_pause" || a == "pause" || a == "play") return 85;
    if (a == "stop") return 86;
    if (a == "next") return 87;
    if (a == "prev" || a == "previous") return 88;
    if (a == "rewind") return 89;
    if (a == "fast_forward" || a == "ff") return 90;
    if (a == "mute" || a == "unmute") return 164;
    if (a == "info") return 165;
    if (a == "ch_up" || a == "channel_up") return 166;
    if (a == "ch_down" || a == "channel_down") return 167;
    if (a == "guide") return 172;
    if (a == "settings") return 176;
    if (a == "input" || a == "hdmi") return 178;
    if (a == "sleep" || a == "power_off" || a == "off") return 223;
    if (a == "wakeup" || a == "wake" || a == "power_on" || a == "on") return 224;
    return -1;
}

std::string TvRemoteService::appLinkFromName(const std::string& app)
{
    std::string a = community::trim(app);
    if (a.find("://") != std::string::npos) return a;
    a = to_lower_str(a);
    for (const auto& k : kKnownApps) {
        if (to_lower_str(k.label) == a || alias_matches(k.aliases, a) || to_lower_str(k.pkg_default) == a) {
            return k.link;
        }
    }
    return "";
}

std::string TvRemoteService::friendlyAppName(const std::string& pkg)
{
    std::string p = to_lower_str(pkg);
    if (p.find("launcher") != std::string::npos || p.find("tvlauncher") != std::string::npos) return "Home";
    return derive_label_from_pkg(pkg);
}
