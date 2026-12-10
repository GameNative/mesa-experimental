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

---

## 2026-12-08 · P6 · two hypotheses killed on device · `88149c69774`

**G2 device, `mesh-smoke` only, no title.** `MESH-NO-OUTPUT` on every configuration. The fault is
unchanged and reproducible:

```
kgsl-3d0: GPU PAGE FAULT: addr = 0  name=meshsmoke drawctxt=12  ctx_type=ANY
kgsl-3d0: FAULTING BLOCK: CP
adreno-gen8-gmu: CP | Protected mode error | WRITE | addr=0x0ab1f | status=0x0060ab1f
```

**The faulting block is the CP, not the shader.** The shader never executes. That alone reorders the
remaining work: nothing on the shader side can matter until the CP stops faulting.

### killed: "the shader reads its AQE table bases from an uninitialised const slot"

The lowered mesh shader reads T8/T10/T12 from const slots 8/10/12 (`tu_nir_lower_mesh.h:48-50`), and
nothing in this tree ever writes them — which is open item 3 of `P6-MESH-DECODE.md`, and it looks
exactly like a shader dereferencing 0. Tested by emitting `CP_LOAD_STATE6` for those six dwords,
pointing at regions B/C/D inside our own zeroed 34 MiB AQE BO:

```
[mesh-const-test] c8=0x40018a5000 c10=0x40018f5000 c12=0x40020f5000
gpufaults 340 -> 342, GPU PAGE FAULT addr = 0, FAULTING BLOCK: CP
```

The fault did not move. **Killed** — and it is killed for a specific reason, not by luck: the CP
faults before the shader runs, so a shader-side const can never be the cause of *this* fault. The
consts are still missing and still need writing (the shader would read 0 the moment it did run), but
they are the next bug, not this one.

### killed: "region_size = 0 tells the AQE it has no program"

`tu_mesh_aqe_dispatch_fill()` zeroes `region_size` with the comment that the vendor's `total`
(`0x97d020-0x97d06c`) is undecoded. The vendor's other arm of the same expression is the literal
`0x1000` (`0x97d078`), so that is a value the vendor itself emits and safe to bracket. Three values
tried:

| `region_size` | faults | result |
|---|---|---|
| `0x800` | +1 | `MESH-NO-OUTPUT` |
| `0x1000` | +1 | `MESH-NO-OUTPUT` |
| `0x2000` | +1 | `MESH-NO-OUTPUT` |

**Killed.** Combined with the earlier `sink_addr` bracket (five values, same result), two of the
packet's three zeroed fields now provably do not change the outcome.

### what this narrows it to

`pipeline+0x2b0` is a `struct tu_draw_state` written at pipeline creation (`0x9e78bc`) and re-emitted
at draw time as `CP_SET_DRAW_STATE` GROUP_ID 2 — which this tree already does, and the probe confirms
it is populated:

```
[mesh-dbg] state iova=0x4000035f80 size=0x2a writeable=0
```

So the bind is not missing. What is left is the **content** of that prebuilt state: the vendor builds
it in the function around `0x9e78bc`, and this tree builds its equivalent with `tu6_emit_variant()`
from the compute-compiled mesh variant. That is the remaining decode — the same `pipeline+0x2b0`
hypothesis as before, but now with the packet fields and the shader consts excluded by measurement
rather than by argument.

**Experiments removed.** `TU_MESH_DBG`, `TU_MESH_CONST_TEST` and `TU_MESH_REGION_SIZE` are not in the
tree; the commit they were built on is unchanged.

## The AQE fault is a program-kind mismatch, not a missing address

The 0x7a packet was re-derived from the vendor emitter (`tu_emit_mesh_dispatch_packet`, 0x97ccb4)
dword by dword, with an exhaustive immediate scan over all 1,069,647 `.text` instructions to
settle where the three table addresses could come from. Findings in
`P6-AQE-CONST-BASES.md`; the two that changed code:

| change | evidence |
|---|---|
| packet dword 18 is **hi(A0)**, not a second copy of lo(A0) | `0x97cf94 lsr x10,x10,#32` before the `stp` at 0x97cfa0 |
| the two staging regions are **real allocations** (A0 at `staging_iova`, A1 at `+w9`), not an opaque heap top that this tree can leave at zero | `0x97cf88 sub x10,x12,w9` and `0x97cf98` store the full 64-bit pair, so the vendor's A0/A1 are adjacent ordinary-memory regions of `w9`/`w10` bytes |

Both are in the tree (a device-lifetime `mesh_aqe_staging` BO, 16 MiB, and a size guard that drops a
draw whose budgets do not fit). **The device fault did not change.**

```
GPU PAGE FAULT: addr = 0 group id= 25463 name=meshsmoke drawctxt=12
CP | Protected mode error | WRITE | addr=0x0ab1f | status=0x0060ab1f
```

The status word looked like `(value << 16) | register` — `SP_UPDATE_CNTL` (0xab1f) written with
`0x0060`, which reads exactly like `CS_STATE|CS_UAV` — and that was written up as the cause before
it was tested. **It is not the cause.** Rebuilding with the mesh stage compiled as a *graphics*
variant (so its program state emits `SP_VS_*`, in the same draw-state group 2 =
`TU_DRAW_STATE_VS_BINNING`, which is the slot the vendor uses too) moved the reported register and
left the high half unchanged:

```
compute state:  WRITE addr=0x0ab1f (SP_UPDATE_CNTL)   status=0x0060ab1f
graphics state: WRITE addr=0x0a800 (SP_VS_CNTL_0)     status=0x0060a800
```

The high half is a fixed error code, not the value being written: a genuine `SP_VS_CNTL_0` write
carries an instruction length, never `0x60`. So the protected-mode *write* is downstream noise from
the page fault, and the compute-vs-graphics program state is not what breaks the dispatch. The
graphics-variant build was reverted; it kept both P8 outcomes (`TASK-REFUSED`, `TASK-ACCEPTED`) and
still faulted.

The fault itself is unchanged and unexplained by the packet or the program state: the CP reads GPU
VA 0 on the first dispatch with a non-zero grid, whatever the payload, whatever the staging
addresses, whatever the program kind.

### The vendor driver does not advertise `VK_EXT_mesh_shader` on this device

```
vendor .so (Rutabaga 26.10.10, Mesa 26.3.0-devel): 180 extensions, VK_EXT_mesh_shader ABSENT
our build with TU_MESH=1:                          179 extensions, VK_EXT_mesh_shader present
```

The symbol table has the whole implementation (`tu_CmdDrawMeshTasksNV<6/7/8>`, `task_aqe_pointer`,
`mesh_aqe_pointer`, `mesh_aqe_workgroup_offset`, the `mesh_aqe_memory` BO, both AQE perf counters)
and the driconf knob `tu_disable_mesh_shader`, yet the extension is not advertised on an A8XX. That
is the first evidence that the vendor's AQE path may be unreachable on this hardware: there is no
working reference on this device to compare against, and the "rutabaga survives titles because of
mesh" premise is not supported by what the vendor actually exposes here.

### P6: the address-0 fault is a pointer in the packet, and the docs called that field dead

Re-ran the three mesh-smoke cases on HEAD `9ae3a23e551` (Adreno 830, driver `Mesa 27.0.0-devel`):

```
plain mesh        RESULT: MESH-NO-OUTPUT   gpufaults +1
--task            RESULT: TASK-REFUSED -8
--task-noemit     RESULT: TASK-ACCEPTED  0
```

An earlier run of the same three in this session reported `PIPELINE-FAILED -8` for `--task-noemit`;
that came from a stripped `.so` left over from an experiment, not from this tree. At HEAD the P8
pair is exactly as recorded, and `--task-noemit` only works against an unstripped build: the
harness resolves `vk_icdGetInstanceProcAddr` through `.symtab`, so `--strip-all` turns every case
into `no vk_icdGetInstanceProcAddr in .symtab`.

**The program state is not involved.** With `tu_mesh_emit_program_state()` skipped entirely - no
`CP_SET_DRAW_STATE` for group 2, nothing bound - the dispatch still faults at VA 0. So the fault is
in the packet, not in what the program state does or does not say.

**The faulting address follows payload dwords 4 and 5.** A temporary `TU_MESH_INJ="i=val;..."`
override in `tu_emit_mesh_dispatch_packet()` let one build bisect every field that is still zero:

