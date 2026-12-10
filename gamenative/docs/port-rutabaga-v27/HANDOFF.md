> pin `Turnip-Rutabaga-v3 @ 781061c5` · status: living · verified 2026-12-06 · supersedes: —

# Handoff — where the P5 work stops and what to do next

## State

```
mesa    /data/workspace/Projects/mesa      branch rutabaga-27.0.0   HEAD cf1f8663418 (code; the docs commit rides on top)
docs    in tree: gamenative/docs/port-rutabaga-v27/ (moved from Adreno-Tools-Drivers)
```

Eleven P5 commits, all building, nothing advertised, the pass unreferenced (dead-stripped from the
`.so` — expected until it is wired).

| lowered | 15/16 KHR intrinsics + 5/6 call ops |
|---|---|
| intrinsics | `length`, `get_coordinate`, `load`, `store`, `construct`, `extract`, `insert`, `copy`, `transpose`, `muladd`, `convert`, `unary_op`, `binary_op`, `scalar_op`, `bitcast` |
| call ops | `per_element_op`, `reduce`, `reduce_finish`, `reduce_2x2` |
| missing | nothing - 16/16 intrinsics, 6/6 call ops (commit `9ccf5ba2cff`) |

## The four remaining items

1. **`tensor_load` / `tensor_store`** — the only code left. Producer: `vtn_cmat.c:379-442`
   (`params[0]=dst, [1]=ptr, [2]=layout, [3]=view, [4]=clip` for load; `[0]=ptr, [1]=src, [2]=layout,
   [3]=view` for store), plus `set_tensor_load_info` and the `decode_vec_fn` mechanism, which nothing
   else in the pass uses. Read the producer first, then the vendor handler; do not infer the callee
   shape.
2. ~~**Wiring**~~ — done in `ecd5f27636b`: called from `tu_shader.cc` after `nir_shader_gather_info`,
   before `ir3_finalize_nir`, with `threadsize_base * (expose_double_threadsize ? 2 : 1)`. The pass is
   no longer dead-stripped (symbol count in the `.so` went 0 -> 3).
3. **Advertisement** — features + `tu_GetPhysicalDeviceCooperativeMatrixPropertiesKHR` returning the
   twelve entries in `RE-NOTES.md` §3 (`M=64`, `N∈{64,32,16}`, `SCOPE_SUBGROUP`, four type rows),
   behind an env gate until validated.
4. **One numerical test** — 64×16×64 `muladd` against a CPU reference on the Odin 3 (Adreno 830) or
   either A7XX unit. Nothing was launched; no driver was installed into GameNative.

## Build (the environment quirk matters)

```sh
cd /data/workspace/Projects/mesa/gamenative/build-v27-android
PATH=/usr/bin:$PATH PYTHONPATH=/tmp/pydeps ninja src/freedreno/vulkan/libvulkan_freedreno.so
```

`meson.build` regeneration needs `mako`/`yaml`, which no system python has; they are installed under
`/tmp/pydeps` (`pip install --target /tmp/pydeps mako pyyaml`). Without `PYTHONPATH` ninja fails at
`build.ninja` regeneration, not at compiling.

## Traps already paid for

- This Mesa has **`nir_progress(progress, impl, preserved)`**, not `nir_metadata_preserve`.
- Shared-matrix variables move with **`exec_node_remove` / `exec_list_push_tail`**, not `list_*`.
- `glsl_scalar_type` needs an explicit **`(enum glsl_base_type)`** cast in C++.
- Barrier scopes are **`SCOPE_WORKGROUP`**, not `NIR_SCOPE_*`.
- `nir_call_instr` has **no `return_deref`** in this tree: the callee's first parameter is an out
  pointer (`params[0] = nir_src_for_ssa(&var_deref->def)`), then the operands.
- Types must be translated **after** the intrinsics are lowered; the handlers read the cmat type.

## Deliberate limits (asserted in code, not gaps)

Saturating accumulation, matrices nested in arrays/structs, and bitcast repacking are asserted away.
Element counts must be a multiple of the subgroup size — M=64 always satisfies this for the subgroup
sizes ir3 runs.

## Devices

| device | SoC | GPU | v27 installed |
|---|---|---|---|
| Odin 3 | `sun` / SM8750 | Adreno 830 (A8XX) | `GN-Turnip_v27.0.0-R2`, `.text` 0x3ea8b8 |
| Retroid Pocket Nova | `kalama` / QCS8550 | Adreno 740v2 | none |
| Retroid Pocket 6 | `kalama` / QCS8550 | Adreno 740v2 | none |

