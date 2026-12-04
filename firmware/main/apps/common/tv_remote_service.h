/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

/**
 * @brief Direct Wi-Fi Android TV / Google TV Remote Protocol v2 service.
 *
 * Implements:
 *  - On-device RSA-2048 keypair + self-signed X.509 v3 cert (persisted in NVS).
 *  - RFC 6762 mDNS unicast-response discovery for `_androidtvremote2._tcp.local`.
 *  - Polo Pairing Protocol v2 over TLS (port 6467) with 6-hex-char PIN verification.
 *  - Remote Control Protocol v2 over TLS (port 6466) with lazy auto-idle disconnect
 *    (0 background tasks and 0 TLS memory when idle), key injection, IME text input,
 *    direct app-link launching, and live TV power/app/volume telemetry.
 */
class TvRemoteService {
public:
    static constexpr uint16_t kRemotePort = 6466;
    static constexpr uint16_t kPairPort   = 6467;
    static constexpr size_t kMaxSavedTvs  = 6;
    static constexpr size_t kMaxLearned   = 12;

    struct DiscoveredTv {
        std::string name;
        std::string ip;
    };

    struct TvDevice {
        std::string ip;
        std::string name;
        bool paired = false;
        std::string mac;  // Optional "AA:BB:CC:DD:EE:FF" (auto-learned via ARP or entered in Web Setup) for WoL
    };

    struct TvAppEntry {
        std::string label;
        std::string link;
        std::string package;
        uint32_t color = 0x232C4A;
        bool installed = false;
        bool pinned    = false;
    };

    struct Status {
        bool configured     = false;
        bool paired         = false;
        bool connected      = false;
        bool pairing_active = false;
        bool tv_power_on    = false;
        bool tv_muted       = false;
        int tv_volume       = -1;
        int tv_volume_max   = -1;
        int active_tv_index = -1;
        int saved_tv_count  = 0;
        std::string tv_ip;
        std::string tv_name;
        std::string current_app;
        std::string last_error;
    };

    static TvRemoteService& instance();

    void loadConfig();
    void setTvIp(const std::string& ip, const std::string& name = "");
    std::string getTvIp() const;
    bool isPaired() const;
    void clearPairing();

    // Multi-TV management (shared RSA-2048 cert works across all saved Android TVs)
    std::vector<TvDevice> getSavedTvs() const;
    int getActiveTvIndex() const;
    int addOrSelectTv(const std::string& ip, const std::string& name = "");
    bool renameActiveTv(const std::string& name);
    bool selectTv(int index);
    bool cycleNextTv(bool paired_only = false);
    bool selectTvByQuery(const std::string& query, std::string& out_msg);
    bool removeTv(int index);
    std::string listTvsSummary() const;

    // Installed / auto-learned / pinned / SD apps (user's real TV apps come first)
    std::vector<TvAppEntry> getAppCatalog() const;
    bool pinCurrentApp(std::string& out_msg);
    bool syncInstalledApps(std::string& out_msg);  // Pull real installed apps from TV via ADB Wi-Fi (:5555)
    uint32_t getAppsVersion() const;
    void flushLearnedApps();  // Call from internal-SRAM task (main loop / worker / voice)

    // Auto-discover Android TVs on the local Wi-Fi network via mDNS (~1.2 s)
    std::vector<DiscoveredTv> discoverTvs(int timeout_ms = 1400);

    // Pairing flow (port 6467): call startPairing() -> TV displays 6-char hex PIN -> finishPairing(pin)
    bool startPairing(const std::string& ip, std::string& out_msg);
    bool finishPairing(const std::string& pin_hex, std::string& out_msg);
    void cancelPairing();

    // Remote control commands (port 6466, auto-connects lazily & disconnects after idle timeout)
    bool sendKey(int keycode, int count = 1, std::string* out_err = nullptr);
    bool sendKeyByName(const std::string& action, int count, std::string& out_msg);
    bool sendWakeOnLan(std::string& out_msg);
    bool launchApp(const std::string& app_or_url, std::string& out_msg);
    bool searchYouTube(const std::string& query, std::string& out_msg);
    bool sendText(const std::string& text, std::string& out_msg);
    bool refreshStatus(std::string& out_msg);

