// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Touch.hpp —— 多指触摸路由 + 屏幕尺寸
//
// 统一规则（替代三个 mod 各自实现的差异）：
//   * 每个 pointerId 独立一个槽位，DOWN/POINTER_DOWN 命中控件即捕获；
//   * 第二根手指不受第一根影响：按着按钮的手指不会挡住另一根手指转视角；
//   * MOVE 一律不消费（把事件还给游戏），只有 DOWN/UP 命中时才消费；
//   * 拖动判定用"相对按下点的总位移"，与 tap 互斥；超过 slop 才进入拖动；
//   * 消费策略可关（某些 mod 需要游戏继续看到这根手指，靠游戏 motion-event 钩子摘除，
//     见 docs/01 的"两种触摸隔离方案"）。
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

#include <jni.h>
#include <pl/Input.hpp>

#include "plui/Widget.hpp"

namespace plui {

class TouchRouter {
public:
    static constexpr int kMaxPointers = 16;

    void add(Button *button);
    void remove(Button *button);

    // true（默认）：落在控件上的 DOWN/UP 返回 true，游戏不会把这根手指当成相机操作
    void setConsume(bool on) { m_consume = on; }
    [[nodiscard]] bool consume() const { return m_consume; }
    void setTapTimeoutMs(int ms) { m_tapTimeoutMs = ms; }
    void setSlopPx(float px) { m_slopPx = px; }

    bool onTouch(const pl::input::TouchEvent &event);
    void cancelAll();

    // 摘指掩码：第 n 位 = pointerId n 应被 plui::motion 从游戏输入里摘掉。
    [[nodiscard]] std::atomic<uint32_t> *stripMask() { return &m_stripMask; }

    struct Stats {
        uint64_t downs{0};
        uint64_t taps{0};
        uint64_t drags{0};
        uint64_t ignored{0};
    };
    [[nodiscard]] const Stats &stats() const { return m_stats; }

private:
    struct Slot {
        bool active{false};
        Button *widget{nullptr};
        float downX{0}, downY{0}, lastX{0}, lastY{0};
        long long downMs{0};
        bool dragging{false};
    };

    [[nodiscard]] Button *hitTest(float x, float y) const;
    Slot *slotFor(int pointerId);

    std::vector<Button *> m_widgets;
    std::array<Slot, kMaxPointers> m_slots{};
    std::atomic<uint32_t> m_stripMask{0};
    bool m_consume{true};
    int m_tapTimeoutMs{350};
    float m_slopPx{12.0f};
    Stats m_stats;
};

// ---------------------------------------------------------------------------
// 屏幕尺寸：优先 JNI DisplayMetrics，失败时用触摸坐标观测值兜底
// ---------------------------------------------------------------------------
namespace screen {
// 绑定 JavaVM（JNI DisplayMetrics 查询用；不绑也能跑，只是会退回触摸观测值）
void setJavaVm(JavaVM *vm);
bool query(int &width, int &height);
void invalidate();
int width();
int height();
// 触摸回调里顺手调用，用于观测真实分辨率（兜底路径）
void noteTouch(float x, float y);
} // namespace screen

} // namespace plui
