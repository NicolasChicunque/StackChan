# StackChan Community Suite — Roadmap

Public-first engineering roadmap for the StackChan modular firmware (`main` branch) and the optional `stackchan-mcp` voice bridge.

> **Guiding Principle:** *Keep it simple.* Every app is built to be modular, clean, and easy to install via **`APP.CENTER`** or **M5Burner**.

---

## Completed Milestones

- **Autonomous On-Device Configuration (`WebSetupService` + `ConfigRegistry` + `SdStorageService`):** 100% standalone operation with zero dependency on external apps or microSD cards: first-boot **Setup Hotspot** (`:80` captive portal + APSTA verification) or **"Use Offline"** boot path, **LAN Token Web Setup**, unified NVS `ConfigRegistry` with canonical JSON backup/restore, ref-counted FAT32 microSD `SdStorageService` (`SPI3_HOST` mutex), explicit **"Import from microSD"** for legacy `.txt` files, and dynamic name-based warm reboot routing.
- **Custom Community App Store (`APP.CENTER` + CI/CD):** Live via [GitHub Releases](https://github.com/NicolasChicunque/StackChan/releases) with **Community / Official** toggle, HTTPS cert bundle + 302 redirect handling, modular CMake flags (`STACKCHAN_ENABLE_APP_*`), `*-ota.bin` (Wi-Fi) and `*-merged.bin` (M5Burner) artifacts, and optional `/sd/apps/` offline SD caching.
- **Voice OS v2 (`VOICE` + Modular `IVoiceSkill` + Offline Wake Word):** Half-duplex Gemini Live voice assistant with local VAD, `SLEEP` offline wake word (built-in WakeNet9L or optional `/sd/models/srmodels_mn7_en.bin`), NVS-backed ConfigRegistry settings, and built-in voice skills with full parity across `MusicEngine`, `AlarmService`, `SpeakerWifiService` + `SpeakerUacService`, `TvRemoteService`, robot dance/motion, avatar switching, and device telemetry.
- **Unified External Speaker (`SPEAKER`):** Wi-Fi Web App + QR + WebSocket PCM + low-latency UDP (`8765`) receiver alongside native USB-C OTG UAC2 (`StackChan Speaker`) with real-time 128-pt FFT lip-sync, 8-band EQ, reactive servo dance, and RGB LED feedback.
- **Direct Wi-Fi Multi-TV Android TV Remote (`TV` + `VOICE` `TvVoiceSkill`):** Native ESP32-S3 Android TV Remote Protocol v2 over LAN TLS (`6467` Polo pairing + `6466` control, zero PC/server) supporting up to 6 saved TVs, mDNS TV discovery, on-screen 6-char Hex PIN pairing, tactile D-Pad/media/app launcher UI, ADB installed-app sync, and hands-free Gemini voice commands (`tv_control`).
- **Unified `GEMINI` + Auto-Attach MCP Bridge:** Native ESP32-S3 Gemini Live WebSocket voice assistant with dual-avatar UI (`FREE` / `AGENT $`), voice & pitch selector with live preview, `pause_listening` voice mute tool, on-screen MCP onboarding, and seamless handoff to Antigravity IDE.
- **3×3 Scrollable Launcher & Unified Top Status Bar:** Clean scrollable app grid, global `Home` + info + `[- VOL +]` top bar, and global Avatar Style setting (`Classic`, `Custom`, `Full Face`) in `SETUP`.
- **MicroSD Personalization (`/sd/avatars/`, `/sd/avatars_full/` & `/sd/config/`):** Custom LVGL v9 `.bin` sprite support and edge-to-edge full-screen `320×240` portraits ([`docs/CUSTOM_AVATARS.md`](CUSTOM_AVATARS.md), `convert_avatars_full.py`) with classic vector face fallback, plus organized `/sd/music/`, `/sd/config/`, and `/sd/apps/` folders.
- **Desktop LVGL 9.5 UI Simulator & Fast `ccache` Builds:** Native Windows/Linux/macOS 320×240 SDL2 simulator (`firmware/sim/`) and modular `ccache` build helper (`firmware/scripts/fast_build.ps1`).
- **Community Labs Pack (12 Apps):** Modular pack available in `APP.CENTER` (`FX`, `HEALTH`, `GAMES`, `DECK`, `NFC`, `HOME`, `CALENDAR`, `ENGLISH`, `TRAKT`, `FILES`, `COMPANION`, `SENTINEL`).

---

## Next Up & Future Ideas

### 1. Store & Distribution Polish
- **SHA-256 OTA Verification:** Verify checksum metadata from `store/apps.json` before applying OTA updates.
- **Installed vs. Available Badges:** Show currently installed version alongside available updates in `APP.CENTER`.
- **Optional Web Flasher (`esp-web-tools`):** One-click Chrome USB-C flasher via GitHub Pages as a complement to M5Burner.

### 2. Deeper Hardware Sensor Integration
Make more use of the CoreS3 + StackChan body sensors across existing and Labs apps:

| Sensor / Input | Planned Enhancements |
| --- | --- |
| **3-Zone Capacitive Head Touch** | `MUSIC`: tap = play/pause, swipe L/R = prev/next. `COMPANION`: petting interaction. |
| **NFC Reader / Writer** | Tap NFC tags to launch radio stations, playlists, alarms, or Smart Home webhooks. |
| **Camera + Ambient Light** | On-demand "look at TV" vision (`GC0308` JPEG + servo TV angle calibration -> Gemini Live for `TV`/`VOICE` Phase 2), auto-dim backlight in dark rooms (`ALARM` Night mode), desk presence in `HEALTH`. |
| **9-Axis IMU** | Shake-to-shuffle in `MUSIC` and richer gesture triggers in `GAMES`. |
| **IR Blaster & RGB LEDs** | Expanded IR remote profiles in `HOME` and ambient timer/notification LED feedback. |
