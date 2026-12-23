// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Widget.hpp —— 统一控件模型：按钮（可带进度指示与拖动）+ 分档滑动
//
// 三个 mod 的按钮差异（改造前）：
//   战斗辅助：多指 pointerId 表，DOWN 消费、MOVE 放行，左滑调间隔（吸附+震动+到档才显示数值）
//   碰撞箱  ：只认 ACTION_DOWN，单指，双进度条（横=外扩X、竖=外扩Y）
//   BetterZoom：从不消费，靠游戏 motion-event 钩子摘掉按钮手指；滑动手感用"累计位移再吸附"
// 统一后的模型：所有控件都走 TouchRouter 的捕获机制；"是否消费"由 Router 统一策略决定；
// 滑动一律"累计位移 → 只在结果上吸附 → 只在跨档时震一次"。
#pragma once

#include <functional>
#include <string>

#include "plui/Draw.hpp"
#include "plui/Types.hpp"

namespace plui {

// ---------------------------------------------------------------------------
// 按钮
// ---------------------------------------------------------------------------
class Button {
public:
    Button(std::string id, Rect rect, Style style = {});

    void setRect(Rect r) { m_rect = r; }
    [[nodiscard]] Rect rect() const { return m_rect; }
    void setStyle(const Style &s) { m_style = s; }
    [[nodiscard]] Style &style() { return m_style; }

    void setIcon(std::string imageId) { m_iconId = std::move(imageId); }
    void setVisible(bool v) { m_visible = v; }
    [[nodiscard]] bool visible() const { return m_visible; }
    void setEnabled(bool v) { m_enabled = v; }
    [[nodiscard]] bool enabled() const { return m_enabled; }

    // 需要先用 registerFont 注册字体，否则不画（启动器没有内置字体）
    void setLabel(std::string text, std::string fontId = {}) {
        m_label = std::move(text);
        m_labelFont = std::move(fontId);
    }
    // 数值读数（七段数码管，无需字体）：value < 0 表示不画
    void setNumeric(int value, float digitH = 0.0f) {
        m_numeric = value;
        m_numericH = digitH;
    }

    // 进度指示：t < 0 关闭；vertical = 画在按钮左缘外侧
    void setProgress(float t, bool vertical = false) {
        m_progress = t;
        m_progressVertical = vertical;
    }

    void onTap(std::function<void()> cb) { m_onTap = std::move(cb); }
    void onDragStart(std::function<void()> cb) { m_onDragStart = std::move(cb); }
    void onDrag(std::function<void(float dx, float dy)> cb) { m_onDrag = std::move(cb); }
    void onDragEnd(std::function<void(bool dragged)> cb) { m_onDragEnd = std::move(cb); }

    [[nodiscard]] bool pressed() const { return m_pressed; }
    [[nodiscard]] bool dragging() const { return m_dragging; }
    void setPressed(bool p) { m_pressed = p; }
    void setDragging(bool d) { m_dragging = d; }

    // TouchRouter 专用：把指针状态翻译成宿主回调
    void handleTap() {
        if (m_onTap) m_onTap();
    }
    void handleDragStart() {
        if (m_onDragStart) m_onDragStart();
    }
    void handleDrag(float dx, float dy) {
        if (m_onDrag) m_onDrag(dx, dy);
    }
    void handleDragEnd(bool dragged) {
        if (m_onDragEnd) m_onDragEnd(dragged);
    }
    void handleDragCancel() {
        if (m_onDragEnd) m_onDragEnd(false);
    }

    [[nodiscard]] const std::string &id() const { return m_id; }
    [[nodiscard]] bool hitTest(float x, float y) const { return m_visible && m_rect.contains(x, y); }

    // 绘制：底板（含按下高亮与外圈） → 图标 → 进度 → 数值/文字
    void draw(draw::Frame &frame) const;

private:
    std::string m_id;
    Rect m_rect;
    Style m_style;
    std::string m_iconId;
    std::string m_label;
    std::string m_labelFont;
    float m_numeric{-1.0f};
    float m_numericH{0.0f};
    float m_progress{-1.0f};
    bool m_progressVertical{false};
    bool m_visible{true};
    bool m_enabled{true};
    bool m_pressed{false};
    bool m_dragging{false};

    std::function<void()> m_onTap;
    std::function<void()> m_onDragStart;
    std::function<void(float, float)> m_onDrag;
    std::function<void(bool)> m_onDragEnd;
};

// ---------------------------------------------------------------------------
// 分档滑动（吸附 + 跨档震动 + 到达阈值才显示提示）
// ---------------------------------------------------------------------------
class StepSlider {
public:
    struct Spec {
        float minValue{1.0f};
        float maxValue{2000.0f};
        float step{100.0f};       // 吸附粒度
        float pixelsPerUnit{1.0f}; // 手指移动 1px 对应多少值
        bool snap{true};           // false = 连续调节
        HapticEffect stepEffect{HapticEffect::Tick};
        float slopPx{24.0f};       // 超过才算"拖动"，才显示数值提示
    };

    explicit StepSlider(Spec spec) : m_spec(spec) {}

    [[nodiscard]] float value() const { return m_value; }
    void setValue(float v);
    [[nodiscard]] bool snap() const { return m_spec.snap; }
    void setSnap(bool s) { m_spec.snap = s; }
    void setStep(float s) { m_spec.step = s > 0.0f ? s : 1.0f; }
    void setPixelsPerUnit(float p) { m_spec.pixelsPerUnit = p; }
    void setSlopPx(float p) { m_spec.slopPx = p; }
    void setRange(float lo, float hi) {
        m_spec.minValue = lo;
        m_spec.maxValue = hi;
        setValue(m_value);
    }
    void setStepEffect(HapticEffect e) { m_spec.stepEffect = e; }

    // 手势驱动
    void begin();
    void dragBy(float dx);
    void end();
    void cancel();

    [[nodiscard]] bool adjusting() const { return m_adjusting; }
    [[nodiscard]] bool labelVisible() const { return m_labelVisible; }
    [[nodiscard]] int detentIndex() const { return m_detent; }

private:
    [[nodiscard]] int detentOf(float v) const;
    [[nodiscard]] float snapped(float v) const;

    Spec m_spec;
    float m_value{0.0f};
    float m_raw{0.0f};
    float m_travel{0.0f};
    int m_detent{0};
    bool m_adjusting{false};
    bool m_labelVisible{false};
};

} // namespace plui
