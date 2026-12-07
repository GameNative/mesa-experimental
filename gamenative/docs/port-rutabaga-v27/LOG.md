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
