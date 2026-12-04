/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#include "workers.h"

#include <apps/common/status_bar/status_bar.h>
#include <hal/config/config_registry.h>
#include <hal/config/safe_nvs.h>
#include <hal/hal.h>
#include <hal/storage/sd_storage_service.h>
#include <hal/web_setup/web_setup_service.h>
#include <mooncake_log.h>
#include <ssid_manager.h>

using namespace uitk::lvgl_cpp;
using namespace setup_workers;
using hal::web_setup::PortalMode;
using hal::web_setup::PortalStatus;
using hal::web_setup::WebSetupService;

namespace {

constexpr const char* kTag = "Setup-WebPortal";

void applyDarkBtnStyle(Button& btn, uint32_t bgHex, uint32_t fgHex, const lv_font_t* font = &lv_font_montserrat_16)
{
    btn.setBgColor(lv_color_hex(bgHex));
    btn.setBorderWidth(0);
    btn.setShadowWidth(0);
    btn.setRadius(12);
    btn.label().setTextFont(font);
    btn.label().setTextColor(lv_color_hex(fgHex));
}

}  // namespace

WebSetupWorker::WebSetupWorker(bool forceSoftAp) : _force_softap(forceSoftAp)
{
    const int top_y = view::is_status_bar_created() ? view::get_status_bar_top_offset() : 0;

    _panel = std::make_unique<Container>(lv_screen_active());
    _panel->setSize(320, 240);
    _panel->setPos(0, 0);
    _panel->setBgColor(lv_color_hex(0x0B0F1A));
    _panel->setBorderWidth(0);
    _panel->setRadius(0);
    _panel->setPadding(0, 0, 0, 0);
    _panel->removeFlag(LV_OBJ_FLAG_SCROLLABLE);

    _qr_card = std::make_unique<Container>(_panel->get());
    _qr_card->setSize(128, 128);
    _qr_card->setPos(10, top_y + 4);
    _qr_card->setBgColor(lv_color_hex(0xFFFFFF));
    _qr_card->setBorderWidth(0);
    _qr_card->setRadius(10);
    _qr_card->setPadding(0, 0, 0, 0);
    _qr_card->removeFlag(LV_OBJ_FLAG_SCROLLABLE);

    _qr = std::make_unique<Qrcode>(_qr_card->get());
    _qr->setSize(118);
    _qr->setDarkColor(lv_color_hex(0x0B0F1A));
    _qr->setLightColor(lv_color_hex(0xFFFFFF));
    _qr->align(LV_ALIGN_CENTER, 0, 0);

    _lbl_title = std::make_unique<Label>(_panel->get());
    _lbl_title->setPos(146, top_y + 6);
    _lbl_title->setWidth(166);
    _lbl_title->setTextFont(&lv_font_montserrat_16);
    _lbl_title->setTextColor(lv_color_hex(0x2DD4BF));
    _lbl_title->setText("WEB SETUP");

    _lbl_info = std::make_unique<Label>(_panel->get());
    _lbl_info->setPos(146, top_y + 30);
    _lbl_info->setWidth(166);
    _lbl_info->setHeight(104);
    _lbl_info->setLongMode(LV_LABEL_LONG_MODE_WRAP);
    _lbl_info->setTextFont(&lv_font_montserrat_14);
    _lbl_info->setTextColor(lv_color_hex(0xE2E8F0));
    _lbl_info->setText("Starting portal...");

    auto& svc     = WebSetupService::instance();
    const bool ok = _force_softap ? svc.startSoftAp() : svc.startAuto();
    _started      = ok;
    if (!ok) {
        _lbl_info->setText("Port :80 busy or failed.\nTry again.");
    }
    update();
}

WebSetupWorker::~WebSetupWorker()
{
    if (_led_notified) {
        GetHAL().showRgbColor(0, 0, 0);
        _led_notified = false;
    }
    WebSetupService::instance().stop(true);
}

