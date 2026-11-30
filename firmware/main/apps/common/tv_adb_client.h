/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <hal/hal.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <mbedtls/base64.h>
#include <mbedtls/bignum.h>
#include <mooncake_log.h>
#include <psa/crypto.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace tv_adb {

constexpr uint16_t kAdbPort     = 5555;
constexpr uint32_t kCmdCnxn     = 0x4E584E43U;  // CNXN
constexpr uint32_t kCmdAuth     = 0x48545541U;  // AUTH
constexpr uint32_t kCmdOpen     = 0x4E45504FU;  // OPEN
constexpr uint32_t kCmdOkay     = 0x59414B4FU;  // OKAY
constexpr uint32_t kCmdClse     = 0x45534C43U;  // CLSE
constexpr uint32_t kCmdWrte     = 0x45545257U;  // WRTE
constexpr uint32_t kAuthToken   = 1U;
constexpr uint32_t kAuthSig     = 2U;
constexpr uint32_t kAuthPubKey  = 3U;
constexpr uint32_t kAdbVersion  = 0x01000000U;
constexpr uint32_t kMaxPayload  = 4096U;

struct Header {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_len;
    uint32_t data_crc;
    uint32_t magic;
};

inline uint32_t adb_checksum(const uint8_t* data, size_t len)
{
    uint32_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum += data[i];
    return sum;
}

