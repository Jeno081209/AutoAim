// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Types.hpp —— 基础类型（零依赖，可被任何 preloader 原生模组静态链接）
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

namespace plui {

// ---------------------------------------------------------------------------
// 颜色：0xAARRGGBB，与启动器 DrawCommand.color 同格式
// ---------------------------------------------------------------------------
struct Color {
    uint32_t argb{0};

    static constexpr Color rgb(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        return Color{(static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(r) << 16) |
                     (static_cast<uint32_t>(g) << 8) | b};
    }
    // 调制整体不透明度（0..1），用于按钮透明度设置项
    [[nodiscard]] Color withOpacity(float o) const {
        o = std::clamp(o, 0.0f, 1.0f);
        const auto a = static_cast<uint32_t>(((argb >> 24) & 0xFFu) * o);
        return Color{(argb & 0x00FFFFFFu) | (a << 24)};
    }
    [[nodiscard]] Color withAlpha(uint8_t a) const {
        return Color{(argb & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24)};
    }
};

// ---------------------------------------------------------------------------
// 屏幕像素矩形
// ---------------------------------------------------------------------------
struct Rect {
    float x{0}, y{0}, w{0}, h{0};

    [[nodiscard]] bool valid() const { return w > 0.0f && h > 0.0f; }
    [[nodiscard]] float right() const { return x + w; }
    [[nodiscard]] float bottom() const { return y + h; }
    [[nodiscard]] float cx() const { return x + w * 0.5f; }
    [[nodiscard]] float cy() const { return y + h * 0.5f; }
    [[nodiscard]] bool contains(float px, float py) const {
        return valid() && px >= x && px <= right() && py >= y && py <= bottom();
    }
};

// ---------------------------------------------------------------------------
// 通用视觉风格
// ---------------------------------------------------------------------------
struct Style {
    Color bg{Color::rgb(0x20, 0x20, 0x30, 0xCC)};
    Color bgPressed{Color::rgb(0x40, 0x60, 0x10, 0xE6)};
    Color border{Color::rgb(0xFF, 0xFF, 0xFF, 0x33)};
    Color fg{Color::rgb(0xFF, 0xFF, 0xFF, 0xFF)};
    float radius{0.18f};   // 相对短边的圆角比例
};

// ---------------------------------------------------------------------------
// 震动效果（对齐 android.os.VibrationEffect 预置常量）
// ---------------------------------------------------------------------------
enum class HapticEffect : int {
    Off = -1,
    OneShot = -2,        // 用 amplitude + durationMs
    Click = 0,           // PREDEFINED_CLICK
    DoubleClick = 1,     // PREDEFINED_DOUBLE_CLICK
    Tick = 2,            // PREDEFINED_TICK
    Thud = 3,            // PREDEFINED_THUD
    Pop = 4,             // PREDEFINED_POP
    HeavyClick = 5,      // PREDEFINED_HEAVY_CLICK
};

} // namespace plui