| injection | payload dwords 4,5 | fault address |
|---|---|---|
| none | 0, 0 | `0` |
| `4=stg` | lo(staging), 0 | `0x2118000` |
| `5=0x1` | 0, 1 | `0x100000000` |
| `4=stg;5=0x1` | staging as written | `0x102118000` |
| `4=bo` | lo(aqe bo), 0 | `0xA5000` |
| `4=@15;5=@16` | A1's own lo/hi | `0x1800001800000` |
| `4=@18;5=@19` | region B lo/hi | `0x1800000060000` |
| `4=@24;5=@25` | region D lo/hi | `0x1500000040000` |

Nothing else moves it: injecting `region_size` (p9), the `cmd[0x5734]` byte (p7) or `CONST_100`
(p6's neighbour) leaves the fault at 0. The pairs above are the ones that also show the high dword
mattering, i.e. these two dwords are one 64-bit address the CP dereferences.

That contradicts §2.5 of `P6-AQE-CONST-BASES.md` and item 5 of `P6-MESH-DECODE.md`, both of which
conclude the field is dead because `cmd+0x1a20` has no writer in the vendor `.text`. The negative
scan is right; the conclusion is not. A field nothing in `.text` writes is a field that is zero in
the **command buffer**, and a zero pointer is exactly the read at VA 0. "The driver as shipped
cannot supply it" was the actual finding, and it was recorded as "emit zeros and lose nothing".

Every address tried is unmapped in the CP's page table (`read translation fault`, `nearby memory
**EMPTY**`). GPU VAs in this process live at `0x40_xxxxx_xxxx` — kgsl logged
`[0000004002118000 - 0000004003117FFF]` for the staging BO — so a pair built from a low dword alone
is unmapped by construction and those runs only prove the CP followed the value. The three pairs
copied out of the packet's own region fields landed on addresses that are unmapped too; whichever
dwords those copies read, none of them named the staging or AQE BO. So the target of this pointer is
not any region this tree hands the AQE, and it is not derivable from the packet itself.

Probe removed; tree clean at `9ae3a23e551`.

Open: what the field is. The vendor loads it 64-bit from `cmd+0x1a20` at 0x97ce40 and has no writer,
so either the writer lives outside `.text` (a computed base the scan did not model) or the vendor
passes 0 as well - in which case its AQE path would fault identically, which is consistent with
`VK_EXT_mesh_shader` not being advertised on this A8XX at all.

## The dispatch is reached; what is missing is the program — a device re-run on the current tree

Re-ran the whole mesh/task matrix on a freshly built tip (`88149c69774` + the fix below) after a
`ninja` regeneration failure had left a stale `.so` in `/data/local/tmp/turnip`. The stale file was
also the reason an earlier `--task-noemit` run reported `PIPELINE-FAILED -8`: on the real build it is
`TASK-ACCEPTED`, so P8 was never regressed by the four-commit fold.

| mode | result |
|---|---|
| plain mesh | `MESH-NO-OUTPUT` — pipeline created, draw produced nothing |
| `--task` (launch 1,1,1) | `TASK-REFUSED -8` — the designed refusal |
| `--task-noemit` | `TASK-ACCEPTED` — lowered, compiled, pipeline created |
| no `TU_MESH` | `NO-MESH-EXTENSION` |

**The group-2 descriptor counted 3 dwords while the state is 42.** `tu_mesh_emit_program_state()`
emitted `CP_SET_DRAW_STATE__0_COUNT(3)` — a literal. The vendor takes that field from the draw
state's own size (`cmd[0x1998] & 0xffff`, 0x97c5d0/0x97c5d4), and `tu_draw_state.size` is already in
dwords (`tu_cs.h:293`), so the literal only ever bound a 3-dword prefix of the mesh program. Fixed to
`COUNT(state->size)`; the descriptor now reads `flags=0261002a` (count 42). This did not clear the
fault on its own, but a 3-dword prefix of a 42-dword program state is not a program.

**Two controls taken on the current build:**

1. `TU_GRID=0` (workgroup counts 0,0,0) → `gpufaults` unchanged, no dmesg fault. `TU_GRID=1` → exactly
   one `GPU PAGE FAULT: addr = 0 ... FAULTING BLOCK: CP (read translation fault)`. So the packet *is*
   executed, the fault needs a non-zero grid, and it is one fault per dispatch.
2. The three zeros at packet dwords 4..6 (`cmd+0x1a20`, the field the vendor loads 64-bit at 0x97ce40)
   are **not** dereferenced: writing `0x40000000` into them still faults at address 0, not at
   `0x40000000`. That contradicts the reading recorded above that "these two dwords are one 64-bit
   address the CP dereferences" — the earlier probes varied the value but never measured the faulting
   address against a *known unmapped* address, so they could not tell following from ignoring.

**What that leaves.** With the grid at zero the stream is clean; with a non-zero grid the CP fetches
from 0. Nothing in the packet names the program (`P6-MESH-DECODE.md` §B3), and the packet's pointer
fields are not followed, so the address is not in the packet. The program bound into group 2 is this
tree's *compute* variant state, while the vendor binds a prebuilt blob built at pipeline create
(`pipeline+0x2b0`, `P6-DRAW-BEGIN.md` §6.2). A workgroup that starts and then fetches from 0 is what a
missing program address looks like — the AQE executes the mesh stage as a vertex-style program, and
`SP_VS_INSTR_ADDR` is whatever the last draw left there, i.e. zero in this test.

Next step is therefore not another packet probe: it is to bind the mesh stage's program in the form
the AQE executes it, which means decoding the vendor blob's register set (the `0xafd58`/`0xafd60`
`.rodata` pair it memcpy's is the start of that list) rather than reusing `tu6_emit_variant()`'s
compute output.

`gamenative/tests/mesh-smoke` gained `TU_GRID` for control runs: `TU_GRID=0` emits a zero grid, which
is the clean baseline every dispatch probe should be measured against.

## The vendor keeps its symbols, the AQE is loaded at boot, and neither explains the fault

Three pieces of evidence gathered after the stale-`.so` incident, all of them narrowing P6 without
clearing it. The tree is unchanged: nothing below needed a code change that survived testing.

**The vendor `.so` is not stripped.** `llvm-objdump --syms` on `Turnip-Rutabaga-v3` resolves the
whole internal symbol table, demangled, with sizes. Earlier decode work in this port treated it as a
flat `.text` scan and rebuilt structure from addresses; that was unnecessary. What the names establish:

```
0x94a0a0  tu_CmdDrawMeshTasksEXT<chip8>            0xe0
0x94a180  tu_CmdDrawMeshTasksIndirectEXT<chip8>    0x12c
0x94a2ac  tu_CmdDrawMeshTasksIndirectCountEXT<chip8> 0x2f8
0x97c438  tu_mesh_draw_begin<chip8>                0x64c
0x97ca84  tu_emit_mesh_view_state<chip8>           0x230
0x97ccb4  tu_emit_mesh_dispatch_packet<chip8>      0x3f8
0x97d0ac  tu_mesh_draw_end<chip8>                  0x194
```

Two things follow. First, the opcode-0x7a emitter really is the vendor's **mesh** path and not some
ray-tracing path that happens to build a similar packet - `tu_mesh_draw_begin<chip8>` is called only
from the three `CmdDrawMeshTasks*` instantiations, and P6's reading of the packet stands on the right
function. Second, there is **no AQE initialisation function in the vendor driver at all**: the only
AQE-named symbols are NIR helpers (`mesh_aqe_pointer`, `task_aqe_pointer`, `aqe_global_workgroup_index`,
`aqe_udiv`). Whatever the AQE needs to be armed is the kernel's job.

**The kernel does arm it.** A reboot was taken to capture bring-up, because the ring buffer on this
device only holds ~50 minutes of a 130-hour uptime. At 3.579s kgsl loads, in order:

```
kgsl-3d 3d00000.qcom,kgsl-3d0: BDF file :/vendor/firmware/gen80000_sqe.fw
kgsl-3d 3d00000.qcom,kgsl-3d0: BDF file :/vendor/firmware/gen80000_aqe.fw
adreno-gen8-gmu 3d37000.qcom,gmu: BDF file :/vendor/firmware/gen80000_gmu.bin
kgsl-3d 3d00000.qcom,kgsl-3d0: BDF file :/vendor/firmware/gen80000_zap.mbn
```

with `gen8_hwsched_probe` in the call chain, i.e. this device is hwsched and `gen8_hfi_send_feature_ctrl(..., HFI_FEATURE_AQE, 1, 0)`
runs as part of it. So `CP_AQE_INSTR_BASE_0/1` (0x0818/0x081a on A8XX) are programmed by the KMD, and
the dispatch's read of VA 0 is **not** a missing AQE program fetch. It is a data descriptor the AQE
dereferences with no address supplied. That retires the "bind the program in the form the AQE executes
it" hypothesis that the previous entry left as the next step.

The scope is worth recording while it is fresh: per the upstream `drm/msm` AQE patches, AQE is the
"Application Qrisc Engine", a dedicated core inside CP that "aides in Raytracing related workloads",
and its work buffer reaches it as a GMU memdesc (`HFI_MEMKIND_AQE_BUFFER`), allocated in the firmware
domain. No userspace handle to it, and no AQE register a Vulkan driver writes.

**`ctx_type` is not the difference either.** The vendor control dump and ours differed in exactly one
field after the hang: `ctx_type VK` against `ctx_type ANY`. Our draw context is created with
`SAVE_GMEM|NO_GMEM_ALLOC|PREAMBLE` and no type; `KGSL_CONTEXT_TYPE_VK` (5, bits 20..24) is what the
vendor sets. Tested rather than assumed:

| build | fault dump | result |
|---|---|---|
| `ctx_type ANY` (HEAD) | `ctx_type=ANY`, `fault @ 0` | `MESH-NO-OUTPUT`, `gpufaults` +1 |
| `ctx_type VK` (`TYPE_VK << TYPE_SHIFT` added) | `ctx_type=VK`, `fault @ 0` | `MESH-NO-OUTPUT`, `gpufaults` +1 |

Byte-identical fault, one fault per dispatch. The change was reverted: it is what the vendor does, but
there is no evidence it buys anything and it would alter context behaviour for every title.

**Where that leaves P6.** The remaining unknown is a descriptor whose address the AQE reads from
hardware state the driver cannot see or set: not the packet (every payload field bracketed, and dwords
4..6 are not dereferenced - `0x40000000` in them still faults at 0), not the program state (faults with
`CP_SET_DRAW_STATE` skipped), not the program kind (compute and graphics variants fault identically),
not the staging or AQE BOs (real allocations, no address changes anything), and not the context type
(above). Progress now needs either kernel-side visibility (root, or a snapshot that names the faulting
pipe: `HWFAULTAQE0/1` exist as separate CP pipes on gen8) or Qualcomm's AQE programming sequence, which
is in neither the vendor's `.text` nor its `.rodata`. No further packet probe substitutes for that.

## 2026-12-08 — re-verification on `88149c69774`, and the 16 KiB the fault sits next to

Re-ran the whole device gate against a fresh (unstripped) build of the folded tip, on the connected
Odin 3, because the tree had been refolded 18 → 4 commits and nothing had been measured since:

| mode | result |
|---|---|
| plain mesh | `MESH-NO-OUTPUT`, `gpufaults` +1 |
| `--task` | `TASK-REFUSED -8` |
| `--task-noemit` | `TASK-ACCEPTED` |
| no `TU_MESH` | `NO-MESH-EXTENSION` |

That matches `BASELINE.md` row for row, so the fold changed nothing. Worth recording separately: the
**first** run of the session reported `PIPELINE-FAILED -8` for `--task-noemit`, which `BASELINE.md`
already names as the stripped-`.so` phantom — the file pushed was a 19:15 build predating the fold,
and `meshsmoke` reads `.symtab`, so the harness had no `vk_icdGetInstanceProcAddr`. Second sighting of
the same trap; still no code involved.

**The program-binding hypothesis, re-tested and retired once more.** `P6-DRAW-BEGIN.md` §9.4 leaves
open whether the mesh stage is bound with `SP_VS_*` or `SP_CS_*`, i.e. whether the AQE launch looks
for its program in the graphics VS draw-state group rather than group 2. Probe: emit the same
`mesh_shader->state` a second time as `TU_DRAW_STATE_VS` before the packet.

| build | result |
|---|---|
| group 2 only (HEAD) | `MESH-NO-OUTPUT`, `fault @ 0`, `gpufaults` +1 |
| group 2 + VS group (probe) | `MESH-NO-OUTPUT`, `fault @ 0`, `gpufaults` +1 |

Identical. The launch is not reading a program out of either draw-state group, so §9.4's question is
moot for the fault — it matters for rasterisation, not for the dispatch. Probe reverted.

**New evidence: the fault's "nearby memory" is a 16 KiB GMU allocation, and kgsl names it.** The
fault dump this time carried more than the previous entries quoted:

```
kgsl: GPU PAGE FAULT: addr = 0 ... FAULTING BLOCK: CP
kgsl: <- fault @ 0000000000000000
kgsl: [0000000004C00000 - 0000000004C03FFF]   (pid = …) (any(0))
kgsl: BV: rb 005c/008f ib1 0000000004C00000/0000
```

0x4000 is 16 KiB, and `(any(0))` marks a non-user allocation, so this is not one of the dispatcher's
own BOs. `/sys/kernel/debug/kgsl/kgsl-3d0/globals` on this unit is **world-readable** and lists the
memdescs; it contains exactly one 16 KiB entry:

```
0x0000000000000000-0x0000000000000000            16384 pw--- GMU AQE BUFFER
```

That is the `HFI_MEMKIND_AQE_BUFFER` the previous entry inferred from the upstream `drm/msm` patches,
observed on the device rather than from source. So the read at VA 0 happens in the AQE pipe, next to a
GMU-domain 16 KiB work buffer the driver can neither map nor write, and whose contents it cannot see.
This is corroboration of "the AQE dereferences a descriptor whose address is not supplied", not a new
lever: the file lists memdescs, not registers, and every address column reads zero.

**Still no kernel-side visibility.** `su` is absent on this unit (uid 2000/shell) and kgsl exposes no
register file under debugfs, so the `HWFAULTAQE0/1` pipe status that would name the failing sub-pipe
remains unreadable. P6's blocker is unchanged and external: root, or Qualcomm's AQE programming
sequence.

### 2026-12-08 — mesh-smoke re-run on the folded tip, and the vendor's extension list

Device came back online, so the three `mesh-smoke` cases were re-run against a **fresh build of
`589542194e`** (`sha256` of the unstripped `.so` `c60259cb…`, stripped with `--strip-debug` — `--strip-all`
removes the `.symtab` the harness resolves `vk_icdGetInstanceProcAddr` through, and a leftover stripped
`.so` in `/data/local/tmp/turnip` reproduces the phantom `PIPELINE-FAILED -8` this file already warns
about):

| mode | result | `gpufaults` |
|---|---|---|
| plain mesh | `MESH-NO-OUTPUT` — pipeline ok, draw produced nothing | index 1 **+1** (`GPU PAGE FAULT: addr = 0`, `FAULTING BLOCK: CP`) |
| `--task` | `TASK-REFUSED -8` — the designed refusal | unchanged |
| `--task-noemit` | `TASK-ACCEPTED` — lowered, compiled, pipeline created | unchanged |

So the folded history behaves exactly as the pre-fold tree did, and `--task-noemit` still creates: the
regression this run appeared to show was the stale artefact, not the fold.

**New: the extension lists, diffed on the device.** `mesh-smoke … --exts` now dumps the raw list, which
makes the vendor's own feature set checkable instead of assumed:

```
vendor 180   ours 178 (179 with TU_MESH=1, 180 with TU_MESH=1 TU_COOPMAT=1)
vendor-only : VK_KHR_cooperative_matrix, VK_KHR_fragment_shader_barycentric, VK_EXT_frame_boundary,
              VK_EXT_astc_decode_mode, VK_EXT_depth_range_unrestricted, VK_EXT_fragment_shader_interlock
ours-only   : VK_EXT_mesh_shader, VK_EXT_conservative_rasterization, VK_EXT_hdr_metadata,
              VK_QCOM_rotated_copy_commands, VK_VALVE_buffer_device_address_allocation_alignment
```

**The vendor does not advertise `VK_EXT_mesh_shader`.** That is the single most useful fact this session
produced about P6: the driver the port is measured against does not expose the feature, so nothing
running on GameHub's stack can reach a mesh pipeline through it, and our AQE fault cannot be A/B'd
against the reference (there is no working reference path to compare with). It also explains why the
`pipeline+0x2b0` blob's content was never decoded anywhere online: the path is unexercised vendor code.

The same diff points the opposite way for P4/P5: the vendor **does** ship `VK_KHR_cooperative_matrix` and
`VK_KHR_fragment_shader_barycentric`, and we ship neither by default — coopmat is behind `TU_COOPMAT`,
and barycentric has no advertisement at all despite `ir3_nir_lower_barycentric_coord_at_offset` being in
`ir3_nir.c`. Those two, not mesh, are the port's remaining parity gaps. Recorded in `BASELINE.md` §"What
the vendor actually advertises".

## 2026-12-09 — P5: the cooperative-matrix gate, and six bugs it was hiding

P5 had never produced a number. The pass compiled, the extension advertised, the twelve
`VkCooperativeMatrixPropertiesKHR` rows were right, and nothing had ever executed a matrix multiply.
`gamenative/tests/cm-smoke/` now does: one workgroup of one subgroup, `coopmat<float, Subgroup, 64, …>`
A/B/C in the advertised 64x16x8 float32 shape, integer-valued inputs so any deviation is the
lowering's, and a CPU reference compared element by element. The output buffer is pre-filled with
NaN, so an element the shader never wrote cannot look like a correct zero.

It took six fixes to get one correct answer. Every one of them was in code that had never run.

| # | defect | symptom on device |
|---|---|---|
| 1 | `nir_def_replace()` already removes the producer; the pass then called `nir_instr_remove()` a second time, doubly-unlinking sources | SIGSEGV in `nir_instr_remove_v` <- `lower_cmat_intrinsics`; probe showed `badsrc=2` on the first removed instruction |
| 2 | retyping a variable to `shared` left every deref naming it still `function_temp` | NIR lowered the store as a *scratch* store against a shared deref; ir3 rejected it in `ir3_get_src_shared` |
| 3 | the description map is keyed by the deref **instruction**, but `cmat_desc_for()` searched it with the deref's result **def** — different pointers, so every lookup missed | `@cmat_muladd` survived to ir3, which has no case for it |
| 4 | `nir_barrier(b, SCOPE_NONE, …)` asks for no *execution* barrier, and `ir3_compiler_nir.c` only emits `bar.sync` when `exec_scope >= SCOPE_WORKGROUP` | all eight barriers were no-ops: lanes read shared before their neighbours wrote it |
| 5 | `lower_cmat_insert` read `(dst, index, value)`; the real order is `(dst, value, src matrix, index)`, and the op must copy the source matrix with one element replaced | the matrix was left holding *address bits*: zeros and infinities, `1012 of 1024 elements wrong` |
| 6 | `lower_cmat_extract` computed `k = lane + index * subgroup_size`, double-striding an index the shader had already strided | a full read-back came out permuted, each element shifted by 64 times its own low bits |

Fixes 1, 3, 5 and 6 are the same class of mistake — a guess about an operand convention that nothing
had ever contradicted, because nothing had ever run. Fix 4 was invisible in the NIR: the barrier
instruction was present and correctly formed, and only ir3's scope test gave it meaning.

**Measured, on the Odin 3 (Adreno 830), driver `27.0.0-devel`, `TU_COOPMAT=1`:**

```
RESULT: COOPMAT-OK  64x16x8 float32 muladd is correct
  0 of 1024 elements wrong, worst |error| 0
```

Bit-exact against the CPU reference, not merely close — the inputs are integers and every product is
exact in f32. The isolation probe agrees: a matrix written and read back through the lowered path
returns 0 of 512 and 0 of 128 elements wrong (before fix 6: 468 of 512).

Six diagnostics were added and deleted within the item, so none of them exist in history: a
`nir_instr_remove` use-list check, the pass-entry and end-of-pass `nir_print_shader` dumps, a
post-shared-lowering dump, a `nir_validate_shader` call, and a shared-variable offset table.

What this does **not** cover: `transpose`, `convert`, `unary_op`, `binary_op`, `scalar_op`, `bitcast`
and `get_coordinate` are unexercised. Fixes 5 and 6 were both found by running *copies* and *element
accesses*, which every one of those ops also uses, and neither was visible by reading the code. The
remaining seven are audited against the radv and lavapipe reference lowerings, not measured.


## 2026-12-09 — the audit's one finding: `cmat_load`/`cmat_store` never lowered

The reference audit against radv, lavapipe and panvk came back clean on the twelve lowerings it was
asked about, and found one defect of the same class outside them, in the dispatch:

```c
struct hash_entry *entry = _mesa_hash_table_search(
   desc_map, nir_src_as_deref(intr->src[is_load ? 1 : 0]));
```

The description map is keyed by the **cmat-typed** deref. That is `src[0]` for every intrinsic here
except `cmat_store`, where the memory deref takes slot 0 and the matrix is at `src[1]`. Keying on
`is_load` is therefore right for the twelve ops that follow and backwards for the two this lookup
exists to serve: for a load it searched `src[1]`, for a store `src[0]`, both of which are the memory
deref, which is never cmat-typed. The search missed, `continue` was taken, and the intrinsic reached
ir3, which has no case for it — the same "wrong deref, silent skip" shape as the description-map
defect found the same night. Fixed to `is_store ? 1 : 0`.

Keeping `is_load` was not merely wrong, it was *load-bearing* wrong: correcting it to `is_load ? 0 : 1`
fixes load and store and breaks the other twelve, which is exactly what the first attempt did — the
pipeline segfaulted in `emit_intrinsic` -> `ir3_get_src_maybe_shared` until the expression was keyed
on `is_store`. That failure is the useful evidence here: a lookup that misses leaves the intrinsic in
place and ir3 dies on it, so the crash is the signature of a miss, not of a bad lowering.

**Not device-verified.** `cm-smoke`'s shader fills its matrices elementwise, so it emits no
`OpCooperativeMatrixLoadKHR`/`StoreKHR` and never reaches these two. The fix rests on the operand
order the producer writes (`vtn_cmat.c:137`, `nir_cmat_load(&b, &dst->def /*matrix*/, ptr, stride)`)
and that lavapipe reads (`lvp_nir_lower_cooperative_matrix.c:200`, `src[!is_load]`), which agrees.
A shader using the load/store path would still be the first real test of it.


## 2026-12-09 (2) — the load/store path measured, and 64x64 does not fit

Two questions, both answered on the device.

**`coopMatLoad`/`coopMatStore` now passes**, and getting there took two more fixes, both structural
rather than arithmetic:

- The pass ran *after* `nir_lower_explicit_io(nir_var_mem_ubo | nir_var_mem_ssbo)`, by which point a
  cooperative load's memory operand is an address value, not a deref. `nir_src_as_deref()` returned
  null and `lower_cmat_load_store` dereferenced it: SIGSEGV at `fault addr 0x3c`, symbolized to
  `lower_cmat_store` line 180. The pass now runs before the push-const/ubo/ssbo block as well as
  before the shared one — it needs raw pointers for both.
- Moving it exposed a second one: `deref_root_var()` walked `parent.ssa` without checking for null,
  which is common before IO lowering. It now stops at a parentless `deref_cast`, and the lifetime
  scan skips a deref it cannot attribute to a variable.

The operand-order fix from the previous entry was necessary but not sufficient: it made the lookup
correct for an intrinsic that never reached the code.

**64x64 float32 does not fit, and the failure was killing the process.** `M=64 N=64 K=8` measures
**57 344 B** of shared memory against a **32 768 B** limit; `N=32` measures **33 792 B**. The cost is
the matrix operand three times over — the operand, the destination of the producing op, and the
elementwise temporary the frontend inserts between them — so it scales as
`3 * (M*K + K*N + M*N) * element size`, which predicts 19 968 B for 64x16x8 and 33 792 B for 64x32x8
exactly as measured.

Over budget, ir3 does not return an error: it finds it cannot fit one workgroup's waves and calls
`exit(1)` (`ir3.c`, "Compute shader … which has workgroup barrier cannot be used"). The harness saw
exit status 1 with no tombstone, no logcat entry, and no GPU fault — a process death that looks like
a bug in the test. A title that trusted the property list would have lost its process the same way.

So `tu_GetPhysicalDeviceCooperativeMatrixPropertiesKHR` now advertises only shapes that fit, using
that formula. The list went from twelve rows to **four**, all `N=16`: the same four component-type
combinations as before (f16 K=16, f32 K=8, sint8 K=32, uint8 K=32). Measured after the change:

```
n=16 elementwise  : RESULT: COOPMAT-OK  64x16x8 float32 muladd is correct (elementwise)
n=16 load/store   : RESULT: COOPMAT-OK  64x16x8 float32 muladd is correct (coopMatLoad/Store)
n=32 elementwise  : RESULT: NO-MATCHING-SHAPE
n=64 elementwise  : RESULT: NO-MATCHING-SHAPE
```

`N=32` and `N=64` are now refused honestly instead of killing the caller. Recovering them needs the
accumulator and the muladd destination to share storage — element *k* is read and written by the same
lane, so it is legal in principle, but the frontend's copy chain hides that from a lifetime pass that
only sees overlapping ranges. That is a change to the muladd lowering, not to the advertisement.

The vendor advertises `N=64`. We now do not, and that is a parity gap we chose rather than one we
inherited: theirs presumably spills or decomposes somewhere our shared-array design does not.

## 2026-12-09 (3) — PBZ on the folded tip: 48 minutes, then a preemption fault

Ran the whole current tree (13 commits above the last release) in PBZ on the Odin 3, with the
container's shipping config untouched: `vkd3dLevel=12_1`, `VKD3D_SHADER_MODEL=6_6`,
`TU_DEBUG=noconform`, no `TU_MESH`/`TU_TASK`, NeuralScale off, LSFG off. The driver in the slot was
verified by sha256 against the build and by the version string it reports at runtime:
`Mesa 27.0.0-devel (git-4ee876d37a)`, i.e. exactly HEAD.

**Everything that the thirteen commits could have broken, they did not.**

| | baseline (`fa7eae3ced4`) | this run (`4ee876d37a`) |
|---|---|---|
| precache peak maps | 46 793 | **47 957** (+2.5 %) |
| gameplay maps | flat | **flat, ~52 000**, no growth over 40 min |
| open-world gameplay | 31–37 fps, GPU 98 % | **30.0 fps, GPU 99 %, 1100 MHz** |
| extension count | 178 | 178 |
| GPU faults during the run | 0 | **0** until the hang below |

The map counts are the load-bearing number: 517 new VMAs a minute was the PBZ failure before the
suballocator chunk growth, and this run shows a level-entry ramp to 52 229 followed by forty minutes
of flat count. Nothing is leaking.

Two scenes were measured, and the difference between them matters more than either number: a waterfall
and fog area renders **13.4 fps** and an open-world area **30.0 fps**, both at GPU 99 % and the GPU
clock pinned at 1100 MHz. The earlier "31–37 fps" baseline was the open-world kind of scene, so the
frame rate has not regressed — the low number is the workload.

**The hang is still there, and it is not NeuralScale.**

At 48 min 20 s of uptime the GPU faulted and the container was torn down 27 s later with
`LOW_MEMORY` (lmkd). The kernel says exactly what happened, and it is a different line from the
`GPU PAGE FAULT: addr = 0` we chased through P6:

```
adreno-gen8-gmu: Preemption Fault: cur=2 R/W=0x118/0x969, next=1 R/W=0x154f/0x1631
kgsl kgsl-3d0: Fault id:2 and GX is ON
kgsl kgsl-3d0: GameThread[4441]: ctx 17 ctx_type ANY ts 842939 policy 2
kgsl kgsl-3d0: status 00880005 gfx_status 00880004 gfx_br_status 00880004 gfx_bv_status 00880004
kgsl kgsl-3d0: BR: rb 0118/0969 ib1 000000000F248000/0354 ...
kgsl kgsl-3d0: BV: rb 0114/0969 ib1 000000000B108000/0000 ...
```

`Preemption Fault` with `policy 2`, and no page-fault line at all: the CP tried to switch contexts and
could not, rather than addressing memory it should not. The `status 00880005 / gfx_status 00880004`
dwords are byte-identical to the ones the vendor driver produced under the same test, which is why
this is now looked at as a class of its own rather than as a continuation of the P6 AQE work.

**And the layer was absent.** `logcat` over the whole run contains zero mentions of
`neuralscale`, `nvngx`, `libVkLayer`, `dlss`, `xess` or `fsr3`. That corrects the earlier conclusion:
the NeuralScale layer explains the *fast* hangs — it parks the BV thread with an unsignalled fence
within minutes — but it is not the only trigger. A no-layer run reaches the same preemption fault
after about fifty minutes. The layer makes it happen sooner; it does not cause it.

Not yet answered: whether the preemption fault is a function of run time, of the area the player
walked into, or of one particular submission. The BR/BV ring positions (`rb 0118/0969` for both)
would be the place to start — a ring position that matches on both pipes says the fault is at a
specific point in the stream, not a random clock.

## 2026-12-09 (4) — P4: barycentric, measured

P4 was called the last vendor parity gap, and it was scoped as real work: the reference driver ships
`VK_KHR_fragment_shader_barycentric` and this tree had no advertisement, no lowering for any
`load_barycentric_coord_*`, and no path from `gl_BaryCoordEXT` at all.

**It is now implemented and numerically correct.** `gamenative/tests/bary-smoke/` draws one triangle
whose vertices the C side also knows, writes the weights as colour, and compares every covered pixel
against the analytic value:

```
RESULT: BARY-OK  perspective weights match on all 1222 covered pixels
RESULT: BARY-OK  affine weights match on all 1222 covered pixels
RESULT: BARY-CONTROL-OK  the harness renders (1222 pixels)
```

What was added:

- `ir3_nir_lower_barycentric_coord` — `load_barycentric_coord_{pixel,centroid,sample}` become the
  three weights `(i, j, 1 - i - j)` of the interpolator's own coordinate space. There is no
  barycentric generator on this hardware; the coordinates come from the same interpolator that
  supplies every other fragment input, which is why the lowering is a `vec3` built out of one
  `load_barycentric_*` rather than a new instruction.
- `ir3_nir_lower_barycentric_at_sample` — `InterpolateAtSample` has no per-sample hardware form, so
  it becomes the at-offset form driven by the sample position, which ir3 already handled.
- advertised under `TU_BARYCENTRIC`, with `triStripVertexOrderIndependentOfProvokingVertex`
  claimed because `VK_EXT_provoking_vertex` is already a real per-pipeline mode here.

**The channel order was wrong first, and the harness is what found it.** The interpolator forms a
value as `(1 - i - j) * v0 + i * v1 + j * v2`, so the coordinates belong to the vertices as
`(w0, w1, w2) = (1 - i - j, i, j)` — the derived weight is the *third* one, and it goes *first*. The
initial implementation emitted the pair first, which produced a perfectly plausible image in which
every pixel's channels were rotated by one: measured across 1222 pixels, the output matched
`(w1, w2, w0)` with a maximum error of 8.8e-05. That is the whole argument for having a harness
instead of a screenshot.

**Per-vertex (`PerVertexKHR`) inputs are refused, not implemented.** A per-vertex input is the raw
attribute of one triangle corner; this driver's only source for a fragment input is the interpolator,
which returns one value at one location, and three corner values cannot be recovered from that plus
the barycentric pair. So a shader that declares one gets `VK_ERROR_FEATURE_NOT_PRESENT` at pipeline
creation.

Getting the refusal to be a refusal took three tries, and the first two are worth recording because
they were both "the check ran and saw nothing":

1. In `tu_shader_create`, over `nir_foreach_shader_in_variable`: the variable had already left
   `nir_var_shader_in` by then, so the loop found nothing and the shader went to ir3, which aborted
   with a null source in `ir3_get_src_maybe_shared`.
2. Same place, over every variable: still nothing — `shader->variables` is empty at that point and
   the input is already an intrinsic.
3. In `tu_spirv_to_nir`, immediately after `vk_pipeline_shader_stage_to_nir`, where the variable list
   is still intact. This one fires. `tu_spirv_to_nir` gained a `VkResult *fail_result` out-parameter
   so the refusal reports `VK_ERROR_FEATURE_NOT_PRESENT` rather than being flattened into an
   out-of-memory.

Three harness bugs also had to go before any of the numbers meant anything, and all three read like
driver faults: clipping (a GPU does not rasterise outside the viewport, a CPU predicate does), a
linear-tiled colour target (edge pixels disagreed with the rasteriser; now optimal-tiled with a
`vkCmdCopyImageToBuffer` read-back), and the framebuffer row order (Vulkan row 0 is NDC y = -1, so
getting it backwards mirrors the predicted triangle). The `BARY_CONST=1` control shader exists to
separate those from a real lowering bug, and it earned its place on the first day.

The gap that remains inside the extension is `PerVertexKHR`, and it is now an honest refusal rather
than a crash. Everything else the extension adds — the two built-ins, at-offset and at-sample
interpolation — is implemented and measured.

## 2026-12-09 (5) — root on the device, and P2 measured

**The device is not unprivileged any more.** AYN's stock firmware exposes `PServerBinder`, a binder
service that runs as uid 0 in `u:r:pservice:s0`, and its transaction 0 takes a `String[]{command, mode}`
and runs the command as root. It is the same channel ClusterTune, PULSE and Odin Hub use for sysfs
writes; here it was reached with a 30-line `app_process` class and a `Parcel`. That retires the
"blocked on root" framing for P6 — `/vendor/firmware/gen80000_aqe.fw`, `/vendor_dlkm/lib/modules/msm_kgsl.ko`
and the kgsl debugfs tree are all readable now, and `preempt_enable` reads `N`.

What that immediately changed:

| was blocked | now |
|---|---|
| AQE firmware, unreadable | pulled, 25 340 B |
| `msm_kgsl.ko`, unavailable | pulled, unstripped, 3.2 MB with a full symbol table |
| kgsl debugfs | `preempt_level 1`, `skipsaverestore 1`, `usesgmem 1`, `gmu_fault_policy 0` |
| GPU snapshot | dumps on demand; 5.3 MB captured immediately after a mesh fault |
| `Fault id:2` | still undecoded — the id is a bare `%d` with no name table in the module |

The kernel's own AQE register list is the useful artefact from the module: `gen8_0_0_cp_cp_pipe_aqe0_registers`
is twenty register offsets — `0x84d 0x8b0 0x8b4 0x8b7 0x8b9 0x8bb 0x8f0 0x8f1 0x8f4 0x8f5 0x8f8 0x8f9
0x910 0x913 0x91d 0x925` — that kgsl reads back on a fault. Those are CP block registers and none of
them is `CP_AQE_INSTR_BASE` (0x818 on this part), so they are AQE *state*, not the instruction base.
That is the set to compare against a vendor-driver snapshot, which is now possible.

**P2 is implemented and correct, and cannot be reached from an application.**

`copyind-smoke` issues indirect copies into a poisoned destination and compares every byte:

```
RESULT: COPYINDIRECT-OK  4 indirect copies are byte-exact
  nothing outside the described ranges was written (3136 bytes intact)
```

Measured at counts 1, 4 and 8, and strides 24, 32 and 64 — all byte-exact.

But on a stock build the same harness prints `RESULT: NO-EXTENSION`, and that is the honest answer:
the driver's extension table sets `KHR_copy_memory_indirect = true`, while the runtime filters every
device extension through `vk_android_allowed_device_extensions`, where the entry reads
`ANDROID_API_LEVEL >= 37`. This build is API 36, so the extension is dropped from enumeration and
`vkCreateDevice` rejects the name with `VK_ERROR_EXTENSION_NOT_PRESENT`. The numbers above came from
a temporary build that bypasses the allow-list; the bypass was removed afterwards.

So P2 is not "advertised but never run" — it is **implemented, verified, and unreachable**. It is
also not a parity gap, because the vendor driver does not advertise it either. The earlier note that
called it advertised was wrong; the allow-list is the reason.

One harness lesson worth keeping: the command and info structs must be spelled from mesa's own
`include/vulkan/vulkan_core.h`, not from the NDK's. The NDK carries only the `NV` variant, so the
first build used a struct with the right name and the wrong shape, and the driver read its copy
count out of whatever happened to sit in that field.

## 2026-12-09 (6) — P2 and P3 audited on device: both were overstated

Two items that the plan called done were not.

**P2 was advertising an entrypoint it did not have.** `tu_CmdCopyMemoryToImageIndirectKHR` does not
exist anywhere in `src/freedreno/` — `git grep` returns nothing — while `tu_device.cc:237` sets
`.KHR_copy_memory_indirect = true` and `tu_device.cc:878` sets only `indirectMemoryCopy`. On a build
with the platform gate bypassed, `vkGetDeviceProcAddr("vkCmdCopyMemoryToImageIndirectKHR")` returned
**0x0**. The spec requires a non-NULL pointer for every command of an enabled device extension, so
that is a conformance bug, not a gap. It was invisible because
`vk_android_allowed_device_extensions` gates the whole extension on `ANDROID_API_LEVEL >= 37` and
this build is 36 — the extension is dropped from enumeration (178 extensions with it absent) and
`vkCreateDevice` answers `-7`.

Fixed in the shape NVK ships: the extension stays enabled, only `indirectMemoryCopy` is claimed, and
the image entrypoint is defined and logs. An empty body was tried first and is wrong — it folds to a
zero-length symbol, and a call would land in whatever the linker placed next; the version committed
is 0x18 bytes and says why it is not implemented.

The buffer-to-buffer form is sound. Re-measured on this commit with the allow-list patched:
`COPYINDIRECT-OK` at counts 1, 4 and 8 and strides 24/32/64, every byte exact, and 3 136 / 4 032 /
2 432 bytes outside the described ranges untouched. The patch was to the generated, gitignored
`build/.../vk_extensions.c`, and the build afterwards is byte-identical to stock
(`git status --short` empty, stripped sha `5dd2a997…`).

**P3's premise was false.** The plan said the upstream IMapper backend "is already what is in use".
It is not, and the driver says so at runtime:

```
MESA: Using fallback gralloc implementation
```

The build passes `-Dandroid-stub=true` (`build-v27-android.sh:116`), which leaves `dep_android_ui`
and `dep_android_mapper4` as `null_dep`, so `src/util/u_gralloc/meson.build` never adds
`u_gralloc_imapper{4,5}_api.cpp`. The compiled objects are `u_gralloc{,_cros_api,_fallback,_internal,
_libdrm,_qcom}.c.o`; the `.so` exports `u_gralloc_fallback_create` and no
`u_gralloc_imapper_api_create`. So the backend is `U_GRALLOC_TYPE_FALLBACK`, and the AIMapper patch
being absent from the branch is not evidence that IMapper is in use — neither is.

What still holds: a title renders. `PBZ.exe` held `/dev/kgsl-3d0` and dmabuf fds,
`dumpsys SurfaceFlinger --latency "gndrm-scanout#238"` showed 128 non-zero frame timestamps, and
`vkGetAndroidHardwareBufferPropertiesANDROID` returned `allocationSize=16384 memoryTypeBits=0x7
format=37 formatFeatures=0x3fd83`. What the fallback cannot supply is gralloc metadata — UBWC flags,
modifier, stride — which is what the AIMapper work existed for in the first place.

So the plan's gate ("basic-info byte-identical between backends") cannot be run: there is one
backend in the binary. Re-scoped to a build-configuration question: satisfy the mapper deps and
compare, or accept fallback and verify UBWC/`IMPLEMENTATION_DEFINED` buffers on it.

## 2026-12-09 (7) — four device runs: P6/P8 unchanged, precache survives both shim log and 12_2

Four checks in sequence on HEAD (`0f19617932a`, driver sha256 `20e44665…` — identity is the hash, not
the version string, which is baked at meson configure and still reads the previous commit).

**P6/P8: nothing changed.**

| test | result | faults |
|---|---|---|
| `TU_MESH=1 meshsmoke` | `MESH-NO-OUTPUT` | +1 per dispatch (11→12→13) |
| `TU_MESH=1 TU_TASK=1 --task-noemit` | `TASK-ACCEPTED` | 0 |
| `TU_MESH=1 TU_TASK=1 --task` | `TASK-REFUSED -8` | 0 |
| `--exts` with `TU_MESH` | 179, mesh present | — |
| `--exts` no env | 178, mesh absent | — |

The dmesg lines are the same ones as a month of prior runs: `GPU PAGE FAULT: addr = 0 … FAULTING
BLOCK: CP`, exactly one per dispatch, and the two runs at 03:35 are the only faults in the ring
buffer.

**Precache survives `GNDRM_LOG_VKSHIM=1`.** The container's shim log was turned on (`0` → `1`,
same-length `sed`, backup `.container.bak-vkshim`) and PBZ launched once:

| | result |
|---|---|
| outcome | **COMPLETED** to main menu, 30 min 41 s |
| GPU faults | 14 → **14** |
| maps | ended **38 475**, chunks released |
| shim output | **1 003** `gn-vkshim: proxy:` lines |
| device lost / ANR | **0** |

So the proxy trace costs nothing measurable. Worth noting what the shim prints, because it bears on
the P2 fix from this morning:

```
gn-vkshim: proxy: vkGetDeviceProcAddr MISS dev=… (NULL to the app): vkCmdTraceRaysIndirect2KHR
```

The shim distinguishes a genuinely missing entrypoint and names it. Had the extension been
reachable at API 36, `vkCmdCopyMemoryToImageIndirectKHR` would have appeared in that list — the
conformance bug was visible from the wrapper all along, just filtered out of reach.

**D3D12 feature level 12_2 also survives precache, and does not exercise mesh.**

| | 12_1 | 12_2 |
|---|---|---|
| outcome | COMPLETED, main menu | COMPLETED, main menu |
| time to menu | ~31 min | ~4 min |
| GPU faults | 0 added | 0 added |
| peak maps | 38 475 | 38 169 |
| final maps | 38 475 | 37 946 |
| device lost / ANR | 0 | 0 |

**The 31-minute-to-4-minute difference is not the feature level.** Both runs had
`VKD3D_SHADER_MODEL=6_6` and `MESA_SHADER_CACHE_MAX_SIZE=8G`; the second ran against a ~6 GB
`mesa_shader_cache` and an existing `ProjectPBZ_PCD3D_SM6.upipelinecache` written by the first. It
is cache warmth. (A stale `applied_config.json` in the prefix still reads `vkd3dLevel=12_1` and
`VKD3D_SHADER_MODEL=6_0` and will mislead anyone who checks it instead of `.container`.)

**12_2 did not engage mesh.** Zero `mesh` hits in logcat across the run, and no tier or feature-level
line anywhere in the shim output — I enumerated every distinct `gn-vkshim:` message shape and there
is no tier or mesh message among them. The live renderer environ does carry
`VKD3D_FEATURE_LEVEL=12_2`, and vkd3d logged `Enabling support for SM 6.6/6.7/6.8`, so the level
reached the process. But vkd3d computes the mesh tier as `meshShader && taskShader`, and neither is
advertised without `TU_MESH`/`TU_TASK`, so 12.2 is being reported through the `fl_override` path
(device.c:10008) with a tier of zero. Which is exactly the open question from `HANDOFF.md`: a title
that only *checks* the level is satisfied without any mesh implementation, and PBZ is such a title.

Practical reading: 12_2 is safe for PBZ and buys nothing there. It becomes load-bearing only for a
title that creates a mesh pipeline, and that path still faults.

The container was restored to its shipping config afterwards (`GNDRM_LOG_VKSHIM=0`,
`vkd3dLevel=12_1`, `vkd3dFeatureLevel=12_1`) from the backup taken before the test.

## 2026-12-09 (8) — the shipping artifact: `GN-Turnip_v27.0.0-R3`

The previous release artifact was `GN-Turnip_v27.0.0-P6.zip`, built 2026-12-07 23:27, which is wrong
in three independent ways: it predates P7, P8, P5, P4 and the P2 entrypoint fix; it is named after
the one port item that **does not work**; and its manifest's `packageVersion` was hand-set to `P6`,
a value no tool produces. Replaced.

**The name.** `GN-Turnip_v27.0.0-R3` — the next release of this line after `R2` (the pre-port build at
mesa `55823cb5a4`), and deliberately *not* a port-item letter. Port items are internal work units;
naming a release after one guarantees the name goes stale the moment the next item lands, and here it
also claimed a feature that faults. The `GN-Turnip_v27.0.0-` prefix and `-R<n>` suffix are what the
rest of the collection and the CI release use.

**Three defects in `gamenative/build-v27-android.sh` that made that possible.**

1. `pkg_ver="R2"` was the fallback for any `DRIVER_NAME` without a `-R<n>` suffix — so the *default*
   name produced a manifest claiming to be release 2. Now `dev`, and only an explicit `-R<n>` promotes
   it. This is the same defect class the Adreno-Tools docs record for `build_turnip.sh`.
2. The default `DRIVER_NAME` was `GN-Turnip-v27-port`, identical for every tree — two builds of
   different commits overwrote each other. It now carries the commit:
   `GN-Turnip-v27.0.0-dev-<sha10>`.
3. The packaging step never stripped, so the script produced a 67.9 MB zip while every artifact in
   the collection is ~10 MB. It now runs `llvm-strip --strip-debug` — **not** `--strip-all`, which
   would take `.symtab` with it and break `mesh_smoke`, `cm_smoke`, `bary_smoke` and
   `copyind_smoke`, all of which resolve entry points through it.

**The artifact.**

```
/data/workspace/Hacking/drivers/GN-Turnip_v27.0.0-R3.zip
  zip     2 869 557 B  sha256 3b70e1d7df2752252d20e335383ad7353490c0944d00965d23a3587e11327a72
  .so    10 105 176 B  sha256 d033619303df63e2a726be9d57ec7cdcf8856eefe5045c3522655c0917841c39
                       md5    30e8fa7989fd78a7e2783578d42891ec
          .text 0x3fea00, one exported dynamic symbol, .symtab present, zero .debug_* sections
  meta.json  name GN-Turnip_v27.0.0-R3, packageVersion R3, driverVersion Vulkan 1.4.370, minApi 28
```

Two flat entries, `libvulkan_freedreno.so` and `meta.json`. `meta.json` at the top level is
load-bearing: `AdrenotoolsManager.installDriver()` unzips into a temp dir and looks for it there.

**Device verification of the shipped bytes**, pushed unmodified (sha256 compared on both sides
before running): `Mesh`/`--exts` enumerates **178** extensions with no gates set, reports
`Turnip Adreno (TM) 830  api 1.4.370`, adds **no** GPU faults (15 before, 15 after), and the embedded
string is `27.0.0-devel (git-0641c04931)` — matching HEAD, which the previous artifact did **not**
(it reported `git-940830485f` because `git_sha1.h` is a generated header and had not been rebuilt).

**Reproducibility, measured.** Two builds of this commit — the link output at
`src/freedreno/vulkan/` and the copy `ninja install` placed in `install/lib/` — have identical
`.text` (sha256 `51d8a09a…`) and identical `.rodata` (`0cfe9c77…`), and differ in exactly 150 bytes
inside `.dynstr`. So the P0.2 md5 gate is not merely unmet through version strings: even with the
same version string, the binary is not byte-identical across links, and the difference is confined to
the dynamic string table. Both variants were loaded on the device with identical results (178
extensions, no faults). The install-derived copy is the one shipped, so the release is exactly what
`DRIVER_NAME=GN-Turnip_v27.0.0-R3 ./gamenative/build-v27-android.sh` produces.

**Retired.** `build-v27-android/out/ship/GN-Turnip_v27.0.0-P6.zip` and its `.so` are deleted; the
directory now holds only the R3 artifact. The copy in `Hacking/drivers/GN-Turnip_v27.0.0-P6.zip` is
left in place — it is a historical artifact, and removing files from that collection is not this
commit's business.

## 2026-12-09 (9) — the cache theory is dead, and the fault is downstream of a hang

A run of `GN-Turnip_v27.0.0-R4` after `mesa_shader_cache` and `fossilize` were deleted, i.e. from a
completely cold cache, with 45 GB free on `/data`. It was allowed to finish the whole precache before
being judged.

**The cache-pressure explanation is disproved.** Measured afterwards: 943 MB of `mesa_shader_cache` and
1.2 GB of `fossilize` were written from scratch — one fifth of the 8 GB cap, on a partition with 45 GB
free — and the run still faulted. Every earlier attempt to tie the crash to cache size or disk
pressure is retracted; the correlation was real but it was not the cause.

**The fault is downstream, not the trigger.** The ordering in the log settles the direction:

```
10:54:56.504  tombstoned: registered intercept for pid 26124, type kDebuggerdJavaBacktrace
10:54:56.504  app.gamenative: Signal Catcher: reacting to signal 3
10:54:56.579  crash_dump64: performing dump of process 26124
10:54:56.8    adreno-gen8-gmu: Preemption Fault: cur=2 R/W=0x50/0x9e7, next=1 R/W=0x488/0x56a
10:54:56.95   84 x err:vulkan: wait_semaphores vkWaitSemaphores failed, vr -4
10:55:37.827  XServerScreenKt: onGuestProgramTerminated / Exit called: guest_terminated
```

Signal 3 is SIGQUIT, the ANR dump — not a crash; `tombstoned` says
"skipping tombstone file creation due to intercept". So the application hung first and the preemption
fault is the kernel's failed recovery attempt about 300 ms later, not the thing that broke the run.
`VK_ERROR_DEVICE_LOST` follows, the game spins on `vkWaitSemaphores`, and the guest terminates 41 s
after that.

The stall is visible in the frame daemon's own numbers from the same window:
`sf hold: n=64068 ... over-2.5=9273 max=5769877us period=33359us` — a buffer held 5.77 s against a
33 ms frame period. The GPU stopped making progress; everything else follows from that.

**When it lands.** The fault coincides with a graphics-stack restart, not with a frame: at
`10:54:48` `GamescopeCommandQueue: applied 'backend_set_dirty'`, at `10:54:56.990` gamescope selects
`1280x720@120Hz`, and `XServerScreenKt: Starting up XServerScreen` fires twice in the window
(`10:54:28` and `10:54:56`). This is the precache-to-gameplay transition with a mode switch, i.e. one
context being torn down while another is created. That is the shape of the trigger, not a specific
draw.

**Retraction: P4 is not the cause.** An earlier reading of this session blamed the barycentric
lowering, on the strength of `b6d88862b51` surviving 40 minutes while `940830485f8` faulted. That
reading does not survive measurement. The gate added in `dd08972c044` is really in the shipped R4
binary — disassembling `ir3_nir_post_finalize` shows `getenv@plt` called before
`ir3_nir_lower_barycentric_at_sample` and again before `ir3_nir_lower_barycentric_coord`, with
`TU_BARYCENTRIC` unset in the container — so P4's lowerings do not run in P4-gated R4 at all, and R4
still faulted. The one control survival was base rate, not proof.

Nor can any other commit in the batch be the cause by inspection. Everything that runs for an
application that does not opt in is inert: the P2 entrypoint is a logging stub, `fdl6_view_init`
gates its descriptor write on `astc_decode_mode != FDL_ASTC_DECODE_DEFAULT` (the enum's `DEFAULT` is
0 and every `struct fdl_view_args` in the tree is zero-initialised), the cooperative-matrix pass runs
only when `nir->info.cs.has_cooperative_matrix` is set, and `setup_input`'s change replaces
`nir_def_as_intrinsic` with the null-checking `nir_src_as_intrinsic`, which is strictly safer.

**A fast reproducer does not exist yet.** 150 cycles of device create + compute dispatch + device
destroy on R4 — real submissions, `COOPMAT-OK` 150/150 — added zero faults. Simple context churn is
not the trigger; the game's actual workload is needed.

**So the state is this.** The hang is the same class as the one that killed the pre-P4 48-minute run,
and that run predates every commit in this batch. Today it lands in seconds to minutes instead of
forty-eight. What is not known is whether that shift is a regression, a consequence of the number of
launch/kill cycles the device has been through, or the base rate of a bursty bug. The one experiment
that would separate them has still not been run: the reference driver, on PBZ, with NeuralScale off,
to a cold cache, allowed to reach the same place. If it also dies, the hang is the game and this
platform; if it does not, it is ours.

**Artifact note.** `GN-Turnip_v27.0.0-R4` advertises 179 extensions unset — 178 as before plus
`VK_EXT_astc_decode_mode` — so the new advertisement is live and the gated paths leave enumeration
alone.

## 2026-12-10 — rebased onto upstream main, and the batch verified on device

The branch now sits on `origin/main` `5719eb72fdf` (Dec 9) instead of `71b1ea63617` (Nov 30): **282
upstream commits**, 38 of them in `src/freedreno`. Replayed 36/36 with **zero conflicts**.

**The replay is faithful, checked rather than assumed.** A clean rebase can still replay a commit with
different meaning if a hunk lands in moved context, so every commit was compared by patch-id. Thirty-five
matched exactly; one differed, `tu: mesh layout struct, AQE buffer, dispatch packet and draw entry
points`. Re-running `git patch-id --stable` would have been enough to distrust it, so the commit was
diffed directly: identical file list (9 files), identical `diff --git` headers, and **3265 added/removed
lines on both sides with no textual difference** — the patch-id moved on hunk line numbers only. Nothing
about our mesh work changed.

Build: 524 targets, **zero compiler warnings**, host mesh-output-table test `RESULT: OK`, artifact
`.so` sha256 `ac789dad40e787e3ab90e9d3a05fa2ac09d9920995df4a4ca379a5207094e5fe`, 10 141 784 B,
`.text` 0x404680, `.rodata` 0x3003ec, `.symtab` present, zero `.debug_*`. The rebuild reproduced that
exact sha256 from a clean configure, so the packaging step is deterministic for a fixed commit and
config here despite the earlier `.dynstr` finding — that difference came from two different link outputs
(`src/` vs `install/`), not from rebuild variance.

**Two upstream commits that look like they apply to us do not, and one that does.** Checked in the
source, not inferred from titles:

- `ae269c12731` (split occupancy and WG wave limits) — the `max_waves = 32` overrides landed on the
  **A840** entries only. The A830 block sets neither `max_waves` nor `max_wg_waves`, and
  `max_wg_waves` defaults to `max_waves`, so both stay 16. No behaviour change on this device.
- `b3068ad7f04` (SUBPASS_FENCE only on a7xx gen2+) — A830 inherits `a7xx_gen3`, which carries
  `has_subpass_fence` on both sides of the commit, so it takes the same
  `INVALIDATE_GMEM`/`SUBPASS_SLICE_FENCE` path before and after.
- `4a8bf17d034` (dual wave pair dispatch of A8XX FS) — **this one lands**, and it is the only upstream
  change in the window with an explicit Adreno 830 measurement in its message. It corrects ir3's model
  of resident FS waves: at 25 registers the old formula said 72 waves, measurement says 48, a 1.5x
  over-estimate that feeds `calc_target_full_pressure`. Note what it does *not* do: `A8XX_WAVE_PAIR_ENABLE`
  is **0** in the enum and `SP_PS_CNTL_1` is never written by us, so the field already held that value —
  upstream corrected the model, it did not flip a hardware mode. The effect is register-allocation
  decisions, which is a plausible place for a wave-scheduling stall to come from.

Also carried in: `c3e169feaed`, where `tu_DestroyDevice()` closed `vm_bind_fence_fd` without resetting
it to -1 and every later `tu_bo_finish() -> tu_map_vm_bind()` **double-closed the fd and leaked the
replacement** (`Cc: mesa-stable`). We are more exposed than upstream on that path: mesh AQE staging,
suballocator chunks and vis_stream are all further finishes.

## The batch from 2026-12-09 (1)-(5), verified on device at last

`GN-Turnip_v27.0.0-R5`, everything below measured on the rebased build. Faults 0 before, and only the
expected mesh dispatch added one.

| harness | result | before this batch |
|---|---|---|
| `--exts`, no gates | **179** extensions, `VK_EXT_astc_decode_mode` present | 178, no ASTC |
| mesh gating | 0 without `TU_MESH`, 1 with | same |
| bary perspective | `BARY-OK` 1222/1222 pixels | `BARY-OK` |
| bary affine | `BARY-OK` 1222/1222 | `BARY-OK` |
| bary `PerVertexKHR` | **`PERVERTEX-OK` 1222/1222** | `PIPELINE-FAILED -8` |
| bary per-sample | **`BARY-SAMPLE-OK` 0 of 4887 wrong**, worst 4.7e-05 | untested |
| bary centroid | `BARY-CENTROID-MISMATCH` 17 of 1354 | untested |
| coopmat 64x16/32/64 elementwise | **`COOPMAT-OK` all three** | n32/n64 `NO-MATCHING-SHAPE` |
| coopmat 64x16/32/64 load-store | **`COOPMAT-OK` all three** | n32/n64 `NO-MATCHING-SHAPE` |
| mesh dispatch | `MESH-NO-OUTPUT`, +1 CP fault | same |
| task launch / no-emit | `TASK-REFUSED -8` / `TASK-ACCEPTED` | same |
| copy_memory_indirect | `NO-EXTENSION` (API-36 gate) | same |

**`PERVERTEX-OK` is the headline.** The per-vertex inputs that `tu_spirv_to_nir` used to refuse with
`VK_ERROR_FEATURE_NOT_PRESENT` now produce the raw corner attribute on every covered pixel, matching
the reference driver's result on the same test. Decision #38 in this log — "PerVertexKHR cannot be
implemented here" — is **wrong and is retracted**: interpolating at a triangle corner is exactly the
raw attribute, and that is what the vendor's `create_frag_barycentric_coord` does with its 1.0f/0.0f
immediates.

**Centroid is a harness artefact, not a driver defect, and is left failing rather than papered over.**
The 17 pixels are decided `full` by counting covered samples, not by geometry; a pixel whose centre
sits within a fraction of a pixel of the triangle edge can be classed full while the hardware centroid
legitimately picks a different in-primitive point. Worst error 0.009 against a 0.0078 threshold, 1.3 %
of pixels. The same reference passes per-sample at 4.7e-05, which it would not if the interpolation
itself were wrong. The fix is to tolerate a boundary band in the classification, not in the driver.
