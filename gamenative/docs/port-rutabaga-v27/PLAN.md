> pin `aef7195d4f0` · status: living · verified 2026-12-06 · supersedes: —
>
> **Rationale for the ordering:** `Adreno-Tools-Drivers/docs/60-port-plan.md` (frozen). **This file is the task list.**
>
> Paths written `Adreno-Tools-Drivers/...` live in that repository, not in this tree.

# Porting Rutabaga's vendor feature set onto Mesa 27.0.0 (HEAD)

> **Status:** executed through P6; code complete, device validation open. The plan is kept as
> written (it is the task list), so read `HANDOFF.md` for what is settled and what is still a guess:
> `HANDOFF.md` records the artifact hashes and the four P6 items only hardware can settle.
>
> **For Hermes:** when executing, use one commit per task, and do not build — the user builds.
> Gates are commands he runs, recorded here so each result is attributable.

**Goal:** a driver built from `rutabaga-27.0.0` (= `origin/main`, `aef7195d4f0`, `VERSION 27.0.0-devel`)
that carries GameHub's vendor feature set — measured off `Rutabaga-26.10.10` in
`Adreno-Tools-Drivers/docs/20-differences.md` — without importing the three things that are proven wrong or non-portable
(§5), and without regressing the memory work already proven on our side (`Adreno-Tools-Drivers/docs/80-stage1-chunk-size.md`).

**Architecture of the port:** reimplementation, not a rebase. There is no GameHub source; the spec is
the symbol inventory plus disassembly. Their tree is 3 843 commits behind this base, so no patch of
theirs applies and none is wanted. Each item lands as an isolated commit that adds code where possible
instead of restructuring upstream files, and each is gated by a build, a symbol check, and a device
measurement before the next one starts.

**Tech stack:** Mesa `rutabaga-27.0.0` (C/C++, meson), Turnip `src/freedreno/vulkan`, ir3
`src/freedreno/ir3`, NIR `src/compiler/nir`, KGSL uAPI `IOCTL_KGSL_*`, Android NDK r29 build via
`Adreno-Tools-Drivers/build_turnip.sh`.

---

## 1. Pins and what "base" means

| item | value | how verified |
|---|---|---|
| target branch | `rutabaga-27.0.0` @ `aef7195d4f0` | `git rev-parse rutabaga-27.0.0` |
| version | `27.0.0-devel` | `VERSION` in the tree |
| target is pristine | yes — no consumer commits | `git log --oneline -1` = upstream commit; reflog shows the branch is the old `build-v27` renamed |
| reference source tree | `archive/gamenative-26.3` @ `3c1e6d20ee6` (tag `gamenative-26.3-final`) = `mesa-26.3.1-222` | `git describe --tags gamenative-26.3-final` |
| reference binary | `Adreno-Tools-Drivers/docs/bin/rutabaga/libvulkan_freedreno.so` | see caveat in §10 |
| distance | 3 843 commits; 332 in `src/freedreno`; 105 in `src/freedreno/vulkan` | `git rev-list --count gamenative-26.3-final..aef7195d4f0 -- src/freedreno[/vulkan]` |

**Naming hazard, ours, twice bitten.** `archive/gamenative-26.3` is **our** 26.3 build source — the
26.3 release plus 130 of our own commits (A8XX UBWC swapchain usage, AIMapper5 gralloc, A8xx context
recovery, bindless invalidate, the suballocator work). It is *not* the vendor reference driver and
must never be decoded as one. The port's spec is the **binary** at
`Adreno-Tools-Drivers/Turnip-Rutabaga-v3/libvulkan_freedreno.so` (`781061c5…`), and only that. The
branch was called `rutabaga-26.3` until 2026-12-08, which invited exactly this misreading; it is
renamed and the tip tagged so a branch cleanup cannot lose it (it exists on no remote).

**Naming hazard (pre-existing):** `build-v27` no longer resolves — it was renamed to `rutabaga-27.0.0`
(`git reflog show rutabaga-27.0.0`). `Adreno-Tools-Drivers/docs/study/README.md:72` and parts of `Adreno-Tools-Drivers/docs/60-port-plan.md`
still say `build-v27`; fix those references in the same commit as this plan (Task P0.1).

**Distance is what makes this a rewrite.** In the eight files the port touches:

```
src/freedreno/vulkan/tu_cmd_buffer.cc   766 +/-     src/freedreno/vulkan/tu_pipeline.cc    50
src/compiler/nir/nir_intrinsics.py       92         src/freedreno/vulkan/tu_cmd_buffer.h    8
src/freedreno/vulkan/tu_knl_kgsl.cc     524         src/freedreno/vulkan/tu_device.cc     156
src/freedreno/vulkan/tu_shader.cc       244         src/freedreno/vulkan/meson.build        2
```