Our tree's `.text` is 0x3ec910 — the +7 256 bytes are exactly the P5 work. Drivers are readable on-device
via `run-as app.gamenative` (GameNative is debuggable); neither driver nor rutabaga exports
`vk_icdGetInstanceProcAddr`, so a direct-dlopen harness does not work — loading goes through
AdrenoTools.

---

# P6 state (mesh) — code-complete, awaiting the device

```
dc541e1394a  tu: bind the mesh program and emit the draw begin/end state
aa377cbfd13  tu: keep the mesh layout on the cached shader; lower shared IO for mesh
5475ebb4875  tu: accept a mesh pipeline and compile its lowered program
94e024611a5  tu: port tu_nir_prepare_mesh (compute system values for mesh)
6cc0c83df24  tu: mesh lowering after I/O, the view_mask lane, and the shared bound
f6564ea1131  tu: fill the mesh region chain
cd67d157ce6 ... 8992e1d37a1  the earlier P6 commits (tables, layout, AQE packet)
```

Everything is behind `TU_MESH`. With it unset, nothing is advertised and no new path runs. With it set:

- a mesh pipeline is accepted; the lowered stage is compiled as a `MESA_SHADER_COMPUTE` variant after
  cross-stage linking, at the vendor's 0xa0bca0 -> 0xa0c25c -> 0xa0cc90 order;
- the AQE layout (`tu_mesh_shader_layout`) is filled per pipeline, stored on `tu_shader`, serialized
  into the shader cache, and read back by `CmdDrawMeshTasks*` (cache hits included);
- draw begin emits `tu6_draw_common`, binds the mesh program as one `CP_SET_DRAW_STATE` descriptor in
  group 2 (`DIRTY|GMEM|SYSMEM`, 0x97c5f4/0x97c604), then the per-view state and the 0x7a packet;
  draw end clears `VPC_UNKNOWN_CNTL` and re-arms the vertex-buffer state (0x97d11c/0x97d1c4);
- the shader half is the full port: output tables, the four arms, the staging chain, the view_mask
  lane, shared-size growth, and the shared-variable explicit-IO lowering.

## P6 on the device (mesh smoke test, 2026-12-08)

### Why the vendor has this feature at all

The port plan left P6 gated on evidence (O1/O3: is PBZ's failure mesh-adjacent,
does PBZ ask for the extension) and that question was never answered. Reading
vkd3d-proton answers a different half of it, and it is not about rendering:

```
device.c:9147   tier = (meshShader && taskShader) ? TIER_1 : NOT_SUPPORTED
device.c:9676   max_feature_level = 12_2  requires  MeshShaderTier >= TIER_1
```

`D3D12_FEATURE_LEVEL_12_2` is *gated on* mesh tier 1, and tier 1 needs **both**
mesh and task. So a driver cannot honestly advertise 12.2 on vkd3d-proton
without implementing both — which is why the vendor's binary carries
`tu_nir_prepare_task`, `tu_nir_lower_task`, `lower_task_intrinsic` (4 748 B) and
`taskShader`, and not just the mesh half. It is an advertisement requirement,
not a rendering one.

That also explains the polarity of its switch: `tu_disable_mesh_shader` is a
driconf option described as "Disable mesh and task shaders for applications
requiring the ordinary graphics path" — enabled by default, with a per-app way
out. The point is that 12.2 is on unless a title prefers the old path.

What this does **not** establish is that any title renders with mesh shaders.
`VKD3D_FEATURE_LEVEL=12_2` alone already fakes the tier
(`device.c:10008`, inside the `fl_override` block), so a game that only *checks*
the feature level can be satisfied without a real implementation. Which of the
two the vendor needed is still open, and it is the difference between P6 being
compatibility theatre and P6 being load-bearing.

Practical consequence for our tree: without mesh tier, vkd3d reports 12.1 for us
and 12.2 for the vendor. A UE5 title that branches on feature level will see a
different device. That is a measurable difference between the two drivers and a
cheaper experiment than porting the task stage: run one title with
`VKD3D_FEATURE_LEVEL=12_2` and see whether its behaviour changes.

### Verification status

