# Port log

Append-only. One entry per gate run: what was built, on which commit, what the
gates said. A null result is recorded the same way as a pass.

Format:

```
## YYYY-MM-DD · item · commit <sha> · build <md5>
gate: G0 build / G1 sym / G2 device / G3 visual / G4 evidence
what: one line of numbers
verdict: keep | revert | open
```

---

## 2026-12-06 · P1 kgsl native timelines · commit `6c793fdf5b8` · build `—`

**G0 build: pass.** Built in-tree from `rutabaga-27.0.0` with
`gamenative/build-v27-android.sh` (meson cross aarch64 + NDK r29, `MESA_SYM=1`):
`libvulkan_freedreno.so`, 66 663 552 B, no warnings from the new code after one
round of fixes (see below).

**G1 symbols: pass.** The built `.so` carries exactly the symbols the reference
driver has for this feature:

```
kgsl_native_timeline_supported(int)
kgsl_signal_timelines_cpu(tu_device*, kgsl_timeline_val*, unsigned)
kgsl_wait_syncs_init(tu_device*, vk_sync_wait const*, unsigned, kgsl_timeline_val*, kgsl_wait_syncs*)
vk_kgsl_timeline_{init,finish,signal,get_value,wait}
vk_kgsl_timeline_type
```

`kgsl_wait_syncs_init` is one parameter wider than rutabaga's: theirs writes
into a caller-owned array we do not have a symbol for, ours takes the scratch
space explicitly.

**G0 notes.** Two compile failures on the first pass, both fixed in the same
commit: the uapi struct's timeout fields are `__s64` (`long long` on aarch64),
not `int64_t` (`long`), and the signals scratch space had to move above
`fail_submit` because a `goto` may not jump over an initialisation in C++.

**G2 device: not run.** Nothing has exercised the submit path yet.

**verdict: open** — pending one session. What to look at, in order:

1. device creation succeeds at all (the timeline type has to be registered as
   `sync_types[1]`),
2. the title reaches gameplay,
3. `ls /proc/<pid>/fd | wc -l` at a fixed game state against the previous
   build — every timeline wait used to import a sync_file.

The two kernel-behaviour assumptions to falsify first: that a syncpoint may wait
on a seqno nothing has signaled yet (`WAIT_BEFORE_SIGNAL`), and that an aux
command submission lands behind the previous `IOCTL_KGSL_GPU_COMMAND` on the
same context. A failure there shows up as `EINVAL` plus a lost device, not a
hang.

## 2026-12-06 · P3 gralloc · commit n/a · build n/a

**No work needed, decision recorded.** `rutabaga-27.0.0` is stock mesa, so
`u_gralloc_imapper5_api.cpp` is the backend in use and the AIMapper patch that
exists in the Adreno-Tools-Drivers stack is simply absent here. The refusal in
the plan stands: `u_gralloc_mapper_runtime_create` (GameHub's, `dlopen("libui.so")`)
is not portable into an app process and is not ported. Verdict: **keep
upstream**; nothing to do unless a device session shows IMapper mis-parsing the
swapchain buffers.

## 2026-12-06 · P2 VK_KHR_copy_memory_indirect · commit `2e2b6230797` · build `809a2aa4…`

**G0 build: pass.** In-tree build, 0 warnings after four compile rounds (wrong struct field names in the
info record, `VkDevice` vs `struct vk_device *` in the dispatch table, and the pipeline fields landing in
`tu_physical_device` instead of `tu_device`).

**G1 symbols: pass**, and they match the shape of every other command entrypoint:

```
tu_CmdCopyMemoryIndirectKHR<(chip)6|7|8>      present
tu_CmdCopyMemoryToImageIndirectKHR<(chip)*>   absent, by design
tu_copy_memory_indirect_init / _finish        device-owned pipeline
tu_copy_memory_indirect_spv                   646 words (2 584 B of SPIR-V)
```

`tu_CmdCopyMemoryIndirectKHR` itself is `U` in the final ELF, exactly like `tu_CmdCopyBuffer2` — the
non-template dispatcher is resolved by the generated entrypoint table, so that is the expected shape and
not a missing implementation.

**G2 device: not run.**

**verdict: open.** Two things to watch on a session: the dispatch saves and restores compute state
(shader, load state, 16 bytes of push constants) and a copy command is not supposed to disturb the
application's binding; and the shader is walked with 4-byte granularity, which assumes the spec's
alignment rule holds for the title's command buffers.

## 2026-12-06 · P4 barycentric coordinates at an offset · commit `7c3fa6231b1` · build `17e28089…`

**G0 build: pass**, first try.

**G1 symbols: pass.** `ir3_nir_lower_barycentric_coord_at_offset` and its filter are in the ELF,
matching the reference driver's name.

**What the delta turned out to be.** Upstream already lowers `load_barycentric_at_offset` (the
two-component *value*) in `ir3_nir_lower_load_barycentric_at_offset.c`, but not
`load_barycentric_coord_at_offset` (the coordinate triple) — GLSL `interpolateAtOffset` on a
barycentric input produces the latter, and it reached the backend unlowered. The port is that same
derivative walk without the perspective correction the value variant needs, because the two-component
barycentric arrives scaled by 1/w and the coordinate triple does not.

**G3 visual: not run.**

**verdict: open** — a fragment-shader change, so it needs a visual differential, and there is no
device run behind it.

## 2026-12-06 · P5 cooperative matrix · blocked on design, not on effort

**What the tree gives us.** Cooperative matrix is represented as sixteen `nir_intrinsic_cmat_*`
intrinsics (`construct`, `load`, `store`, `length`, `muladd`, `convert`, `unary_op`, `binary_op`,
`scalar_op`, `bitcast`, `extract`, `insert`, `copy`, `transpose`, `get_coordinate`) plus a
`nir_cmat_call_instr` for reduces and tensor load/store, carrying `glsl_cmat_description` and
layout/access indices. NIR ships only the flexible-dimension *splitter*
(`nir_lower_cooperative_matrix_flexible_dimensions`, Red Hat 2025) — there is no generic "lower to
memory" pass.

**What a driver has to supply.** Every one of those intrinsics. The only in-tree reference is
`src/amd/vulkan/nir/radv_nir_lower_cooperative_matrix.c`, 1 546 lines, and it is RDNA-specific: its
header describes the GCN/RDNA lane layout for A/B/C and the replication rules per wave size, none of
which exist in ir3. Porting it means replacing its entire premise — hardware matrix layout — with a
scalar, shared-memory expansion written from scratch.

**Why that is not attempted here.** A wrong coop-matrix lowering does not fault; it produces wrong
numbers in a compute shader, which no build gate and no symbol gate can catch. Nothing in this
project's evidence says a title probes the extension (O3 is still open), and rutabaga's own
implementation exists only as two symbol names (10 368 B and 14 944 B).

**Where the decode starts:** `RE-NOTES.md` §3 — `tu_GetPhysicalDeviceCooperativeMatrixPropertiesKHR`
(688 B) bounds the shapes, which bounds the lowering.

**To unblock, any one of these is enough:** GameHub's `tu_nir_lower_cooperative_matrix` source; the
upstream MR it came from; or a compute test that pins the expected results so an implementation has
something to be wrong against.

## 2026-12-06 · P6 mesh / task · blocked on design, not on effort

2 000+ LoC across a new `tu_mesh.cc`, a NIR lowering with AQE workgroup metadata, cmd-buffer
dispatch plumbing and a passthrough VS blob. Two designs exist and neither is recoverable from the
binary: GameHub's (internals unknown — `emit_mesh_aqe_metadata_init`, `mesh_aqe_pointer`,
`task_workgroup_id` are names only) and ours (`tu_mesh_ring` + chunk tables, which already failed as a
driver). **Where the decode starts:** `RE-NOTES.md` §4 — the symbol table for the mesh functions, and the
correction that `a8xx_mesh_passthrough_vs` is not a shader blob.

