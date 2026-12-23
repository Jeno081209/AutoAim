# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Jeno081209

#!/usr/bin/env python3
"""从 .so 的指定 rva 提取一段机器码，生成通配签名并验证唯一性。

用途：绑定表里没有的函数（例如本 mod 需要的 Actor::setRotation），
用"反汇编定位 → 按 rva 取字节 → 全库查重"的方式得到签名，避免手抄字节。

用法：
    python3 tools/mksig_from_rva.py --so ../../lib/26.60/libminecraftpe.so \
            --rva 0xfd8f694 --len 16
"""
import argparse
import json
import mmap
import sys

sys.path.insert(0, __file__.rsplit("/", 1)[0])
from sigscan import parse_pattern, scan  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--so", required=True)
    ap.add_argument("--rva", required=True)
    ap.add_argument("--len", type=int, default=16)
    ap.add_argument("--json-out")
    args = ap.parse_args()

    rva = int(args.rva, 16)
    f = open(args.so, "rb")
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    raw = mm[rva:rva + args.len]
    pattern = " ".join("%02X" % b for b in raw)

    cur = parse_pattern(pattern)
    hits = scan(mm, cur)
    print("pattern : " + pattern)
    print("hits    : %d -> %s" % (len(hits), [hex(h) for h in hits[:5]]))
    print("verdict : " + ("UNIQUE" if len(hits) == 1 else "AMBIGUOUS/MISSING"))
    mm.close()
    f.close()

    if args.json_out:
        json.dump({"rva": args.rva, "len": args.len, "pattern": pattern,
                   "hits": len(hits), "verdict": "UNIQUE" if len(hits) == 1 else "AMBIGUOUS"},
                  open(args.json_out, "w"), indent=1)


if __name__ == "__main__":
    main()
