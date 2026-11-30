/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once
#include <lvgl.h>
#include <string_view>

LV_FONT_DECLARE(MontserratSemiBold26);

extern const char ogg_camera_shutter_start[] asm("_binary_camera_shutter_ogg_start");
extern const char ogg_camera_shutter_end[] asm("_binary_camera_shutter_ogg_end");
static const std::string_view OGG_CAMERA_SHUTTER{
    static_cast<const char*>(ogg_camera_shutter_start),
    static_cast<size_t>(ogg_camera_shutter_end - ogg_camera_shutter_start)};

extern const char ogg_new_notification_start[] asm("_binary_new_notification_ogg_start");
extern const char ogg_new_notification_end[] asm("_binary_new_notification_ogg_end");
static const std::string_view OGG_NEW_NOTIFICATION{
    static_cast<const char*>(ogg_new_notification_start),
    static_cast<size_t>(ogg_new_notification_end - ogg_new_notification_start)};

namespace assets {

lv_image_dsc_t get_image(std::string_view name);

/**
 * @brief Load a custom avatar sprite. When `prefer_full` is true, checks
 *        `/sd/avatars_full/` first (native 320x240 full-screen sprites) and
 *        falls back to `/sd/avatars/` (existing sprites) if not found.
 *        Sets `*out_is_full = true` when served from `/sd/avatars_full/`.
 */
lv_image_dsc_t get_avatar_image(std::string_view name, bool prefer_full, bool* out_is_full = nullptr);

}  // namespace assets