| piece | state | evidence |
|---|---|---|
| extension + feature advertisement | **verified** | `TU_MESH=1` adds `VK_EXT_mesh_shader` and `meshShader=1`; unset, neither appears (179 vs 178 extensions) |
| mesh pipeline creation | **verified** | `vkCreateGraphicsPipelines` returns `VK_SUCCESS` after the three null-dereference fixes |
| shader compilation + lowering | **verified** | mesh SPIR-V parses, lowers, compiles; pipeline has a cached mesh layout |
| draw path state (program, per-view, draw end) | **verified** | submit + `vkDeviceWaitIdle` succeed, `gpufaults` unchanged, with the packet suppressed |
| AQE dispatch packet | **fails on device, cause is kernel-side state** | CP reads VA 0 on the first dispatch with a non-zero grid. Ruled out with device runs: every payload field (dwords 4..6 are **not** dereferenced - `0x40000000` in them still faults at 0), the program state (faults with `CP_SET_DRAW_STATE` skipped), the program kind (compute and graphics variants fault identically), the staging and AQE BOs (real allocations, no address moves the fault), and the draw-context type (`TYPE_VK`, as the vendor sets it, changes nothing). The AQE itself **is** armed: the kernel loads `gen80000_aqe.fw` at boot and enables `HFI_FEATURE_AQE`, and the vendor `.so` has no AQE init function of its own - so this is a descriptor the AQE reads from state no driver writes |
| mesh rasterisation | **not reached** | depends on the packet |
| `TU_MESH` unset ⇒ no behaviour change | **verified** | control run clean, no fault, extension absent |

So P6 is verified as far as the driver's own code goes, and the dispatch is
where it stops. The remaining work is decode, not verification.

`gamenative/tests/mesh-smoke/` is the only way to exercise P6: no installed title
can reach a mesh pipeline, because vkd3d-proton requires *both* meshShader and
taskShader for `D3D12_MESH_SHADER_TIER_1` (`libs/vkd3d/device.c:9147`) and we
advertise only meshShader, with `VKD3D_SHADER_MODEL=6_0` on top.

First run found three null dereferences in the driver, all from a graphics
pipeline that has no vertex stage, fixed in `1cfc2809315`:

| site | fault |
|---|---|
| `tu6_emit_vpc()` | `last_shader = vs` (NULL) → `->stream_output`, @0x694 |
| `tu6_patch_control_points()` | `tcs->variant`, no tessellation, @0x28 |
| `tu6_const_size()` | `shaders[VERTEX]->const_state`, @0x178 |

After that the pipeline is created and the draw is submitted, and the GPU
reports:

```
kgsl: GPU PAGE FAULT: addr = 0 ... FAULTING BLOCK: CP (read translation fault)
gmu:  CP | Protected mode error | WRITE | addr=0x0ab1f
```

That signature was read as "the AQE packet's zero fields" and it is not — not
only, at least. Bisected by suppressing one emitted piece at a time behind
temporary environment gates (`TU_MESH_NO_*`), the fault has **two independent
sources**, and each one alone reproduces it:

| piece | alone | with the others |
|---|---|---|
| `tu6_draw_common` | clean | — |
| mesh program state (`CP_SET_DRAW_STATE`, group 2) | clean | — |
| per-view state | clean | — |
| AQE dispatch packet (opcode `0x7a`) | **faults** | faults |
| `tu_mesh_draw_end()` | **faulted** | fixed |

`tu_mesh_draw_end()` was the first: it called `tu_cs_emit_draw_state()`, which
emits only the group descriptor, without first emitting the
`CP_SET_DRAW_STATE` header that the function's other callers always pair with
it. The CP then read the descriptor's flag dword as a packet header — hence
`Protected mode error | WRITE | addr=0x0ab1f` and the page fault at 0. Fixed in
`4b87c5f801d`: one `tu_cs_emit_pkt7(cs, CP_SET_DRAW_STATE, 3)` line.

With that in place the draw path is clean end to end: pipeline, program state,
per-view state, draw end, submit and `vkDeviceWaitIdle` all succeed and no fault
is counted (`/sys/class/kgsl/kgsl-3d0/gpufaults` unchanged) as long as the AQE
packet is not emitted. What is left is exactly one fault source, the packet,
which is item 2 below. The draw currently renders nothing, which is expected:
the AQE is what would turn the dispatch into vertices.

Measured, on the Odin 3 (`TU_MESH=1`, `meshsmoke`):

```
pipeline created                             VK_SUCCESS
everything but the packet                    waitIdle 0, gpufaults unchanged, image stays clear
with the packet                              waitIdle VK_ERROR_DEVICE_LOST, gpufaults +1
control, TU_MESH unset                       extension absent, exit 3, gpufaults unchanged
```

### The flag word is not layout data (`1cdf11329e6`)

