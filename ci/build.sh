#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/.ci-ws/_work/autoaim-dev"
bash build.sh --package
mkdir -p "$ROOT/release"
ver="$(python3 -c 'import json; print(json.load(open("manifest.json", encoding="utf-8"))["version"])')"
cp dist/*.levipack "$ROOT/release/AutoAim_v${ver}.levipack"
