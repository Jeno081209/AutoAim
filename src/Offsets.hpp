// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

#pragma once

#include <cstddef>

// 目标：Minecraft Bedrock 1.26.60.04 / arm64-v8a（本机 lib/26.60/libminecraftpe.so）
//
// 证据来源（两条独立证据一致才写进来，见 文档/02-偏移与ABI证据.md）：
//
// 1) World-Analysis dot60-layouts.json 的 changed_constants：
//      Actor::mStateVectorComponent 0x208 -> 0x228
//      Actor::mActorRotationComponent 0x218 -> 0x238
//    该文件的 build_id 与 rvas 与本机 26.60 库逐条一致（GameModeAttack 0x1009cba4、
//    ActorFetchNearbyActorsSorted 0xfdb3228、ClientInstanceGetLocalPlayer 0x9b7f610 …）。
//
// 2) 本机对 26.60 库做的 getter 普查（tools/sigscan.py + 专用扫描）：
//      0xfd86998: ldr x0,[x0,#0x228]; ret      <- state vector 组件取指针
//      0xfd869b0: ldr x0,[x0,#0x238]; ret      <- rotation 组件取指针
//      0xfdaf960: ldr x8,[x0,#0x238]; ldr s0,[x8,#4]; ret
//    与 26.52 库中同角色的 0xf564370(0x208) / 0xf564388(0x218) 成对 +0x20 平移，互相印证。
//
// 3) 位置字段的直接证据（不是取指针，而是引擎自己算包围盒）：
//    ActorFetchNearbyActorsSorted 头部（0xfdb3228）：
//      ldr x8, [x0, #0x230]      <- 位置组件指针
//      ldp s0, s3, [x8]          <- pos.x, pos.y
//      ldp s5, s6, [x8, #0x8]    <- pos.y/z 邻域
//      fsub s0, s0, s1 / fadd ...<- pos ± extent 构造 AABB
//    26.52 同一函数读 [x0,#0x210]，正好也是 +0x20 平移。
//
// 结论：位置组件指针 = actor+0x230（Vec3 在 +0 起），旋转组件指针 = actor+0x238
//       （Vec2 在 +0 起；x = pitch，y = yaw —— 见 文档/02 的推导与运行时校验）。

namespace autoaim::offsets {

// actor + 0x230 -> 指向 Vec3 {x, y, z}（脚底/包围盒底中心，Bedrock 的 StateVector 位置）
// 位置统一由 AABB（0x230）推导：脚底 y = AABB.min.y，水平 = AABB 中心。
// 0x228 那一路实测对 LocalPlayer 给出的是"眼位"（脚底 + 1.62），不可当位置用。
// 碰撞箱 = AABBShapeComponent，其起始就是 AABB{min,max} 六个 float
// 依据：26.62 FetchNearby 用 [actor+0x230] 取组件后读 [0]/[8]/[0x10] 六个 float；
// 与 BedrockTools 的 BuiltInActorComponents::mAABBShapeComponent=8 / AABBShapeComponent::mAABB=0 一致。
inline constexpr std::size_t kActorAabbComponent = 0x230;
// BlockSource 取自 Dimension（Dimension::mBlockSource = 0xD0，BedrockTools World.hpp）

// actor + 0x238 -> 指向 Vec2 {x = pitch, y = yaw}（度）
inline constexpr std::size_t kActorRotationComponent = 0x238;

// GameMode + 0x8 -> 这张 GameMode 所属的 Player*。
//
// 证据（26.60 反汇编）：
//   GameModeAttack 0x1009cba4 里：`ldr x0,[x19,#8]`（x19 = GameMode*），
//   紧接着 `bl 0xfd8d9a4`；而 0xfd8d9a4 的第一条是 `ldr x0,[x0,#0x1f0]` ——
//   0x1f0 正是 26.60 的 Actor::mLevel（dot60-layouts：mLevel 0x1d0 -> 0x1f0），
//   也就是"取这个 Actor 的 Level，再虚调用它的某方法返回 bool"。
//   → [gameMode+0x8] 是一个带 Level 的 Actor，即所属玩家。
//
// 运行期再用 ActorIsPlayer() 校验一次：校验不过就当作拿不到（fail-open）。
inline constexpr std::size_t kGameModePlayer = 0x8;

// actor + 0x220 -> uint32 ActorCategory 位掩码（26.60；dot60-layouts: mCategories 0x200 -> 0x220）。
// 用途：只把"和引擎本次攻击目标同一类"的实体当候选 —— 掉落物/箭/经验球与生物没有共同分类位，
// 于是不会被吸走。位含义不写死，运行期从目标身上学。
inline constexpr std::size_t kActorCategories = 0x220;

// Actor + 0x1e0 -> Dimension*（26.60；dot60-layouts: mDimension 0x1c0 -> 0x1e0）
inline constexpr std::size_t kActorDimension = 0x1e0;

// Dimension + 0xd0 -> BlockSource*。
// 来源：26.52 的 World.hpp 里 Dimension::mBlockSource = 208 = 0xd0。
// ⚠️ 26.60 上这一步没有独立证据（dot60-layouts 没列它，可能没变也可能变了），
// 所以遮挡检测默认关闭，并且在调用前做空指针检查；判定为"看不出来"时一律按"可见"处理。
inline constexpr std::size_t kDimensionBlockSource = 0xd0;

} // namespace autoaim::offsets
