#!/usr/bin/env bash
# Build the mesh-smoke vector for Android/aarch64.
#
#   ./build.sh            # -> mesh_smoke (aarch64), mesh_spv.h
#   ANDROID_NDK=… ./build.sh
#
# The GLSL is compiled with the host's glslangValidator (it understands
# GL_EXT_mesh_shader), then embedded as a C array. The test binary is
# standalone: it dlopens the driver and resolves its entry points from .symtab,
# because turnip exports nothing through .dynsym.
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NDK="${ANDROID_NDK:-/home/joshua/Android/Sdk/ndk/29.0.14206865}"
BIN="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin"
API=28

[ -d "$BIN" ] || { echo "NDK not found: $NDK (set ANDROID_NDK)" >&2; exit 1; }
command -v glslangValidator >/dev/null || { echo "glslangValidator missing" >&2; exit 1; }

cd "$HERE"

glslangValidator -V --target-env vulkan1.3 -o mesh.spv mesh.mesh
glslangValidator -V --target-env vulkan1.3 -o frag.spv frag.frag
glslangValidator -V --target-env vulkan1.3 -o task.spv task.task
glslangValidator -V --target-env vulkan1.3 -o task_noemit.spv task_noemit.task

python3 - <<'PY'
import pathlib

def emit(spv, sym, header):
    data = pathlib.Path(spv).read_bytes()
    words = [int.from_bytes(data[i:i+4], "little") for i in range(0, len(data), 4)]
    out = [f"/* generated from {spv} by build.sh -- do not edit */",
           "#pragma once",
           "#include <stdint.h>",
           f"#define {sym.upper()}_LEN {len(data)}",
           f"static const uint32_t {sym}[] = {{"]
    for i in range(0, len(words), 8):
        out.append("   " + ", ".join(f"0x{w:08x}" for w in words[i:i+8]) + ",")
    out.append("};")
    out.append(f"static const uint32_t {sym}_len = {sym.upper()}_LEN;")
    pathlib.Path(header).write_text("\n".join(out) + "\n")
    print(f"{header}: {len(data)} bytes, {len(words)} words")

emit("mesh.spv", "mesh_spv", "mesh_spv.h")
emit("frag.spv", "frag_spv", "frag_spv.h")
emit("task.spv", "task_spv", "task_spv.h")
emit("task_noemit.spv", "task_noemit_spv", "task_noemit_spv.h")
PY

"$BIN/aarch64-linux-android${API}-clang" -O2 -Wall -Wextra -Wno-unused-parameter \
   -o mesh_smoke mesh_smoke.c -ldl -llog

"$BIN/llvm-strip" --strip-all mesh_smoke
ls -l mesh_smoke
echo "run: adb push mesh_smoke /data/local/tmp/ && adb shell 'TU_MESH=1 /data/local/tmp/mesh_smoke /data/local/tmp/turnip/libvulkan_freedreno.so'"
