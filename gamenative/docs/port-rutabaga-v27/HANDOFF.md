> pin `Turnip-Rutabaga-v3 @ 781061c5` · status: living · verified 2026-12-06 · supersedes: —

# Handoff — where the P5 work stops and what to do next

## State

```
mesa    /data/workspace/Projects/mesa      branch rutabaga-27.0.0   HEAD 49c3bb391e3
docs    /data/workspace/Hacking/drivers/Adreno-Tools-Drivers        HEAD a0a9c3f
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
/data/workspace/Hacking/drivers/GN-Turnip_v27.0.0-P6.zip
  libvulkan_freedreno.so  sha256 ecb5c528083a301af68aa291b4a008fb57efb48f43dec094177226d783986669
  zip                      sha256 a66c65b61dc1bd44ac759537ced5c116d4d73a57e9d894c20e1d0af39d85bb29
  mesa d912511d5de, .text 0x3facb0, 8 575 408 B stripped, one dynsym (HMI) like R3
```

The build dir relinks on every ninja invocation (the `git_sha1.h` custom target is always dirty), so the shipped .so's sha is the authoritative one; rebuilding changes only that header and the build id. Import it as a driver and set `TU_MESH=1` in the container environment (the extension and every mesh
path are gated on it; unset, this build behaves like the previous one). A first launch exercises the
compile path even before any mesh title: `TU_MESH=1` advertises `VK_EXT_mesh_shader`, and a mesh
pipeline's creation returns success instead of `VK_ERROR_FEATURE_NOT_PRESENT`.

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