The decode said the packet's flag word (direct p13) is built by OR-ing
`layout[0x4d..0x54]` in. That is wrong. Those bytes are **six `driQueryOption`
results**, in order, and the code at 0x97ce54-0x97ce90 only *tests* them:

| layout byte | option | how it is read |
|---|---|---|
| `[0x4d]` | `tu_split_indexed_draws` | `driQueryOptionb`, bit 0 |
| `[0x4e]` | `tu_disable_mesh_shader` | `driQueryOptionb`, bit 0 |
| `[0x4f]` | `tu_emulate_second_queue` | `driQueryOptionb`, bit 0 |
| `[0x50]` | `tu_override_graphics_shader_version` | `driQueryOptioni`, bit 0 of the int |
| `[0x52]` | `tu_emulate_alpha_to_coverage` | `driQueryOptionb`, bit 0 |
| `[0x53]` | `tu_restrict_subgroup_size_64` | `driQueryOptionb`, bit 0 |

If any is set, `w11` = 1 (0x97ce94) and `region_size` becomes the constant
`0x1000` (0x97cf38); if all are clear the code jumps to 0x97d078, `w11` becomes
`layout[0x54] | w19`, and `region_size` is `total >> 1` (0x97cf18). With a
default configuration every one of those bytes is zero, so **`flags` = 0 is
correct** and the port was not wrong there.

### The two size budgets were zero (`1cdf11329e6`)

`tu_mesh_output_usage_from_nir()` walked `nir_foreach_variable_in_shader()`,
but it runs after `nir_lower_io()`, which has already replaced the mesh output
variables with the 883/885 store intrinsics. It therefore saw **zero**
variables, and every table entry stayed empty:

```
vars seen                          0
nir->info.outputs_written          0x108000001   (POS, PRIMITIVE_INDICES, CLIP_DIST0)
nir->info.per_primitive_outputs    0x8000000     (PRIMITIVE_INDICES)
```

so `per_vertex_stride` was 0, and both staging budgets (which multiply it) came
out zero:

```
before   pv_stride 0    metadata_size 0        primitive_size 0
after    pv_stride 32   metadata_size 0xc0000  primitive_size 0
```

Fixed by seeding the usage from the two `nir->info` masks (one bit per
varying location) and letting the variable walk refine the component counts when
it does see a variable. PRIMITIVE_INDICES stays excluded, as in the vendor scan
at 0x9acf8c.

### What the next decode has to settle

The budgets now say 768 KiB of staging, while the layout's own region chain says
`region_end = 0` and `staging_limit = 0x100` — because `tu_mesh_layout_fill()`
derives `region_end` from `nir->info.shared_size`, which is 0 for this shader.
Two candidate readings, both cheap to test once decoded:

- `region_end` is not `shared_size` but the total staged output size (the vendor
  reads `shader->[0x16c]` at 0x9ad5e8 and that field is only INFERRED here);
- the `<< 13` in the budget formula is a unit conversion, so 0xc0000 is not
  768 KiB of BO but 768 KiB of something else.

Until one of those is settled the packet still faults, and `sink_addr` cannot be
pinned either: it is `heap_top - primitive_size` in the vendor, and with
`primitive_size` non-zero the value depends on which of those readings is right.

**Retired 2026-12-08:** binding the mesh program where the AQE might look for it —
the mesh stage's draw state emitted a second time as `TU_DRAW_STATE_VS` alongside
group 2 — leaves the fault byte-identical (`fault @ 0`, one fault per dispatch). So
the launch is not reading a program out of either draw-state group, and
`P6-DRAW-BEGIN.md` §9.4's `SP_VS_*`-vs-`SP_CS_*` question is moot for the fault. It
still matters for rasterisation, if the dispatch ever runs. Do not re-run this probe.

### The packet executes; what is missing is outside it

Bisecting the payload by dword (empty tail, then one field group at a time,
then cumulative) gives a cleaner answer than any single-field guess:

| packet | grid | tail | result |
|---|---|---|---|
| selector only | 0,0,0 | empty | clean |
| any | **1,1,1** | empty | **fault at address 0** |
| any | 1,1,1 | any cumulative subset of the tail | **fault at address 0** |
| full | 1,1,1 | full | **fault at address 0** |

So the packet *is* executed as soon as the grid counts are non-zero — the CP
starts workgroups — and it dereferences address 0 no matter which of the
packet's own fields we populate. Adding `sink_addr` candidates, `flags = 1` with
`region_size = 0x1000`, or the vendor's own region arithmetic changes nothing.

