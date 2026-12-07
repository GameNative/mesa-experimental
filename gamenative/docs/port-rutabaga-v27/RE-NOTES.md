> pin `Turnip-Rutabaga-v3 @ 781061c5` · status: living · verified 2026-12-06 · supersedes: —
> Paths written `Adreno-Tools-Drivers/...` live in that repository, not in this tree.

# RE notes for the remaining port items (P5, P6)

No source exists for GameHub's driver, so the only way forward on the two items that
`LOG.md` stops at is the binary. This file is the working record: which binary is
authoritative, what has already been decoded from it, and the exact next decodes.

## 1. Use this binary, and only this one

| path | md5 | size | what it is |
|---|---|---|---|
| `/data/workspace/Hacking/drivers/Turnip-Rutabaga-v3/libvulkan_freedreno.so` | `781061c5fbde0c349bf29726e5c77140` | 17 927 672 B | **the packaged artifact**, `Rutabaga-26.10.10`, the one every measurement in `Adreno-Tools-Drivers/docs/10`–`Adreno-Tools-Drivers/docs/80` was taken on |
| `Adreno-Tools-Drivers/docs/bin/rutabaga/libvulkan_freedreno.so` | `9955aeb772e6888fb87b17831dd0e9b6` | 17 880 808 B | a **different build** of the same driver, 46 864 B smaller |

Symbol addresses and sizes in this file are taken from the first one. Anything decoded
from the `Adreno-Tools-Drivers/docs/bin` copy must be re-checked: on the two files the same function does not
sit at the same address, and at least the suballocator decode in `Adreno-Tools-Drivers/docs/20` was done on the
copy. The `.so` also ships `meta.json` beside it, which is where the `driverVersion` in
`Adreno-Tools-Drivers/docs/10` comes from.

Method, unchanged from `Adreno-Tools-Drivers/docs/20`:

```sh
llvm-nm -C -S --defined-only libvulkan_freedreno.so       # address + size per symbol
llvm-readelf -S -W libvulkan_freedreno.so                 # section vaddr/offset map
```

`.rodata` has `vaddr == file offset` (both `0x4bf40`), so a `'r'` symbol's address *is* its
byte offset and a blob can be cut out with `dd`. `.text` does not (`vaddr 0x8e1040`,
`offset 0x8dd040`), so code addresses need the 0x10000 correction before touching the file.

## 2. P2 — decoded, and it differs from what we shipped

`copy_memory_indirect_spv` is **0xc00 = 3 072 bytes** of SPIR-V at `0xbdae0`. It
disassembles cleanly with `spirv-dis` and is the whole story of their implementation:

```
OpCapability Int64, PhysicalStorageBufferAddresses
OpMemoryModel PhysicalStorageBuffer64 GLSL450
OpEntryPoint GLCompute %main "main" %gl_LocalInvocationIndex
OpExecutionMode %main LocalSize 64 1 1
```

* push constants are **one `ulong`: `command_address`** — no count, no stride;
* the command struct is `{src_address, dst_address, size}`, each stored as **`v2uint`**
  (two `u32`) with `Aligned 4`, loaded and then `OpBitcast` to `ulong`;
* the body never reads `gl_WorkGroupID`: it converts `command_address` to a pointer, loads
  *that one* command, and copies it with `gl_LocalInvocationIndex`, stepping `offset` by
  **256 bytes** per iteration (64 lanes × 4 bytes), `OpULessThan offset < size`.

So their design is **one workgroup per command, one dispatch per command**, with the CPU
walking the list: `address = base + i * stride` per dispatch, stride handled host-side.
That is why the shader needs neither count nor stride, and why
`tu_get_copy_memory_indirect_pipeline(device, &pipeline, &layout)` has a `::key` symbol
next to it (0x18 B) — the pipeline/push-constant layout is keyed per configuration.

Ours (`2e2b6230797`) is the other legal shape: **one dispatch for the whole list**,
count and stride in 16 bytes of push constants, `gl_WorkGroupID` selecting the command.
Fewer submissions, one more push-constant word. Both are correct; theirs scales the
CPU-side submit count with `copyCount`, ours does not. Nothing here needs re-porting —
but if a title ever shows submit-bound behaviour, this is the knob.

## 3. P5 — what the binary says about cooperative matrix

```
0x9a8530  0x2880  tu_nir_lower_cooperative_matrix(nir_shader*)
0x98a994  0x02b0  tu_GetPhysicalDeviceCooperativeMatrixPropertiesKHR(...)
0xb7a218  0x018c  nir_lower_cooperative_matrix_flexible_dimensions   (upstream, inlined)
```

`strings` confirms they drive the same NIR contract we would:

```
cmat_muladd  cmat_bitcast  cmat_mov_transpose_nv  cmat_call_reduce_2x2  cmat_call_reduce_finish
glsl_type_is_cmat
```

`glsl_type_is_cmat` is a *compiler* helper, so their lowering is a NIR pass over the
`nir_intrinsic_cmat_*` set, not a backend pattern match — i.e. the design we would have
written, and the 10 368 B is the size of it.