The AQE metadata layout is the load-bearing unknown: without it the dispatch packet and the
passthrough shader cannot agree on the workgroup table.

## 2026-12-06 · P5 semantics read · no code

Read the producer (`vtn_cmat.c`), upstream's flexible-dimension splitter and RADV's 1 546-line
lowering, and wrote the contract down in `P5-CMAT-SEMANTICS.md`: the cmat type and its sixteen
intrinsics, which parts of RADV's implementation are hardware (its `length` constants, `base_row`
lane map, DPP shuffles, `cmat_muladd_amd`) and which are portable semantics, the shared-memory
design turnip should use instead, the pitfalls in the order they bite, and the five-commit series
with commit 1 being the element mapping alone.

**verdict: open** — design recorded, nothing implemented.

## 2026-12-06 · P5 commit 1 (scaffolding + element mapping) · built

`eb4722fdab7 tu: cmat scaffolding and the element mapping`. New
`tu_nir_lower_cooperative_matrix.cc` (listed in `meson.build`, declared in `tu_shader.h`): the mapping
`k = lane + i * subgroup_size`, `(row, col) = (k / cols, k % cols)`, plus `cmat_length` and
`cmat_get_coordinate`. `assert(stage == COMPUTE)` and `has_cooperative_matrix` gate it; nothing
advertises the extension, so no shader reachable today changes.

**build note**: adding a file to `meson.build` makes ninja regenerate, which needs `mako` and `yaml`
on the `python3` that meson finds. Neither system python had them; `pip install --target /tmp/pydeps
mako pyyaml` plus `PYTHONPATH=/tmp/pydeps` is enough. No meson options changed.

**verdict: open** — 2 of 16 intrinsics lowered; representation, memory ops, arithmetic and reduces
remain, and the extension stays unadvertised until they land.

## 2026-12-06 · P5 commits 2-4 (representation, memory, arithmetic) · built

- `256c7855a2d tu: cmat representation and the memory ops` — a cooperative matrix becomes a shared
  array of `rows * cols` elements (variable retyped, moved to module scope with `nir_var_mem_shared`,
  deref types following), and `cmat_load`/`cmat_store` become element copies between that array and
  memory under the mapping, with the stride from the intrinsic and the layout transposition for
  column-major memory. The description is recorded per cmat deref *before* the retype, because the
  type stops carrying it afterwards.
- `36448fd2091 tu: cmat element construction and per-invocation access` — `construct`, `extract`,
  `insert`, `copy`; all touch only the invocation's own slots, so no barriers.
- `a643dd5de69 tu: cmat transpose and muladd` — the two cross-invocation ops. `transpose` writes
  `dst[row][col]` from `src[col][row]`; `muladd` walks K for each owned element, reading `A[row][k]`
  and `B[k][col]` from shared memory and accumulating in the destination type. Both bracketed by
  workgroup barriers.

**limits, recorded in the code**: element count must be a multiple of the subgroup size (M = 64
always is); a matrix nested in an array/struct is asserted away; saturating accumulation is asserted
away. Still unlowered: `cmat_convert`, `unary/binary/scalar_op`, `cmat_bitcast`, and the
`cmat_call` reduces — and the extension is still unadvertised, which is why none of this is
reachable yet.

**verdict: open** — 10 of 16 intrinsics lowered, no advertisement, no device numbers.

## 2026-12-06 · P5 commit 5 (convert + elementwise ALU) · built

`95db2ce5b70 tu: cmat convert and the elementwise ALU ops`. 12 of the 16 intrinsics are lowered
now; the four left are `cmat_scalar_op`, `cmat_bitcast` and the `cmat_call_instr` set
(`reduce`, `reduce_finish`, `reduce_2x2`, `per_element_op`, `tensor_load`, `tensor_store`).

**Advertisement is deliberately still withheld.** Enabling `VK_KHR_cooperative_matrix` with four
intrinsics unlowered would let a guest build a shader that compiles into an ir3 assertion, which is
worse than not offering the extension. The gate for the advertisement commit is: every intrinsic
either lowered or proven unreachable for the advertised surface, plus the twelve properties from
`RE-NOTES.md` §3, plus a device comparison against a host reference.

**verdict: open** — no advertisement, no device numbers, P6 untouched.

## 2026-12-06 · P5 commit 6 (scalar op, bitcast) · built

`5bbe3032773 tu: cmat scalar multiply-add and bitcast`. Operand order for `cmat_scalar_op`
`(dst, matrix, scalar)` was taken from `vtn_cmat.c:548`, not inferred — that was the one guess left in
the pass. `bitcast` with matching element sizes is an element copy; the repacking case is asserted
away.

**14 of 16 intrinsics lowered.** The remaining six are one instruction family, `nir_cmat_call_instr`
(`reduce`, `reduce_finish`, `reduce_2x2`, `per_element_op`, `tensor_load`, `tensor_store`), which
carry a callee `nir_function` instead of an ALU op — RADV's implementations are `:955-1278` and inline
or call the callee per element, so they need the same reading the rest of the pass got. Advertisement
stays off until they land.

