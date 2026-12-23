// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Motion.hpp —— 把"按钮手指"从游戏的输入事件里摘掉
//
// 为什么需要它（2026-11-15 实测 + BetterZoom 的同一结论）：
//   Android 的 MotionEvent 一次携带**所有**按下的指针。用"消费 DOWN"来挡住按钮手指，
//   游戏就永远看不到那根手指的 DOWN；之后第二根手指报的是 POINTER_DOWN，事件里却含着一个
//   游戏不认识的指针 —— 引擎的指针表因此对不上，表现为：
//     * 先按按钮，再想用另一根手指转视角 → 转不动；
//     * 先转视角再按按钮 → 正常（此时指针表是连续的）。
//
// 正确做法（Flarial / BetterZoom 同款）：**从不消费**，而是在游戏自己的触摸桥
//   `GameActivityMotionEvent_fromJava` 里，把按钮手指的槽位从事件结构体中删掉
//   （memmove 后续槽位 + count-1），让游戏只看见相机手指，指针表始终连续。
//
// 结构体偏移（26.62 反汇编核实，与 BetterZoom 的 26.40–26.60 常量一致）：
//   count  : outEvent + 0x38 (56)
//   slot i : outEvent + 0x3c (60) + i * 0xd0
//   slot.id: +0
#pragma once

#include <atomic>
#include <cstdint>

namespace plui::motion {

// 安装摘指钩子。mask 是一个位掩码：第 n 位 = pointerId n 需要从游戏输入中摘掉。
// 返回 false 表示该构建上没有这个桥（或装钩失败），调用方应回退到"消费"策略。
bool install(std::atomic<uint32_t> *mask);
bool installed();
void shutdown();

// 诊断：钩子被调用的次数、成功摘掉的指针数、最近一次事件里的 count 与指针 id
struct Stats {
    uint64_t calls;          // 桥被调用次数
    uint64_t stripped;       // 累计摘掉的指针数
    uint32_t lastCount;      // 最近一次事件的原始指针数
    int32_t lastIds[8];      // 最近一次事件的指针 id
    uint32_t targetAddress;  // 钩住的桥地址低 32 位（0 = 没装上）
};
Stats stats();

} // namespace plui::motion