So: no cherry-picks, no `git rebase --onto`. Each item is written against HEAD's shapes
(`cmd->state.program` is a `const struct tu_program_state *` at `tu_cmd_buffer.h:499`, which is the
same shape GameHub's own mesh patch was rebased onto in `a425517`).

## 2. What is being ported (measured inventory)

Method, reproducible in one line per side:

```sh
llvm-nm -C -S --defined-only <so> | awk '$2 ~ /^[Tt]$/ {s=$0; sub(/^[^ ]+ [^ ]+ /,"",s); print s"\t"$2}' | sort
```

Result: **7 298 shared text symbols, 239 only in rutabaga (322 888 B), 295 only in ours.**
Of the 239, ~80 are vendor features (~65 KB, 1.6 % of rutabaga's 4.21 MB `.text`); the remaining
~150 are inlining/template drift (`tu_pipeline_builder_build<(chip)6/7>`, `tu_cmd_render_tiles`,
`tu6_emit_vpc`, `store_3d_blit`, `r3d_common`, `resolve_sysmem`, …) and 9 are newer-upstream functions
emitted out-of-line in their build (`nir_lower_memcpy`, `nir_format_unpack_11f11f10f`, `expand_rpt`, …).
**Do not chase the 150.**

| # | item | funcs | size | effort | order |
|---|---|---|---|---|---|
| P1 | KGSL native timelines | 9 | 2 280 B | 350–450 LoC | 1 |
| P2 | `VK_KHR_copy_memory_indirect` | 12 | ~14.2 KB¹ | 700–900 LoC | 2 |
| P3 | gralloc backend — decision, not a port | 2 | 1 388 B | verify + delete | 3 |
| P4 | barycentric inputs at an offset | 5 | ~3.5 KB | small ir3/NIR | 4 |
| P5 | cooperative matrix | 4 | ~25.8 KB | 500–800 LoC | 5 |
| P6 | mesh / task shader emulation | 25–30 | ~31.6 KB | 2 000+ LoC | 6 (gated) |
| P7 | suballocator: 256 KiB pipeline + separate 128 KiB shader | — | ~30 lines | config + 4 call sites | 7 |
| P8 | task shaders, to unlock D3D12 feature level 12_2 | ~10 | ~9.0 KB | 400–600 LoC | 8 (after P6) |

¹ The `Adreno-Tools-Drivers/docs/60` figure of 8 912 B omits `build_copy_memory_to_image_indirect_fs_shader` (10 960 B by
direct symbol size), which is the single largest vendor function. Use ~14 KB.

### 2.1 Symbol lists (the spec)

**P1 — timelines**
`kgsl_native_timeline_supported(int)`, `kgsl_signal_timelines_cpu(tu_device*, kgsl_timeline_val*, unsigned)`,
`kgsl_wait_syncs_init(kgsl_wait_syncs*, vk_sync_wait const*, unsigned, kgsl_timeline_val*)`,
`vk_kgsl_timeline_{init,finish,signal,get_value,wait,wait_many}`.

**P2 — copy memory indirect**
`tu_CmdCopyMemoryIndirectKHR<(chip)6|7|8>` (748 B each), `tu_CmdCopyMemoryToImageIndirectKHR<(chip)6|7|8>`
(1 304 B each), `tu_get_copy_memory_indirect_pipeline` (312 B),
`build_copy_memory_to_image_indirect_fs_shader(bool)` (10 960 B),
`indirect_copy_{format_info,load_global,load_u32,div_round_up,command_address}`, `copies_array_for_var`,
`memcpy_load_deref_elem`.

**P3 — gralloc**
`u_gralloc_mapper_runtime_create`, `mapper_runtime_get_buffer_basic_info`, plus a `dlopen("libui.so")`.

**P4 — barycentric at offset**
`ir3_nir_lower_barycentric_coord_at_offset` (1 220 B), `create_frag_barycentric_coord`,
`fixup_barycentric_coord_inlocs`, `fixup_per_vertex_input_inlocs`, `emit_intrinsic_barycentric`.

**P5 — cooperative matrix**
`tu_nir_lower_cooperative_matrix(nir_shader*)` (10 368 B), `split_matrix_impl` (14 944 B),
`all_sat_compatible`, `nir_lower_cooperative_matrix_flexible_dimensions`.

**P6 — mesh / task**
`tu_nir_prepare_mesh`, `tu_nir_lower_mesh(nir_shader*, tu_mesh_shader_layout*, bool, unsigned)` (7 044 B),
`lower_mesh_intrinsic` (6 556 B), `lower_task_intrinsic` (4 748 B), `lower_task_intrin`,
`lower_task_prepare_intrinsic`, `lower_nv_task_output`, `mesh_output_address`, `copy_shared_to_payload`,
`emit_mesh_aqe_metadata_init` (1 120 B), `aqe_udiv`, `aqe_global_workgroup_index`,
`mesh_aqe_workgroup_offset`, `mesh_aqe_pointer`, `task_aqe_pointer`, `task_workgroup_id`,
`task_num_workgroups`, `task_payload_type_info`, `tu_mesh_draw_begin<(chip)8>` (1 612 B),
`tu_mesh_draw_end<(chip)8>`, `tu_emit_mesh_dispatch_packet<(chip)8>`, `tu_emit_mesh_view_state<(chip)8>`,
`tu_nir_prepare_task`, `tu_nir_lower_task`, embedded `a8xx_mesh_passthrough_vs` SPIR-V,
distinct `mesh_shader_cache_abi`.

## 3. Baseline: what is already true at `aef7195d4f0`

Checked read-only on the pristine tree — these are prerequisites, not tasks:

- All four shipped patches apply with `git apply --check`: `a8xx/0001-device-compatibility`,
  `a6xx/0002-kgsl-context-recovery`, `common/tu-suballoc-pipeline-1m`,
  `a8xx/0003-a8xx-bindless-invalidate-on-set-bind`.
- Rewriter anchors still present: `return 8 + 5 * num_rts;` (`tu_pipeline.cc:3339`),
  `GRAS_LRZ_COLOR_COMP_MASK` (`registers/adreno/a6xx.xml`), `REG_A8XX_RB_RESOLVE_CNTL_5`
  (`freedreno_devices.py`), `gmsm` (`u_gralloc_fallback.c`).
- `tu_bo_ib_flags()` is gone; `tu_bo_ib1_flags()` exists (`tu_device.h`, `tu_cs.cc`) — our IB1
  narrowing is already upstream. Nothing to re-port.
- NIR infrastructure for the two compiler items is upstream in this tree:
  `src/compiler/nir/nir_lower_task_shader.c`, `src/compiler/nir/nir_lower_cooperative_matrix.c`
  (+ `_flexible_dimensions` in `nir.h`).
- Upstream IMapper gralloc backend exists: `src/util/u_gralloc/u_gralloc_imapper5_api.cpp`.
- `Adreno-Tools-Drivers/build_turnip.sh` already supports `MESA_REPO` + `MESA_BRANCH` (lines 14–48), so the branch is
  buildable without touching the script's patch path.

## 4. Stage plan

Each task is one commit. Order is by cost per unit of uncertainty, not by size:
self-contained subsystem → decision → compiler → the big untestable one.

### P0 — make the baseline reproducible and current

**P0.1 — fix stale branch references in docs** — *done 2026-12-06.*
- Done: `build-v27` → `rutabaga-27.0.0` in `study/01`, `study/02`, `study/04`, `study/README`
  (with a rename note at `study/README.md` §"Which tree is which"); the wrong suballocator flag row in
  `study/02`; the drifted `tu_device.cc:3118/3125/3112` and `tu_shader.cc:3266` citations.
- Remaining mentions of `build-v27` are the rename notes themselves and this plan's history.

**P0.2 — record the baseline driver** — *written: `BASELINE.md`*
- Modify: `docs/port-rutabaga-v27/` (new `BASELINE.md`).
- Done: the three references (vendor, R2, current tree) with md5, BuildID, `.text`/`.rodata` sizes,
  marker greps and the device-level numbers, plus what the baseline does **not** have.
- Gate: md5 reproducibility on a second build is **not** satisfied — `BASELINE.md` says so plainly
  rather than implying it. Reproducing a 17 MB C++ link byte-for-byte needs `SOURCE_DATE_EPOCH`, a
  pinned compiler and a pinned build path; until then only BuildID *presence* is informative.

### P1 — KGSL native timelines (safest, on the submit path) — *implemented, `6c793fdf5b8`, built; device gate open*

See `LOG.md` for the build and symbol result. The section below is the design as
planned; the commit follows it.

- Modify: `src/freedreno/vulkan/tu_knl.h` (add `vk_sync` type + ops), `src/freedreno/vulkan/tu_knl_kgsl.cc`
  (probe, timeline create/wait/signal, `kgsl_wait_syncs_init`), `src/freedreno/vulkan/tu_device.cc`
  (choose timeline sync type when the probe passes).
- Do not: change the `sync_file` path. It stays the fallback.
- Steps: (1) add `kgsl_native_timeline_supported()` probe against `IOCTL_KGSL_TIMELINE_*`;
  (2) `vk_kgsl_timeline_*` implementing `vk_sync_type`; (3) route queue submits through it when
  supported; (4) keep `sync_file` import for external semaphores.
- Gate: title reaches gameplay; `gpufaults` counters unchanged; `/proc/<pid>/fd` count lower than
  baseline at the same game state; map slope no worse than baseline.

### P2 — `VK_KHR_copy_memory_indirect`

- Create: `src/freedreno/vulkan/tu_copy_memory_indirect.cc` (command implementations + FS builder),
  add to `src/freedreno/vulkan/meson.build` `libtu_files`.
- Modify: `src/freedreno/vulkan/tu_device.cc` (entrypoint table), `tu_pipeline.cc`/`tu_shader.cc`
  only as needed to build the helper pipeline.
- Steps: (1) `indirect_copy_*` NIR helpers + `build_copy_memory_to_image_indirect_fs_shader`;
  (2) `tu_CmdCopyMemoryIndirectKHR` for 6/7/8; (3) `tu_CmdCopyMemoryToImageIndirectKHR`;
  (4) advertise the extension only after both are exercised.
- Gate: a test title path that queries the extension behaves; no new faults; symbol gate (§7) shows
  the 8 tu_ symbols at order-of-magnitude matching sizes.

**Measured 2026-12-09. Half the item exists, and the other half was advertised anyway.**
`gamenative/tests/copyind-smoke/` issues indirect copies into a poisoned destination and compares
every byte: `COPYINDIRECT-OK` at counts 1, 4 and 8 and at strides 24, 32 and 64 — on a build whose
allow-list was patched, because the stock build filters the extension out (below).

`tu_CmdCopyMemoryToImageIndirectKHR` **did not exist at all** — `git grep` over `src/freedreno/`
returns nothing, and on a bypassed build `vkGetDeviceProcAddr` returned `0x0` for it — while
`tu_device.cc:237` set `.KHR_copy_memory_indirect = true`. A non-NULL `vkGetDeviceProcAddr` for
every command of an enabled extension is required, so that was a latent non-conformance: harmless
only because the platform gate hides it, and fatal at API 37. Fixed by defining the entrypoint
(`tu_cmd_buffer.cc`, logging and returning) in the shape NVK ships — extension enabled, only
`indirectMemoryCopy` true, stub for the image form. Implementing the image form properly needs the
FS-shader builder the reference driver carries (10 960 B), and is not done.

But no application can reach either on this platform. The runtime filters device extensions through
`vk_android_allowed_device_extensions`, whose entry reads `ANDROID_API_LEVEL >= 37`; this build is
API 36, so the extension is dropped from enumeration and `vkCreateDevice` rejects the name. The
numbers above came from a build that bypassed the allow-list, since removed. So P2 is implemented,
verified and unreachable — not advertised, and not a parity gap, because the vendor does not
advertise it either.

### P3 — gralloc: the premise was wrong; the driver uses the fallback backend

**Corrected 2026-12-09 by measurement.** The earlier text said "the upstream IMapper backend is
already what is in use". It is not. The build passes `-Dandroid-stub=true`
(`gamenative/build-v27-android.sh:116`), which leaves `dep_android_ui` and `dep_android_mapper4` as
`null_dep` in `src/util/u_gralloc/meson.build`, so neither IMapper source is compiled: the objects
are `u_gralloc{,_cros_api,_fallback,_internal,_libdrm,_qcom}.c.o` and the `.so` exports no
`u_gralloc_imapper_api_create` at all. At runtime the driver says so itself:

```
MESA: Gralloc doesn't support lock_ycbcr ...
MESA: Using fallback gralloc implementation
```

So the backend is `U_GRALLOC_TYPE_FALLBACK`. A title still renders — `PBZ.exe` holds
`/dev/kgsl-3d0` and dmabuf fds, and `dumpsys SurfaceFlinger --latency` shows 128 non-zero frame
timestamps — and `vkGetAndroidHardwareBufferPropertiesANDROID` returns a sane
`allocationSize=16384 memoryTypeBits=0x7 format=37 formatFeatures=0x3fd83`. What the fallback
cannot supply is the gralloc *metadata*: UBWC flags, the modifier, and the stride come from ioctl
guesses rather than from IMapper, which is exactly what the at-offset/AIMapper work existed for.

The gate's second clause ("basic-info byte-identical between backends") is therefore
**unmeasurable** — there is only one backend in the binary. Re-scoped: either build with the mapper
deps satisfied and compare, or accept fallback and verify UBWC/`IMPLEMENTATION_DEFINED` buffers
work on it. The first is a build-configuration change, not a port.

- Read: `src/util/u_gralloc/u_gralloc.c`, `u_gralloc_imapper5_api.cpp`, `Adreno-Tools-Drivers/patches/android/aimapper/*`.
- Step 1: build one binary with the AIMapper backend and one with upstream IMapper, log
  `u_gralloc_get_buffer_basic_info` (stride, format, UBWC flags) for the same swapchain buffer.
- Step 2: if identical, delete `Adreno-Tools-Drivers/patches/android/add_aimapper_gralloc.py` + `Adreno-Tools-Drivers/patches/android/aimapper/`
  and drop them from `Adreno-Tools-Drivers/build_turnip.sh`.
- Step 3: if not identical, the difference *is* the reason the patch exists — fix the IMapper path,
  and only then delete.
- Never port `u_gralloc_mapper_runtime_create`: it `dlopen`s `libui.so`, a private platform library
  that an AdrenoTools-loaded driver cannot resolve by basename (`Adreno-Tools-Drivers/docs/60` P3).
- Gate: swapchain renders; `u_gralloc` basic-info byte-identical between backends.

### P4 — barycentric

- Modify: `src/freedreno/ir3/ir3_nir.c` (`ir3_nir_lower_barycentric_coord_at_offset`),
  `src/freedreno/ir3/ir3_nir_lower_load_barycentric_at_offset.c`, `tu_device.cc`.
- Steps: (1) add the lowering and wire it where `lower_barycentric` runs today; (2) handle the
  offset form of `nir_intrinsic_load_barycentric_*`; (3) fix up inloc ordering for packed inputs.

**Gate met 2026-12-09, numerically rather than visually.** `gamenative/tests/bary-smoke/` renders a
known triangle and compares the weights against the analytic value: `BARY-OK` on all 1222 covered
pixels for both `gl_BaryCoordEXT` and `gl_BaryCoordNoPerspEXT`, with a constant-colour control that
proves the harness itself renders. The channel order was wrong on the first attempt — the derived
weight is the third one, not the first — and only the harness could see it.

`PerVertexKHR` inputs are **not** implemented: they are refused at `tu_spirv_to_nir` with
`VK_ERROR_FEATURE_NOT_PRESENT`, because a per-vertex input needs the raw attribute of a triangle
corner and the interpolator returns one value at one location. The extension is behind
`TU_BARYCENTRIC` until that changes.

### P5 — cooperative matrix

- Create: `src/freedreno/vulkan/tu_nir_lower_cooperative_matrix.cc`
  (`tu_nir_lower_cooperative_matrix`, `split_matrix_impl`, `all_sat_compatible`).
- Use: upstream `nir_lower_cooperative_matrix.c` + `_flexible_dimensions` (already in this tree).
- Modify: `src/freedreno/vulkan/tu_device.cc` (features), `meson.build`.
- Gate: extension probe true; a matrix workload renders/computes correctly, or the title's path is
  unchanged. Do not advertise if no title exercises it — advertisement changes cost nothing but lies.

**Gate met 2026-12-09**, for the shapes that fit. `gamenative/tests/cm-smoke/` runs a 64x16x8 float32
`coopMatMulAdd` on the Odin 3 through both entry points — element-at-a-time and
`coopMatLoad`/`coopMatStore` — and compares all 1024 elements against a CPU reference:
`RESULT: COOPMAT-OK`, 0 wrong, worst error 0, on both. It took eight fixes in and around the lowering
to get there; see the two 2026-12-09 entries in `LOG.md`.

**N is now capped at 16 by the device, not by policy.** A matrix operand costs shared memory three
times over, so 64x64 needs 57 344 B against a 32 768 B limit, and 64x32 needs 33 792 B. The property
list is filtered to shapes that fit — four rows, all N=16 — because an over-budget shape does not
fail an API call, it makes ir3 call `exit(1)`. `transpose`, `convert`, `*_op`, `bitcast` and
`get_coordinate` remain unexercised, so advertising is still `TU_COOPMAT`-gated.

### P6 — mesh / task emulation (last, and gated on evidence)

Do not start this because it is the largest. Start it when §9's O1 or O3 says the precache failure
is mesh-adjacent **or** the extension list shows PBZ taking a mesh path on rutabaga.

- Create: `src/freedreno/vulkan/tu_mesh.cc` (`tu_mesh_shader_layout`, `tu_mesh_draw_begin/end`,
  `tu_emit_mesh_dispatch_packet`, `tu_emit_mesh_view_state`), a NIR lowering file
  (`tu_nir_prepare_mesh`, `tu_nir_lower_mesh`, `mesh_output_address`, `emit_mesh_aqe_metadata_init`,
  `lower_mesh_intrinsic`, task-side equivalents, `copy_shared_to_payload`).
- Modify: `src/compiler/nir/nir_intrinsics.py` (mesh AQE system values), `tu_cmd_buffer.cc`
  (`CmdDrawMeshTasks*`, workgroup table dispatch), `tu_pipeline.cc` (mesh stages in the builder),
  `tu_device.cc` (feature advertisement), `src/freedreno/ir3` if the lowering needs an opcode.
- Add: the `a8xx_mesh_passthrough_vs` SPIR-V blob and a distinct shader cache ABI string, so a
  mesh-path bug is not masked by a cached pipeline from another driver.
- Design constraint: implement **their** design (NIR lowering + AQE metadata + passthrough VS), not ours.
  Our ring-and-chunk-table patch (`Adreno-Tools-Drivers/patches/a8xx/mesh-and-compute/0001`) is a different architecture,
  already failed once as a driver, and its `a425517` rebase is only of historical interest.
- Gate: extension probe true; `vkCreateGraphicsPipelines`/`vkCreateComputePipelines` on a mesh title
  return without fault; visual differential; map slope unchanged.

### P7 — suballocator: adopt the vendor's layout, keep the free policy

**Superseding an earlier version of this section**, which said "port nothing, keep 1 MB plus the
free list from `rutabaga-26.3`" (as it was then named). Both halves of that were wrong for this tree:

- There is no 1 MB to keep. `rutabaga-27.0.0` was cut from pristine `aef7195d4f0` and still carries
  upstream's `128 * 1024` (`tu_device.cc:3312`, confirmed in the shipped binary as
  `mov w2, #0x20000`).
- The 16-slot free list is **our** invention (`b3e727e4fea`, on what is now `archive/gamenative-26.3`), not the vendor's.
  The reference driver's `tu_suballoc_bo_free` (`0xa17fd0`, 56 B) is a single `cached_bo` slot at
  `+0x20` with no in-place reuse path — the same policy we already have.

What the vendor actually ships, from `tu_CreateDevice` (`0x98b404`):

| allocator | vendor | ours | evidence |
|---|---|---|---|
| `pipeline_suballoc` | **256 KiB** | 128 KiB | `mov w2, #0x40000` @ `0x98be54` |
| `shader_suballoc` | **128 KiB, separate** (device+0x23c8) | absent | `mov w2, #0x20000` @ `0x98beac`, name at `0x95037` |
| `kgsl_profiling_suballoc` | 128 KiB | 128 KiB | same |
| `event_suballoc` | `getpagesize()` | `os_page_size` | same — no change |
| `vis_stream_suballoc` | `getpagesize()` | 4 KiB | same — no change |
| free policy | single `cached_bo` | single `cached_bo` | identical — **no new policy** |

**The change, exactly:** `pipeline_suballoc` 128 KiB → 256 KiB; add `shader_suballoc` at 128 KiB and
move the four sites in `tu_shader.cc` that currently draw from `pipeline_suballoc` onto it

```
tu_shader.cc:3288   tu_suballoc_bo_alloc(&shader->bo, &dev->pipeline_suballoc, …)
tu_shader.cc:3327   tu_suballoc_bo_free(&dev->pipeline_suballoc, &shader->bo)
tu_shader.cc:4316   tu_suballoc_bo_alloc(&shader->bo, &dev->pipeline_suballoc, …)
tu_shader.cc:4427   tu_suballoc_bo_free(&dev->pipeline_suballoc, &shader->bo)
```

plus the `init`/`finish` pair beside the existing `pipeline_suballoc` ones in `tu_device.cc`, and the
field in `tu_device.h` (absent today). ~30 lines, no policy change.

**Why 256 KiB and not 1 MB.** 1 MB was our own memory-ceiling measure and it is a different
trade — it swaps a hard cap on mappings for a soft cap on RSS (2 059 MiB in 2 059 mappings, and not
one chunk ever released: `Adreno-Tools-Drivers/docs/80`). This item is not that. It is fidelity to the
reference driver plus the shader/pipeline split, whose point is BO turnover rather than chunk bytes:
shader allocations and pipeline allocations have different lifetimes and currently fight over one
128 KiB chunk, so the active chunk fills and turns over faster than either pattern alone.

**Gate (G0 only, plus G2 if a title runs).** Zero warnings; host mesh test `RESULT: OK`; on a title,
`gpufaults` unchanged and map slope no worse than the P0.2 baseline. Any power or CPU claim must come
from a profile (`simpleperf`, `ioctl` vs turnip frames), not from the overlay — see
`HANDOFF.md` "Why the vendor has this feature at all" and the power note below.

**Deliberately not in scope:** the free list (ours, not the vendor's); `3c1e6d20ee6` "don't re-map a
suballocator BO" (rests on a false premise — `tu_bo_map()` already early-returns when `bo->map` is
set at `tu_knl.cc:144`, and the suballocator always passes `placed_addr == NULL`).

**Superseded on 2026-12-08: the chunk size grows.** The vendor's 256/128 KiB split was ported as
specified and it did *not* fix PBZ — four runs still died at 63.3–63.7k mappings. Reading
`/proc/<pid>/maps` showed why: every chunk is one BO and one VMA, and 128 KiB buys about three
shaders, so the precache minted 517 new mappings a minute. `tu_suballoc.cc` now doubles a
suballocator's chunk on each fill up to a 4 MiB cap (`TU_SUBALLOC_MAX_SIZE`). With that, PBZ's
precache completes and reaches its main menu. The vendor's layout is still the *start* size, which
is why this is a change to P7 rather than a reversal of it — see `LOG.md` for the A/B.

### P8 — task shaders, and the D3D12 feature level they unlock

**Why this exists.** `D3D12_FEATURE_LEVEL_12_2` is gated on `MeshShaderTier >= TIER_1`, and
vkd3d-proton computes that tier as `meshShader && taskShader` (`libs/vkd3d/device.c:9147`), with the
feature level assignment at `:9676`. Advertising `meshShader` alone therefore caps us at **12.1**, one
rung below the reference driver, and a UE5 title that branches on feature level sees a different
device. So 12.2 is not reachable without a task shader, no matter how complete the mesh half is.

**Ordering constraint: this is after P6 works.** Advertising `taskShader` makes vkd3d report tier 1 and
12.2, and titles then create mesh+task pipelines. Today the mesh dispatch still faults the CP
(`HANDOFF.md` §"The packet executes; what is missing is outside it"), so turning the advertisement on
first would convert "the game takes its non-mesh path" into "the game takes a broken path". P8 lands
only when P6 draws.

**What upstream already gives us.** `src/compiler/nir/nir_lower_task_shader.c` is present in this tree
(17 274 B) and is the same pass the vendor ships (`nir_lower_task_shader`, 0xbb14b8, 2 080 B). It is
not wired for turnip. That removes the largest single piece of the work — we supply the callbacks and
the AQE addressing, not the lowering algorithm.

**Symbol inventory, from the vendor `.so`** (sizes are `llvm-nm -S`):

| symbol | size | note |
|---|---|---|
| `nir_lower_task_shader` | 2 080 B | already upstream; needs wiring + callbacks |
| `lower_task_intrin` | 1 516 B | the `nir_lower_task_shader` callback |
| `lower_task_intrinsic` | 4 748 B | turnip's intrinsic lowering for the task AQE |
| `lower_task_prepare_intrinsic` | 564 B | the prepare pass' intrinsics |
| `lower_nv_task_output` | 584 B | `NV_mesh_shader` task output form |
| `task_workgroup_id` | 552 B | AQE-side `gl_WorkGroupID` for a task workgroup |
| `task_num_workgroups` | 500 B | AQE-side `gl_NumWorkGroups` |
| `task_aqe_pointer` | 200 B | task-side counterpart of `mesh_aqe_pointer` |
| `tu_nir_prepare_task` | 100 B | like `tu_nir_prepare_mesh`: compute system values |
| `tu_nir_lower_task` | 76 B | entry point, mirrors `tu_nir_lower_mesh` |
| `task_payload_type_info` | 72 B | payload type/stride description |
| `copy_shared_to_payload` | — | task→mesh payload handoff (P6 §2.1 list) |

**Steps.**

1. Widen the stage tables past `MESA_SHADER_MESH_STAGES` to include `MESA_SHADER_TASK`, and accept a
   task stage in `tu_pipeline.cc` (currently `VK_ERROR_FEATURE_NOT_PRESENT` at `:1820`), including the
   mesh+task pair whose only legal partner is a mesh stage.
2. Compile the task stage as a compute variant, exactly as the mesh stage is: `nir_lower_io` →
   `nir_lower_task_shader` with turnip callbacks → `tu_nir_lower_task` → `tu_shader_create`. The
   ordering to mirror is the vendor's mesh one (`0xa08d30` → `0xa0bca0` → `0xa0c25c` → `0xa0cc90`).
3. Port the AQE side: `task_aqe_pointer`, `task_workgroup_id`, `task_num_workgroups`, and the
   `copy_shared_to_payload` handoff, so the task dispatch can write the payload the mesh dispatch
   reads.
4. Advertise `features->taskShader` — truthfully, i.e. only when both halves work — which is what makes
   `device.c:9147` return `TIER_1` and `:9676` promote the feature level to 12.2.
5. Gate it like `TU_MESH`: `TU_TASK` in the environment until a task-using title has been run.

**Gate.** G0 (zero warnings, host mesh table test `RESULT: OK`); the mesh smoke test extended with a
task+mesh pair that produces the same green pixel; vkd3d must then report
`Max feature level: 0xc200` and `Mesh shading tier 1` in its TRACE; `gpufaults` unchanged on a
non-mesh title. A title that only checks the feature level is *not* a gate — `VKD3D_FEATURE_LEVEL=12_2`
fakes that on its own (`device.c:10008`), so a pass there proves nothing about this work.

**Explicitly out of scope:** `multiviewMeshShader` and `primitiveFragmentShadingRateMeshShader` (both
stay false, as in the vendor's `tu_disable_mesh_shader` default path), and any change to the
`D3D12_OPTIONS7` tier gate itself — it is vkd3d's rule, not ours.

## 5. Deliberately not ported

| refused | why |
|---|---|
| `kgsl_bo_init` shape `unsigned int` flags → `IOCTL_KGSL_GPUMEM_ALLOC_ID` only | silently drops `KGSL_MEMFLAGS_FORCE_32BIT` (bit 32). `docs/30` V2. Ours is correct; theirs never fires. |
| `0x8b` flags on `pipeline_suballoc` (`NO_32B_ROLLOVER`) | on A8XX, low-4 GB placement for data shaders breaks rendering/compute (`cc656a6ce1e`). We carry `tu_bo_ib1_flags()`. |
| `u_gralloc_mapper_runtime_create` | needs `libui.so`, unresolvable in an app process. |
| ~~256 KB pipeline + 128 KB `shader_suballoc`~~ | **now ported — moved into P7.** The earlier refusal rested on build C (256 KB + split still died at 7X % of the precache), which measured the *map ceiling*, not the driver's behaviour at the vendor's layout. P7 adopts the layout for BO turnover; the ceiling remains a separate item. |
| mesh ring implementation (ours, `Adreno-Tools-Drivers/patches/.../0001`) | different design from theirs; keep the patch as a record, do not revive it under a rutabaga port. |

## 6. Commit series (suggested)

```
tu: fix stale build-v27 references in docs
tu/kgsl: native timeline sync objects
tu: implement VK_KHR_copy_memory_indirect
u_gralloc: verify IMapper parity, delete the AIMapper backend
ir3: lower barycentric inputs at an offset
tu: lower cooperative matrix through NIR
tu: mesh and task shader emulation through NIR lowering
tu: split shader allocations onto their own suballocator, 256K pipeline chunks
tu: task shaders through nir_lower_task_shader, and advertise mesh tier 1
```

Each commit must build alone, and each must name its own gate result in the message body (what was
measured, on which build). No commit may depend on a later one.

## 7. Gates

**G0 — build.** User runs the build; zero new warnings (project rule). Marker greps in
`Adreno-Tools-Drivers/build_turnip.sh` must still pass, and any rewriter that prints a WARNING counts as a failure, not a pass.

**G1 — symbol.** For the item just implemented, the new `.so` must gain exactly the symbols in §2.1,
with sizes within ~2× of rutabaga's (codegen drift, `-O2`, inlining):

```sh
llvm-nm -C -S --defined-only build.so | awk '$2 ~ /^[Tt]$/ {s=$0; sub(/^[^ ]+ [^ ]+ /,"",s); print s"\t"$2}' | sort > after.txt
comm -13 before.txt after.txt
```

**G2 — device.** Same protocol as `Adreno-Tools-Drivers/docs/70`: `/proc/<pid>/maps` every 5 s, kgsl histogram at
end-of-precache and mid-gameplay, `gpufaults` counters, fps. Compare against the P0.2 baseline.
A regression in map slope blocks the next item.

**G3 — visual.** For P4 and P6 only: same scene, same camera, screenshot set diffed against baseline.
A mesh/compiler change that alters rendering without a measured win is a defect.

**G4 — evidence.** P6 does not start without O1 (faulting frame) or O3 (PBZ's extension list).
Both are still open in `docs/30-verdicts.md`.

## 8. Files likely to change

```
src/freedreno/vulkan/tu_device.cc          ads, features, sync type selection
src/freedreno/vulkan/tu_device.h           stored sync type, suballoc fields
src/freedreno/vulkan/tu_knl.h              vk_sync type for KGSL timelines
src/freedreno/vulkan/tu_knl_kgsl.cc        timelines, mesh dispatch packets
src/freedreno/vulkan/tu_cmd_buffer.cc      indirect copy, mesh draws
src/freedreno/vulkan/tu_pipeline.cc        helper pipelines, mesh stages
src/freedreno/vulkan/tu_shader.cc          barycentric fixups, mesh lowering hooks
src/freedreno/vulkan/tu_mesh.cc            new  (P6)
src/freedreno/vulkan/tu_copy_memory_indirect.cc  new  (P2)
src/freedreno/vulkan/tu_nir_lower_cooperative_matrix.cc  new (P5)
src/freedreno/vulkan/meson.build           file list
src/compiler/nir/nir_intrinsics.py         mesh AQE system values (P6)
src/freedreno/ir3/ir3_nir.c                barycentric at offset (P4)
src/util/u_gralloc/                        P3 deletes, not adds
```

## 9. Open questions (unchanged, and they gate P6)

- **O1 — which function faults** in the precache. Needs gdb on an unstripped build,
  `handle SIGSEGV stop print pass`, `bt` + `info registers pc`. Blocks P6 prioritisation.
- **O3 — what PBZ asks for.** Breakpoint on `vkEnumerateDeviceExtensionProperties` plus counts of
  `vkCreateGraphicsPipelines` / `vkCreateComputePipelines` on both drivers. If the counts differ,
  "rutabaga survives the precache" is comparing two different workloads and P6's priority changes.
- **Is rutabaga's precache really the same workload?** Its sampled session peaked at 30 838 maps over
  698 s at 11.4 maps/s; H ran 1 401 s and died at 65 771 (`Adreno-Tools-Drivers/docs/70`). No run has shown it completing
  the precache this driver dies in.

## 10. Risks and caveats

- **The reference binary in this repo is not the packaged artifact.** `Adreno-Tools-Drivers/docs/bin/rutabaga/libvulkan_freedreno.so`
  is md5 `9955aeb7…`, 17 880 808 B; `Adreno-Tools-Drivers/docs/10-drivers.md` records `781061c5…`, 17 927 672 B for
  `Rutabaga-26.10.10`. Symbol-level conclusions hold across that delta; any byte-exact comparison
  (instruction matching, size ratios) must be re-run against the packaged `.so` first.
- **Attribution risk on the big items.** 80 vendor functions total 1.6 % of rutabaga's `.text`; porting
  them cannot by itself explain a 2.35× map-slope difference. Land them because they are features,
  not because they are expected to fix the precache.
- **Extension advertisement is itself a behaviour change.** Shipping `VK_EXT_mesh_shader` when it is
  emulated can move a title onto a path it otherwise never takes. Measure before and after; do not
  advertise in the same commit that implements.
- **Byte-diff gates across builds with different version strings are invalid** — mask PC-relative
  immediates or compare instruction counts, as `Adreno-Tools-Drivers/docs/60` found out.
- **2 000+ LoC of untestable mesh code** is the single largest risk here; it is also the item with the
  least evidence that it is needed at all. That is why it is last and gated.

## 11. Definition of done

- Every item P1–P5 lands with G0/G1/G2 green; P6 only if G4 opens.
- The built driver's symbol set contains each §2.1 group and none of the §5 refusals.
- Device sessions show map slope and fault counters no worse than the P0.2 baseline, and the shipped
  suballocator stays 1 MB + free-list.
- `docs/30-verdicts.md` gains a verdict row for each item that was expected to change behaviour,
  including the ones that did not.
