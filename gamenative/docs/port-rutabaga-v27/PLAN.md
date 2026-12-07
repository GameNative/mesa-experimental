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
| reference source tree | `rutabaga-26.3` @ `3c1e6d20ee6` = `mesa-26.3.1-222` | `git describe --tags rutabaga-26.3` |
| reference binary | `Adreno-Tools-Drivers/docs/bin/rutabaga/libvulkan_freedreno.so` | see caveat in §10 |
| distance | 3 843 commits; 332 in `src/freedreno`; 105 in `src/freedreno/vulkan` | `git rev-list --count rutabaga-26.3..rutabaga-27.0.0 -- src/freedreno[/vulkan]` |

**Naming hazard:** `build-v27` no longer resolves — it was renamed to `rutabaga-27.0.0`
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
| P7 | suballocator | — | config only | **do not port** (§5) | — |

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

**P0.2 — record the baseline driver**
- Modify: `docs/port-rutabaga-v27/` (new `BASELINE.md`).
- Step: build from `rutabaga-27.0.0` with `MESA_BRANCH` (user runs:
  `MESA_REPO=/data/workspace/Projects/mesa MESA_BRANCH=rutabaga-27.0.0 DRIVER_NAME=GN-Turnip-v27-base bash \
  /data/workspace/Hacking/drivers/Adreno-Tools-Drivers/build_turnip.sh`),
  record md5, BuildID, `.text`/`.rodata` sizes, and the marker greps.
- Gate: md5 reproducible on a second build; marker asserts all pass. A baseline with different
  md5 on rebuild invalidates every later comparison.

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

### P3 — gralloc: verify, then delete rather than port — *resolved: keep upstream, no work*

`rutabaga-27.0.0` is stock mesa, so the upstream IMapper backend (`u_gralloc_imapper5_api.cpp`)
is already what is in use and the AIMapper patch is absent from this branch. Nothing to
port; see `LOG.md` for the recorded decision.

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

### P4 — barycentric inputs at an offset

- Modify: `src/freedreno/ir3/ir3_nir.c` (`ir3_nir_lower_barycentric_coord_at_offset`),
  `src/freedreno/vulkan/tu_shader.cc` (`create_frag_barycentric_coord`, inloc fixups).
- Steps: (1) add the lowering and wire it where `lower_barycentric` runs today; (2) handle the
  offset form of `nir_intrinsic_load_barycentric_*`; (3) fix up inloc ordering for packed inputs.
- Gate: visual differential on the same scene (screenshot set, same camera); no new faults.

### P5 — cooperative matrix

- Create: `src/freedreno/vulkan/tu_nir_lower_cooperative_matrix.cc`
  (`tu_nir_lower_cooperative_matrix`, `split_matrix_impl`, `all_sat_compatible`).
- Use: upstream `nir_lower_cooperative_matrix.c` + `_flexible_dimensions` (already in this tree).
- Modify: `src/freedreno/vulkan/tu_device.cc` (features), `meson.build`.
- Gate: extension probe true; a matrix workload renders/computes correctly, or the title's path is
  unchanged. Do not advertise if no title exercises it — advertisement changes cost nothing but lies.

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

### P7 — suballocator: port nothing, keep ours

`pipeline_suballoc` stays at 1 MB plus the free-list from `rutabaga-26.3` (`b3e727e4fea`), and the
256 KB + 128 KB `shader_suballoc` split is **not** ported. Reasons, all measured:

- 256 KB + split is `Adreno-Tools-Drivers/docs/20` F4 and build C: reproduced exactly, still died at 7X % of the precache.
- 1 MB is the only change that has ever moved this driver past the wall: 1 208 MiB → 2 059 mappings
  instead of 22 963, session survived 59 minutes (`Adreno-Tools-Drivers/docs/80`).
- The 26.3 branch's second commit, `3c1e6d20ee6` ("don't re-map a suballocator BO"), rests on a false
  premise: `tu_bo_map()` already early-returns when `bo->map` is set (`tu_knl.cc:144`), and the
  suballocator always passes `placed_addr == NULL`. Drop that commit when replaying; the free-list
  commit stands on its own.

## 5. Deliberately not ported

| refused | why |
|---|---|
| `kgsl_bo_init` shape `unsigned int` flags → `IOCTL_KGSL_GPUMEM_ALLOC_ID` only | silently drops `KGSL_MEMFLAGS_FORCE_32BIT` (bit 32). `docs/30` V2. Ours is correct; theirs never fires. |
| `0x8b` flags on `pipeline_suballoc` (`NO_32B_ROLLOVER`) | on A8XX, low-4 GB placement for data shaders breaks rendering/compute (`cc656a6ce1e`). We carry `tu_bo_ib1_flags()`. |
| `u_gralloc_mapper_runtime_create` | needs `libui.so`, unresolvable in an app process. |
| 256 KB pipeline + 128 KB `shader_suballoc` | build C; §P7. |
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