**Decoded: the property table.** `tu_GetPhysicalDeviceCooperativeMatrixPropertiesKHR` (688 B)
does not enumerate a general matrix space, it emits **12 fixed entries** and returns early with
`propertyCount = 0` unless a device field equals `0x40` and a feature byte at
`physical_device + 0x1cc5` is set.

Each entry is one `VkCooperativeMatrixPropertiesKHR` (stride `0x38`, confirmed by
`umaddl x0, w3, w13(=0x38), x2`), written at fixed offsets:

| field | offset | value |
|---|---|---|
| sType / pNext | 0 / 8 | constant / NULL |
| M | 16 | **64** |
| N | 20 | from a 3-entry table at `0xbecc8` = **{64, 32, 16}** |
| K, AType, BType, CType | 24, 28, 32, 36 | one of four 16-byte constants |
| ResultType, saturatingAccumulation | 40, 44 | 8-byte constant |
| scope | 48 | **3** = `VK_SCOPE_SUBGROUP_KHR` |

The four type vectors, read straight out of `.rodata` and decoded as `VkComponentTypeKHR`
(`F16`=0, `F32`=1, `S8`=3, `U8`=7, `S32`=5):

```
q6 @0xaebb0  K=16  A=F16 B=F16 C=F32   + d1 Result=F32 sat=0
q0 @0xaebc0  K= 8  A=F32 B=F32 C=F32   + d1 Result=F32 sat=0
q2 @0xae580  K=32  A= S8 B= S8 C=S32   + d3 Result=S32 sat=1
q5 @0xaeda0  K=32  A= U8 B= U8 C=S32   + d4 Result=S32 sat=0
```

So the whole advertised surface is `M = 64`, `N ∈ {64, 32, 16}`, subgroup scope, with
F16/F32 and int8 (signed and unsigned, saturating and not) accumulate paths. **That bounds
the lowering**: no workgroup-scope matrices, no F64, no bf16, and `M` never varies — the
10 KB pass only ever has to handle those shapes.

```sh
llvm-objdump -d --start-address=0x98a994 --stop-address=0x98ac44 libvulkan_freedreno.so
# the .rodata vectors
python3 -c "import struct;d=open('libvulkan_freedreno.so','rb').read();print(struct.unpack_from('<4I',d,0xaebb0))"
```

## 4. P6 — a correction to `Adreno-Tools-Drivers/docs/20`, and the real target

`Adreno-Tools-Drivers/docs/20-differences.md` §3 says the mesh work carries "an embedded SPIR-V blob
(`a8xx_mesh_passthrough_vs`)". It does not:

```
0x0c1154  0x80  r  _ZL24a8xx_mesh_passthrough_vs
```

128 bytes in `.rodata`, **one non-zero byte** (offset 7 = `0x03`). It is not SPIR-V, has no
`0x07230203` magic and no instructions, so whatever it is — a placeholder object, a
serialized key — the passthrough vertex shader is **built at runtime**, not shipped as a
blob. That removes the one artefact the plan was going to lean on, and it means the AQE
metadata layout has to come out of the code, not out of a shader.

The decodes that can produce it, in order of expected yield. Addresses and sizes are from
the packaged binary:

| symbol | address | size |
|---|---|---|
| `tu_emit_mesh_dispatch_packet<(chip)8>` | `0x97ccb4` | `0x3f8` |
| `tu_mesh_draw_begin<(chip)8>` | `0x97c438` | `0x64c` |
| `tu_mesh_draw_end<(chip)8>` | `0x97d0ac` | `0x194` |
| `tu_emit_mesh_view_state<(chip)8>` | `0x97ca84` | `0x230` |
| `tu_nir_lower_mesh` | `0x9aca2c` | `0x1b84` |
| `lower_mesh_intrinsic` | `0x9ae5b0` | `0x199c` |
| `emit_mesh_aqe_metadata_init` | `0x9b1220` | `0x460` |
| `mesh_output_address` | `0x9b1bbc` | `0x1b8` |
| `mesh_aqe_workgroup_offset` | `0x9b1748` | `0x10c` |
| `mesh_aqe_pointer` / `task_aqe_pointer` | `0x9b1680` / `0x9b0bf0` | `0xc8` each |

1. **`tu_emit_mesh_dispatch_packet<(chip)8>`** — it builds the dispatch packet fields from
   `tu_mesh_shader_layout`; the immediate offsets it writes are the layout.
2. **`mesh_aqe_pointer` / `task_aqe_pointer` / `mesh_aqe_workgroup_offset`** — small
   helpers that compute field addresses; their `add`/`mov` immediates are the struct
   offsets we need.
3. **`emit_mesh_aqe_metadata_init`** (1 120 B) — writes the initial workgroup table; its
   immediate stores give the field order and count.
4. `tu_mesh_draw_begin<(chip)8>` (1 612 B) and `tu_mesh_draw_end` — how the table is
   consumed and how the passthrough draw is sized.