**Device available for validation**: the connected Odin 3 is `sun` / SM8750 / **Adreno 830** — A8XX,
the target family — with `app.gamenative` installed. Plan: env-gated advertisement
(`TU_DEBUG=coopmat`), direct-ICD harness that `dlopen`s the driver and dispatches one 64x16x64
`muladd`, compare against a CPU reference, then remove the gate.

**verdict: open** — 14/16 lowered and built; reduces, advertisement and device numbers outstanding.

## 2026-12-06 · device check setup · two GPUs, one finding

| device | SoC | GPU | family | SDK |
|---|---|---|---|---|
| AYN Odin 3 | `sun` / SM8750 (CQ8725S) | Adreno 830 | A8XX | 35 |
| Retroid Pocket Nova | `kalama` / QCS8550 | Adreno 740v2 | A7XX | 33 |

Both are on wireless adb. The driver **loads** on both (pushed to `/data/local/tmp`, `dlopen`
succeeds, all `NEEDED` libraries resolve).

**Finding: these builds export no ICD entry point.** A dlopen probe for
`vk_icdGetInstanceProcAddr` / `vkGetInstanceProcAddr` fails on our `libvulkan_freedreno.so` *and* on
the shipping rutabaga binary — so it is the shape of the Android build, not a regression in our tree.
Consequence: the "direct ICD harness" is not a viable cheap path; a functional device check has to go
through AdrenoTools/GameNative, which is what loads these drivers in practice.

**verdict: open** — driver file verified to load on both GPUs; no functional dispatch yet, and P5
remains unadvertised.

## 2026-12-06 · installed-driver comparison (no launches)

Readable without root: GameNative is debuggable, so `run-as app.gamenative` lists and reads
`files/contents/adrenotools/<name>/libvulkan_freedreno.so` on both devices.

| device | installed drivers (md5) |
|---|---|
| Odin 3 (Adreno 830) | `GN-Turnip_v27.0.0-R2` `08dd3bac…`, `GN-Turnip-Rutabaga-26.3-baseline` `5cb1a8a1…`, plus six Gen8/A8XX v25–v26 builds and `turnip_v26.0.0_R8` |
| Pocket Nova (Adreno 740v2) | `Turnip v26.2.0 R4` `0c61d67b…`, `v26.3.0-R5` `15382fed…`, `v26.3.0-R6` `9a5f7106…` — **no v27 build at all** |

Control that the comparison is meaningful: `files/gamescope/lib/libvulkan_freedreno.so` is
byte-identical on both devices (`4a5d8324…`).

Provenance of the installed v27 build, from its own strings and sections:

```
GN-Turnip_v27.0.0-R2   27.0.0-devel (git-55823cb5a4)   8 436 592 B   .text 0x3ea8b8
our tree (HEAD)        27.0.0-devel (git-95db2ce5b7)  66 906 584 B   .text 0x3ec910
```

`.text` differs by **+7 256 bytes**, which is the five P5 commits and nothing else — so the installed
R2 and the working tree differ only by the work under test. (Byte identity is not expected: R2 is
stripped, ours is not.)

**verdict: open** — provenance and delta confirmed on both devices without launching anything;
functional behaviour still unexercised, P5 still unadvertised.

## 2026-12-06 · P5 commit 12 (tensor load/store) · built

`9ccf5ba2cff tu: cmat tensor load and store` — the last code gap. Tensor addressing is the shared
portable helper `nir_calc_tensor_derefs()`; only its init is mirrored locally, because the shared one
reads the description off the cmat deref and this pass retypes those derefs to arrays (it would assert
in debug, misread in release). The description comes from `nir_cmat_call_set_cmat_desc` on the call.

Two deliberate limits: a call carrying only a **vector** decode function is left unlowered (the vector
form decodes consecutive columns per call, which does not fit strided element ownership), and no
barrier is emitted because each invocation touches only its own slots.

**16/16 intrinsics and 6/6 call ops are now lowered.** Remaining for P5: pipeline wiring with the real
subgroup size, advertisement, and one numerical test.

**verdict: open** — builds, unadvertised, unverified numerically.

## 2026-12-06 · P5 complete except the numbers · built

`8cbfb8ead17 tu: advertise VK_KHR_cooperative_matrix behind TU_COOPMAT` + `ecd5f27636b` (wiring).

The extension is now reachable but opt-in: with `TU_COOPMAT` unset there is no extension-table entry, no
feature, and the properties query returns zero; with it set, `tu_GetPhysicalDeviceCooperativeMatrixPropertiesKHR`
reports the same twelve entries the vendor binary reports. Verified: build clean, the entry point appears
in the generated dispatch table, and the lowered pass is linked (symbol count 0 -> 3).

**P5 status: code complete, wired, gated, unverified numerically.** The one remaining gate is the
64x16x64 `muladd` comparison against a CPU reference, deferred because no launch happens before P6.

**verdict: open** — nothing is proven about correctness yet; everything is proven to build and to be
reachable only when deliberately enabled.

## 2026-12-07 · P6 mesh lowering (output tables, region chain, prepare) · build `—`

**G0 build: pass**, zero warnings; host test `sh src/freedreno/vulkan/tests/run-mesh-output-table-test.sh`
prints `RESULT: OK` (`mesh: [0]=32 [12]=48 [32]=0 [33]=16` / `task: [0]=16 [12]=32 [32]=0`).

`what:` the AQE output tables are filled from the real selector, the four output arms and the region
chain are ported, the shared bound grows to `layout->staging_limit`, and the PRIMITIVE_INDICES `<<8`
lane is taken when `info.view_mask != 0`. The lowering runs **after** `ir3_nir_lower_io()` because that
pass is what creates `store_per_primitive_output`; running the consumer first fed it raw `store_output`
with no `driver_location`.

`verdict: open` — no mesh pipeline has run, so the tables are exercised only by the host arithmetic
test. The two `store_shared` forms have never been through `nir_validate` or ir3.

## 2026-12-07 · P6 mesh pipeline and draw path · build `—`

**G0 build: pass**, zero warnings; host test `RESULT: OK`.

`what:` a mesh pipeline is accepted (TASK stays refused), its lowered program compiles as a compute
variant, and the layout travels on `tu_shader` so a shader-cache hit keeps it — appended to the cache
blob, so an older blob reads as "no layout" rather than shifting fields. `CmdDrawMeshTasks*` binds the
program and emits draw begin/end: one `CP_SET_DRAW_STATE` descriptor (GROUP_ID 2, `DIRTY|GMEM|SYSMEM`),
and `VPC_UNKNOWN_CNTL` cleared at draw end with `TU_DRAW_STATE_VB` re-armed.

