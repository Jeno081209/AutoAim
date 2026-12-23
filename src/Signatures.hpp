// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Jeno081209

// 本文件由 tools/gen_signatures.py 生成，不要手工编辑。
// 来源：World-Analysis-main/compatibility/dot60-bindings.json（目标 1.26.60.04）
// 生成命令：python3 tools/gen_signatures.py
#pragma once

#include <array>
#include <cstddef>

namespace autoaim::sig {

enum Id : std::size_t {
    VersionString,
    GameModeAttack,
    ActorFetchNearbyActorsSorted,
    ActorIsPlayer,
    LocalPlayerApplyTurnDelta,
    BlockSourceIsSolidBlockingBlock,
    NormalTick,
    Count,
};

struct Definition {
    Id id;
    const char *name;
    const char *pattern;
    std::uintptr_t rva;   // 绑定表记录的文件虚拟地址；运行时构建门禁用（不是运行时地址）
    const char *rvaText;  // 同样的值，仅用于日志
};

inline constexpr std::array<Definition, Count> kDefinitions{{
    Definition{Id::VersionString, "VersionString",
               "FF 03 01 D1 FD 7B 02 A9 F4 4F 03 A9 FD 83 00 91 54 D0 3B D5 F3 03 08 AA 88 16 40 F9 A8 83 1F F8 E8 03 00 91 AC FF FF 97 C2 4B F9 B0 42 E4 31 91",
               0xfaff884, "0xfaff884"},
    Definition{Id::GameModeAttack, "GameModeAttack",
               "FF 43 07 D1 FD 7B 18 A9 FC CB 00 F9 F8 5F 1A A9 F6 57 1B A9 F4 4F 1C A9 FD 03 06 91 58 D0 3B D5 F3 03 00 AA F4 03 03 AA 08 17 40 F9 F5 03 02 2A",
               0x1009cba4, "0x1009cba4"},
    Definition{Id::ActorFetchNearbyActorsSorted, "ActorFetchNearbyActorsSorted",
               "FF 83 03 D1 FD 7B 08 A9 FC 6F 09 A9 FA 67 0A A9 F8 5F 0B A9 F6 57 0C A9 F4 4F 0D A9 FD 03 02 91 5B D0 3B D5 F3 03 08 AA F5 03 02 2A 68 17 40 F9",
               0xfdb3228, "0xfdb3228"},
    Definition{Id::ActorIsPlayer, "ActorIsPlayer",
               "09 08 40 F9 EA B1 84 52 AA 2B BF 72 2B A1 43 A9 08 01 0B CB 08 FD 43 D3 08 05 00 51 0C 01 0A 8A 08 18 40 B9 6B 0D 0C 8B 2C 29 40 F9 6B 01 40 F9 7F 05 00 B1 40 03 00 54 8B 15 0B 8B 6D 09 40 B9",
               0xfd8e120, "0xfd8e120"},
    Definition{Id::LocalPlayerApplyTurnDelta, "LocalPlayerApplyTurnDelta",
               "FF C3 02 D1 E8 33 00 FD FD 7B 07 A9 F8 5F 08 A9 F6 57 09 A9 F4 4F 0A A9 FD C3 01 91 56 D0 3B D5 F3 03 00 AA F4 03 01 AA C8 16 40 F9 A8 83 1E F8 00 54 46 F9 08 00 40 F9 09 F9 42 F9 E8 83 00 91",
               0xaf5fd50, "0xaf5fd50"},
    Definition{Id::BlockSourceIsSolidBlockingBlock, "BlockSourceIsSolidBlockingBlock",
               "09 00 40 F9 23 08 40 B9 28 08 40 29 24 DD 40 F9 E1 03 08 2A 80 00 1F D6 FF 03 01 D1 FD 7B 02 A9",
               0x1037352c, "0x1037352c"},
    Definition{Id::NormalTick, "NormalTick",
               "E8 0F 19 FC FD 7B 01 A9 FC 6F 02 A9 FA 67 03 A9 F8 5F 04 A9 F6 57 05 A9 F4 4F 06 A9 FD 43 00 91 FF C3 09 D1 54 D0 3B D5 F3 03 00 AA 88 16 40 F9",
               0xaf5e460, "0xaf5e460"},
}};

} // namespace autoaim::sig