That rules the packet payload out as the whole story. What the dispatch lacks is
**command-stream state the vendor emits elsewhere**: the prebuilt mesh program
state at `pipeline+0x2b0` (open item 4 of `P6-DRAW-BEGIN.md`), which this tree
replaces with a compute-compiled variant, plus whatever the vendor's AQE needs
that a compute launch does not. With grid zero the CP never starts a workgroup
and the missing state is never touched, which is why that case is clean.

`TU_MESH=1` therefore reaches the GPU and faults; it does not render. Nothing
below changes that, and no further device run can, until that program state is
decoded.

### The packet's fields, bracketed

`sink_addr` is the only one of the three that can be given a candidate value
from inside this tree, so it was tried at three offsets and each still faults
(`gpufaults` +1, `vkDeviceWaitIdle` → `VK_ERROR_DEVICE_LOST`):

| `sink_addr` | result |
|---|---|
| 0 (as shipped) | faults |
| `bo + primitive_region_base` | faults |
| `bo + staging_limit` | faults |
| `bo + TU_MESH_AQE_BO_SIZE` | faults |

Repeated after the budget fix, so the budgets were not the reason: `sink_addr`
at 0, `bo`, `bo + primitive_region_base` and `bo + staging_limit` all still
fault (`gpufaults` +1 each). So `sink_addr` is not the only load-bearing field,
and no further device run can say anything until the packet is decoded properly.
The candidates were removed and the code carries the result as a comment, so
nobody repeats them.

One thing the zero budgets did hide: with `metadata_size` = 0, `sink - w9` was
0 and harmless; with the budgets filled it becomes `0 - 0xc0000` = `0xfff40000`,
a wrapped address emitted twice in the packet. That is a second reason the two
fields cannot be read independently.

Two decodes are outstanding, in this order:

1. **`flags`** (`0x97ce54`-`0x97ce90`). The vendor ORs five layout bytes
   (`layout[0x4d]`, `[0x4e]`, `[0x4f]`, `[0x50]`, `[0x52]`, `[0x53]`) into it
   and branches on each bit; the branch taken changes `region_size`
   (`0x97cf18`: `flags ? 0x1000 : total >> 1`) and the size clamp. Reading the
   five bytes' writers in the layout fill is the way in, and the layout is
   partially decoded already (`tu_mesh_layout_fill_regions`).
2. **`sink_addr`'s heap.** `cmd[0x1798] → +0x1a80 → +0x1c10` is a device-global
   heap in the vendor; identifying what that heap holds is what makes the
   address derivable instead of bracketed.

Both are reverse-engineering tasks on `Turnip-Rutabaga-v3`, not driver changes,
and neither can be shortcut by another smoke run.

## PBZ: the precache death now has a frame

Recorded because it changes what the next session should do. On the rebased build
(`36c6fee3dc2`, installed unstripped) PBZ reached **77 %** of the shader precache and died here:

```
04c8:err:vulkan:vkCreateComputePipelines Exception 0xc0000005 in Unix call.
F/libc: FORTIFY: pthread_mutex_lock called on a destroyed mutex
```

