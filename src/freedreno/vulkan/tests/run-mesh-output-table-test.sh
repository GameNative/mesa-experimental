#!/bin/sh
# Host-side check for the two per-location output-offset tables that
# tu_mesh_layout_fill_output_offsets() writes (layout[0x158] / layout[0x1d8]),
# and for the address arithmetic of the four mesh output arms -- LAYER (0x16),
# VIEWPORT (0x17), PRIMITIVE_SHADING_RATE (0x18) and PRIMITIVE_INDICES (0x1b):
# T8 slab/record/field offsets, the two 16-bit tag word forms, the shading-rate
# RMW and its 4*idx + layout[0x28] staging, and the indices vec3/vec4 lane
# selection with its store (record base) / 16-bit read (+C) / staging offsets.
#
# Compiles the real src/freedreno/vulkan/tu_mesh_aqe.cc for the host and links
# it against mesh_output_table_test.cc, which feeds synthetic output usage and
# synthetic topologies through the real helpers. The offsets half exists
# because an un-filled table makes the ordinary-store arm of the lowering add a
# constant 64 KiB out of range; the arms half pins the arithmetic so a layout
# field read at the wrong offset or a lost +C / wgid term shows up as a failing
# host test instead of a corrupted AQE record.
#
# The TU is compiled with -ffunction-sections and linked with --gc-sections so
# the device/AQE helpers that need a whole turnip build are dropped instead of
# dragging in their dependencies.
#
# Not covered here: the NIR the lowering builds. That needs a NIR link (the
# build tree's libnir.a is target-only) and a GPU-side layout, so the harness
# asserts the arithmetic and the builders obtain every compile-time factor from
# the same helpers.
#
# Usage: run-mesh-output-table-test.sh [repo-root [build-dir]]
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH= cd -- "$here/../../../.." && pwd)
build=${2:-$root/gamenative/build-v27-android}

src="$root/src/freedreno/vulkan"
out=${TMPDIR:-/tmp}/tu-mesh-output-table-test.$$
trap 'rm -f "$out".o "$out".test' EXIT

inc=
for d in src/freedreno/vulkan include include/android_stub src src/freedreno \
         src/freedreno/common src/freedreno/registers \
         src/freedreno/registers/adreno src/compiler/nir src/compiler \
         src/util src/vulkan/util src/vulkan/runtime src/vulkan/wsi; do
   inc="$inc -I$root/$d"
done
# generated headers (u_format_gen.h, vk_*_entrypoints.h, ...)
for d in src src/util/format src/compiler src/compiler/nir src/freedreno/vulkan \
         src/freedreno/registers src/freedreno/registers/adreno \
         src/vulkan/util src/vulkan/runtime src/vulkan/wsi \
         src/freedreno/vulkan/libvulkan_freedreno.so.p include; do
   [ -d "$build/$d" ] && inc="$inc -I$build/$d"
done

# -D__ANDROID__ pins util/u_endian.h and the c11 shims to the same branch the
# target build uses; -DHAVE_STRUCT_TIMESPEC / HAVE_PTHREAD match its config.
defs="-D__ANDROID__ -DHAVE_ANDROID_PLATFORM -DUTIL_ARCH_LITTLE_ENDIAN=1 \
      -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_PTHREAD=1 -DHAVE_STRUCT_TIMESPEC \
      -D__STDC_CONSTANT_MACROS -DPACKAGE_VERSION=\"27.0.0-devel\""

${CXX:-g++} -std=c++17 -O1 -c -fno-exceptions -ffunction-sections \
   -fdata-sections $defs $inc "$src/tu_mesh_aqe.cc" -o "$out.o"
${CXX:-g++} -std=c++17 -O1 -c -fno-exceptions $defs $inc \
   "$here/mesh_output_table_test.cc" -o "$out.test.o"
${CXX:-g++} -Wl,--gc-sections "$out.test.o" "$out.o" -o "$out.test"

"$out.test"
