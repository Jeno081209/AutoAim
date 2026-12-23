#!/usr/bin/env bash
# Recreate the workspace layout expected by the mod build scripts, using the
# vendored preloader/plui SDK and the Android NDK installed by the workflow.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MOD_DIR="autoaim-dev"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
if [ -z "$NDK" ] || [ ! -d "$NDK" ]; then
  echo "error: Android NDK not found (set ANDROID_NDK_HOME)" >&2
  exit 1
fi
TOOLCHAIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
if [ ! -d "$TOOLCHAIN" ]; then
  echo "error: NDK toolchain not found at $TOOLCHAIN" >&2
  exit 1
fi
SYSROOT="$TOOLCHAIN/sysroot"
WS="$ROOT/.ci-ws"
rm -rf "$WS"
mkdir -p "$WS/_work" "$WS/lib"
cp -a "$ROOT/ci/vendor/.tools" "$WS/.tools"
if [ -d "$ROOT/ci/vendor/_work/plui" ]; then
  cp -a "$ROOT/ci/vendor/_work/plui" "$WS/_work/plui"
fi
mkdir -p "$WS/_work/$MOD_DIR"
tar -C "$ROOT" \
  --exclude=.git --exclude=.ci-ws --exclude=dist --exclude=build \
  --exclude=release --exclude=backup --exclude='*.o' --exclude='*.levipack' \
  --exclude='*.bak' --exclude='*.bak-*' \
  -cf - . | tar -C "$WS/_work/$MOD_DIR" -xf -

# Build scripts expect libclang_rt/libunwind at the sysroot root, as in the
# development tree. Link them from the real NDK layout.
COMPAT="$WS/.tools/ndk-sysroot"
mkdir -p "$COMPAT"
ln -s "$SYSROOT/usr" "$COMPAT/usr"
RT="$(find "$NDK" -type f -path '*aarch64*' -name 'libclang_rt.builtins*.a' | head -1 || true)"
UNW="$(find "$NDK" -type f -path '*aarch64*' -name 'libunwind.a' | head -1 || true)"
if [ -z "$RT" ] || [ -z "$UNW" ]; then
  echo "error: cannot locate NDK aarch64 builtins/unwind libraries" >&2
  exit 1
fi
ln -s "$RT" "$COMPAT/libclang_rt.builtins-aarch64-android.a"
ln -s "$UNW" "$COMPAT/libunwind.a"
cat > "$WS/.tools/env.sh" <<ENV
export CC="$TOOLCHAIN/bin/clang"
export CXX="$TOOLCHAIN/bin/clang++"
export STRIP="$TOOLCHAIN/bin/llvm-strip"
export NDK_SYSROOT="$COMPAT"
export ANDROID_API=26
ENV
echo "==> CI workspace ready: $WS (NDK $NDK)"
