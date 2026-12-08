#!/usr/bin/env bash
# Build libvulkan_freedreno.so for Android/aarch64 straight out of this tree.
#
# In-tree equivalent of Adreno-Tools-Drivers/build_turnip.sh: same cross file,
# same meson options, same output layout, but it builds whatever is checked out
# here instead of cloning and patching.  Nothing outside the tree is needed
# except the NDK and the python modules meson wants (mako, pyyaml), taken from
# MESA_PYDEPS when set.
#
#   gamenative/build-v27-android.sh              # configure if needed, build, package
#   gamenative/build-v27-android.sh --reconfig   # wipe the build dir first
#   DRIVER_NAME=… gamenative/build-v27-android.sh
#
set -euo pipefail

green='\033[0;32m'; red='\033[0;31m'; nocolor='\033[0m'
log() { echo -e "${green}$*${nocolor}"; }
die() { echo -e "${red}$*${nocolor}" >&2; exit 1; }

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_ROOT="$(cd "$HERE/.." && pwd)"
BUILD_DIR="$HERE/build-v27-android"
INSTALL_DIR="$BUILD_DIR/install"
OUT_DIR="$BUILD_DIR/out"

NDK="${ANDROID_NDK:-/home/joshua/Android/Sdk/ndk/29.0.14206865}"
MESA_PYDEPS="${MESA_PYDEPS:-/data/workspace/Hacking/drivers/Adreno-Tools-Drivers/turnip_workdir/pydeps}"
# A self-build must never claim a release number it does not have.  The default
# carries the commit, so two builds of different trees cannot collide, and
# packageVersion stays "dev" unless the name ends in -R<n>.
DRIVER_NAME="${DRIVER_NAME:-GN-Turnip-v27.0.0-dev-$(git -C "$HERE/.." rev-parse --short=10 HEAD 2>/dev/null || echo nogit)}"
MESA_SYM="${MESA_SYM:-1}"
MIN_API=28

[ -d "$NDK" ] || die "NDK not found: $NDK (set ANDROID_NDK)"
if [ -n "$MESA_PYDEPS" ] && [ -d "$MESA_PYDEPS" ]; then
    export PYTHONPATH="$MESA_PYDEPS${PYTHONPATH:+:$PYTHONPATH}"
fi

BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
[ -d "$BIN" ] || die "NDK toolchain not found: $BIN"

cver=36
for try in 36 35 34; do
    if [ -f "$BIN/aarch64-linux-android${try}-clang" ]; then cver=$try; break; fi
done
[ -f "$BIN/aarch64-linux-android${cver}-clang" ] || die "no aarch64 clang in $BIN"

cd "$SRC_ROOT"

if [ "${1:-}" = "--reconfig" ]; then
    log "Wiping $BUILD_DIR"
    rm -rf "$BUILD_DIR"
    shift
fi

mkdir -p "$BUILD_DIR/bin"
ln -sf "$BIN/clang"   "$BUILD_DIR/bin/cc"
ln -sf "$BIN/clang++" "$BUILD_DIR/bin/c++"

export PATH="$BUILD_DIR/bin:$BIN:$PATH"
export CC=clang CXX=clang++ AR=llvm-ar RANLIB=llvm-ranlib
export STRIP=llvm-strip OBJDUMP=llvm-objdump OBJCOPY=llvm-objcopy
export LDFLAGS="-fuse-ld=lld"
COMMON_FLAGS="-D__ANDROID__ -Wno-error -Wno-error=gnu-empty-initializer -Wno-gnu-empty-initializer -Wno-deprecated-declarations -Wno-incompatible-pointer-types-discards-qualifiers -Wno-incompatible-pointer-types"
export CFLAGS="$COMMON_FLAGS"
export CXXFLAGS="$COMMON_FLAGS"

strip_opt=true
if [ "$MESA_SYM" = "1" ]; then
    strip_opt=false
    export CFLAGS="$CFLAGS -g"
    export CXXFLAGS="$CXXFLAGS -g"
fi

