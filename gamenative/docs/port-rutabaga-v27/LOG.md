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