No tombstone (wine's SEH handler caught the SIGSEGV), no `DEVICE_LOST`, `gpufaults` unchanged, no
`scudo` line. Full record in `LOG.md`.

Three consequences:

- **`Adreno-Tools-Drivers/docs/70`'s open item S7 is answered for this build** — the faulting call is
  `vkCreateComputePipelines`, and it is an access violation rather than a failed `mmap`.
- **77 % is not evidence of progress.** The same docs record earlier builds dying at "7X % of the
  precache". Same band; the difference is the failure mode, not the position.
- **Cause vs symptom is open.** A BO/map exhaustion inside pipeline creation would make `tu_bo_init`
  fail and a NULL dereference would look exactly like this. The next run should carry
  `simpleperf record -g` rather than another map sampler, because the answer is a frame, not a count.

### Superseded 2026-12-08: the map ceiling is not the cause, and 12.2 does not move the wall

PBZ was re-run on the P8 build (`a3652ebaf3`, stripped `19cc8336daa1…`) with the advertisement
actually live — `TU_MESH=1 TU_TASK=1 VKD3D_SHADER_MODEL=6_6` confirmed in both `PBZ.exe`
`/proc/<pid>/environ`, and **`dxwrapperConfig` `vkd3dLevel=12_2,vkd3dFeatureLevel=12_2`**, which is
a knob separate from the env and was still `12_1` in the 77 % run.

- It reached **82 %**, the furthest any build has got, then died at the same
  `vkCreateComputePipelines Exception 0xc0000005 in Unix call.`
- **It died at 54 918 mappings**, with `vm.max_map_count = 65 530`. The resource-exhaustion reading
  above is dead: pipeline creation was not out of maps when it faulted.

  > **Correction, same day.** That process was **not** faulted by the driver: `files/exit_info/exits.json`
  > records `LOW_MEMORY` (reasonCode 3, `hard=true`) at **03:29:49**, two seconds before the renderer
  > vanished. Only the 03:06 run carried a real `err:vulkan … 0xc0000005` with no `LOW_MEMORY` at that
  > time. Every run that "died at N %" after it — including the R2 control below — was an lmkd kill.
  > The mapping count is still real; the inference drawn from it at the time was wrong.
- **The R2 baseline (`55823cb5a4`, pre-P6) also fails in the same early window** (44 791 maps), so
  the wall predates P6/P7/P8. Its exact signature was lost to a container teardown; looseness noted
  in `LOG.md`.
- Every run now reaches the wall in ~3 min instead of ~30 because vkd3d's pipeline cache is warm and
  Fossilize replays recorded pipelines at device creation — the fault is in the **replay** of a
  cached pipeline, not in compiling it. That is a new and useful frame: the crash needs a warm cache
  to reproduce quickly.
- `WINEDEBUG=+seh` is a dead end for the address: it floods the ring buffer, and wine's stderr into
  logcat is block buffered, so the fatal record is lost with the process.

Next step is a deterministic `TU_CRASHLOG` print pair around `tu_CreateComputePipelines`
(entry / per stage / after cache) rather than a ptrace-based sampler.

## CPU and power differential vs the reference driver

Users report that GameHub's rutabaga driver runs games at lower power. There is **no measurement**
behind that yet, and the number it is usually read from is unreliable: `PWR` in the overlay is the
battery rail, which on this device reports `75.7 W` while `status=Full` and the pack is charging
(`current_now` negative), and `0.4–1.2 W` when idle. It describes the charger, not the GPU.

The honest metric is **milliwatts per frame**, not watts: a driver that renders fewer frames draws
less power for free, and that is not a win. Any comparison needs the same scene, the same fps cap and
the device discharging.

### What the reference driver actually does differently (proven, from its `.so`)

Only the suballocator layout. From `tu_CreateDevice` (`0x98b404`):

| allocator | vendor | ours |
|---|---|---|
| `pipeline_suballoc` | 256 KiB (`mov w2, #0x40000` @ `0x98be54`) | 128 KiB |
| `shader_suballoc` | 128 KiB, separate (`0x98beac`, name `0x95037`) | absent — shaders share `pipeline_suballoc` |

Everything else in this area is identical or favours us; see the corrections below. P7 in `PLAN.md`
adopts these two parameters. That is the whole of the transferable change.

### Three claims made about this that were wrong

Recorded so they are not repeated:

1. **"Event and vis_stream chunks are 16× smaller."** False. The vendor uses `getpagesize()` for
   both (`0x98bef8`/`0x98bf38`), and so do we. No difference.
2. **"The vendor has a 16-slot free list for suballocated BOs."** False. The vendor's
   `tu_suballoc_bo_free` (`0xa17fd0`, 56 B) is a single `cached_bo` slot at `+0x20`, and
   `tu_bo_suballocator_init` (`0xa17e04`) only ever clears `bo` and `cached_bo` — there is no free
   list and no in-place "reuse active BO" path. The 16-slot free list is **ours**, from
   `b3e727e4fea`, on what is now `archive/gamenative-26.3`.
3. **"The vendor defers VA frees and we don't."** False on both halves. The twelve symbols matching
   `deferred` in the vendor are all `vk_common_DeferredOperation*` plus
   `vk_android_init_deferred_image` — `VK_KHR_deferred_host_operations`, unrelated to BO frees. We
   carry deferred VA free as `a1e9f888421 tu/kgsl: Fix BDA capture/replay failures due to deferred VA
   frees`.

### One correction to the frame-cost analysis

An earlier reading took `x11 cmd 10: vkCmdBlitImage … blit=1280x720` in the Hades II log as a
per-frame WSI copy by the driver, and counted ~3.7 MB/frame of extra bandwidth against us. That is
wrong: the blit is **gamescope's SGSR upscaling**, enabled for that title by the user. It is not
driver overhead and it is not present with upscaling off. Remove it from any per-frame cost model.

### What is left

The allocator layout (P7), plus unattributed drift across the ~3 843 upstream commits between the
vendor's base and ours. The obvious candidates in that window were checked and each either matches
the vendor or favours us (bindless base addresses: identical function at `0x980dd4`). Settling the
rest needs a profile — `simpleperf` on both drivers, same scene, time in `ioctl` versus time in
turnip's own frames. If `ioctl` dominates, it is P7; if not, the profile names the function.

## What the device is expected to settle

1. **The const file bases c8/c10/c12.** B2 proves no instruction in the vendor `.so` writes them; the
   presumption is that the CP/AQE seeds them from the 0x7a packet. If it does not, the mesh shader
   reads a garbage T8/T10/T12 base and the first draw faults. One capture (or the absence of a
   `CP_LOAD_STATE6_*` with a 0x02073xxx payload) decides it; if absent, the port must publish them
   itself from `bo->iova + per-view base + layout offset`.
2. **The packet's three zero fields.** flags (layout[0x4d..0x54] bit packing), region_size
   (flags ? 0x1000 : total>>1) and sink_addr are undecoded and emitted as zero. Payload ordering past
   dword 7 is INFERRED (B3).
3. **The program state.** The vendor's prebuilt state at pipeline+0x2b0 is not decoded (open item 4
   of P6-DRAW-BEGIN.md); this tree emits its own compute-compiled mesh state instead. If the AQE needs
   the prebuilt VS-shaped state, the symptom is a dispatch that runs nothing.