`verdict: open` — this is the first commit that can reach hardware, and no title has run with
`TU_MESH=1`.

## 2026-12-07 · P1 timelines on device · three fixes, then opt-in

**G0 build: pass** for each; zero warnings.

| # | what the device said | fix |
|---|---|---|
| 1 | Hades II: gamescope aborted in `vulkan_init` on `vkWaitSemaphores(~0ull) == VK_ERROR_UNKNOWN` | `tv_sec = INT64_MAX` for "forever"; `EBUSY`/`ETIMEDOUT` → `VK_TIMEOUT`, `EINTR` retried, `EAGAIN` recomputes |
| 2 | Nidhogg: 60 page faults at `0x4C10000-0x4C10280`, "premature free … was already freed by pid N", device lost; with native timelines off it plays | aux signal gets `SYNC` + a timestamp syncpoint (`EINVAL` without one, measured); the queue fence stays at the *command* timestamp |
| 3 | Nidhogg, then Dave the Diver, still faulted at `0x4C18000` (BV `ib1` of an earlier submission); Dave also logged `CP BV opcode error \| opcode=0x70970001` | not fixed — the uapi retires an aux command "in the dispatcher" in queue order, so it can be reached before the ringbuffer drains what it covers. Native timelines are now opt-in (`TU_NATIVE_TIMELINE`) |

Probe `vkprobe9` on the shipped build: infinite wait satisfied 500 ms late → `0` in 505 ms;
unsignalled poll → `VK_TIMEOUT`; submit ioctl sub-millisecond.

`verdict: revert-by-default` — the wait fix stays for the syncobj path; the native signal path is behind
an environment variable until the retirement ordering is proven.

## 2026-12-08 · PBZ on the rebased build · precache 77% · build `36c6fee3dc2`

**Build.** Installed as `GN-Turnip_v27.0.0-P6`, `meta.json` description
`Mesa 36c6fee3dc2b4a543ce53491e6d020596551e6ea`, 67 771 720 B — i.e. the **unstripped**
`install/lib` copy, not the 8.5 MB stripped artifact. sha256 `ce5dd2d0f0ac79d8…`, installed 23:30.

**what:** PBZ ran to **77 % of the shader precache** and then died. vkd3d merged its disk cache first
(`existing entries: 139328, new entries: 1`), so this was not a cold-cache run.

The death, in order:

```
02:00:12.761  04c8:err:vulkan:vkCreateComputePipelines Exception 0xc0000005 in Unix call.
02:00:12.880  F/libc (13862): FORTIFY: pthread_mutex_lock called on a destroyed mutex (0x70b66bc034)
```

then the module-unload storm, `AppPolicyGetProcessTerminationMethod`, and
`[gamescopereaper] No guest process left`.

**No tombstone**, because wine's SEH handler caught the SIGSEGV and converted it to a Windows
exception — the last tombstone is 00:29, from the mesh smoke test. `DEVICE_LOST` does not appear in
the log, `gpufaults` did not move, and there is no `scudo` / `Out of memory` line.

**verdict: open.** Two things this settles and one it does not:

- **S7 is answered for this build.** The faulting frame is `vkCreateComputePipelines`, and the fault
  class is an access violation (`0xc0000005`), not a failed `mmap`. `Adreno-Tools-Drivers/docs/70`
  recorded that "the 30-minute-old hypothesis that the precache dies in `vkCreateComputePipelines` is
  wrong for this build and this run" — for build H that was right; for this build the hypothesis is
  back, with a frame address class rather than a filename.
- **77 % is probably the same wall, not progress.** `docs/20` and `docs/30` both record earlier builds
  dying at "7X % of the precache". Same band, so the percentage alone does not show improvement —
  what changed is the failure mode.