void WebSetupWorker::rebuild_controls(int mode, bool auth, bool hasPendingNonce)
{
    _btn_primary.reset();
    _btn_hotspot.reset();
    _btn_secondary.reset();
    _primary_clicked   = false;
    _hotspot_clicked   = false;
    _secondary_clicked = false;

    const auto pmode = static_cast<PortalMode>(mode);
    if (pmode == PortalMode::SoftApProvisioning || pmode == PortalMode::FallbackSoftAp) {
        _btn_primary = std::make_unique<Button>(_panel->get());
        _btn_primary->setPos(24, 182);
        _btn_primary->setSize(272, 42);
        applyDarkBtnStyle(*_btn_primary, 0x232C4A, 0xFFFFFF);
        _btn_primary->label().setText("Use Offline");
        _btn_primary->onClick().connect([this]() { _primary_clicked = true; });
        return;
    }

    if (pmode == PortalMode::SwitchingWifi) {
        _btn_secondary = std::make_unique<Button>(_panel->get());
        _btn_secondary->setPos(24, 182);
        _btn_secondary->setSize(272, 42);
        applyDarkBtnStyle(*_btn_secondary, 0x232C4A, 0xFFFFFF);
        _btn_secondary->label().setText("Cancel");
        _btn_secondary->onClick().connect([this]() { _secondary_clicked = true; });
        return;
    }

    if (pmode == PortalMode::WifiConnected) {
        _btn_primary = std::make_unique<Button>(_panel->get());
        _btn_primary->setPos(10, 182);
        _btn_primary->setSize(146, 42);
        if (!auth && hasPendingNonce) {
            applyDarkBtnStyle(*_btn_primary, 0x3B82F6, 0xFFFFFF);
            _btn_primary->label().setText("Authorize");
        } else {
            applyDarkBtnStyle(*_btn_primary, 0x232C4A, 0xFFFFFF);
            _btn_primary->label().setText("More Setup");
        }
        _btn_primary->onClick().connect([this]() { _primary_clicked = true; });

        _btn_secondary = std::make_unique<Button>(_panel->get());
        _btn_secondary->setPos(164, 182);
        _btn_secondary->setSize(146, 42);
        applyDarkBtnStyle(*_btn_secondary, 0x22C55E, 0x062825);
        _btn_secondary->label().setText("Continue");
        _btn_secondary->onClick().connect([this]() { _secondary_clicked = true; });
        return;
    }

    _btn_primary = std::make_unique<Button>(_panel->get());
    _btn_primary->setPos(8, 182);
    _btn_primary->setSize(124, 42);
    applyDarkBtnStyle(*_btn_primary, auth ? 0x22C55E : 0x3B82F6, 0xFFFFFF, &lv_font_montserrat_14);
    _btn_primary->label().setText(auth ? "Authorized" : "Authorize");
    _btn_primary->onClick().connect([this]() { _primary_clicked = true; });

    _btn_hotspot = std::make_unique<Button>(_panel->get());
    _btn_hotspot->setPos(138, 182);
    _btn_hotspot->setSize(92, 42);
    applyDarkBtnStyle(*_btn_hotspot, 0x232C4A, 0xFFFFFF, &lv_font_montserrat_14);
    _btn_hotspot->label().setText("Hotspot");
    _btn_hotspot->onClick().connect([this]() { _hotspot_clicked = true; });

    _btn_secondary = std::make_unique<Button>(_panel->get());
    _btn_secondary->setPos(236, 182);
    _btn_secondary->setSize(76, 42);
    applyDarkBtnStyle(*_btn_secondary, 0xEF4444, 0xFFFFFF, &lv_font_montserrat_14);
    _btn_secondary->label().setText("Close");
    _btn_secondary->onClick().connect([this]() { _secondary_clicked = true; });
}