inline bool sock_write_all(int fd, const void* buf, size_t len)
{
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t sent   = 0;
    while (sent < len) {
        int r = send(fd, p + sent, len - sent, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        sent += static_cast<size_t>(r);
    }
    return true;
}

inline bool sock_read_all(int fd, void* buf, size_t len, int timeout_ms)
{
    auto* p     = static_cast<uint8_t*>(buf);
    size_t got  = 0;
    uint32_t t0 = GetHAL().millis();

    while (got < len) {
        int rem = timeout_ms - static_cast<int>(GetHAL().millis() - t0);
        if (rem <= 0) return false;

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = {.tv_sec = rem / 1000, .tv_usec = (rem % 1000) * 1000};
        int sel           = select(fd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel <= 0) return false;

        int r = recv(fd, p + got, len - got, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

inline bool send_msg(int fd, uint32_t cmd, uint32_t arg0, uint32_t arg1, const void* data, size_t len)
{
    Header h = {
        cmd,
        arg0,
        arg1,
        static_cast<uint32_t>(len),
        adb_checksum(static_cast<const uint8_t*>(data), len),
        cmd ^ 0xFFFFFFFFU,
    };
    if (!sock_write_all(fd, &h, sizeof(h))) return false;
    return (len == 0) || sock_write_all(fd, data, len);
}

inline bool recv_msg(int fd, Header& out_h, std::vector<uint8_t>& out_data, int timeout_ms)
{
    if (!sock_read_all(fd, &out_h, sizeof(out_h), timeout_ms)) return false;
    if ((out_h.command ^ 0xFFFFFFFFU) != out_h.magic) return false;
    if (out_h.data_len > 65536U) return false;
    out_data.resize(out_h.data_len);
    if (out_h.data_len > 0 && !sock_read_all(fd, out_data.data(), out_h.data_len, timeout_ms)) return false;
    return true;
}

/**
 * @brief Build AOSP 524-byte RSAPublicKey struct (Base64 + " StackChan\0") from big-endian RSA-2048 (n, e).
 */
inline bool build_adb_pubkey_payload(const std::vector<uint8_t>& mod_be, const std::vector<uint8_t>& exp_be,
                                     std::string& out_payload)
{
    if (mod_be.size() != 256 || exp_be.empty() || exp_be.size() > 4) return false;

    uint32_t exp_val = 0;
    for (uint8_t b : exp_be) exp_val = (exp_val << 8) | b;

    // 256-byte modulus in little-endian bytes -> n[0..63]
    std::vector<uint8_t> n_le(256, 0);
    for (size_t i = 0; i < 256; ++i) n_le[i] = mod_be[255 - i];

    uint32_t n0 = static_cast<uint32_t>(n_le[0]) | (static_cast<uint32_t>(n_le[1]) << 8) |
                  (static_cast<uint32_t>(n_le[2]) << 16) | (static_cast<uint32_t>(n_le[3]) << 24);
    if ((n0 & 1U) == 0) return false;

    // Newton's method for -N^(-1) mod 2^32
    uint32_t inv = 1;
    for (int i = 0; i < 5; ++i) inv *= (2U - n0 * inv);
    uint32_t n0inv = 0U - inv;

    // Compute rr = 2^4096 mod N via mbedtls_mpi
    mbedtls_mpi m_n, m_r2, m_rr;
    mbedtls_mpi_init(&m_n);
    mbedtls_mpi_init(&m_r2);
    mbedtls_mpi_init(&m_rr);

    std::vector<uint8_t> rr_be(256, 0);
    bool mpi_ok = (mbedtls_mpi_read_binary(&m_n, mod_be.data(), mod_be.size()) == 0) &&
                  (mbedtls_mpi_lset(&m_r2, 1) == 0) && (mbedtls_mpi_shift_l(&m_r2, 4096) == 0) &&
                  (mbedtls_mpi_mod_mpi(&m_rr, &m_r2, &m_n) == 0) &&
                  (mbedtls_mpi_write_binary(&m_rr, rr_be.data(), rr_be.size()) == 0);
    mbedtls_mpi_free(&m_n);
    mbedtls_mpi_free(&m_r2);
    mbedtls_mpi_free(&m_rr);
    if (!mpi_ok) return false;

    std::vector<uint8_t> rr_le(256, 0);
    for (size_t i = 0; i < 256; ++i) rr_le[i] = rr_be[255 - i];

    // Pack exact 524-byte AOSP RSAPublicKey struct (little-endian)
    std::vector<uint8_t> raw(524, 0);
    uint32_t words = 64U;
    std::memcpy(raw.data() + 0, &words, 4);
    std::memcpy(raw.data() + 4, &n0inv, 4);
    std::memcpy(raw.data() + 8, n_le.data(), 256);
    std::memcpy(raw.data() + 264, rr_le.data(), 256);
    std::memcpy(raw.data() + 520, &exp_val, 4);

    std::vector<uint8_t> b64(768, 0);
    size_t b64_len = 0;
    if (mbedtls_base64_encode(b64.data(), b64.size(), &b64_len, raw.data(), raw.size()) != 0) return false;

    out_payload.assign(reinterpret_cast<const char*>(b64.data()), b64_len);
    out_payload += " StackChan";
    out_payload.push_back('\0');
    return true;
}

/**
 * @brief Sign 20-byte ADB AUTH_TOKEN with RSA-2048 PKCS#1 v1.5 SHA-1 via PSA Crypto.
 */
inline bool sign_adb_token(const std::vector<uint8_t>& key_der, const uint8_t* token, size_t token_len,
                           std::vector<uint8_t>& out_sig)
{
    if (key_der.empty() || !token || token_len != 20) return false;
    if (psa_crypto_init() != PSA_SUCCESS) return false;

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_RSA_KEY_PAIR);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH);
    psa_set_key_algorithm(&attr, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_1));

    psa_key_id_t kid = 0;
    psa_status_t st  = psa_import_key(&attr, key_der.data(), key_der.size(), &kid);
    psa_reset_key_attributes(&attr);
    if (st != PSA_SUCCESS) return false;

    out_sig.resize(256);
    size_t sig_len = 0;
    st = psa_sign_hash(kid, PSA_ALG_RSA_PKCS1V15_SIGN(PSA_ALG_SHA_1), token, token_len, out_sig.data(), out_sig.size(),
                       &sig_len);
    psa_destroy_key(kid);
    if (st != PSA_SUCCESS) {
        out_sig.clear();
        return false;
    }
    out_sig.resize(sig_len);
    return true;
}

/**
 * @brief Run one short-lived ADB shell command over LAN TCP port 5555.
 *
 * Returns true if ADB authenticated and executed the shell command.
 * First connection to a new TV pops up "Allow USB debugging?" on the TV screen
 * (waits up to `allow_timeout_ms` for the user to approve once).
 */
inline bool run_shell(const std::string& ip, const std::vector<uint8_t>& key_der, const std::vector<uint8_t>& mod_be,
                      const std::vector<uint8_t>& exp_be, const std::string& shell_cmd, std::string& out_stdout,
                      std::string& out_err, int connect_timeout_ms = 1200, int allow_timeout_ms = 12000)
{
    out_stdout.clear();
    out_err.clear();
    if (ip.empty()) {
        out_err = "No TV IP";
        return false;
    }

    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (fd < 0) {
        out_err = "ADB socket failed";
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    sockaddr_in addr = {};
    addr.sin_family  = AF_INET;
    addr.sin_port    = htons(kAdbPort);
    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) != 1) {
        ::close(fd);
        out_err = "Invalid TV IP";
        return false;
    }

    int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    if (rc < 0 && errno != EINPROGRESS) {
        ::close(fd);
        out_err = "ADB port 5555 closed (enable USB Debugging on TV)";
        return false;
    }
    if (rc < 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {.tv_sec = connect_timeout_ms / 1000, .tv_usec = (connect_timeout_ms % 1000) * 1000};
        int sel           = select(fd + 1, nullptr, &wfds, nullptr, &tv);
        int so_err        = 0;
        socklen_t slen    = sizeof(so_err);
        if (sel <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
            ::close(fd);
            out_err = "ADB port 5555 unavailable (enable USB Debugging on TV)";
            return false;
        }
    }

    fcntl(fd, F_SETFL, flags);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct timeval stv = {.tv_sec = 3, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

    // 1. Send CNXN handshake
    const char banner[] = "host::StackChan";
    if (!send_msg(fd, kCmdCnxn, kAdbVersion, kMaxPayload, banner, sizeof(banner))) {
        ::close(fd);
        out_err = "ADB CNXN send failed";
        return false;
    }

    bool authed   = false;
    bool sent_sig = false;
    bool sent_pub = false;
    Header h{};
    std::vector<uint8_t> data;

    for (int step = 0; step < 6 && !authed; ++step) {
        int wait_ms = sent_pub ? allow_timeout_ms : 2500;
        if (!recv_msg(fd, h, data, wait_ms)) {
            ::close(fd);
            out_err = sent_pub ? "Approve USB debugging prompt on TV and retry" : "ADB handshake timeout";
            return false;
        }
        if (h.command == kCmdCnxn) {
            authed = true;
            break;
        }
        if (h.command == kCmdAuth && h.arg0 == kAuthToken) {
            if (!sent_sig) {
                sent_sig = true;
                std::vector<uint8_t> sig;
                if (!sign_adb_token(key_der, data.data(), data.size(), sig) ||
                    !send_msg(fd, kCmdAuth, kAuthSig, 0, sig.data(), sig.size())) {
                    ::close(fd);
                    out_err = "ADB RSA sign failed";
                    return false;
                }
            } else if (!sent_pub) {
                sent_pub = true;
                std::string pub;
                if (!build_adb_pubkey_payload(mod_be, exp_be, pub) ||
                    !send_msg(fd, kCmdAuth, kAuthPubKey, 0, pub.data(), pub.size())) {
                    ::close(fd);
                    out_err = "ADB public key send failed";
                    return false;
                }
                mclog::tagInfo("TV_ADB", "Sent ADB RSA pubkey to {} - waiting for TV approval...", ip);
            } else {
                ::close(fd);
                out_err = "ADB auth rejected by TV";
                return false;
            }
        }
    }

    if (!authed) {
        ::close(fd);
        out_err = "ADB auth incomplete";
        return false;
    }

    // 2. Open shell stream
    const uint32_t local_id = 1;
    std::string svc         = "shell:" + shell_cmd;
    svc.push_back('\0');
    if (!send_msg(fd, kCmdOpen, local_id, 0, svc.data(), svc.size())) {
        ::close(fd);
        out_err = "ADB shell open failed";
        return false;
    }

    uint32_t remote_id = 0;
    uint32_t t0        = GetHAL().millis();
    while ((GetHAL().millis() - t0) < 4000U) {
        if (!recv_msg(fd, h, data, 1500)) break;
        if (h.command == kCmdOkay && h.arg1 == local_id) {
            remote_id = h.arg0;
        } else if (h.command == kCmdWrte && h.arg1 == local_id) {
            if (remote_id == 0) remote_id = h.arg0;
            if (!data.empty() && out_stdout.size() < 24576U) {
                out_stdout.append(reinterpret_cast<const char*>(data.data()), data.size());
            }
            send_msg(fd, kCmdOkay, local_id, remote_id, nullptr, 0);
        } else if (h.command == kCmdClse && h.arg1 == local_id) {
            if (remote_id != 0) send_msg(fd, kCmdClse, local_id, remote_id, nullptr, 0);
            break;
        }
    }

    ::close(fd);
    return true;
}

}  // namespace tv_adb
