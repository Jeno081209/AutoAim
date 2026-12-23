# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Jeno081209

#!/usr/bin/env python3
"""把 dist/ 里的产物打成启动器可导入的 .levipack（zip），并校验包内只有一个 .so。"""
import hashlib
import json
import os
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCES = {
    "manifest.json": os.path.join(ROOT, "manifest.json"),
    "libautoaim.so": os.path.join(ROOT, "dist", "libautoaim.so"),
    "icon.png": os.path.join(ROOT, "icon.png"),
    "attack_icon.png": os.path.join(ROOT, "attack_icon.png"),
}

def main():
    manifest = json.load(open(SOURCES["manifest.json"], encoding="utf-8"))
    out = os.path.join(ROOT, "dist", f"{manifest['name']}_{manifest['version']}.levipack")
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        for name, path in SOURCES.items():
            if not os.path.isfile(path):
                raise SystemExit(f"缺 {path}")
            z.write(path, name)
    with zipfile.ZipFile(out) as z:
        sos = [n for n in z.namelist() if n.endswith(".so")]
        if len(sos) != 1:
            raise SystemExit(f"包内 .so 数量异常: {sos}")
        for name, path in SOURCES.items():
            if z.read(name) != open(path, "rb").read():
                raise SystemExit(f"包内 {name} 与源文件不一致")
    sha = hashlib.sha256(open(out, "rb").read()).hexdigest()
    print(f"==> 发布包 {out}  {os.path.getsize(out)} B  sha256 {sha}")
    open(out + ".sha256", "w").write(f"{sha}  {os.path.basename(out)}\n")

    # 同步一份到工作区的 产出/（交付物统一放这里）
    deliver = os.path.abspath(os.path.join(ROOT, "..", "..", "产出"))
    if os.path.isdir(deliver):
        import shutil
        shutil.copy2(out, os.path.join(deliver, os.path.basename(out)))
        print(f"==> 已同步到 {deliver}/{os.path.basename(out)}")

if __name__ == "__main__":
    main()