    void requestDisconnect();  // Non-blocking wakeup safe from LVGL/UI thread
    void disconnect();
    Status getStatus() const;

    static int keycodeFromAction(const std::string& action);
    static std::string appLinkFromName(const std::string& app);
    static std::string friendlyAppName(const std::string& package_name);

private:
    TvRemoteService() = default;
    ~TvRemoteService();

    struct TlsSession;
    enum class RecvResult : uint8_t { Ok = 0, Timeout = 1, Error = 2 };

    struct TxItem {
        std::vector<uint8_t> payload;
        uint32_t seq            = 0;
        uint32_t delay_after_ms = 0;
    };

    bool ensure_client_identity(std::string& out_err);
    bool load_identity_from_nvs_locked();
    bool generate_and_save_identity(std::vector<uint8_t>& out_cert, std::vector<uint8_t>& out_key,
                                    std::string& out_err);

    void sync_active_fields_locked();
    void save_tvs_nvs_locked();
    void load_tvs_nvs_locked();
    void try_learn_active_mac_from_arp();
    void load_apps_nvs_and_sd_locked();
    void save_learned_apps_nvs_locked();
    void note_foreground_app_locked(const std::string& pkg);
    std::string resolve_app_link_locked(const std::string& app_or_url) const;
    bool adb_run_shell_for_active_tv(const std::string& cmd, std::string& out_stdout, std::string& out_err,
                                     int allow_timeout_ms = 12000);
    bool adb_launch_package(const std::string& pkg, std::string& out_err);

    bool tls_connect(TlsSession& sess, const std::string& ip, uint16_t port, int timeout_ms, std::string& out_err);
    void tls_close(TlsSession& sess);
    bool tls_send_pb(TlsSession& sess, const std::vector<uint8_t>& payload);
    RecvResult tls_recv_pb(TlsSession& sess, std::vector<uint8_t>& out_payload, int timeout_ms);

    bool ensure_remote_connected(std::string& out_err);
    bool enqueue_tx_and_wait(std::vector<TxItem>&& items, std::string& out_err);
    void stop_remote_session_locked();
    static void remote_rx_task_entry(void* arg);
    void remote_rx_task_loop();
    void handle_remote_message(TlsSession& sess, const uint8_t* data, size_t len);

    mutable std::mutex _mtx;
    std::mutex _io_mtx;
    std::mutex _tx_mtx;

    std::vector<TvDevice> _tvs;
    int _active_tv_idx = -1;
    std::string _tv_ip;
    std::string _tv_name;
    bool _paired = false;
    std::vector<uint8_t> _cert_der;
    std::vector<uint8_t> _key_der;

    // Learned/pinned TV apps (from live TV packages or Web Setup JSON)
    struct LearnedApp {
        std::string package;
        std::string label;
        bool pinned = false;
    };
    std::vector<LearnedApp> _learned_apps;
    std::vector<TvAppEntry> _sd_apps;
    std::atomic<bool> _apps_dirty_nvs{false};
    std::atomic<uint32_t> _apps_version{1};

    // Active pairing TLS session (lives only between startPairing & finishPairing)
    TlsSession* _pair_sess = nullptr;
    std::vector<uint8_t> _pair_server_pk_raw;

    // Active remote TLS session (owned exclusively by tv_rx task; zero concurrent MbedTLS access)
    std::string _connect_ip;
    std::string _connect_err;
    std::atomic<bool> _remote_running{false};
    std::atomic<bool> _remote_exited{true};
    std::atomic<bool> _remote_ready{false};
    std::atomic<bool> _tx_failed{false};
    std::atomic<uint32_t> _last_activity_ms{0};
    std::atomic<uint32_t> _tx_done_seq{0};
    uint32_t _tx_next_seq = 0;
    std::deque<TxItem> _tx_queue;

    // Live TV telemetry
    bool _tv_power_on    = false;
    bool _tv_muted       = false;
    int _tv_volume       = -1;
    int _tv_volume_max   = -1;
    int _active_features = 0;
    int _ime_counter     = 0;
    int _ime_field_ctr   = 0;
    std::string _current_app;
    std::string _last_error;
};