void WebSetupWorker::update()
{
    auto& svc = WebSetupService::instance();
    if (_primary_clicked) {
        _primary_clicked = false;
        const auto cur   = svc.getStatus();
        if (cur.mode == PortalMode::SoftApProvisioning || cur.mode == PortalMode::FallbackSoftAp) {
            svc.selectUseOffline();
            _is_done = true;
            return;
        }
        if (cur.mode == PortalMode::WifiConnected && (cur.browserAuthorized || cur.pendingNonceCount == 0)) {
            svc.enterLanPortalMode();
        } else {
            svc.authorizePendingBrowser();
        }
    }
    if (_hotspot_clicked) {
        _hotspot_clicked = false;
        if (!svc.startSoftAp()) {
            _lbl_info->setText("Hotspot start failed.");
            return;
        }
        _last_poll_ms = 0;
        _last_mode    = -1;
    }
    if (_secondary_clicked) {
        _secondary_clicked = false;
        const auto cur     = svc.getStatus();
        if (cur.mode == PortalMode::WifiConnected) {
            svc.acknowledgeConnected();
        } else {
            svc.stop(false);
        }
        _is_done = true;
        return;
    }

    const uint32_t now = GetHAL().millis();
    if (now - _last_poll_ms < 200 && _last_mode >= 0) {
        return;
    }
    _last_poll_ms = now;

    svc.tick();
    const PortalStatus st = svc.getStatus();

    if (st.offlineRequested || st.finishedAndConnected || (_started && st.mode == PortalMode::Stopped)) {
        _is_done = true;
        return;
    }

    const bool isConnectedState =
        (st.mode == PortalMode::WifiConnected) ||
        (st.mode == PortalMode::SwitchingWifi && st.wifiState == "connected");
    if (isConnectedState && !_led_notified) {
        GetHAL().showRgbColor(0, 180, 70);
        _led_notified = true;
    } else if (!isConnectedState && _led_notified) {
        GetHAL().showRgbColor(0, 0, 0);
        _led_notified = false;
    }

    if (!_started) {
        if (_last_mode != -2) {
            _last_mode = -2;
            _btn_primary.reset();
            _btn_hotspot.reset();
            _btn_secondary = std::make_unique<Button>(_panel->get());
            _btn_secondary->setPos(95, 184);
            _btn_secondary->setSize(130, 40);
            applyDarkBtnStyle(*_btn_secondary, 0xEF4444, 0xFFFFFF, &lv_font_montserrat_14);
            _btn_secondary->label().setText("Close");
            _btn_secondary->onClick().connect([this]() { _secondary_clicked = true; });
        }
        return;
    }

    const int modeInt             = static_cast<int>(st.mode);
    const bool hasPendingNow      = st.pendingNonceCount > 0;
    const bool hadPendingBefore   = _last_pending_nonces > 0;
    if (modeInt != _last_mode || st.browserAuthorized != _last_auth || st.wifiState != _last_wifi_state ||
        hasPendingNow != hadPendingBefore) {
        _last_mode           = modeInt;
        _last_auth           = st.browserAuthorized;
        _last_wifi_state     = st.wifiState;
        _last_pending_nonces = st.pendingNonceCount;
        rebuild_controls(modeInt, st.browserAuthorized, hasPendingNow);

        if (st.mode == PortalMode::SoftApProvisioning) {
            _lbl_title->setTextColor(lv_color_hex(0x2DD4BF));
            _lbl_title->setText("SOFTAP SETUP");
        } else if (st.mode == PortalMode::FallbackSoftAp) {
            const bool isFail = (st.wifiState == "failed");
            _lbl_title->setTextColor(lv_color_hex(isFail ? 0xEF4444 : 0xF59E0B));
            _lbl_title->setText(isFail ? "WI-FI FAILED (AP)" : "FALLBACK AP");
        } else if (st.mode == PortalMode::SwitchingWifi) {
            const bool verified = (st.wifiState == "connected");
            _lbl_title->setTextColor(lv_color_hex(verified ? 0x22C55E : 0xF59E0B));
            _lbl_title->setText(verified ? "WI-FI VERIFIED!" : "CONNECTING...");
        } else if (st.mode == PortalMode::WifiConnected) {
            _lbl_title->setTextColor(lv_color_hex(0x22C55E));
            _lbl_title->setText("WI-FI CONNECTED!");
        } else {
            _lbl_title->setTextColor(lv_color_hex(0x2DD4BF));
            _lbl_title->setText("LAN WEB SETUP");
        }
    }

    if (!st.qrPayload.empty() && st.qrPayload != _last_qr) {
        _last_qr = st.qrPayload;
        _qr->update(_last_qr);
    }

    std::string displayInfo;
    uint32_t infoColor = 0xE2E8F0;
    if (st.mode == PortalMode::SoftApProvisioning || st.mode == PortalMode::FallbackSoftAp) {
        displayInfo = "SSID:\n" + st.apSsid + "\nhttp://192.168.4.1/\n" + st.stateMsg;
        if (st.wifiState == "failed") infoColor = 0xFCA5A5;
    } else if (st.mode == PortalMode::SwitchingWifi) {
        if (st.wifiState == "connected") {
            displayInfo = "Wi-Fi: " + st.wifiSsid + "\nIP: " + st.wifiIp + "\nStarting LAN...";
            infoColor   = 0xDCFCE7;
        } else {
            displayInfo = st.stateMsg + "\n\nPlease wait...";
            infoColor   = 0xFDE68A;
        }
    } else if (st.mode == PortalMode::WifiConnected) {
        displayInfo = "Wi-Fi: " + st.wifiSsid + "\nIP: " + st.wifiIp + "\n" + st.url + "\nToken: " + st.token;
        infoColor   = 0xDCFCE7;
    } else {
        displayInfo = st.url + "\nToken: " + st.token + "\n" + st.stateMsg;
        if (st.wifiState == "failed") infoColor = 0xFCA5A5;
    }
    if (displayInfo != _last_msg) {
        _last_msg = displayInfo;
        _lbl_info->setTextColor(lv_color_hex(infoColor));
        _lbl_info->setText(displayInfo);
    }
}

