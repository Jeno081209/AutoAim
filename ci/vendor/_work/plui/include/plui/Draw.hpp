// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Draw.hpp —— 绘制面：原语 + 提交节流 + 非法几何自检
//
// 为什么不直接用 pl::modmenu::submitDrawCommands：
//   1. 启动器会整条丢弃 non-finite（NaN/Inf）几何的指令，且只在日志里说一句
//      "Rejected draw command … non-finite geometry or size"——现象就是"mod 加载了但没画出来"；
//   2. Java 侧按 revision 拉取命令，内容不变时反复提交是浪费；但完全不重复提交，
//      在某些界面切换后命令会被清掉（战斗辅助实测），所以需要"变了立即提交 + 定期兜底"；
//   3. 一个 mod 往往有多个 overlay（主 HUD / 按钮 / 提示），必须有统一的 moduleId 命名，
//      否则两个 mod 用同名 module 时，后注册的会被启动器以 duplicate 拒绝，绘制直接消失。
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <pl/ModMenu.hpp>

#include "plui/Types.hpp"

namespace plui::draw {

using Command = pl::modmenu::DrawCommand;

// ---------------------------------------------------------------------------
// 一帧命令集合
// ---------------------------------------------------------------------------
class Frame {
public:
    void clear();
    [[nodiscard]] bool empty() const { return m_cmds.empty(); }
    [[nodiscard]] const std::vector<Command> &commands() const { return m_cmds; }
    [[nodiscard]] std::vector<Command> &commands() { return m_cmds; }

    void rect(Rect r, Color c);
    // 圆角矩形：用分层矩形近似（启动器没有圆角原语，这是三个 mod 实测可行的画法）
    void roundedRect(Rect r, float radiusPx, Color c);
    // 按下外圈：比按钮大一圈的描边（用四条边矩形拼）
    void outline(Rect r, float thickness, Color c);
    void circle(float cx, float cy, float radius, Color c);
    void line(float x1, float y1, float x2, float y2, float thickness, Color c);
    void image(std::string_view imageId, Rect r, Color tint = Color::rgb(255, 255, 255));
    void text(std::string_view text, float x, float y, float size, Color c,
              std::string_view fontId = {});
    // 进度条（t 会被 clamp 到 0..1）；vertical = 自下而上
    void progress(Rect track, float t, Color fg, Color bg, bool vertical = false);
    // 没有字体时的数字显示（七段数码管，纯矩形拼）
    void sevenSeg(int value, float x, float y, float digitH, Color c);

private:
    std::vector<Command> m_cmds;
};

// ---------------------------------------------------------------------------
// 一个 overlay 的提交面
// ---------------------------------------------------------------------------
class Surface {
public:
    explicit Surface(std::string moduleId);

    // 模块是否注册成功。未注册时提交不会显示，Surface 会在日志里明确提示。
    void markRegistered(bool ok) { m_registered = ok; }
    [[nodiscard]] bool registered() const { return m_registered; }
    [[nodiscard]] const std::string &moduleId() const { return m_moduleId; }

    void setRefreshIntervalMs(int ms) { m_refreshMs = ms; }
    void invalidate() { m_force.store(true, std::memory_order_relaxed); }

    // 提交：内容指纹变了立即提交；否则最多每 refreshMs 兜底提交一次。
    void submit(Frame &frame);
    // 清空（把命令列表置空并提交，用于隐藏）
    void hide();

    struct Stats {
        uint64_t submitted{0};
        uint64_t skipped{0};
        uint64_t sanitized{0};
        uint64_t dropped{0};
        size_t lastCount{0};
    };
    [[nodiscard]] const Stats &stats() const { return m_stats; }

private:
    std::string m_moduleId;
    bool m_registered{true};
    std::atomic<bool> m_force{true};
    int m_refreshMs{2000};
    long long m_lastSubmitMs{0};
    uint64_t m_lastHash{0};
    Stats m_stats;
};

// 供 Surface 与测试使用的工具
uint64_t hashCommands(const std::vector<Command> &cmds);
// 丢弃 non-finite 几何并返回丢弃数量
size_t sanitize(std::vector<Command> &cmds);

} // namespace plui::draw
