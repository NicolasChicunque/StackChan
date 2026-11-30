/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once
#include "../../avatar/avatar.h"
#include "../../avatar/elements/feature.h"
#include <lvgl.h>
#include <smooth_lvgl.hpp>
#include <algorithm>
#include <memory>

namespace stackchan::avatar {

enum class AvatarStyle : uint8_t {
    Classic  = 0,
    Custom   = 1,
    FullFace = 2,
};

AvatarStyle getAvatarStyle();
void setAvatarStyle(AvatarStyle style);

/**
 * @brief Apply consistent image sizing for Custom vs FullFace sprites.
 *
 * - FullFace + native (/sd/avatars_full/, e.g. 320x240): cover target box 1:1.
 * - FullFace + fallback (/sd/avatars/ 180x180): crisp nearest-neighbor face zoom.
 * - Custom: fit cleanly inside target height (existing behavior).
 */
inline void apply_avatar_fit(lv_obj_t* img, const lv_image_dsc_t* dsc, int target_w, int target_h, bool full_face,
                             bool is_native_full, int base_ox = 0, int base_oy = 0)
{
    if (!img || !dsc || !dsc->data || dsc->header.w == 0 || dsc->header.h == 0) return;

    lv_image_set_src(img, dsc);
    const int sw = static_cast<int>(dsc->header.w);
    const int sh = static_cast<int>(dsc->header.h);

    if (full_face && is_native_full) {
        uint32_t sx = static_cast<uint32_t>((target_w * 256) / sw);
        uint32_t sy = static_cast<uint32_t>((target_h * 256) / sh);
        uint32_t sc = std::clamp<uint32_t>(std::max(sx, sy), 64, 512);
        lv_image_set_antialias(img, sc != 256);
        lv_image_set_scale(img, sc);
        lv_obj_align(img, LV_ALIGN_CENTER, base_ox, base_oy);
        return;
    }

    if (full_face) {
        // Smart face close-up zoom on existing /sd/avatars/ sprite (keeps pixel art crisp)
        int crop_w  = std::max(1, (sw * 72) / 100);
        uint32_t sc = std::clamp<uint32_t>(static_cast<uint32_t>((target_w * 256) / crop_w), 128, 768);
        int zoom_oy = -(target_h * 9) / 100;
        lv_image_set_antialias(img, false);
        lv_image_set_scale(img, sc);
        lv_obj_align(img, LV_ALIGN_CENTER, base_ox, base_oy + zoom_oy);
        return;
    }

    uint32_t sc = std::clamp<uint32_t>(static_cast<uint32_t>((target_h * 256) / sh), 96, 320);
    lv_image_set_antialias(img, false);
    lv_image_set_scale(img, sc);
    lv_obj_align(img, LV_ALIGN_CENTER, base_ox, base_oy);
}

/**
 * @brief
 *
 */
class DefaultAvatar : public Avatar {
public:
    lv_color_t primaryColor   = lv_color_white();
    lv_color_t secondaryColor = lv_color_black();

    ~DefaultAvatar() override;

    void init(lv_obj_t* parent, const lv_font_t* font = &lv_font_montserrat_16);
    void setEmotion(const Emotion& emotion) override;
    void update() override;
    void setSpriteVariant(int variant);
    uitk::lvgl_cpp::Container* getPanel() const;

private:
    std::unique_ptr<uitk::lvgl_cpp::Container> _pannel;
    lv_obj_t* _avatar_img      = nullptr;
    bool _avatar_enabled       = false;
    bool _full_enabled         = false;
    AvatarStyle _active_style  = AvatarStyle::Classic;
    int _forced_variant        = -1; // -1 = follow Emotion; 0..6 = manual sprite override
    int _current_sprite        = -1;
    int _last_ox               = 9999;
    int _last_oy               = 9999;
    uint32_t _last_anim_ms     = 0;

    // 0: Calm, 1: Thinking, 2: Happy, 3: Sleepy, 4: Shy, 5: Smug, 6: Pouty
    lv_image_dsc_t _avatar_sprites[7] = {};
    lv_image_dsc_t _full_sprites[7]   = {};
    bool _full_is_native[7]           = {false};
    uint8_t* _avatar_psram_bufs[7]    = {nullptr};

    void ensure_full_sprites_loaded();
    void apply_avatar_sprite(int idx);
    void sync_avatar_style(bool force = false);
};

/**
 * @brief
 *
 */
class DefaultEyes : public Feature {
public:
    DefaultEyes(lv_obj_t* parent, lv_color_t primaryColor, lv_color_t secondaryColor, bool isLeftEye);
    ~DefaultEyes();

    void setPosition(const uitk::Vector2i& position) override;
    void setWeight(int weight) override;
    void setRotation(int rotation) override;
    void setEmotion(const Emotion& emotion) override;
    void setVisible(bool visible) override;
    void setSize(int size) override;

private:
    bool _is_left_eye    = false;
    int _eyelid_offset_y = 0;

    std::unique_ptr<uitk::lvgl_cpp::Container> _container;
    std::unique_ptr<uitk::lvgl_cpp::Container> _eye;
    std::unique_ptr<uitk::lvgl_cpp::Container> _eyelid;
};

/**
 * @brief
 *
 */
class DefaultMouth : public Feature {
public:
    DefaultMouth(lv_obj_t* parent, lv_color_t primaryColor, lv_color_t secondaryColor);
    ~DefaultMouth();

    void setPosition(const uitk::Vector2i& position) override;
    void setWeight(int weight) override;
    void setRotation(int rotation) override;
    void setVisible(bool visible) override;

private:
    std::unique_ptr<uitk::lvgl_cpp::Container> _mouth;
};

/**
 * @brief
 *
 */
class DefaultSpeechBubble : public SpeechBubble {
public:
    DefaultSpeechBubble(lv_obj_t* parent, lv_color_t primaryColor, lv_color_t secondaryColor, const lv_font_t* font);
    ~DefaultSpeechBubble();

    void setSpeech(std::string_view text) override;
    void clearSpeech() override;
    void setVisible(bool visible) override;
    void setTextFont(void* font) override;

private:
    std::unique_ptr<uitk::lvgl_cpp::Container> _container;
    std::unique_ptr<uitk::lvgl_cpp::Image> _arrow;
    std::unique_ptr<uitk::lvgl_cpp::Container> _bubble;
    std::unique_ptr<uitk::lvgl_cpp::Label> _text;
};

}  // namespace stackchan::avatar
