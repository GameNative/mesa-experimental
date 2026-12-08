#!/usr/bin/env bash
# Build the copy-memory-indirect smoke test for Android/aarch64.
#
#   ./build.sh            # -> copyind_smoke
#   ANDROID_NDK=… ./build.sh
#
# Standalone: it dlopens the driver and resolves its entry points from .symtab,
# because turnip exports nothing usable through .dynsym.  The driver must
# therefore be stripped with --strip-debug, never --strip-all.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NDK="${ANDROID_NDK:-/home/joshua/Android/Sdk/ndk/29.0.14206865}"
BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
API=28

[ -d "$BIN" ] || { echo "NDK not found: $NDK (set ANDROID_NDK)" >&2; exit 1; }
cd "$HERE"

"$BIN/aarch64-linux-android${API}-clang" -O2 -Wall -Wextra -Wno-unused-parameter \
   -o copyind_smoke copyind_smoke.c -ldl -llog

"$BIN/llvm-strip" --strip-all copyind_smoke
ls -l copyind_smoke
echo "run: adb push copyind_smoke /data/local/tmp/ && adb shell \\"
echo "       'cd /data/local/tmp && ./copyind_smoke <driver.so>'"
