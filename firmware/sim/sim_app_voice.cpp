#include "sim_apps.h"
#include "sim_ui_helpers.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

/**
 * Preview of StackChan's AppVoice (Always-On Alexa-style Voice OS with
 * full-screen reactive avatar + bottom contextual background-service bar).
 */
namespace sim {

namespace {

constexpr int W = 320;
constexpr int H = 240;

enum class SimVoiceState {
    Listening = 0,
    Thinking,
    Speaking,
    MusicBg,
    Sleep,
};

SimVoiceState s_state = SimVoiceState::Listening;
bool s_in_settings    = false;
bool s_dance          = true;
int s_sensitivity     = 75;

lv_obj_t* s_root         = nullptr;
lv_obj_t* s_main_cont    = nullptr;
lv_obj_t* s_set_cont     = nullptr;
lv_obj_t* s_stage        = nullptr;
lv_obj_t* s_badge_box    = nullptr;
lv_obj_t* s_lbl_badge    = nullptr;
lv_obj_t* s_eye_l        = nullptr;
lv_obj_t* s_eye_r        = nullptr;
lv_obj_t* s_mouth        = nullptr;
lv_obj_t* s_halo_bar     = nullptr;
lv_obj_t* s_ctx_pill     = nullptr;
lv_obj_t* s_lbl_ctx      = nullptr;
lv_obj_t* s_btn_set      = nullptr;
lv_obj_t* s_lbl_sens_val = nullptr;
lv_obj_t* s_btn_dance    = nullptr;

void refresh_voice_ui()
{
    if (!s_root) return;
    if (s_main_cont) {
        if (s_in_settings) lv_obj_add_flag(s_main_cont, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(s_main_cont, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_set_cont) {
        if (s_in_settings) lv_obj_remove_flag(s_set_cont, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_add_flag(s_set_cont, LV_OBJ_FLAG_HIDDEN);
    }

    uint32_t border_col = 0x1E293B;
    int border_w        = 2;
    const char* badge   = "READY";
    uint32_t badge_bg   = community::COL_CARD_HI;
    uint32_t badge_fg   = community::COL_DIM;
    const char* ctx_txt = LV_SYMBOL_AUDIO "  Say \"Hi StackChan\"";

    switch (s_state) {
        case SimVoiceState::Listening:
            border_col = community::COL_TEAL;
            border_w   = 4;
            badge      = "LISTENING";
            badge_bg   = community::COL_TEAL_DK;
            badge_fg   = community::COL_WHITE;
            ctx_txt    = LV_SYMBOL_VOLUME_MAX "  Speak naturally...";
            break;
        case SimVoiceState::Thinking:
            border_col = community::COL_AMBER;
            border_w   = 3;
            badge      = "THINKING";
            badge_bg   = 0x78350F;
            badge_fg   = community::COL_AMBER;
            ctx_txt    = LV_SYMBOL_REFRESH "  Thinking...";
            break;
        case SimVoiceState::Speaking:
            border_col = community::COL_BLUE;
            border_w   = 3;
            badge      = "SPEAKING";
            badge_bg   = 0x1E3A8A;
            badge_fg   = community::COL_WHITE;
            ctx_txt    = LV_SYMBOL_VOLUME_MAX "  Speaking... (tap to stop)";
            break;
        case SimVoiceState::MusicBg:
            border_col = community::COL_GREEN;
            border_w   = 2;
            badge      = "MUSIC";
            badge_bg   = 0x14532D;
            badge_fg   = community::COL_GREEN;
            ctx_txt    = LV_SYMBOL_AUDIO "  Chill Beats 01 | SD";
            break;
        case SimVoiceState::Sleep:
            border_col = community::COL_CARD_HI;
            border_w   = 2;
            badge      = "SLEEP";
            badge_bg   = community::COL_CARD_HI;
            badge_fg   = community::COL_DIM;
            ctx_txt    = LV_SYMBOL_VOLUME_MAX "  Say \"Hi StackChan\" or tap";
            break;
    }

    if (s_stage) {
        lv_obj_set_style_border_color(s_stage, lv_color_hex(border_col), 0);
        lv_obj_set_style_border_width(s_stage, border_w, 0);
    }
    if (s_badge_box) lv_obj_set_style_bg_color(s_badge_box, lv_color_hex(badge_bg), 0);
    if (s_lbl_badge) {
        lv_label_set_text(s_lbl_badge, badge);
        lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(badge_fg), 0);
    }
    if (s_lbl_ctx) lv_label_set_text(s_lbl_ctx, ctx_txt);
    if (s_halo_bar) {
        if (s_state == SimVoiceState::Listening || s_state == SimVoiceState::Speaking) {
            lv_obj_remove_flag(s_halo_bar, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_halo_bar,
                                      lv_color_hex(s_state == SimVoiceState::Listening ? community::COL_TEAL : community::COL_BLUE), 0);
        } else {
            lv_obj_add_flag(s_halo_bar, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (s_lbl_sens_val) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%d%%", s_sensitivity);
        lv_label_set_text(s_lbl_sens_val, buf);
    }
    if (s_btn_dance) {
        lv_obj_set_style_bg_color(s_btn_dance, lv_color_hex(s_dance ? community::COL_TEAL_DK : community::COL_CARD_HI), 0);
    }
}

}  // namespace

void create_voice_preview(lv_obj_t* parent)
{
    destroy_voice_preview();

    const int top_y   = view::get_status_bar_top_offset();
    const int stage_y = top_y + 4;
    const int bar_y   = 198;
    const int bar_h   = 36;
    const int stage_h = (bar_y - 6) - stage_y;

    s_root = lv_obj_create(parent);
    lv_obj_set_pos(s_root, 0, 0);
    lv_obj_set_size(s_root, W, H);
    community::style_box(s_root, community::COL_BG, 0);

    // Main Voice View
    s_main_cont = lv_obj_create(s_root);
    lv_obj_set_pos(s_main_cont, 0, 0);
    lv_obj_set_size(s_main_cont, W, H);
    community::style_box(s_main_cont, community::COL_BG, 0);

    // Full-screen Avatar Stage
    s_stage = lv_obj_create(s_main_cont);
    lv_obj_set_pos(s_stage, 8, stage_y);
    lv_obj_set_size(s_stage, 304, stage_h);
    community::style_box(s_stage, community::COL_CARD, 16);
    lv_obj_set_style_border_width(s_stage, 2, 0);
    lv_obj_set_style_border_color(s_stage, lv_color_hex(0x1E293B), 0);

    // Compact State Badge (top-right inside stage)
    s_badge_box = lv_obj_create(s_stage);
    lv_obj_set_pos(s_badge_box, 206, 8);
    lv_obj_set_size(s_badge_box, 90, 22);
    community::style_box(s_badge_box, community::COL_CARD_HI, 11);

    s_lbl_badge = lv_label_create(s_badge_box);
    lv_obj_center(s_lbl_badge);
    lv_obj_set_style_text_font(s_lbl_badge, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_badge, lv_color_hex(community::COL_WHITE), 0);

    // Classic StackChan Face centered in large stage
    const int cy = stage_h / 2;
    s_eye_l = lv_obj_create(s_stage);
    lv_obj_set_size(s_eye_l, 22, 22);
    lv_obj_set_pos(s_eye_l, 96, cy - 22);
    community::style_box(s_eye_l, community::COL_WHITE, 11);

    s_eye_r = lv_obj_create(s_stage);
    lv_obj_set_size(s_eye_r, 22, 22);
    lv_obj_set_pos(s_eye_r, 186, cy - 22);
    community::style_box(s_eye_r, community::COL_WHITE, 11);

    s_mouth = lv_obj_create(s_stage);
    lv_obj_set_size(s_mouth, 46, 10);
    lv_obj_set_pos(s_mouth, 129, cy + 20);
    community::style_box(s_mouth, community::COL_WHITE, 5);

    // Alexa-style glowing bottom light bar inside stage
    s_halo_bar = lv_obj_create(s_stage);
    lv_obj_set_size(s_halo_bar, 180, 5);
    lv_obj_set_pos(s_halo_bar, 62, stage_h - 10);
    community::style_box(s_halo_bar, community::COL_TEAL, 3);

    // Contextual Background Service Strip (bottom)
    s_ctx_pill = lv_button_create(s_main_cont);
    lv_obj_set_pos(s_ctx_pill, 8, bar_y);
    lv_obj_set_size(s_ctx_pill, 248, bar_h);
    community::style_box(s_ctx_pill, community::COL_CARD, 12);
    lv_obj_add_event_cb(
        s_ctx_pill,
        [](lv_event_t*) {
            int next = (static_cast<int>(s_state) + 1) % 5;
            s_state  = static_cast<SimVoiceState>(next);
            refresh_voice_ui();
        },
        LV_EVENT_CLICKED, nullptr);

    s_lbl_ctx = lv_label_create(s_ctx_pill);
    lv_obj_align(s_lbl_ctx, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_set_width(s_lbl_ctx, 224);
    lv_label_set_long_mode(s_lbl_ctx, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(s_lbl_ctx, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(s_lbl_ctx, lv_color_hex(community::COL_TEXT), 0);

    // Compact Settings Button
    s_btn_set = community::make_btn(s_main_cont, 262, bar_y, 50, bar_h, LV_SYMBOL_SETTINGS, community::COL_CARD_HI,
                                    community::COL_TEXT, &lv_font_montserrat_16);
    lv_obj_add_event_cb(
        s_btn_set,
        [](lv_event_t*) {
            s_in_settings = true;
            refresh_voice_ui();
        },
        LV_EVENT_CLICKED, nullptr);

    // Settings Sub-View
    s_set_cont = lv_obj_create(s_root);
    lv_obj_set_pos(s_set_cont, 0, 0);
    lv_obj_set_size(s_set_cont, W, H);
    community::style_box(s_set_cont, community::COL_BG, 0);

    lv_obj_t* btn_back = community::make_btn(s_set_cont, 8, top_y + 4, 150, 28, "< VOICE SETTINGS",
                                             community::COL_BG, community::COL_TEAL, &lv_font_montserrat_14);
    lv_obj_add_event_cb(
        btn_back,
        [](lv_event_t*) {
            s_in_settings = false;
            refresh_voice_ui();
        },
        LV_EVENT_CLICKED, nullptr);

    lv_obj_t* card_wk = lv_obj_create(s_set_cont);
    lv_obj_set_pos(card_wk, 8, top_y + 38);
    lv_obj_set_size(card_wk, 304, 54);
    community::style_box(card_wk, community::COL_CARD, 12);
    lv_obj_t* l1 = lv_label_create(card_wk);
    lv_obj_set_pos(l1, 12, 8);
    lv_obj_set_style_text_font(l1, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(l1, lv_color_hex(community::COL_DIM), 0);
    lv_label_set_text(l1, "WAKE WORD (/sd/config/voice.txt)");
    lv_obj_t* l2 = lv_label_create(card_wk);
    lv_obj_set_pos(l2, 12, 26);
    lv_obj_set_style_text_font(l2, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(l2, lv_color_hex(community::COL_WHITE), 0);
    lv_label_set_text(l2, "\"Hi StackChan\"");

    lv_obj_t* card_sn = lv_obj_create(s_set_cont);
    lv_obj_set_pos(card_sn, 8, top_y + 98);
    lv_obj_set_size(card_sn, 304, 46);
    community::style_box(card_sn, community::COL_CARD, 12);
    lv_obj_t* ls = lv_label_create(card_sn);
    lv_obj_align(ls, LV_ALIGN_LEFT_MID, 12, 0);
    lv_obj_set_style_text_font(ls, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(ls, lv_color_hex(community::COL_TEXT), 0);
    lv_label_set_text(ls, "Sensitivity");

    lv_obj_t* b_min = community::make_btn(card_sn, 168, 7, 36, 32, "-", community::COL_CARD_HI);
    lv_obj_add_event_cb(b_min, [](lv_event_t*) { s_sensitivity = std::max(10, s_sensitivity - 5); refresh_voice_ui(); }, LV_EVENT_CLICKED, nullptr);
    s_lbl_sens_val = lv_label_create(card_sn);
    lv_obj_set_pos(s_lbl_sens_val, 210, 14);
    lv_obj_set_style_text_font(s_lbl_sens_val, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_lbl_sens_val, lv_color_hex(community::COL_TEAL), 0);
    lv_obj_t* b_pls = community::make_btn(card_sn, 258, 7, 36, 32, "+", community::COL_CARD_HI);
    lv_obj_add_event_cb(b_pls, [](lv_event_t*) { s_sensitivity = std::min(95, s_sensitivity + 5); refresh_voice_ui(); }, LV_EVENT_CLICKED, nullptr);

    s_btn_dance = community::make_btn(s_set_cont, 8, top_y + 150, 148, 38, "DANCE: ON", community::COL_TEAL_DK);
    lv_obj_add_event_cb(s_btn_dance, [](lv_event_t*) { s_dance = !s_dance; refresh_voice_ui(); }, LV_EVENT_CLICKED, nullptr);
    community::make_btn(s_set_cont, 164, top_y + 150, 148, 38, "RELOAD SD", community::COL_BLUE);

    refresh_voice_ui();
}

void update_voice_preview(uint32_t now_ms)
{
    if (!s_root || s_in_settings) return;
    float t = static_cast<float>(now_ms) * 0.006f;

    if (s_mouth) {
        if (s_state == SimVoiceState::Speaking) {
            int mh = 10 + static_cast<int>((std::sin(t * 2.5f) * 0.5f + 0.5f) * 18.0f);
            lv_obj_set_height(s_mouth, mh);
        } else if (s_state == SimVoiceState::MusicBg) {
            int mh = 10 + static_cast<int>((std::sin(t * 1.8f) * 0.5f + 0.5f) * 10.0f);
            lv_obj_set_height(s_mouth, mh);
        } else {
            lv_obj_set_height(s_mouth, 8);
        }
    }

    if (s_halo_bar && !lv_obj_has_flag(s_halo_bar, LV_OBJ_FLAG_HIDDEN)) {
        int w = 120 + static_cast<int>((std::sin(t * 1.4f) * 0.5f + 0.5f) * 140.0f);
        lv_obj_set_width(s_halo_bar, w);
        lv_obj_set_x(s_halo_bar, (304 - w) / 2);
    }
}

void destroy_voice_preview()
{
    if (s_root) {
        lv_obj_delete(s_root);
        s_root = nullptr;
    }
    s_main_cont = s_set_cont = s_stage = s_badge_box = s_lbl_badge = nullptr;
    s_eye_l = s_eye_r = s_mouth = s_halo_bar = s_ctx_pill = s_lbl_ctx = nullptr;
    s_btn_set = s_lbl_sens_val = s_btn_dance = nullptr;
}

}  // namespace sim
