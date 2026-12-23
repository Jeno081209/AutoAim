# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Jeno081209

#!/usr/bin/env python3
"""从 World-Analysis 的 dot60 绑定表生成 src/Signatures.hpp（禁止手抄字节）。

用法：
    python3 tools/gen_signatures.py [--bindings <dot60-bindings.json>] [--out src/Signatures.hpp]

源文件（本机已有，只读引用）：
    _work/autoaim/reference/World-Analysis-main/compatibility/dot60-bindings.json

只挑本 mod 真正用到的签名；生成结果里保留 name + pattern，运行时由
pl::memory::resolveSignature() 解析。生成后可用 tools/check_sigs.py 复验。
"""
import argparse
import json
import os

DEFAULT_BINDINGS = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "reference", "World-Analysis-main", "compatibility", "dot60-bindings.json")
DEFAULT_OUT = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "src", "Signatures.hpp")
DEFAULT_EXTRA = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tools", "extra-sigs.json")

# 顺序即枚举顺序，不要随意重排（index 直接用作数组下标）
WANTED = [
    "VersionString",           # 仅日志
    "GameModeAttack",          # 唯一钩子
    "ActorFetchNearbyActorsSorted",
    "ActorIsPlayer",           # 用它校验"自己是玩家"
    "LocalPlayerApplyTurnDelta",  # 相机转向的输入管线（BetterZoom 用的同一个）
    "BlockSourceIsSolidBlockingBlock",  # 遮挡检测（仅在"只吸附可见生物"开关打开时用）
    "NormalTick",                       # 游戏线程的每 tick 回调（界面打开时也能拿到）
]

HEADER = """// SPDX-License-Identifier: GPL-3.0-or-later\n// Copyright (c) 2026 Jeno081209\n\n// 本文件由 tools/gen_signatures.py 生成，不要手工编辑。
// 来源：World-Analysis-main/compatibility/dot60-bindings.json（目标 1.26.60.04）
// 生成命令：python3 tools/gen_signatures.py
#pragma once

#include <array>
#include <cstddef>

namespace autoaim::sig {{

enum Id : std::size_t {{
{enums}
    Count,
}};

struct Definition {{
    Id id;
    const char *name;
    const char *pattern;
    std::uintptr_t rva;   // 绑定表记录的文件虚拟地址；运行时构建门禁用（不是运行时地址）
    const char *rvaText;  // 同样的值，仅用于日志
}};

inline constexpr std::array<Definition, Count> kDefinitions{{{{
{entries}
}}}};

}} // namespace autoaim::sig
"""


WANTED_EXTENDED = []


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bindings", default=DEFAULT_BINDINGS)
    ap.add_argument("--out", default=DEFAULT_OUT)
    ap.add_argument("--extra", default=DEFAULT_EXTRA)
    args = ap.parse_args()

    data = json.load(open(args.bindings, encoding="utf-8"))
    by_id = {s["id"]: s for s in data["signatures"]}
    if os.path.exists(args.extra):
        extra = json.load(open(args.extra, encoding="utf-8"))["signatures"]
        for s in extra:
            by_id.setdefault(s["id"], s)
        for s in extra:
            if s["id"] not in WANTED:
                WANTED_EXTENDED.append(s["id"])
    missing = [i for i in WANTED if i not in by_id]
    if missing:
        raise SystemExit("绑定表缺少：%s" % ", ".join(missing))

    all_ids = list(WANTED) + [i for i in WANTED_EXTENDED if i not in WANTED]
    enums = "\n".join("    %s," % n for n in all_ids)
    entries = []
    for n in all_ids:
        s = by_id[n]
        pat = " ".join(s["pattern"].split())
        entries.append(
            '    Definition{Id::%s, "%s",\n'
            '               "%s",\n'
            '               0x%x, "%s"},' % (n, n, pat, int(s["rva"], 16), s["rva"]))
    text = HEADER.format(enums=enums, entries="\n".join(entries))

    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(text)
    print("wrote %s (%d signatures, target=%s sha256=%s)" %
          (args.out, len(WANTED), data.get("target"), data.get("sha256")))


if __name__ == "__main__":
    main()