4. **The two `store_shared` forms** (4-byte scalar at 4*idx+layout[0x28]; 48/64-bit vector at
   idx*stride+layout[0x4]) have never been through nir_validate or ir3.
5. **Multiview.** `keys[].multiview_mask` is only set for VS..GEOMETRY, so a mesh stage has
   `view_mask == 0`; the LAYER staging region is sized non-multiview and the PRIMITIVE_INDICES view
   lane is not taken. Untouched; a multiview mesh title would exercise it.

## Device build

```
/data/workspace/Hacking/drivers/GN-Turnip_v27.0.0-R5.zip
  libvulkan_freedreno.so  sha256 ac789dad40e787e3ab90e9d3a05fa2ac09d9920995df4a4ca379a5207094e5fe
                          md5    8a248d4d87334e595ae40f9522dc6795
                          10 141 784 B, .text 0x404680, .rodata 0x3003ec
  mesa d3a66ca524, on upstream main 5719eb72fdf
  meta.json  name GN-Turnip_v27.0.0-R5, packageVersion R5, Vulkan 1.4.370, minApi 28
```

Built by `DRIVER_NAME=GN-Turnip_v27.0.0-R5 gamenative/build-v27-android.sh`; this is exactly what that
command emits, not a hand-assembled zip. Two flat entries, with `meta.json` at the top level, which is
where `AdrenotoolsManager.installDriver()` looks for it.

**R5 is the first build on a rebased branch.** It sits on `origin/main` `5719eb72fdf` rather than
`71b1ea63617`; the 36-commit replay was conflict-free and every commit was patch-id compared, with the
one differing commit diffed by hand and shown textually identical. The rebuild reproduced the same
`.so` sha256 from a clean configure.

**What it contains, stated so nobody has to infer it.** The 4 MiB suballocator chunk growth that makes
PBZ's precache complete; `VK_KHR_fragment_shader_barycentric` including **PerVertexKHR** (verified on
device, `PERVERTEX-OK`) and per-sample interpolation (`BARY-SAMPLE-OK`), behind `TU_BARYCENTRIC`;
`VK_KHR_cooperative_matrix` at **N=16, 32 and 64** (`COOPMAT-OK` on all six shape/variant combinations)
behind `TU_COOPMAT`; `VK_EXT_astc_decode_mode` on a8xx, advertised by default; native timelines behind
`TU_NATIVE_TIMELINE`; the P2 image-to-buffer entrypoint defined rather than missing. **Mesh does not
work**: `TU_MESH=1` advertises `VK_EXT_mesh_shader` and a mesh pipeline is created successfully, but
every dispatch faults the CP at address 0, which is one fault per dispatch and is expected. `TU_TASK`
accepts a task stage that launches nothing and refuses one that does. Neither gate is set by default, so
a stock container behaves as the previous release did. The vendor driver does not advertise mesh on this
A8XX at all, so this is beyond parity rather than behind it.

The one open harness failure is `BARY-CENTROID-MISMATCH`, 17 of 1354 pixels at up to 0.009. It is a
classification artefact: `full` is decided by covered-sample count rather than geometry, so a pixel whose
centre lies within a fraction of a pixel of the triangle edge can be classed full while the hardware
centroid legitimately lands elsewhere in the pixel. Per-sample passes at 4.7e-05 on the same reference,
which it could not do if the interpolation were wrong.

