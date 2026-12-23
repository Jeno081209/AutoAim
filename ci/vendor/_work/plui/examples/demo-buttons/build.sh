#!/usr/bin/env bash
# plui 示例模组构建：kit 源码 + 示例源码 → libpluidemo.so
# 一条命令完成：编译 → 链接 → strip → 三条出厂自检 → 落 dist/（--package 再打 .levipack）
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
KIT="$(cd "$ROOT/../.." && pwd)"
WS="$(cd "$ROOT/../../../.." && pwd)"
OUT="$ROOT/build"
DIST="$ROOT/dist"
SO_NAME="libpluidemo.so"

# shellcheck disable=SC1091
source "$WS/.tools/env.sh" >/dev/null

API="${ANDROID_API:-26}"
SYSROOT_INC="$NDK_SYSROOT/usr/include"
SYSROOT_LIB="$NDK_SYSROOT/usr/lib/aarch64-linux-android/$API"
SYSROOT_LIB_TOP="$NDK_SYSROOT/usr/lib/aarch64-linux-android"
PRELOADER_STUB="$WS/.tools/preloader/lib/libpreloader-1.5.16.so"
TARGET="aarch64-linux-android${API}"

CXXFLAGS=(
    --target="$TARGET" --sysroot="$NDK_SYSROOT" -std=c++20 -fPIC -Os
    -fvisibility=hidden -fvisibility-inlines-hidden -fno-rtti
    -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-stack-protector -fno-exceptions
    -ffunction-sections -fdata-sections
    -Wall -Wextra -Wno-unused-parameter
    -isystem"$SYSROOT_INC/c++/v1"
    -isystem"$SYSROOT_INC/aarch64-linux-android"
    -isystem"$SYSROOT_INC"
    -I"$WS/.tools/preloader/include"
    -I"$WS/.tools/preloader/third_party/fmt"
    -I"$WS/.tools/preloader/third_party"
    -DFMT_HEADER_ONLY
    -I"$KIT/include"
)

LDFLAGS=(
    --target="$TARGET" -shared -nostdlib
    -Wl,-z,max-page-size=16384 -Wl,--hash-style=gnu -Wl,--gc-sections -Wl,--icf=all
    -Wl,--exclude-libs,ALL
    -Wl,--version-script="$ROOT/exports.map"
    -L"$SYSROOT_LIB" -L"$SYSROOT_LIB_TOP"
    -Wl,--no-as-needed "$PRELOADER_STUB" -Wl,--as-needed
    "$NDK_SYSROOT/libunwind.a"
)

mkdir -p "$OUT" "$DIST"
rm -f "$OUT"/*.o

echo "==> 编译 kit"
for src in "$KIT"/src/*.cpp; do
    "$CXX" "${CXXFLAGS[@]}" -c "$src" -o "$OUT/kit_$(basename "${src%.cpp}").o"
done

echo "==> 编译示例"
for src in "$ROOT"/src/*.cpp; do
    "$CXX" "${CXXFLAGS[@]}" -c "$src" -o "$OUT/demo_$(basename "${src%.cpp}").o"
done

echo "==> 链接"
"$CXX" "${LDFLAGS[@]}" \
    "$SYSROOT_LIB/crtbegin_so.o" "$OUT"/*.o \
    -lc++_static -lc++abi -ldl -llog -lm -lc \
    "$NDK_SYSROOT/libclang_rt.builtins-aarch64-android.a" \
    "$SYSROOT_LIB/crtend_so.o" -o "$OUT/$SO_NAME"

if command -v "$STRIP" >/dev/null 2>&1; then
    cp "$OUT/$SO_NAME" "$OUT/$SO_NAME.unstripped"
    "$STRIP" --strip-all "$OUT/$SO_NAME"
fi

echo "==> 出厂自检"
EXPORTED="$(readelf --dyn-syms -W "$OUT/$SO_NAME" | awk 'NR>3 && $7 != "UND" {print $8}' | sort -u | tr '\n' ' ')"
[ "$EXPORTED" = "PLGetModRegistration " ] || { echo "error: 导出面不是只有 PLGetModRegistration: [$EXPORTED]" >&2; exit 1; }
readelf -dW "$OUT/$SO_NAME" | grep -q 'Shared library: \[libpreloader.so\]' \
    || { echo "error: NEEDED 缺 libpreloader.so" >&2; exit 1; }
# 允许未解析的只有 preloader API 本身（运行时由 libpreloader.so 提供）。
PRELOADER_SYMS="$(readelf --dyn-syms -W "$PRELOADER_STUB" | awk 'NR>3 && $7 != "UND" {print $8}' | sort -u)"
UNDEF_BAD="$(readelf --dyn-syms -W "$OUT/$SO_NAME" | awk '$7 == "UND" {print $8}' | grep '^_ZN' | sort -u | comm -23 - <(echo "$PRELOADER_SYMS") || true)"
[ -z "$UNDEF_BAD" ] || { echo "error: 未解析且不在 preloader 里的 C++ 符号：" >&2; echo "$UNDEF_BAD" >&2; exit 1; }

cp "$OUT/$SO_NAME" "$DIST/$SO_NAME"
cp "$ROOT/manifest.json" "$DIST/manifest.json"
cp "$ROOT/icon.png" "$DIST/icon.png" 2>/dev/null || true
SIZE="$(stat -c%s "$DIST/$SO_NAME")"
SHA="$(sha256sum "$DIST/$SO_NAME" | cut -d' ' -f1)"
echo "    exports: PLGetModRegistration | NEEDED: ok | own symbols: resolved"
echo "==> 产物 $DIST/$SO_NAME  ${SIZE} B  sha256 ${SHA}"
printf '%s  %s\n' "$SHA" "$SO_NAME" > "$DIST/$SO_NAME.sha256"

if [ "${1:-}" = "--package" ]; then
    PKG="plui示例_0.2.3.levipack"
    ( cd "$DIST" && rm -f "$PKG" && zip -q -9 "$PKG" manifest.json "$SO_NAME" icon.png )
    echo "==> 包 $DIST/$PKG $(stat -c%s "$DIST/$PKG") B"
fi