cat > "$BUILD_DIR/android-aarch64.txt" <<EOF
[binaries]
ar = '$BIN/llvm-ar'
c = ['$BIN/aarch64-linux-android${cver}-clang']
cpp = ['$BIN/aarch64-linux-android${cver}-clang++', '-fno-exceptions', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables', '--start-no-unused-arguments', '-static-libstdc++', '--end-no-unused-arguments']
c_ld = '$BIN/ld.lld'
cpp_ld = '$BIN/ld.lld'
strip = '$BIN/llvm-strip'
pkg-config = ['env', 'PKG_CONFIG_LIBDIR=$BIN/pkg-config', '/usr/bin/pkg-config']

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8'
endian = 'little'
EOF

cat > "$BUILD_DIR/native-x86_64.txt" <<'EOF'
[build_machine]
c = ['clang']
cpp = ['clang++']
ar = 'llvm-ar'
strip = 'llvm-strip'
c_ld = 'ld.lld'
cpp_ld = 'ld.lld'
system = 'linux'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
EOF

if [ ! -f "$BUILD_DIR/build.ninja" ]; then
    log "Configuring $BUILD_DIR (SDK $cver, min API $MIN_API)…"
    meson setup "$BUILD_DIR" \
        --cross-file "$BUILD_DIR/android-aarch64.txt" \
        --native-file "$BUILD_DIR/native-x86_64.txt" \
        --prefix "$INSTALL_DIR" \
        --libdir lib \
        -Dbuildtype=release \
        -Dstrip=$strip_opt \
        -Dplatforms=android \
        -Dvideo-codecs= \
        -Dplatform-sdk-version=36 \
        -Dandroid-stub=true \
        -Dgallium-drivers= \
        -Dvulkan-drivers=freedreno \
        -Dvulkan-beta=true \
        -Dfreedreno-kmds=kgsl \
        -Degl=disabled \
        -Dandroid-libbacktrace=disabled
else
    log "Using existing $BUILD_DIR (pass --reconfig to start over)"
fi

log "Building…"
ninja -C "$BUILD_DIR" install "$@"

SO="$INSTALL_DIR/lib/libvulkan_freedreno.so"
[ -f "$SO" ] || die "libvulkan_freedreno.so was not produced"

header_version="$(awk '$2 == "VK_HEADER_VERSION" {print $3}' include/vulkan/vulkan_core.h)"
mesa_sha="$(git -C "$SRC_ROOT" rev-parse HEAD)"
pkg_ver="dev"
[[ "$DRIVER_NAME" =~ -R([0-9]+)$ ]] && pkg_ver="R${BASH_REMATCH[1]}"

mkdir -p "$OUT_DIR"
python3 - "$mesa_sha" "$header_version" "$MIN_API" "$OUT_DIR/meta.json" \
          "$DRIVER_NAME" "Mesa 27.0.0-devel (git-${mesa_sha:0:10})" "$pkg_ver" <<'PYMETA'
import json, sys
from pathlib import Path
commit, header_version, min_api, output, name, desc, pkg_ver = sys.argv[1:]
meta = {
    "schemaVersion": 1,
    "name": name,
    "description": desc,
    "author": "StevenMXZ, Joshua Tam",
    "packageVersion": pkg_ver,
    "vendor": "Mesa",
    "driverVersion": f"Vulkan 1.4.{header_version}",
    "minApi": int(min_api),
    "libraryName": "libvulkan_freedreno.so",
}
Path(output).write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
PYMETA

cp "$SO" "$OUT_DIR/libvulkan_freedreno.so"
# Ship --strip-debug, never --strip-all: DWARF goes, .symtab stays.  The device
# harnesses (mesh_smoke, cm_smoke, bary_smoke, copyind_smoke) resolve their
# entry points through .symtab, and a stripped-to-nothing .so makes every one of
# them report "no vk_icdGetInstanceProcAddr in .symtab" instead of a real answer.
"$BIN/llvm-strip" --strip-debug "$OUT_DIR/libvulkan_freedreno.so"
(cd "$OUT_DIR" && rm -f "$DRIVER_NAME.zip" && zip -9 -q "$DRIVER_NAME.zip" libvulkan_freedreno.so meta.json)

log "so:  $SO"
log "zip: $OUT_DIR/$DRIVER_NAME.zip"
md5sum "$OUT_DIR/libvulkan_freedreno.so"