The build dir relinks on every ninja invocation (the `git_sha1.h` custom target is always dirty), and
two different link outputs of one commit differ in 150 bytes of `.dynstr` even though `.text` and
`.rodata` match; the shipped `.so`'s sha256 is therefore the authoritative identity.

## P1 timelines: the first device run's failure (fixed in `fc2efd5abfc`)

The first Hades II launch never reached the game: gamescope aborted in
`vulkan_init` -> `vulkan_create_texture_from_bits` on
`vk.WaitSemaphores(..., ~0ull) == VK_ERROR_UNKNOWN`. That was the P1 timeline
port (`6c793fdf5b8`), not P6:

- our `vk_kgsl_timeline_wait()` wrote `tv_sec = 1<<30` for an infinite wait and
  mapped every errno except ETIMEDOUT to a fatal device error;
- this kernel wants `tv_sec = INT64_MAX` for "forever" and reports an
  unsatisfied wait as **EBUSY**.

Measured on the Odin 3, probe `vkprobe8`, same .so before/after:

| case | before | after |
|---|---|---|
| infinite wait, signal 500 ms later | `-13` in 0 ms | `0` after 501 ms |
| non-blocking poll, unsignalled | `-13` | `VK_TIMEOUT` (2) |
| finite 200 ms, unsignalled | `VK_TIMEOUT` | `VK_TIMEOUT` |

The non-blocking case matters beyond gamescope: vkd3d-proton polls timelines,
so every title would have seen `VK_ERROR_UNKNOWN` from a poll.

## P1 timelines: the second device run, and why the path is now opt-in (`d912511d5de`)

Nidhogg ran clean with `TU_NO_NATIVE_TIMELINE=1` and faulted with native
timelines on, every launch. Dave the Diver then did the same on the same build.
Two different games, one mechanism:

| title | kernel report |
|---|---|
| Nidhogg | 60 page faults at `0x4C10000-0x4C10280`, "premature free ... was already freed by pid N", device lost |
| Dave the Diver | `CP BV opcode error \| opcode=0x70970001`, `BR/BV ib1 0000000004C18000`, "Fault id:2 and GX is ON", then the game hangs on a black screen with `gn-vkshim wsi stall: no guest call ... last=acquire` and the GPU at 0% |

Both addresses are the BV `ib1` of an earlier submission, so in both cases
something the CP was still going to fetch had already been retired.

Two attempts at fixing the ordering did not survive the device:

1. `069613d245b` submitted the signal aux command with
   `KGSL_GPU_AUX_COMMAND_SYNC` plus a `KGSL_CMD_SYNCPOINT_TYPE_TIMESTAMP` on
   the command submit's timestamp (this kernel returns `EINVAL` for `SYNC`
   without a syncpoint — measured), and stopped publishing the aux timestamp as
   the queue fence. Nidhogg still faulted ("premature free", same address);
   Dave the Diver faulted too, as `CP BV opcode error` instead.
2. Re-reading the uapi is what undercuts the premise: an aux command is
   documented as *"not performed on hardware ... processed in order in the
   queue ... retired in the dispatcher"*, so queue ordering was never the
   missing piece. What is left is that the dispatcher reaches the aux command
   before the ringbuffer has drained the commands it covers, so the timeline is
   signalled early and the app legitimately frees what the CP is still reading.
   The timestamp syncpoint was supposed to hold it back and does not.

Decision: the native path is opt-in. `device->sync_types[1]` selects
`vk_kgsl_timeline_type` only when `TU_NATIVE_TIMELINE` is set, so a default
build uses the `vk_sync_timeline` wrapper over the binary syncobj exactly as
every build before `6c793fdf5b8` did. The wait-side fix (`fc2efd5abfc`) stays:
it is correct for that wrapper too, and it is what makes a poll return
`VK_TIMEOUT` instead of `VK_ERROR_UNKNOWN`.

The win is still real (no `sync_file` import per wait, no fence fd per signal)
and the code is kept for the next attempt; what it needs next is evidence about
when the dispatcher retires a `KGSL_GPU_AUX_COMMAND_TIMELINE`, which only a
kernel-side trace or a vendor `.so` trace of the same submit can give.

## Process note

P6 rounds 6-11 were reviewed at build-and-verify level rather than line-by-line; the decode passes
repeatedly refuted each other. Read `P6-MESH-DECODE.md` and `P6-DRAW-BEGIN.md` before trusting any
field name. Nothing here has run on hardware.
