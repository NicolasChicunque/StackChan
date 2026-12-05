<div align="center">

# StackChan Community Suite

**Modular open-source firmware for M5Stack StackChan (CoreS3 / ESP32-S3)**  
*Voice OS (Gemini + Wake Word + Skills) · Wi-Fi & USB-C Speaker · Android TV Remote · Offline Music & Radio · Alarm Clock · Custom App Store*

[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v6.1-E7352C?logo=espressif&logoColor=white)](https://docs.espressif.com/projects/esp-idf/en/v6.1/esp32s3/index.html)
[![Hardware](https://img.shields.io/badge/Hardware-M5Stack%20CoreS3-0071C5)](https://docs.m5stack.com/en/StackChan)
[![Release](https://img.shields.io/github/v/release/NicolasChicunque/StackChan?label=Latest%20Release)](https://github.com/NicolasChicunque/StackChan/releases)
[![Built with AI-Assisted](https://img.shields.io/badge/Built%20with-AI--Assisted-7c3aed)](#about--support)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[Apps](#whats-included) · [Quick Install](#quick-install) · [MicroSD Layout](#microsd-card-layout) · [Docs](#documentation) · [Support](#about--support)

<img src="https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/1205/K151_stack_chan_main_pictures_01.webp" width="52%" alt="M5Stack StackChan">

</div>

---

## What's Included

Built on top of the official M5Stack StackChan firmware (preserving `AI.AGENT`, `AVATAR`, `DANCE`, `ESPNOW.REMOTE`, `EZDATA`, and `SETUP`), **Community Suite** runs **100% autonomously without external apps, cloud accounts, or a mandatory microSD card**. Configure Wi-Fi, Gemini Live, Personality, TVs, Radio, and JSON backups straight from any phone/PC browser via **`SETUP → Web Setup`** (local HTTP `:80` portal), or choose **"Use Offline"** at first boot.

Highlights alongside the scrollable 3×3 launcher, unified top status bar (**Home** + info + **`[- VOL +]`**), and **`APP.CENTER`**:

| App | Highlights |
| --- | --- |
| **`VOICE`** | Hands-free **Voice OS** powered by Gemini Live + local VAD + offline Wake Word `SLEEP` mode (built-in WakeNet9L or optional MultiNet7) with extensible `IVoiceSkill` control over Music/Radio, Alarms/Timers/Stopwatch, Wi-Fi/USB-C Speaker, Multi-TV Android TV control, Robot Dance/Motion, Avatar switching, and device telemetry. Configured in NVS via **`SETUP → Web Setup`**. |
| **`SPEAKER`** | Unified **Wi-Fi** (Web App + QR + WebSocket PCM + low-latency UDP `8765`) and native **USB-C OTG UAC2** (`StackChan Speaker`) external speaker with real-time 128-pt FFT lip-sync, 8-band EQ, reactive servo dance, and RGB LED feedback. |
| **`TV`** | Direct Wi-Fi **Multi-TV Android TV / Google TV Remote** (Protocol v2 over LAN TLS, zero PC/server) supporting up to 6 saved TVs, mDNS discovery, on-screen 6-char Hex PIN pairing, tactile D-Pad/media UI, ADB app sync, and NVS/pinned app launchers. |
| **`MUSIC`** | Offline `.mp3`/`.wav` player from optional microSD (PSRAM index for 1,000+ tracks), live HTTP/HTTPS Internet Radio (custom streams in NVS or `/sd/config/radio_ext.txt`), and a built-in **Web Remote + QR code** with Wi-Fi MP3 upload. |
| **`ALARM`** | RTC-backed Alarm Clock, Countdown Timer, and Stopwatch with laps, synthesized + optional microSD `.mp3` ringtones, background wake service, Nightstand mode, pet-to-snooze, and shake-to-stop. |
| **`GEMINI`** | Direct **Gemini Live API** voice assistant over Wi-Fi (`WSS`, no PC required) configured from shared NVS settings, with hands-free adaptive VAD, voice & pitch presets, plus **Auto-Attach MCP** to escalate coding/workspace tasks to an optional PC host ([architecture](docs/stackchan-mcp-flow.svg)). |
| **`SETUP`** | Autonomous setup portal (**Web Setup** AP hotspot + LAN token mode), multi-network Wi-Fi selector, Device settings (Robot Name, Avatar Style, Status Bar, Volume, Brightness, Timezone), Hardware Test, App visibility, and manual **Import from microSD** / JSON backup. |
| **`APP.CENTER`** | Built-in **Community / Official** store toggle (configurable URL in NVS) for Wi-Fi HTTPS OTA switching between firmware packs and standalone apps, plus optional `/sd/apps/` offline caching. |

> **Want more?** Inside `APP.CENTER` (Community tab), install the **Community Labs Pack (12 Apps)**: `FX` Currency, `HEALTH` Water/Break Reminders, `GAMES` Shake-to-Roll Dice, `DECK` Stream Deck, `NFC` Studio, `HOME` Smart Home & IR, `CALENDAR`, `ENGLISH` Streaks, `TRAKT`, `FILES` SD Explorer, `COMPANION` Buddy, and `SENTINEL` CI Monitor.

All apps can be shown or hidden anytime in **`SETUP → Apps → App visibility`**.

---

## Showcase

<div align="center">
  <img src="docs/images/stackchan-music-radio.jpg" width="420" alt="StackChan Community Suite — Internet Radio & Custom MicroSD Avatar">
  <br>
  <sub>Live Internet Radio streaming in <code>MUSIC</code> with custom MicroSD avatar &amp; RGB LED feedback.</sub>
</div>

<!-- GALLERY & YOUTUBE DEMO — Uncomment and update links when ready:
### Video Walkthrough

<div align="center">
  <a href="https://www.youtube.com/watch?v=YOUR_VIDEO_ID">
    <img src="https://img.youtube.com/vi/YOUR_VIDEO_ID/maxresdefault.jpg" width="560" alt="StackChan Community Suite Demo Video">
  </a>
</div>

### App Gallery

| Launcher (3×3) | Music & Internet Radio |
| :---: | :---: |
| <img src="docs/images/gallery-launcher.jpg" width="280" alt="3x3 Launcher"> | <img src="docs/images/stackchan-music-radio.jpg" width="280" alt="Music & Radio"> |

| Alarm & Nightstand | Gemini Live + MCP |
| :---: | :---: |
| <img src="docs/images/gallery-alarm.jpg" width="280" alt="Alarm Clock"> | <img src="docs/images/gallery-gemini.jpg" width="280" alt="Gemini Live"> |
-->

---

## Quick Install

### 1. M5Burner — 1-Click USB-C Flash *(Recommended)*

1. Open **[M5Burner](https://burner.m5stack.com/)**, select **CoreS3 / StackChan**, and search for **StackChan Community Suite** *(or download `stackchan-community-suite-merged.bin` from [GitHub Releases](https://github.com/NicolasChicunque/StackChan/releases) and flash at offset `0x0`)*.
2. Connect StackChan via USB-C, click **Burn**, and on first boot either launch **Setup Hotspot** from your phone/PC browser (`http://192.168.4.1`) or tap **"Use Offline"** to explore offline apps right away.
3. Anytime later, open **`SETUP → Web Setup`** to edit Wi-Fi, Gemini API key/personality, TVs, Radio, or export/restore a full JSON backup — and switch between **Community Labs Pack**, standalone apps, or **Official M5Stack** firmware via **`APP.CENTER`**.

### 2. Wi-Fi OTA *(Already on Community Suite)*

Open **`APP.CENTER` → Community**, pick any pack or standalone app, and tap **Install**.

### 3. Build from Source *(ESP-IDF v6.1)*

```bash
git clone https://github.com/NicolasChicunque/StackChan.git
cd StackChan/firmware
python3 ./fetch_repos.py
idf.py set-target esp32s3 && idf.py build flash
```

See [firmware/README.md](firmware/README.md) for modular `STACKCHAN_ENABLE_APP_*` CMake flags, `ccache` fast builds, the LVGL desktop UI simulator, `merge-bin` commands, and host-side tests.

---

## MicroSD Card Layout *(Optional)*

All core settings (Wi-Fi networks, Gemini API key, Voice/Personality, Robot Name, Timezone, Custom Radio, TV list, and App visibility) live in internal **NVS** and are edited via **`SETUP → Web Setup`**. A **FAT32** microSD card (`/sd`) is **completely optional** for heavy media, JSON backups, and manual legacy import:

| Path on MicroSD | Purpose |
| --- | --- |
| `/sd/music/` *(or `/sd/`)* | `.mp3` and `.wav` files for **`MUSIC`**, **`VOICE`**, and **`ALARM`** ringtones (scanned recursively). |
| `/sd/avatars/avatar_*.bin` | Custom LVGL v9 character sprites (enable **Custom** in `SETUP → Device → Avatar Style`). See [docs/CUSTOM_AVATARS.md](docs/CUSTOM_AVATARS.md). |
| `/sd/avatars_full/avatar_*.bin` | Full-screen `320×240` RGB565 portraits (enable **Full Face** in `SETUP → Device → Avatar Style`; convert with `firmware/scripts/convert_avatars_full.py`). |
| `/sd/apps/` | Cached `.bin` firmwares for offline switching in **`APP.CENTER`**. |
| `/sd/config/backup.json` | Canonical JSON backup exported from or restored via **`SETUP → Web Setup`** / **`SETUP → Advanced → Import from microSD`**. |
| `/sd/config/ext_prompt.txt` | Optional extended system prompt (`> 400` bytes) when `ext_prompt` is enabled in **`VOICE`**. |
| `/sd/config/radio_ext.txt` | Optional overflow Internet Radio list (`Name\|StreamURL`) beyond the 8 NVS stations. |
| `/sd/models/srmodels_mn7_en.bin` | Optional MultiNet7 acoustic model for custom offline wake phrases. |

*(Legacy `/sd/config/gemini.txt`, `voice.txt`, `radio.txt`, `tv.txt`, `tv_apps.txt`, `store.txt`, and `personality.txt` are not auto-loaded on boot; use **`SETUP → Advanced → Import from microSD`** once to migrate them into NVS.)*

---

## Documentation

| Guide | Description |
| --- | --- |
| [firmware/README.md](firmware/README.md) | ESP-IDF v6.1 build setup, modular CMake app flags, `fast_build.ps1`, `merge-bin` for M5Burner, and unit tests. |
| [firmware/sim/README.md](firmware/sim/README.md) | 320×240 LVGL 9.5 + SDL2 desktop UI simulator for ~2 s UI iteration without flashing hardware. |
| [docs/CUSTOM_AVATARS.md](docs/CUSTOM_AVATARS.md) | Convert PNG/JPG portraits to LVGL v9 `.bin` files for `/sd/avatars/` and full-screen `/sd/avatars_full/`. |
| [host/stackchan-mcp/HOST_SERVER_INSTALL_GUIDE.md](host/stackchan-mcp/HOST_SERVER_INSTALL_GUIDE.md) | Optional PC host bridge connecting StackChan's **`GEMINI`** app to Antigravity IDE. |
| [docs/ROADMAP.md](docs/ROADMAP.md) | Completed milestones, hardware sensor ideas, and upcoming improvements. |
| [docs/CUSTOM_APP_STORE_ROADMAP.md](docs/CUSTOM_APP_STORE_ROADMAP.md) | Architecture of the zero-backend Community App Store and GitHub Actions CI/CD pipeline. |
| [store/apps.json](store/apps.json) | Live JSON catalog consumed by **`APP.CENTER`**. |

---

## Safety & Disclaimer

> [!WARNING]
> **Hardware safety:** Do not forcibly rotate StackChan's servos by hand while powered, as this can damage the gears or motors.

This is an **unofficial community fork** and is not affiliated with or endorsed by M5Stack. Provided as-is under the [MIT License](LICENSE). You can return to the official M5Stack firmware at any time via `APP.CENTER → Official` or M5Burner.

---

## About & Support

This project is built as a **personal hobby** using my own hardware/resources and **AI-assisted development (vibe coding)**, shared freely for the StackChan community. Bug reports, ideas, and pull requests are always welcome!

<!-- DRAFT SUPPORT LINKS — Uncomment once accounts are created:
If you enjoy this firmware and want to support ongoing hobby development:

[![Ko-fi](https://img.shields.io/badge/Support%20on-Ko--fi-FF5E5B?logo=ko-fi&logoColor=white)](https://ko-fi.com/YOUR_USERNAME)
[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20Me%20a%20Coffee-FFDD00?logo=buy-me-a-coffee&logoColor=black)](https://buymeacoffee.com/YOUR_USERNAME)
-->

---

## Upstream & Community Credits

Based on [M5Stack StackChan](https://github.com/m5stack/StackChan) (`upstream` branch kept intact for reference).

- **Hardware & Docs:** [M5Stack Store](https://shop.m5stack.com/products/stackchan-kawaii-co-created-open-source-ai-desktop-robot) · [Official Docs](https://docs.m5stack.com/en/StackChan) · [StackChan-BSP](https://github.com/m5stack/StackChan-BSP)
- **Original StackChan Creators:** [@stack_chan](https://x.com/stack_chan) (Shinya Ishikawa) & [@mongonta555](https://x.com/mongonta555) (Takao Akaki)
