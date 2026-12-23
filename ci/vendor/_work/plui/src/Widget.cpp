// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#include "plui/Widget.hpp"

#include <cmath>

#include "plui/Haptics.hpp"

namespace plui {

// ---------------------------------------------------------------------------
Button::Button(std::string id, Rect rect, Style style)
    : m_id(std::move(id)), m_rect(rect), m_style(style) {}

void Button::draw(draw::Frame &f) const {
    if (!m_visible || !m_rect.valid()) return;
    const float radiusPx = m_style.radius * std::min(m_rect.w, m_rect.h);

    const Color bg = m_pressed ? m_style.bgPressed : m_style.bg;
    f.roundedRect(m_rect, radiusPx, bg);

    // 按下反馈：外圈 + 底板提亮（战斗辅助的视觉反馈）
    if (m_pressed) {
        f.outline(Rect{m_rect.x - 3.0f, m_rect.y - 3.0f, m_rect.w + 6.0f, m_rect.h + 6.0f}, 3.0f,
                  m_style.fg.withAlpha(0xB0));
    } else if (((m_style.border.argb >> 24) & 0xFFu) != 0) {
        f.outline(m_rect, 1.5f, m_style.border);
    }

    // 图标：按内缩 8% 铺满
    if (!m_iconId.empty()) {
        const float inset = std::min(m_rect.w, m_rect.h) * 0.12f;
        f.image(m_iconId,
                Rect{m_rect.x + inset, m_rect.y + inset, m_rect.w - inset * 2.0f,
                     m_rect.h - inset * 2.0f},
                m_style.fg);
    }

    // 进度指示
    if (m_progress >= 0.0f) {
        const float t = std::clamp(m_progress, 0.0f, 1.0f);
        if (m_progressVertical) {
            const Rect track{m_rect.x - 7.0f, m_rect.y + 8.0f, 5.0f,
                             std::max(0.0f, m_rect.h - 16.0f)};
            f.progress(track, t, Color::rgb(0x30, 0xD0, 0xFF), Color::rgb(0, 0, 0, 0x60), true);
        } else {
            const Rect track{m_rect.x + 8.0f, m_rect.bottom() - 12.0f,
                             std::max(0.0f, m_rect.w - 16.0f), 6.0f};
            f.progress(track, t, Color::rgb(0xFF, 0xC0, 0x30), Color::rgb(0, 0, 0, 0x60), false);
        }
    }

    // 数值读数
    if (m_numeric >= 0.0f && m_numericH > 0.0f) {
        f.sevenSeg(static_cast<int>(m_numeric), m_rect.cx() - m_numericH, m_rect.cy() - m_numericH * 0.5f,
                   m_numericH, m_style.fg);
    }

    // 文字（需要字体）
    if (!m_label.empty() && !m_labelFont.empty()) {
        f.text(m_label, m_rect.cx() - m_rect.w * 0.35f, m_rect.cy() - 8.0f,
               std::min(m_rect.w, m_rect.h) * 0.28f, m_style.fg, m_labelFont);
    }
}

// ---------------------------------------------------------------------------
int StepSlider::detentOf(float v) const {
    if (m_spec.step <= 0.0f) return 0;
    return static_cast<int>(std::lround(v / m_spec.step));
}

float StepSlider::snapped(float v) const {
    v = std::clamp(v, m_spec.minValue, m_spec.maxValue);
    if (!m_spec.snap || m_spec.step <= 0.0f) return v;
    const float s = std::round(v / m_spec.step) * m_spec.step;
    return std::clamp(s, m_spec.minValue, m_spec.maxValue);
}

void StepSlider::setValue(float v) {
    m_value = snapped(v);
    m_raw = m_value;
    m_detent = detentOf(m_value);
}

void StepSlider::begin() {
    m_adjusting = true;
    m_labelVisible = false;   // 按下先不显示提示，越过阈值才显示
    m_travel = 0.0f;
    m_raw = m_value;
    m_detent = detentOf(m_value);
}

void StepSlider::dragBy(float dx) {
    if (!m_adjusting) return;
    m_travel += std::fabs(dx);
    if (!m_labelVisible && m_travel > m_spec.slopPx) m_labelVisible = true;

    // 累计位移 → 只对"结果"做吸附（BetterZoom 2.5.4 的教训：
    // 每次触摸事件单独吸附会让慢速拖动看起来卡住不动）
    m_raw = std::clamp(m_raw + dx * m_spec.pixelsPerUnit, m_spec.minValue, m_spec.maxValue);
    const float next = snapped(m_raw);
    const int nextDetent = detentOf(next);
    if (nextDetent != m_detent) {
        m_detent = nextDetent;
        // 只在跨档时震一次；连续调节时才按值变化震
        haptics::pulse(haptics::Pulse{m_spec.stepEffect, 110, 16});
    }
    m_value = next;
}

void StepSlider::end() {
    m_adjusting = false;
    m_labelVisible = false;
    m_travel = 0.0f;
}

void StepSlider::cancel() {
    m_adjusting = false;
    m_labelVisible = false;
    m_travel = 0.0f;
}

} // namespace plui