SdImportWorker::SdImportWorker()
{
    const int top_y = view::is_status_bar_created() ? view::get_status_bar_top_offset() : 0;

    _panel = std::make_unique<Container>(lv_screen_active());
    _panel->setSize(320, 240);
    _panel->setPos(0, 0);
    _panel->setBgColor(lv_color_hex(0x0B0F1A));
    _panel->setBorderWidth(0);
    _panel->setRadius(0);
    _panel->removeFlag(LV_OBJ_FLAG_SCROLLABLE);

    _lbl_title = std::make_unique<Label>(_panel->get());
    _lbl_title->setPos(14, top_y + 8);
    _lbl_title->setTextFont(&lv_font_montserrat_20);
    _lbl_title->setTextColor(lv_color_hex(0x2DD4BF));
    _lbl_title->setText("Import from microSD");

    _lbl_status = std::make_unique<Label>(_panel->get());
    _lbl_status->setPos(14, top_y + 42);
    _lbl_status->setWidth(292);
    _lbl_status->setHeight(110);
    _lbl_status->setLongMode(LV_LABEL_LONG_MODE_WRAP);
    _lbl_status->setTextFont(&lv_font_montserrat_14);
    _lbl_status->setTextColor(lv_color_hex(0xE2E8F0));
    _lbl_status->setText(
        "Reads /sd/config/backup.json or legacy .txt files into NVS.\n"
        "Requires FAT32 microSD card.");

    _btn_import = std::make_unique<Button>(_panel->get());
    _btn_import->setPos(14, 182);
    _btn_import->setSize(190, 42);
    applyDarkBtnStyle(*_btn_import, 0x2DD4BF, 0x062825);
    _btn_import->label().setText("Import Now");
    _btn_import->onClick().connect([this]() { _import_clicked = true; });

    _btn_back = std::make_unique<Button>(_panel->get());
    _btn_back->setPos(214, 182);
    _btn_back->setSize(92, 42);
    applyDarkBtnStyle(*_btn_back, 0x232C4A, 0xFFFFFF);
    _btn_back->label().setText("Back");
    _btn_back->onClick().connect([this]() { _back_clicked = true; });
}

void SdImportWorker::update()
{
    if (_back_clicked) {
        _is_done = true;
        return;
    }
    if (!_import_clicked) return;
    _import_clicked = false;

    std::string source, err;
    auto mr = hal::storage::MountResult::IoError;
    hal::config::SafeNvs::instance().runOnInternalSramWorker([&]() {
        mr = hal::storage::SdStorageService::instance().importFromSd(
            hal::config::ConfigRegistry::instance(), source, err, 2500);
    });
    if (mr == hal::storage::MountResult::Ok) {
        _lbl_status->setTextColor(lv_color_hex(0x22C55E));
        _lbl_status->setText(("Imported cleanly (" + source + ").").c_str());
    } else {
        _lbl_status->setTextColor(lv_color_hex(0xEF4444));
        _lbl_status->setText(err.empty() ? hal::storage::mountResultMessage(mr) : err.c_str());
    }
}