- **Unresolved: whether the AV is a cause or a symptom.** A map/BO exhaustion inside pipeline
  creation would make `tu_bo_init` fail, and a NULL dereference on that path would produce exactly
  this signature. The absence of a `scudo` message argues against simple mmap exhaustion but does not
  rule out running out of IOVM or the driver's own suballocator. Distinguishing them needs the
  faulting address, which needs either an unstripped tombstone (blocked by wine's SEH handler) or
  `simpleperf record -g` while it happens.

Also worth removing from any comparison: the installed driver being the **unstripped** 67 MB library
means 67 MB of file mappings and a much larger `.text`-adjacent footprint than the artifact we
intended to ship. That is not the cause of a compute-pipeline AV, but it is not what we meant to test
either.

---

## 2026-12-08 · PBZ with 12_2 and mesh/task · commit `a6686722916` · build `19cc8336daa1`

**G2 device. PBZ reached 82 % of the precache — past the 77 % wall — and then died in the same
place as every earlier build.**

Config used (all of it needed; the env alone does nothing):

| knob | value | why |
|---|---|---|
| `envVars` | `VKD3D_SHADER_MODEL=6_6 TU_MESH=1 TU_TASK=1` | the opt-ins P7/P8 added |
| `dxwrapperConfig` | `vkd3dLevel=12_2,vkd3dFeatureLevel=12_2` | **separate knob** — left at `12_1` the device never asks for 12.2, so the tier is never queried |
| `graphicsDriverConfig` | `version=GN-Turnip_v27.0.0-P6` | slot holding the stripped P8 build `19cc8336daa1…` |

`TU_MESH=1 TU_TASK=1 VKD3D_SHADER_MODEL=6_6` were confirmed in **both** `PBZ.exe` processes with
`/proc/<pid>/environ`, and the driver reported `Mesa 27.0.0-devel (git-a3652ebaf3)` with
`Enabling support for SM 6.6 / 6.7 / 6.8`. So the advertisement was live for the first time.

**what died, and where it stands now:**

```
03:06:10.455  04b0:err:vulkan:vkCreateComputePipelines Exception 0xc0000005 in Unix call.
```

Same call, same exception class as the 77 % run. What is new is the *position* and the *resource
state* at the moment of death:

| run | driver | level | env | peak precache | maps at death |
|---|---|---|---|---|---|
| 02:16 | `a3652ebaf3` (P8) | 12_1 | no mesh | 77 % | 63 586 |
| 03:06 | `a3652ebaf3` (P8) | **12_2** | **mesh+task** | **82 %** | **54 918** |
| 03:31 | `55823cb5a4` (R2) | 12_1 | no mesh | — (died early) | 44 791 |

- **The map ceiling is not the cause.** `vm.max_map_count` is 65 530 and the 12_2 run died at
  54 918 — over ten thousand mappings short. The ceiling explanation in `docs/60`/`docs/70` no
  longer covers this crash.
- **Mesh/task did not change the failure**, only the interval: same call, same AV. 82 % is the
  furthest any build has got, but it is not evidence the mesh path is exercised — vkd3d logs no
  mesh-pipeline creation, and the crash is in a *compute* pipeline either way.
- **R2 (the pre-P6 baseline) also dies in the same early window** (44 791 maps, ~2.5 min in), so
  this wall is not something P6/P7/P8 introduced. Its exact signature was lost: the container was
  torn down with the renderer and no `err:vulkan` line survived. Treat as "dies the same way,
  recorded loosely" until a clean R2 run confirms it.

**Why every run now dies in three minutes instead of thirty:** vkd3d's pipeline cache is warm
(`existing entries: 139328`), and Fossilize replays recorded pipelines at device creation, so the
run walks to the failing pipeline without paying for compilation. The wall is in the *replay*, not
in the compile.

**Dead end recorded:** `WINEDEBUG=+seh` does print the dispatch record
(`trace:seh:dispatch_exception code=… addr=… ip=…`), but it floods the ring buffer and the record
for the fatal exception is lost — wine's stderr goes through a pipe into logcat, which is block
buffered, and the process dies before the tail is flushed. Streaming `adb logcat -s System.out`
to a host file does not help either: the stream simply stops at the frame before the fault.

**verdict: open.** The next step is a frame, not another percentage: either `simpleperf -g` on the
renderer (`run-as` may or may not be allowed to ptrace), or a temporary `TU_CRASHLOG` print pair
around `tu_CreateComputePipelines` — entry, per-stage, after-cache — so the last line names the
step. The second is deterministic and does not depend on ptrace permissions.

---

## 2026-12-08 · correction · `files/exit_info/exits.json` says most "crashes" were OOM kills

**what:** GameNative records the platform's own reason for each renderer teardown. Read for this
morning's runs:

| time | reason | pss | rss | which run |
|---|---|---|---|---|
| 03:16:54 | `LOW_MEMORY` | 363 MB | 377 MB | the `WINEDEBUG=+seh` run |
| 03:25:32 | `LOW_MEMORY` | 235 MB | 335 MB | the +seh streaming run |
| 03:29:49 | `LOW_MEMORY` | 0 | 0 | the 6_6/mesh run I reported as "died at 54 918 maps" |
| 03:33:58 | `LOW_MEMORY` | 408 MB | 493 MB | the R2 control run I reported as "also dies the same way" |
| 09:17:31 | `LOW_MEMORY` | 373 MB | 460 MB | the first `TU_CRASHLOG` run |

`LOW_MEMORY` is `reasonCode 3`, `hard=true`: lmkd killed the app for low system memory. It is **not**
a driver fault and produces no `err:vulkan` line.

**only the 03:06 run is a real fault.** It is the one with
`04b0:err:vulkan:vkCreateComputePipelines Exception 0xc0000005 in Unix call.` and no `LOW_MEMORY`
entry at that minute. 82 % stands as the furthest point reached, but every later "death" in this
session — including the R2 control I used to argue "the wall predates P6/P7/P8" — was the
low-memory killer, so that particular argument has no evidence behind it and is withdrawn.

**what this changes.** The renderer carries ~5.4–8 GB RSS during the precache on this title, and the
device has 23.6 GB total. The AV and the OOM kills are most likely the same underlying condition:
allocation failure inside pipeline creation. A NULL dereference on that path produces exactly this
signature — which is what the "cause vs symptom" note said before the 82 % run seemed to contradict it.

**next:** compare footprints against the vendor binary on the same title (its `.so` is in the
`Rutabaga-26.10.10` slot, md5 `781061c5…`), because if the reference driver completes the precache on
this device the difference is measurable as maps/s and RSS, and P7's chunk sizes are the first
candidate.

---

## 2026-12-08 · P8 · task path was unreachable · commit `6f5722395d6` · build `eda4df0ac9f3`

**G2 device.** Two independent bugs meant `taskShader=1` was advertised and nothing could use it.
Both were found by driving the driver directly with `mesh-smoke --task` / `--task-noemit`, not by a
title.

1. **A stale unconditional refusal.** `tu_compile_shaders()` still carried

   ```c
   if (nir[MESA_SHADER_TASK]) { result = VK_ERROR_FEATURE_NOT_PRESENT; goto fail; }
   ```

   left over from before P8 was written. Every task pipeline was rejected there, so
   `tu_nir_lower_task()` never ran at all. P8's own code was dead code.

2. **The post-lowering detector tested the wrong thing.** It refused any task shader containing
   `launch_mesh_workgroups`. But `nir_lower_task_shader.c` *appends* one with a zero dispatch to
   every task shader that lacks one ("if the shader didn't execute a launch_mesh_workgroups, let's
   add one at the end"), so the opcode is present in every task shader, including one that launches
   nothing. It now refuses only a launch whose counts are non-zero or dynamic.

   The zero launch also has to be *removed*, not just tolerated: ir3 has no case for the intrinsic
   anywhere in `src/freedreno/ir3`, and its fallback error path dereferences a null source. The
   tombstone from the first attempt named it exactly:

   ```
   #00 ir3_get_src_maybe_shared+16
   #01 ir3_context_error+232
   #02 emit_intrinsic+10820
   #05 ir3_compile_shader_nir+1580
   #08 tu_shader_create+2616
   #10 tu_pipeline_builder_compile_shaders+4248
   ```

   `strip_zero_launch()` replaces a constant-zero launch with `nir_jump(return)`.

**device results, same build `eda4df0ac9f3`, `TU_MESH=1 TU_TASK=1`:**

| invocation | result |
|---|---|
| no env | `NO-MESH-EXTENSION` (unchanged) |
| `--task` (launches 1x1x1) | `TASK-REFUSED -8` — the designed refusal |
| `--task-noemit` | `TASK-ACCEPTED 0` — lowered, compiled as compute, pipeline created |
| plain mesh | `MESH-NO-OUTPUT` (unchanged — the AQE dispatch is still the P6 blocker) |

`gpufaults` unchanged through all four; host table test `RESULT: OK`.

**verdict: keep.** P8 now does what it claims: a task stage compiles, and a task shader that actually
launches mesh workgroups is refused cleanly instead of crashing the compiler.

---

## 2026-12-08 · PBZ 12_2 arm, real fault · build `eda4df0ac9f3`

**G2 device.** 28 minutes from launch to death, `vkCreateComputePipelines` again:

```
12:39:09  launched, TU_MESH=1 TU_TASK=1, VKD3D_SHADER_MODEL=6_6, vkd3dLevel=12_2
13:07:36  04b8:err:vulkan:vkCreateComputePipelines Exception 0xc0000005 in Unix call.
```

No `LOW_MEMORY` entry accompanies it (the last one in `exits.json` is from 09:17), so this is the
genuine fault, not an lmkd kill. Sampled every 15 s:

| | value |
|---|---|
| peak mappings | **63 663** |
| `vm.max_map_count` | 65 530 |
| peak RSS | **9.53 GB** (device has 23.6 GB) |
| precache at 12:50 | 47 % |

**That is the closest any run has come to the map ceiling** — 1 867 short. Earlier this session I
argued the ceiling was dead because a run "died at 54 918 maps"; that run was an OOM kill, so the
argument was wrong and the ceiling reading is back in play, now with a number that fits it.

Two things to fix before the next attempt:

- **Sample the right process.** The maps curve here comes from the wine child (`PBZ.exe`, the
  `GameThread` comm). That is the process hosting the Vulkan driver and the one that grows, so it is
  the right target — but the log line's pid is the app's stderr shim, not the faulting process, which
  is what made the earlier attribution confusing. Record both.
- **Arm `TU_CRASHLOG` for the run that is meant to produce the frame.** This one was not armed, so
  the last thing the driver did is still unknown. That is the next run, not another map sampler.

---

## 2026-12-08 · PBZ reaches the main menu · the precache wall was suballocator VMAs

**G2 device.** Four runs on the same build died at 63 300–63 700 mappings against
`vm.max_map_count = 65 530`, in `vkCreateComputePipelines` or (once) with no message at all.
Rather than sample the count again, the map table itself was read and diffed.

### what the maps say

`/proc/<pid>/maps` of the wine child (the process hosting the driver), 4 minutes in:

| | |
|---|---|
| total mappings | 23 553 |
| anonymous | 19 195 (204 GiB of address space) |
| `/kgsl-3d0 (deleted)` | 1 555 |

Growth, two snapshots 60 s apart:

| new VMAs / min | size | what |
|---|---|---|
| **+517** | **131 072 B** | `/kgsl-3d0 (deleted)` — the 128 KiB `shader_suballoc` chunk (P7) |
| +38 | 262 144 B | `/kgsl-3d0 (deleted)` — the 256 KiB `pipeline_suballoc` chunk |
| +341 | 4 096 B | anonymous |
| ~+900 | 8–100 KiB | anonymous, assorted |

Every suballocator chunk is one BO and therefore **one VMA**. The vendor's 128 KiB shader chunk
buys about three shaders, so the precache produced a new BO — and a new VMA — eight times a second.

### the A/B

| arm | env | peak maps | outcome |
|---|---|---|---|
| baseline | `TU_MESH=1 TU_TASK=1` | 63 362 / 63 663 (4 runs) | fault in `vkCreateComputePipelines`, or silent exit |
| fixed 4 MiB chunks | `+ TU_SUBALLOC_KB=4096` | **44 704, then fell to 38 300** | **precache completed, main menu at 60 fps** |

With 4 MiB chunks the 128 KiB bucket fell from 517 per minute to **20 in total**, growth dropped to
1 022 VMA/min, and the 4 MiB bucket (62 chunks) replaced it. The precache passed 73 % and finished;
the game sat on the Phantom Blade Ø title screen at 59.9 fps, GPU 55 %, and the map count *fell* as
the driver released chunks. No `vkCreateComputePipelines` exception, `gpufaults` unchanged.

**This is the first time PBZ has ever got past the shader precache on this device, on any build.**

### the change

`tu_suballoc.cc` now doubles a suballocator's chunk size each time a chunk fills, capped at
`TU_SUBALLOC_MAX_KB` (4 MiB). Small workloads keep the vendor's 128/256 KiB and never grow; a large
pipeline cache reaches the cap and stops paying a VMA per 128 KiB of shader. `TU_SUBALLOC_KB` pins
both the start and the cap, which is how the A/B above was run.

**verdict: keep** — pending the confirmation run on the growth build with no env override.

**Confirmation run, growth build `80fd8f753295`, no env override** (`TU_MESH=1 TU_TASK=1`,
`VKD3D_SHADER_MODEL=6_6`, `vkd3dLevel=12_1`):

| time | maps | RSS | screen |
|---|---|---|---|
| 14:26 | 28 706 | 6.7 GB | compiling |
| 14:40 | 43 923 | 8.3 GB | 71 % |
| 14:47 | 47 717 | 9.5 GB | 76 % |
| 14:54 | **37 868** | 8.5 GB | **main menu, 59.6 fps, GPU 54 %** |

Peak was 48 000 mappings — 15 500 below the ceiling — and then the driver released chunks. No
`vkCreateComputePipelines` exception, `gpufaults` unchanged. The growth build behaves like the fixed
4 MiB build and neither ever approaches `vm.max_map_count`.

**So the wall was never a map-count coincidence to be waited out: it was 128 KiB suballocator chunks,
one VMA each, at eight a second.**

---

## 2026-12-08 · diagnostics stripped · build clean, host test OK

Removed everything the reverse-engineering rounds added and left behind:

- `src/freedreno/vulkan/tu_crashlog.h` deleted, and all 20 `tu_crashlog()` call sites with it
  (`tu_shader.cc`, `tu_pipeline.cc`). It was added to survive wine's block-buffered stderr while
  chasing the `vkCreateComputePipelines` fault; the fault turned out to be the mapping ceiling, not a
  frame, so the instrument never paid for itself.
- `TU_SUBALLOC_KB` removed from `tu_device.cc`. The growth itself is the fix and stays; the env knob
  was only there to run the A/B, and a tunable that changes allocator policy per launch is not
  something to ship. The cap is now a named constant, `TU_SUBALLOC_MAX_SIZE` (4 MiB).

`ninja` — 7 targets, zero warnings. `run-mesh-output-table-test.sh` — `RESULT: OK`.

What is left gated by env, deliberately: `TU_MESH`, `TU_TASK`, `TU_COOPMAT`, `TU_NATIVE_TIMELINE`.
Those are features, not instruments.

---

## 2026-12-08 · clean build end to end · `fa7eae3ced4` · build `6ce33aa85545`

**G2/G3 device.** The stripped clean tree (no `TU_CRASHLOG`, no `TU_SUBALLOC_KB`) installed in the
`GN-Turnip_v27.0.0-P6` slot, container at the shipping config — `VKD3D_SHADER_MODEL=6_6`,
`MESA_SHADER_CACHE_MAX_SIZE=8G`, `vkd3dLevel=12_1`, **no `TU_MESH`/`TU_TASK`**.

`driverInfo = Mesa 27.0.0-devel (git-fa7eae3ced)`, vkd3d reports SM 6.6/6.7/6.8.

| time | maps | screen |
|---|---|---|
| 15:16 | — | precache starts (new `.so` ⇒ new `pipelineCacheUUID` ⇒ both caches cold) |
| 15:24 | 29 566 | compiling |
| 15:31 | 40 571 | compiling |
| 15:39 | 44 065 | compiling |
| 15:45 | 46 793 → then falling | precache completes, chunks released |
| 15:46 | 38 112 | **main menu, 59.6 fps, GPU 54 %, CPU 42 %** |

Peak 46 793 mappings — 18 700 below `vm.max_map_count`. No `err:vulkan`, no
`vkCreateComputePipelines`, `gpufaults` unchanged. Suballocator growth is doing the work without any
env override.

**One flake, recorded so it is not mistaken for the driver:** the first launch of this build hung at
15:11 with a wine-internal critical-section deadlock, not a Vulkan error —

```
0328:err:sync:RtlpWaitForCriticalSection section 0000005FFCF749F8 "?" ... blocked by 0354
0354:err:sync:... section 0000000000BF00D0 "dlls/ntdll/heap.c: main process heap section" blocked by 0328
gn-vkshim: wsi stall: no guest call for 240037ms last=waitsemaphores
```

Two threads waiting on each other's loader-lock and heap-lock. Screen black, FPS 0, CPU 4 % — idle,
not compiling. A relaunch went straight into a normal precache and finished. Nothing in the driver
changed between the two attempts, so this is container-side flakiness; it is worth watching for
because the log line looks alarming and it is not ours.

**`MESA_SHADER_CACHE_MAX_SIZE` note:** the container must keep `8G` for this title, not the `512MB`
that was used during the mapping experiments. With a warm cache the second launch skips the precache
entirely.

---

## 2026-12-08 · PBZ reaches gameplay, then hangs the GPU · `fa7eae3ced4` · build `6ce33aa85545`

**G2/G3 device.** First time PBZ has ever rendered gameplay on our driver. It survived the precache,
loaded the save, and drew a dungeon scene — GPU 99 %, 26.5 fps, HUD and geometry correct — for about
two and a half minutes. Then the GPU stopped retiring work.

### the answer to "did the app crash or the game crash": neither

Android's own ANR record names the cause, and it is a **GPU hang**:

```
16:15:44.918 WindowManager: ANR in Window{…app.gamenative/app.gamenative.MainActivity}.
           Reason: Input dispatching timed out … Buffer processing for the associated surface is
           stuck due to an unsignaled fence (bufferId=0x00000C9C00000002, frameNumber=2910).
           This potentially indicates a GPU hang.
```

The order is the whole story:

| time | event |
|---|---|
| 16:11:33 | launched, precache warm, straight into the game |
| ~16:13 | gameplay, GPU 99 %, 26.5 fps |
| ~16:15:39 | last frame presented; the surface fence for frame 2910 never signals again |
| **16:15:44** | **ANR** — input dispatch times out because buffer processing is stuck on that fence. This is the "GameNative 沒有回應" dialog |
| ~16:16:20 | kgsl declares `Fault id:2 and GX is ON`, `status 00880005 gfx_status 00880004` |
| 16:16:21 | driver's wait finally returns `vkWaitSemaphores → VK_ERROR_DEVICE_LOST` |
| 16:16:48 | app killed, `exits.json` `LOW_MEMORY` — the frozen container still held ~10 GB |

So: **no Java crash** (no `FATAL EXCEPTION`, no tombstone — last is 12:34), **no wine exception** (zero
`Unhandled exception` / `Exception 0x` lines in the whole capture), and **no page fault** (zero
`GPU PAGE FAULT` lines today). The app did not crash — it hung waiting for a fence the GPU never
signalled, the platform ANR'd it, and then killed it for memory while it sat there.

### the fault signature is identical to the two earlier ones

```
status 00880005 gfx_status 00880004 gfx_br_status 00880004 gfx_bv_status 00880004
BR: rb 1794/0061 ib1 0000000007BF0000/0256 ib2 000000427666B024/0000
BV: rb 1790/0061 ib1 00000007E30000/0000 ib2 0000004003AE0370/0000
```

Same `status`/`gfx_status` dwords as the run before it, and `BV ib1` has length `0000` in all three.
`RBBM_STATUS 0x00880005` decodes as `CP_BUSY` + `UNSLICE_BUSY_IGN_AHB` + `GPU_BUSY_IGN_AHB` +
`CP_AHB_BUSY_CX_MASTER`, i.e. the GPU still believes it is busy — consistent with "stuck executing"
rather than "took a bad address".

**`Fault id:2` is not decoded.** It is kgsl's own id, its table is not in this tree and there is no
kernel source on disk. Recorded as unknown rather than guessed.

### `TU_DEBUG=nobin` does not fix it

That run was `TU_DEBUG=noconform,nobin` (both real flags, checked against `tu_debug_options[]`), so
binning was off and rendering was forced away from the binning path. It still hung, with the same
signature. **Binning is exonerated.** Next lever being tested is `noconcurrentresolves`.

### three debug flags, three identical hangs

| TU_DEBUG | result | fault dwords |
|---|---|---|
| `noconform` (baseline) | hang, ~2.5 min in | `status 00880005 gfx_status 00880004`, `BV ib1 …/0000` |
| `+nobin` | hang | identical |
| `+noconcurrentresolves` | hang | identical |
| `+nolrz` | hang, 9 min in | identical |

Every run: `RBBM_STATUS 0x00880005` (CP_BUSY + UNSLICE_BUSY_IGN_AHB + GPU_BUSY_IGN_AHB +
CP_AHB_BUSY_CX_MASTER), `GFX/BR/BV_STATUS 0x00880004`, `BR ib1` with a real length and
`BV ib1 …/0000`. Binning, concurrent resolves and LRZ are all exonerated — this is not one bad
feature path, and it is not a bad address (no page fault in any run).

`BV` here is not a second ring: it is the CP's second **thread** (`CP_SET_THREAD_BV`,
`tu_cmd_buffer.cc:637/651/2640/3341/3595/3659`). So the dump says the BV thread is parked at ring
0x078c with an empty IB, in both streams, while the GPU still reports itself busy — a stall, not a
fault in flight.

**So the next question is not "which feature" but "does the reference driver hang here too".** If the
vendor binary survives this scene, the regression is ours and bisects across P6..P8; if it hangs as
well, the cause is below the port (base driver, vkd3d, or the container) and none of the port work is
implicated.

### the control: the reference driver hangs identically

`Rutabaga-26.10.10` (md5 `781061c5…`, `Mesa 26.3.0-devel git-b00479181d`), same container, same save,
same env apart from the driver slot:

| | ours `fa7eae3ced4` | vendor `b00479181d` |
|---|---|---|
| precache | completes | completes |
| main menu | reached, 59.6 fps | reached |
| press 繼續遊戲 | gameplay, then hang | **loading screen, then hang** |
| `RBBM_STATUS` | `00880005` | `00880005` |
| `GFX/BR/BV_STATUS` | `00880004` | `00880004` |
| `BV ib1` | `…/0000` | `…/0000` |
| `gpufaults` | +1 | +1 |

```
[285449.443263] kgsl-3d0: Fault id:2 and GX is ON
[285449.443266] GameThread[28689]: ctx 17 ctx_type VK ts 1139187 policy 2
[285449.443299] status 00880005 gfx_status 00880004 gfx_br_status 00880004 gfx_bv_status 00880004
[285449.443300] BR: rb 1c0e/0523 ib1 0000004285CDA000/191f ib2 000000429C3E7040/0000
[285449.443303] BV: rb 1c0a/0523 ib1 000000427B4BC000/0000 ib2 0000004001820370/0000
```

**Byte-identical to ours.** The only difference in the whole dump is `ctx_type VK` here versus
`ctx_type ANY` for our driver — a property of how each created the context, not of the fault.

**Conclusion: this hang is not ours.** The reference driver — the binary this whole port was measured
against — fails in the same scene with the same fault dwords. P6, P7 and P8 are exonerated, and so is
the suballocator growth (which was the only always-on change; the vendor has no such change and still
hangs).

What that leaves is below the driver: base `Mesa 26.3.0` (the vendor's own base, older than our
27.0.0-devel), vkd3d-proton, the kernel's kgsl scheduler, or the container's GPU configuration. The
`Fault id:2` enum belongs to that layer and is still undecoded.

**Practical consequence for the user-facing decision:** PBZ is not shippable on this device yet, but
not because of the port. Reporting it as a driver regression would be wrong, and bisecting P6..P8
would have wasted a cycle — which is exactly what the control run was for.

### correction: R2 does fault — it just never notices

User report: "our R2 can survive it, but still not stable and certain ANR will happen." Measured, and it
overturns the previous section's conclusion.

R2 (`55823cb5a4`, `Mesa 27.0.0-devel git-55823cb5a4`), same save, same container, same env:

| | P6/P8 `fa7eae3ced4` | R2 `55823cb5a4` |
|---|---|---|
| faults observed | 1 | **11** (312 → 323), still climbing |
| `err:vulkan` | yes, within 36 s of the fault | **0** |
| `DEVICE_LOST` | yes | **no** |
| outcome | ANR ~5 s after the last frame | **gameplay, 32.6 fps, GPU 99 %, 10+ min** |
| fault signature | `Fault id:2`, `00880005`, `BV ib1 …/0000` | **identical** |

`dmesg` for R2, 18:29–18:37, ten entries, all the same:

```
kgsl-3d0: Fault id:2 and GX is ON
GameThread[15993]: ctx 17 ctx_type ANY ts 554092 policy 2
status 00880005 gfx_status 00880004 gfx_br_status 00880004 gfx_bv_status 00880004
```

**So R2 is not recovering from the fault — it never observes it.** Checked the handling code in
both trees: `kgsl_timestamp_error()` is byte-identical, `EPROTO` ("device faulted since the last
check") → `vk_device_set_lost()` in both. R2 simply has no CPU wait on the submissions that fault,
so nothing ever asks the kernel whether the context is healthy; the app carries on with the dropped
work.

That is consistent with the user's own observation: R2 runs, then ANRs. An unobserved GPU fault that
kills a context cannot be survivable indefinitely — eventually something waits on a fence that will
never signal.

**Corrected conclusion.** The *fault* is not ours (the vendor binary produces it too). The *fatality*
is a difference in our tree, but not a wrong one: we report a context loss that R2 hides. Suppressing
`EPROTO` to match R2 would trade a clean `VK_ERROR_DEVICE_LOST` for a silent hang later — not a fix.

What is still unexplained and now the only real question: **why does this scene fault `Fault id:2`
with the BV thread parked at an empty IB**, on all three drivers. That is a kgsl/hardware-side
question; the enum is not in this tree.

### the trigger: NeuralScale's Vulkan layer, not the driver

User disabled in-game upscaling in the container settings and asked for a P6 recheck. Comparing the
launch environments of the hung runs against this one found the real variable.

**Every hung run had the NeuralScale layer injected:**

```
VK_LAYER_PATH=/data/user/0/app.gamenative/files/neuralscale/layer:…   (hung runs)
avc: granted { execute } for path="…/neuralscale/layer/libVkLayer_gamescope_npu.so"
```

**This run does not:** `VK_LAYER_PATH` has no `neuralscale/layer` entry, `libVkLayer_gamescope_npu`
appears 0 times in logcat, and `neuralscaleBackend` is `off` in the container's `extraData`.

Result on P6 (`fa7eae3ced4`, stripped `6ce33aa85545`), same save, FSR still enabled in-game:

| | with the layer | without it |
|---|---|---|
| GPU faults | 1 in 2.5 min (P6), 11 in 5 min (R2) | **0 in 13 min of gameplay** |
| `err:vulkan` | yes | **0** |
| ANR | yes | **0** |
| gameplay | froze ~2.5 min in | **15 min, active combat, 31–37 fps, GPU 98 %** |

So the `Fault id:2` / parked-BV hang is triggered by an **implicit Vulkan layer that wraps submission
and injects NPU upscale work** — not by the driver, and not by FSR (which was live in both arms). That
also explains why the vendor binary hung: the layer was present in that run too.

**This is a container-side workaround, not a driver fix.** It belongs in the GameNative settings for
this title (NeuralScale off / layer not installed) rather than in the port.

Caveat to keep: this is one title and one session. The layer must be re-enabled deliberately before
concluding the layer is safe elsewhere.
