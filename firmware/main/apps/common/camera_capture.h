/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <hal/board/hal_bridge.h>
#include <jpg/image_to_jpeg.h>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace camera_capture {

/**
 * @brief Captures one live JPEG frame from StackChan's onboard camera.
 * Shared by AntigravityBridge (/snapshot) and RobotVoiceSkill (camera_see).
 */
inline bool capture_jpeg(std::vector<uint8_t>& out_jpeg, int quality = 75, std::string* out_err = nullptr)
{
    out_jpeg.clear();
    auto* camera = hal_bridge::board_get_camera();
    if (!camera) {
        if (out_err) *out_err = "Camera unavailable";
        return false;
    }

    auto frame_lock = camera->TryLockFrame();
    if (!frame_lock.owns_lock()) {
        if (out_err) *out_err = "Camera busy";
        return false;
    }

    bool captured = false;
    for (int attempt = 0; attempt < 3 && !captured; ++attempt) {
        captured = camera->StreamCaptures();
    }
    if (!captured) {
        if (out_err) *out_err = "Capture failed";
        return false;
    }

    uint8_t* jpeg_data = nullptr;
    size_t jpeg_len    = 0;
    const bool encoded = image_to_jpeg(const_cast<uint8_t*>(camera->GetFrameData()), camera->GetFrameSize(),
                                       camera->GetFrameWidth(), camera->GetFrameHeight(),
                                       static_cast<v4l2_pix_fmt_t>(camera->GetFrameFormat()), quality, &jpeg_data,
                                       &jpeg_len);
    if (!encoded || !jpeg_data || jpeg_len == 0) {
        if (jpeg_data) {
            std::free(jpeg_data);
        }
        if (out_err) *out_err = "JPEG encode failed";
        return false;
    }

    out_jpeg.assign(jpeg_data, jpeg_data + jpeg_len);
    std::free(jpeg_data);
    return true;
}

}  // namespace camera_capture
