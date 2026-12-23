# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Jeno081209

#!/usr/bin/env python3
"""纯 stdlib 的通配符签名扫描器（本机无 numpy/capstone，替代 skill 的 sigscan/multi_verify）。

用法：
    python3 sigscan.py --so <lib.so> --sigs patterns.json [--json out.json]
    python3 sigscan.py --so a.so,b.so --sigs patterns.json        # 多版本矩阵

patterns.json 形如 {"GameModeAttack": "FF 43 07 D1 ? ? ..."}，
`?` / `??` 为通配字节。

事实依据：本机两个 libminecraftpe.so 的第一个 PT_LOAD 是 offset 0 / vaddr 0，
所以 `.text` 内「文件偏移 == 虚拟地址」，与 skill 的约定一致（已用 readelf -l 核对）。
"""
import json
import mmap
import sys


def parse_pattern(text):
    """'FF 03 ? ?' -> [(0xFF, True), ...]"""
    out = []
    for tok in text.replace("\n", " ").split():
        if tok in ("?", "??") or set(tok) <= {"?"}:
            out.append((0, False))
        else:
            out.append((int(tok, 16), True))
    return out


def anchor_of(pat, min_len=16, max_anchor=64):
    """最长连续确定字节段作为锚点：(start_index, bytes)"""
    best = (0, b"")
    cur_start, cur = None, bytearray()
    for i, (b, fixed) in enumerate(pat):
        if fixed:
            if cur_start is None:
                cur_start = i
            cur.append(b)
        else:
            if cur_start is not None and len(cur) > len(best[1]):
                best = (cur_start, bytes(cur))
            cur_start, cur = None, bytearray()
    if cur_start is not None and len(cur) > len(best[1]):
        best = (cur_start, bytes(cur))
    if len(best[1]) > max_anchor:
        best = (best[0], best[1][:max_anchor])
    if len(best[1]) < min_len:
        # 锚太短：退化为从头开始的定长窗口（仍然正确，只是慢一点）
        head = bytes(b for b, f in pat[:min_len] if f)
        if len(head) == min_len:
            return 0, head
    return best


def scan(mm, pat):
    """返回所有命中的文件偏移（== .text 虚拟地址）。"""
    n = len(pat)
    a_start, a_bytes = anchor_of(pat)
    if not a_bytes:
        return []
    hits = []
    pos = 0
    limit = len(mm) - n
    while True:
        j = mm.find(a_bytes, pos, limit + a_start + len(a_bytes))
        if j < 0:
            break
        base = j - a_start
        pos = j + 1
        if base < 0 or base > limit:
            continue
        ok = True
        for k, (b, fixed) in enumerate(pat):
            if fixed and mm[base + k] != b:
                ok = False
                break
        if ok:
            hits.append(base)
    return hits


def main():
    args = sys.argv[1:]
    so_paths, sigs_path, json_out = None, None, None
    i = 0
    while i < len(args):
        if args[i] == "--so":
            so_paths = args[i + 1].split(",")
            i += 2
        elif args[i] == "--sigs":
            sigs_path = args[i + 1]
            i += 2
        elif args[i] == "--json":
            json_out = args[i + 1]
            i += 2
        else:
            sys.exit("unknown arg " + args[i])
    if not so_paths or not sigs_path:
        sys.exit(__doc__)

    pats = json.load(open(sigs_path))
    report = {}
    for so in so_paths:
        with open(so, "rb") as f:
            mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            rows = {}
            for name, text in pats.items():
                pat = parse_pattern(text)
                hits = scan(mm, pat)
                rows[name] = {
                    "count": len(hits),
                    "rva": ["0x%x" % h for h in hits[:8]],
                    "verdict": "UNIQUE" if len(hits) == 1 else ("MISSING" if not hits else "AMBIGUOUS"),
                }
            report[so] = rows
            mm.close()

    names = list(pats)
    print("%-46s" % "signature" + "".join("%-14s" % ("[" + s.split("/")[-1][-14:] + "]") for s in so_paths))
    for name in names:
        cells = []
        for so in so_paths:
            r = report[so][name]
            tag = {"UNIQUE": "OK", "AMBIGUOUS": "AMB%d" % r["count"], "MISSING": "MISS"}[r["verdict"]]
            if r["verdict"] == "UNIQUE":
                tag = "OK" + r["rva"][0]
            cells.append("%-14s" % tag)
        print("%-46s" % name + "".join(cells))

    if json_out:
        json.dump(report, open(json_out, "w"), indent=1)
        print("\n-> " + json_out)


if __name__ == "__main__":
    main()