`mesh_shader_cache_abi`, which `Adreno-Tools-Drivers/docs/20` §3 also names, is real but is not a symbol of its
own: it is a function-local static UUID inside `tu_device_get_cache_uuid`
(`_ZZL24tu_device_get_cache_uuidP18tu_physical_devicePvE21mesh_shader_cache_abi`), i.e. the
mesh shader cache is separated by UUID, not by a separate cache object.

Recovering the layout is necessary but not sufficient: the passthrough VS must agree with
it, and that shader exists only as generated code, so it has to be re-derived from the
same offsets. That is the real cost of P6, and it is why the item is still open.

## 5. Standing rules for this RE work

- Decode against `Turnip-Rutabaga-v3`, never `Adreno-Tools-Drivers/docs/bin/rutabaga`; record which one a claim
  came from, the way `Adreno-Tools-Drivers/docs/20` does for the suballocator.
- `llvm-nm` first, disassembly second: symbol set and sizes settle "is this feature here"
  in one command, and several claims in `Adreno-Tools-Drivers/docs/20` were only wrong until the ELF was read.
- An extension *name string* is not an advertisement; `tu_*` entry points are.
- Write each decode into `LOG.md` with the command used, so a null result is repeatable.

## 6. What the P5 lowering has to be, now that the surface is bounded

The advertised surface from §3 is small enough to write a scalar lowering for, in this shape:

1. **Materialise each cooperative matrix in shared memory.** One `nir_variable` per cmat value,
   `M*K` (or `K*N`, `M*N`) elements of the component type, `nir_var_mem_shared`. This is the only
   representation that survives the cross-invocation traffic `muladd` needs without matrix hardware.
2. **One pass per intrinsic**, in the order the intrinsics appear: `construct`, `load`, `store`,
   `copy`, `bitcast`, `length`, `get_coordinate`, `extract`, `insert`, `transpose`, `convert`,
   then the arithmetic (`unary_op`, `binary_op`, `scalar_op`, `muladd`) and the `nir_cmat_call_instr`
   reduces. Each one is a loop over the element range with `nir_barrier` on both sides of anything
   that changes the shared array.
3. **`muladd` is the only hard one**: for each output element `(i, j)` assigned to this invocation,
   accumulate `sum_k A[i,k] * B[k,j]` by reading both operands from shared memory, then add `C`.
   With `M=64`, `N ∈ {64,32,16}` and `K` from the four rows in §3, the loop bound is a constant per
   pipeline, so the pass can fully unroll or keep it as a loop with a compile-time trip count.
4. **Advertise only what is lowered.** `indirectMemoryCopy`-style gating: the
   `VK_KHR_cooperative_matrix` feature stays off until every intrinsic in the list has a lowering
   and a device test shows the numbers.

The coordinate mapping is the part to get right first: `cmat_get_coordinate` is what tells an
invocation which elements it owns, and `construct`/`extract`/`insert` are defined in terms of it.
Get that wrong and every op after it is wrong in a way that still compiles.

## 7. P6 — the first decode, and what it rules out

`tu_emit_mesh_dispatch_packet<(chip)8>` (`0x97ccb4`, `0x3f8`) reads `tu_mesh_shader_layout` bytes at
**`+0x4b` and `+0x4c`** and otherwise works on `tu_cs` fields (`+0x8`/`+0x18` size arithmetic,
`+0x10` a pointer) — i.e. it sizes and emits the packet, it does not describe the table.

`mesh_aqe_workgroup_offset(nir_builder*, unsigned)` (`0x9b1748`) builds a NIR intrinsic with opcode
**`0x2f0` (752)** and inserts it, rather than adding an immediate to a base pointer. So the AQE
offsets live in the **shader** side (`emit_mesh_aqe_metadata_init` and the intrinsic's numbering),
not in a C-side struct the dispatch packet could mirror.

Consequence for the port: the table layout has to be recovered from the *pairs* —
`emit_mesh_aqe_metadata_init` writing fields and `mesh_aqe_pointer`/`mesh_output_address` reading
them — and the two must be decoded together. Decoding either alone gives offsets without a subject.

## 8. The representation, and why it changes the P5 plan for the better

Reading the SPIR-V side answers the question the lowering design depended on:
`src/compiler/spirv/vtn_cmat.c` shows that a cooperative matrix in NIR is **not** an SSA vector —
every `OpCooperativeMatrix*` operand and result is a `nir_deref_instr` to a *local variable* whose
type is a cmat type (`glsl_type_is_cmat`, `vtn_create_cmat_temporary` → `nir_local_variable_create`).

That is the good case for a scalar implementation: the matrix already lives in a variable, so the
lowering does not have to invent an SSA-to-memory conversion. It retypes each cmat variable to a
shared-memory array of `rows * cols` elements, rewrites the derefs, and then each intrinsic becomes a
loop over that array with barriers between ops — which is exactly the design in §6, now with the
piece that made it look expensive removed.

`vtn_cmat.c` is also where the element↔invocation mapping is defined (it builds `cmat_get_coordinate`
and the construct/extract/insert paths), so it is the file to read before the first commit of the
pass: the mapping has to be copied from there, not invented.
