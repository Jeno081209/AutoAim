// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// plui/Conflict.hpp —— 冲突处理工具：签名多锚点 / 钩子装载 / 模块注册约束
// 设计依据见 docs/02-冲突处理规范.md（"已加载但绘制不生效"的四类根因）。
#pragma once

#include <cstdint>
#include <span>
#include <string_view>

namespace plui::conflict {

// 钩子链优先级（与 pl::memory::HookPriority 同值）。
// 约定：谁"拥有"这个语义，谁用更高优先级；永远调用 original，绝不丢弃调用。
inline constexpr int kPriorityHighest = 0;
inline constexpr int kPriorityHigh = 100;
inline constexpr int kPriorityNormal = 200;
inline constexpr int kPriorityLow = 300;
inline constexpr int kPriorityLowest = 400;

// 依次尝试多条签名，返回第一个命中的地址（0 = 全不中）。
// 推荐顺序：深锚点（跳过被别的 mod 改写过的函数头）→ 头部锚点 → 备用形态。
uintptr_t resolveFirst(std::string_view name, std::span<const char *const> patterns,
                       std::string_view module, int *which = nullptr);

// 地址是否真的落在指定模块里（dladdr 校验；防止把数据段/野地址当函数调用）
bool inModule(const void *address, std::string_view module);

// 安装钩子：先校验目标在模块内，再调用 pl::memory::hook；失败只记日志，不抛。
bool installHook(void *target, void *detour, void **original, int priority,
                 std::string_view what);

} // namespace plui::conflict
