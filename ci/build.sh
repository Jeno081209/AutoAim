#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT/.ci-ws/_work/autoaim-dev"
bash build.sh --package
mkdir -p "$ROOT/release"
cp dist/*.levipack "$ROOT/release/"
