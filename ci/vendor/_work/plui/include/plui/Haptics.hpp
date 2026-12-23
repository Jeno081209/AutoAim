// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Haptics.hpp —— 震动反馈（JNI Vibrator，无额外 .so 依赖）
//
// 设计约束（来自 BetterZoom / 战斗辅助 的实测教训）：
//   1. Activity 在 enable() 时可能还不存在 → 懒初始化 + 定期重试，永不抛异常；
//   2. 设备没有马达 / 没有 VIBRATE 权限 → 静默降级，绝不拖垮游戏；
//   3. 高频路径必须限流（<=60 次/秒），否则马达会被"喂死"；
//   4. 预置波形（CLICK/TICK/THUD/POP/HEAVY_CLICK）忽略振幅与时长，这是 OEM 调好的手感。
#pragma once

#include <jni.h>

#include "plui/Types.hpp"

namespace plui::haptics {

struct Pulse {
    HapticEffect effect{HapticEffect::Tick};  // Predefined 值 >= 0 时用预置波形
    int amplitude{110};                       // 仅 OneShot 生效（1..255）
    int durationMs{16};                       // 仅 OneShot 生效
};

// 绑定 JavaVM。可在 load()/enable() 任意时刻调用；真正建对象是懒的。
void init(JavaVM *vm);

// 主动准备一次（返回当前是否可用）；失败会安排 2s 后重试。
bool prepare();

// 当前是否可用（不触发 JNI）。
bool available();

// 发一次脉冲（内部限流 ~60/s）。
void pulse(const Pulse &p);

// 语义化快捷入口
void press();   // 按下：轻短
void step();    // 跨档：Tick
void deny();    // 无效操作：DoubleClick
void release();

void shutdown();

} // namespace plui::haptics
