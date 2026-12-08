> pin `Turnip-Rutabaga-v3 @ libvulkan_freedreno.so` md5 `781061c5fbde0c349bf29726e5c77140`, 17 927 672 bytes
> status: first pass · every claim tagged CERTAIN (instruction quoted) or INFERRED
> Paths written `Adreno-Tools-Drivers/...` live in that repository, not in this tree.

# P6 — AQE mesh metadata: what is in the table, who writes it, who reads it

This is the reference for the per-workgroup metadata that rutabaga's mesh emulation ("AQE") uses,
recovered from the packaged `.so` only. Upstream source was **not** available: `gitlab.freedesktop.org`
serves an Anubis challenge to this host and the local Mesa tree (`Projects/mesa`, branch
`rutabaga-27.0.0`) predates mesh support — it has no `tu_mesh*` file and no `AQE` symbol anywhere in
`src/freedreno/vulkan`. So nothing below is copied from source; the build tree named in the binary's own
strings is `../mesa-witcher3-hdr/src/freedreno/...` (see `.rodata` 0x6d3af), i.e. a tree this host does
not have.

Ranges disassembled (all `llvm-objdump -d --no-show-raw-insn`, prefixes `LC_ALL=C`):

| symbol | address | size |
|---|---|---|
| `emit_mesh_aqe_metadata_init(nir_builder*, tu_mesh_shader_layout const*, nir_def*)` | 0x9b1220 | 0x460 |
| `mesh_aqe_pointer(nir_builder*, unsigned)` | 0x9b1680 | 0xc8 |
| `mesh_aqe_workgroup_offset(nir_builder*, unsigned)` | 0x9b1748 | 0x10c |
| `task_aqe_pointer(nir_builder*, unsigned)` | 0x9b0bf0 | 0xc8 |
| `aqe_global_workgroup_index(nir_builder*, nir_def*)` | 0x9b0230 | 0x178 |
| `mesh_output_address(...)` | 0x9b1bbc | 0x1b8 |
| `tu_nir_lower_mesh` | 0x9aca2c | 0x1b84 |
| `lower_mesh_intrinsic` | 0x9ae5b0 | 0x199c |
| `tu_mesh_draw_begin<(chip)8>` | 0x97c438 | 0x64c |
| `tu_emit_mesh_dispatch_packet<(chip)8>` | 0x97ccb4 | 0x3f8 |
| `tu_mesh_draw_end<(chip)8>` | 0x97d0ac | 0x194 |

Two helpers make the listing readable and were used throughout; both are cheap to redo:

```
# nir_intrinsic_op / nir_op name for an immediate
#   nir_intrinsic_infos @ 0xd3cad8, stride 0x88, name at record+0
#     (nm: "nir_intrinsic_infos"), verified against 366=load_deref, 343=load_const_ir3,
#     752=load_workgroup_id, 874=store_global_offset, 627=load_shared
#   nir_op_infos @ 0xd36868, stride 0x38, name at record+0
#     (nm: "nir_op_infos"), verified against 256=iadd, 396=uge, 286=imul, 300=ior
# struct offsets used to decode: nir_def.bit_size=+0x15 num_components=+0x14,
#   nir_intrinsic_instr: def=+0x20, intrinsic=+0x38, num_components=+0x3c,
#   const_index[0]=+0x40, name=+0x68, src[0]=+0x70 (0x20 bytes each, .ssa at +0x18)
#   nir_intrinsic_info: index_map[] starts at +0x23 (enum order: BASE=0, WRITE_MASK=1,
#   ACCESS=19, ALIGN_MUL=22, ALIGN_OFFSET=23, OFFSET_SHIFT=24)
```

---

## 0. The model in one page

**CERTAIN, high level.** There is one GPU buffer for all of this, a `tu_bo` created on demand on
`tu_device`, and the mesh/task shaders write per-workgroup records into it through three 64-bit base
pointers that the driver places in the shader's constant file. The draw path also emits one Type-7
"opcode 0x7a" packet per view that tells the CP/AQE where the same buffer's regions are.

```
device->[0x27d0]  = tu_bo "mesh_aqe_memory", size 0x02073000
                    (0x97c474 ldr x8,[x21,#0x27d0]; 0x97c4c0/e0 size; 0x76c56 = name)

shader const file:  c0, c1   = u32 pair used by aqe_global_workgroup_index   (0x9b02dc/0x9b0364)
                    c8|c9    = u64 table-8  base   (mesh prim metadata)      (0x9b1534 -> "8")
                    c10|c11  = u64 table-10 base   (per-wg u32 count)        (0x9afac4 -> "10")
                    c12|c13  = u64 table-12 base   (per-wg 32-byte bitmap)   (0x9ae91c -> "12")
```

Three per-workgroup tables, each selected by the constant-file slot passed to `mesh_aqe_pointer`:

| table | base | per-workgroup stride | element | written by | read by |
|---|---|---|---|---|---|
| **T8** primitive metadata | `c8` | `layout[0x8]` **per record**, block = `layout[0x8]*layout[0x38]` per workgroup | u16 at record offset `C` (see §4) | `emit_mesh_aqe_metadata_init` (zero fill), `lower_mesh_intrinsic` (bit-field RMW) | same shader (`load_global_offset` 16-bit), then the AQE/CP |
| **T10** workgroup counter | `c10` | 4 | u32 | `lower_mesh_intrinsic` (0x9afbb4) | the AQE/CP |
| **T12** per-workgroup bitmap | `c12` | 0x20 | 256 bits, 4-byte atomic granularity | `global_atomic` in `lower_mesh_intrinsic` (0x9ae9b0) | same shader (channel/`iand`/`ishl` rewrite at 0x9aed20-0x9aed40) |

The record layout inside T8 is *not* a C struct in the binary — it is a byte offset computed as
`index * layout[0x8] + C`, with `C` an immediate the shader builds itself. Everything the shader
touches in T8 is a 16-bit field.

---

## 1. The AQE buffer: `mesh_aqe_memory`

**CERTAIN.** `tu_mesh_draw_begin` creates it lazily under a device mutex and zeroes it:

| what | instruction |
|---|---|
| mutex | 0x97c44c `mov w23,#0x2a08`, 0x97c464 `add x0,x21,x23`, 0x97c470 `bl mtx_lock` |
| BO slot | 0x97c474 `ldr x8,[x21,#0x27d0]`, 0x97c478 `cbz x8,` |
| size `0x02073000` | 0x97c4c0 `mov w3,#0x3000`, 0x97c4d0 `movk w3,#0x207, lsl #16` |
| alloc flags 7 / 9 | 0x97c4d8 `mov w5,#0x7`, 0x97c4dc `mov w6,#0x9` |
| name | 0x97c4e4 `adrp x8,0x76000`, 0x97c4e8 `add x8,x8,#0xc56` → .rodata **0x76c56 = "mesh_aqe_memory"** |
| explicit iova = size | `tu_bo_init_new_explicit_iova(device, &dev->[0x27d0], NULL, size, 7, 9, NULL, name)` at 0x97c4f0 |
| map + zero | 0x97c504 `bl tu_bo_map`; 0x97c9e0 `memset(bo->map, 0, 0x2073000)` |
| gpuaddr field | `bo+0x10` (0x97cf34 `ldr x11,[x15,#0x10]`, x15 = *(device+0x27d0)) |

Regions inside that buffer, recovered from the immediates the dispatch packet adds to
`bo->gpuaddr` (all in `tu_emit_mesh_dispatch_packet`; the base is `x11 = *(bo+0x10)`, 0x97cf34):

| offset | immediate(s) | note |
|---|---|---|
| `+0x01068000` | 0x97cf6c `mov w13,#0x8000` + 0x97cf78 `movk w13,#0x106, lsl #16` | INFERRED: address region A |
| `+0x01800000` | 0x97cf70 `mov w14,#0x1800000` | INFERRED: region B (start) |
| `+0x01850000` | 0x97cfa4 `mov w10,#0x1850000` | INFERRED: region C |
| `+0x02050000` | 0x97cfb4 `mov w12,#0x2050000` | INFERRED: region D |
| `+0x02053000` + `(w7&1)<<16` | 0x97cf0c `mov w14,#0x3000` + 0x97cf10 `movk w14,#0x205,lsl16` + 0x97cf20 `add w14,w14,w7,lsl #16` | INFERRED: per-view region E, 2 × 64 KiB |
| `+0x02073000` | BO size | end |

`w7` is `param7`, and `tu_CmdDrawMeshTasksEXT` passes exactly `iteration & 1`
(0x94a128 `and w7,w26,#0x1` inside a "iterate set bits of the view mask" loop), so region E is
double-buffered *per view index parity*, not per view. INFERRED: it is the per-view AQE state copy.

---

## 2. `tu_mesh_shader_layout` — the contract

**CERTAIN: `sizeof(layout) == 0x258`** (`memset(layout, 0, 0x258)` at 0x9ad480-0x9ad484). The struct is
a compile-time product: `tu_compile_shaders` allocates it on the stack, passes it to
`tu_nir_lower_mesh` (0xa0c25c, layout at `sp+0x60+0x1088`), which fills most of it, and the draw path
reads it back later.

Writers are in `tu_nir_lower_mesh` (0x9ad480-0x9ad6e0) unless noted. Readers are the draw path
(`tu_emit_mesh_dispatch_packet`, `tu_mesh_draw_begin`) and the shader-side emitters
(`emit_mesh_aqe_metadata_init`, `lower_mesh_intrinsic`, `mesh_output_address`).

| off | width | writer (addr) | value written | readers | name (best guess) | conf |
|---|---|---|---|---|---|---|
| 0x00 | u32 | 0x9ad614 `str w1,[x28]` | `align64(shader->[0x16c] + 0x3f)`, computed 0x9ad600-0x9ad60c | — | region size / total | CERTAIN value, INFERRED name |
| 0x04 | u32 | 0x9ad63c `stp w1,w3,[x28,#0x4]` | same `w1` as +0x00 | — | duplicate of +0x00 | CERTAIN |
| 0x08 | u32 | 0x9ad63c (second half of stp) | `DRAW_REGS[0xea4/4 + shader->[0x1b8]]` — table at 0xc0000+0xea4, indexed at 0x9ad628-0x9ad62c | **every T8 stride term**: 0x9b13f4, 0x9aec74, 0x9af428, 0x9af838 | per-record stride in T8 | CERTAIN access, INFERRED name (`record_stride`) |
| 0x0c | u32 | 0x9ad654 `str w2,[x28,#0xc]` | `align64((shader->[0x16c]+0x3f|0x3e) + w3*shader->[0x1b6])` (0x9ad600-0x9ad650) | 0x9b1c20 (mesh_output_address, as a base) | next region offset | CERTAIN |
| 0x10 | u32 | (not in the analysed range) | — | 0x97ce9c (`ldr w13,[x2,#0x10]`, multiplied by +0x34) | workgroup count X? | INFERRED |
| 0x18 | u32 | — | — | 0x97cea0 (multiplied by +0x38) | workgroup count Y? | INFERRED |
| 0x2c | u32 | — | — | 0x9ae190 (`ldr w19,[x28,#0x2c]` when `layout[0x55]==1`) | count A | INFERRED |
| 0x34 | u32 | 0x9ad61c `str w13,[x28,#0x34]`, from `shader->[0x1b4]` (u16) | | 0x97ce98 (× +0x10) | local size X? | INFERRED |
| 0x38 | u32 | 0x9ad620 `str w12,[x28,#0x38]`, from `shader->[0x1b6]` (u16) | | 0x97ce98 (× +0x18), **and every T8 block term** 0x9b13f0/0x9aec70/0x9af424/0x9af834 | records per workgroup in T8 (`max_prims`) | CERTAIN access, INFERRED name |
| 0x3c | u32 | — | — | 0x9ae1c0 (`ldr w19,[x28,#0x3c]`, the `layout[0x55]!=1` path) | count B | INFERRED |
| 0x40 | u32 | — | — | 0x9ae1f0 → passed as the 3rd arg of `emit_mesh_aqe_metadata_init` (0x9ae41c `mov x2,x27`) | count C = loop bound | INFERRED |
| 0x44 | u8 | 0x9ad64c `strb w2,[x28,#0x44]` | `(0x300000201 >> (8 * shader->[0x1b8])) & 0xff` → **{1,2,0,3}** (0x9ad628-0x9ad64c) | 0x9b1224, 0x9aec98, 0x9af44c, 0x97cfec | selector for the T8 field offset `C` = `(v==1)?6:2*v` | CERTAIN value, INFERRED name (`fmt_class`) |
| 0x45 | u8 | 0x9ad754 region (ten `strb` between 0x9ad754-0x9ad7xx) | — | 0x97cff8 (`ldrb w9,[x2,#0x45]`, multiplied by +0x38) | count/size | INFERRED |
| 0x46 | u8 | 0x9ad698 | — | 0x97cec4 (bool), 0x9aec? (as `w28==0x16` selector at 0x9af4d8) | flag | INFERRED |
| 0x47 | u8 | 0x9adb14 | — | — | flag | INFERRED |
| 0x48 | u8 | 0x9adb3c | — | — | flag | INFERRED |
| 0x49 | u16 | 0x9ad494 `sturh w8(0xffff),[x28,#0x49]` | 0xffff | — | sentinel | CERTAIN |
| 0x4b | u8 | 0x9ad500 `strb w13`, re-written 0x9ad5e4 | mask `~(-1 << bits)` (bits = `ubfx(*(shader+0x190),4,4)`), and a second combined mask | **0x97ccb8** (`ldrb w8,[x2,#0x4b]` — first thing the packet does) | "has 16-bit outputs" style flag / mask | CERTAIN access, INFERRED name |
| 0x4c | u8 | 0x9ad584 `strb w12,[x28,#0x4c]` | mask from `ubfx(*(shader+0x190),8,4)` and `(…,4,4)` (0x9ad504-0x9ad540) | **0x97cd20** (`ldrb w8,[x2,#0x4c]`) | mask | CERTAIN access |
| 0x4d..0x50 | u8 | 0x9ad4a0, 0x9ad4ac, 0x9ad4b0, 0x9ad4bc | bools from `sp+0x284/0x288/0x28c` and `w19` | 0x97ce54, 0x97ce6c, 0x97ce74, 0x97ce7c — all OR'd into the packet flag word | feature bits | CERTAIN access |
| 0x51,0x52 | u8 | 0x9ad4bc, 0x9ad4c4 | bools | 0x97ce84, and `mesh_output_address` (index_map offsets 0x23+0x2f / 0x23+0x0a) | feature bits | CERTAIN access |
| 0x53,0x54 | u8 | 0x9ad4e0, 0x9ad4ec | `ubfx(*(shader+0xa0),17,1)`, `ubfx(*(shader+0xa4),18,1)` | 0x97ce8c, 0x97d078 | feature bits | CERTAIN |
| 0x55 | u8 | (written outside the analysed range; 0x9aeb38 writes it in `lower_mesh_intrinsic`) | bool | 0x9ae180 (`cmp w8,#1`) — selects count source | flag | CERTAIN access |
| 0x56 | u8 | 0x9afd04 | bool | 0x9adc78 | flag | CERTAIN access |
| 0x57..0x157 | bytes | 0x9ad548-0x9ad59c, `str q2` with `q2 = -1` | all `0xff` | — | "invalid entry" table, byte sized | CERTAIN |
| 0x158 | u16[64] | pre-filled `0xffff` (0x9ad574-0x9ad59c), then written by `strh` at 0x9adb58 / 0x9adba4 (+0x158, +0x170) | per-output-location offset | 0x9b1c34 `ldrh w9,[x11,x9,lsl #1]` in `mesh_output_address` (x11 = layout+0x158 when `flag==0`) | per-location byte offset table (mesh) | CERTAIN access, INFERRED name |
| 0x1d8 | u16[64] | pre-filled `0xffff`, `strh` at 0x9ad6e0 | read back 0x9ad6d0 `ldrsh` | 0x9b1c34 with x11 = layout+0x1d8 (`flag==1`) | same table for the task stage | CERTAIN access |
| 0x1d8+0x80 = 0x258 | — | | | | end of struct | CERTAIN |

Confidence note: the *accesses* (offset, width, which function) in this table are certain — each has the
quoted instruction. The *names* are mostly guesses; the only ones I would defend are `+0x8` (a stride
multiplier on every T8 access), `+0x38` (a multiplier that turns a workgroup index into a record index),
and `+0x158`/`+0x1d8` (u16 arrays indexed by an output location, used to build output addresses).

---

## 3. The two AQE helper functions (the "who")

`mesh_aqe_pointer(b, slot)` — 0x9b1680..0x9b1748. CERTAIN, fully decoded:

```
0x9b16a4  nir_load_const_instr_create(shader, 1, 32)      -> u32 0
0x9b16d0  nir_intrinsic_instr_create(shader, 343 /*load_const_ir3*/)
0x9b16f0  nir_def_init(&def, instr, 2, 32)                -> 2 x 32 = one u64
0x9b1724  str w20,[x8,#0x3c]      ; const_index[index_map[BASE]-1] = slot   (info+0x23)
0x9b1744  tail-call nir_build_alu1(b, 332 /*pack_64_2x32*/, def)
```

So `mesh_aqe_pointer` is literally `(u64)load_const_ir3(slot)` — a 64-bit pointer fetched from
constant registers. `task_aqe_pointer` (0x9b0bf0) is byte-for-byte the same shape with a caller-supplied
slot (0x9b0c94 `str w20,[x8,#0x3c]`).

`mesh_aqe_workgroup_offset(b, stride)` — 0x9b1748..0x9b1854. CERTAIN:

```
0x9b175c  nir_intrinsic_instr_create(shader, 752 /*load_workgroup_id*/)
0x9b1784  nir_def_init(&def, instr, 3, 32)                -> uvec3
0x9b1794  ldrb w8,[x22,#0x34]  ; num_components == 1 ? take the value directly
0x9b17ec  otherwise nir_alu_instr_create(shader, 318 /*mov*/), nir_def_init(...,1,bits)
0x9b1804  src[0] = the uvec3                            -> component 0, i.e. wgid.x
0x9b1848  tail-call nir_imul_imm(b, that, stride)
```

Result: **`wgid.x * stride`, a scalar u32** (not a vec3). That resolves the apparent mismatch with the
scalar `iadd`s in the callers: every caller's `iadd(vec3, scalar)` never happens, because this helper
narrows to one component (the `mov` at 0x9b17ec has `num_components=1`, 0x9b17f8 `mov w2,#0x1`).

`aqe_global_workgroup_index(b, x)` — 0x9b0230..0x9b03a8. CERTAIN:

```
a = load_const_ir3(0)   (0x9b02dc  str wzr,...  -> base 0)
c = load_const_ir3(1)   (0x9b0364  str w25(=1),... -> base 1)
return iadd(imul(c, a), x)                       (0x9b0378 op 286=imul, 0x9b03a4 op 256=iadd)
```

i.e. `c1 * c0 + x`. INFERRED: `c0` is a row stride (workgroups in the grid row) and the callers add a
per-axis index, giving a linear workgroup index. Callers: 0x9abe60, 0x9aee74, 0x9af23c.

---

## 4. Table 8 — the per-primitive metadata

### 4.1 Index arithmetic (CERTAIN)

Two independent sites compute the same address, which is what makes it trustworthy:

```
0x9aec70  ldr w8,[x21,#0x38]        ; layout[0x38]
0x9aec74  ldr w9,[x21,#0x8]         ; layout[0x8]
0x9aec7c  mul w1, w9, w8            ; stride * layout[0x38]
0x9aec80  bl mesh_aqe_workgroup_offset   -> wgid.x * (stride*layout[0x38])
0x9aec88  ldr w2,[x21,#0x8]
0x9aec94  bl nir_imul_imm(x22, layout[0x8])    -> idx * stride
0x9aec98  ldrb w8,[x21,#0x44]
0x9aecb4  bl nir_iadd_imm(..., (v==1)?6:2*v)  -> + C
0x9aecc8  bl nir_build_alu2(256 /*iadd*/)     -> offset
0x9aecd8  bl mesh_aqe_pointer(8)              -> base
```

and the same in `emit_mesh_aqe_metadata_init` at 0x9b13f0-0x9b1510, and at 0x9af424-0x9af48c,
0x9af834-0x9af890.

**Address of a T8 field:**

```
byte = base8
     + (wgid.x * layout[0x38] + i) * layout[0x8]     // record index * record stride
     + C                                             // C = (layout[0x44]==1) ? 6 : 2*layout[0x44]
```

with **`layout[0x8]` the per-record stride** and **`layout[0x38]` the number of records per workgroup**.
Both are u32 fields of the layout (§2), and `layout[0x38]` comes from a 16-bit field of the shader
(`shader->[0x1b6]` at 0x9ad620).

INFERRED: `i` is a primitive index inside the workgroup's emission (the bound in the init loop is the
lowered intrinsic's `src[1]`, 0x9afab0 `ldr x2,[x20,#0xa8]`, which is the primitive count argument).

### 4.2 What is in the record (CERTAIN accesses, INFERRED semantics)

Only two access patterns exist, both 16-bit, both at `+C`:

**(a) zero-fill** — `emit_mesh_aqe_metadata_init`, whole function:

```
0x9b12c8  nir_push_loop
0x9b12dc  deref of a local named "aqe_metadata_primitive"   (.rodata 0x5b45c, type glsl_uint @0x88d5a0)
0x9b1300  n = load_deref(var)                                (op 366)
0x9b13bc  nir_build_alu2(396 /*uge*/, n, limit)  ; 0x9b13c8 push_if ; 0x9b13d4 jump(3)  -> break
0x9b1400  wgid.x * (layout[0x8]*layout[0x38])
0x9b1414  n * layout[0x8]
0x9b14d8  + C
0x9b14f0  iadd
0x9b1508  nir_load_const_instr_create(shader, 1, 16)  ; 16-bit zero
0x9b1538  mesh_aqe_pointer(8)
0x9b1544  nir_intrinsic_instr_create(shader, 874 /*store_global_offset*/)  (call at 0x9b154c)
0x9b1594-0x9b15e4  const_index[] patch: base=0, write_mask=~0, access=4, align_mul=2,
                   align_offset=0, offset_shift=0  (all six via *info->index_map[..])
0x9b1574  src[0].ssa = the u16 zero      (stp xzr,x26,[x0,#0x80])
0x9b157c  src[1].ssa = base8             (stp xzr,x25,[x0,#0xa0])
0x9b1584  src[2].ssa = the computed offset (stp xzr,x24,[x0,#0xc0])
0x9b1640  n = n + 1  ; 0x9b1654 store_var ; 0x9b167c nir_pop_loop
```

So the "init" pass writes a **16-bit zero** at `base8 + (wgid*layout[0x38] + i)*layout[0x8] + C` for
`i = 0 .. limit-1`, one per iteration, with `align_mul=2` (2-byte alignment) and
`write_mask = ~0` (all ones — the mask is derived from the *loop counter's* bit size, 0x9b15ec
`ldrb w2,[x23,#0x35]`, not from the stored value; that is a quirk worth reproducing literally).

**(b) 4-bit field RMW** — `lower_mesh_intrinsic`, the "write output" intrinsic:

```
0x9aecfc  nir_build_load_global_offset(b, 1, 16, base8, offset)   ; u16 load
0x9aed20  nir_channel(loaded, 0)
0x9aed30  nir_iand_imm(..., 0xf)          ; low nibble of the loaded word
0x9aed40  nir_ishl_imm(..., 4)            ; << 4
0x9aed60  (u2u16)
0x9aed70  nir_iand_imm(loaded, -0xf1)     ; clear bits 7:4   (0xffffff0f)
0x9aed88  nir_build_alu2(300 /*ior*/)
0x9aed98  mesh_aqe_pointer(8)
0x9aedb?  store_global_offset(...16-bit)
```

A variant at 0x9af4c8-0x9af52c: same load, but if the intrinsic selector `w28 == 0x16` it shifts the
4-bit value **left by 8** instead of 4 and ORs without masking (0x9af4e0-0x9af52c).

**So the T8 word carries at least two 4-bit fields: bits 7:4 and bits 11:8.**
INFERRED: this is a per-primitive "what kind of thing did this invocation emit and where" tag; the low
nibble read back at 0x9aed30 is the field's previous value, so the 4 bits are a payload copied from
shared memory (`nir_build_store_shared` at 0x9ae8b0 / 0x9aec6c immediately precedes both sites).

---

## 5. Tables 10 and 12

### T10 — one u32 per workgroup (CERTAIN)

`lower_mesh_intrinsic`, mesh prologue path (0x9afa9c-0x9afbd4):

```
0x9afaa0  nir_build_alu2(264 /*ieq*/) ; 0x9afaac nir_push_if
0x9afab0  ldr x2,[x20,#0xa8]                 ; limit = intrinsic->src[1]
0x9afabc  emit_mesh_aqe_metadata_init(b, layout, limit)
0x9afac8  mesh_aqe_pointer(10)
0x9afad8  mesh_aqe_workgroup_offset(4)       ; wgid.x * 4
0x9afb88  nir_imul_imm(load_const_ir3(1), 4) ; + 4 * c1
0x9afb9c  iadd                                ; offset = 4*wgid.x + 4*c1
0x9afba4  x25 = intrinsic->src[1]             ; the count
0x9afbb4  store_global_offset(value = that count, base = ptr10, offset)
```

So T10[wgid] = a 32-bit **count taken from the lowered intrinsic's second operand**, i.e. the
workgroup's emitted-primitive (or vertex) count. Writing it is what the AQE needs to know how much to
read back. CERTAIN for the code; "primitive count" is INFERRED from the value's provenance.

### T12 — a 256-bit bitmap per workgroup (CERTAIN mechanism, INFERRED purpose)

```
0x9ae8d8  mesh_aqe_workgroup_offset(0x20)          ; wgid.x * 32
0x9ae8e4  nir_udiv_imm(x22, 4)  then imul_imm 4    ; (x/4)*4  -> dword index
0x9ae910  iadd                                      ; offset = wgid*32 + (x/4)*4
0x9ae920  mesh_aqe_pointer(12)
0x9ae940  u2u64                                     ; widen the offset
0x9ae958  iadd                                      ; base + offset
0x9ae968  nir_imm_int(1)
0x9ae97c  nir_iand_imm(x22, 0x1f)
0x9ae990  nir_build_alu2(303 /*ishl*/, 1, x%32)
0x9ae9a0  nir_build_alu1(296 /*inot*/)
0x9ae9b0  _nir_build_global_atomic(...)
```

`addr = base12 + wgid.x*32 + (x>>5)*4`, `bit = x & 31`, so a 32-byte (8 dword) region per workgroup and
one atomic per element. The `inot` of `1<<bit` implies the atomic's value is a *cleared* mask
(`~(1<<bit)`), i.e. the operation clears the bit. INFERRED.

---

## 6. The dispatch packet (`tu_emit_mesh_dispatch_packet`)

**CERTAIN shape.** Two forms, chosen by `layout[0x4b]`/`layout[0x4c]` (view flags) and by whether
`param6` (the indirect buffer address) is non-NULL:

| form | header constant | payload | total |
|---|---|---|---|
| indirect (`x6 != 0`) | `0x707a801e` from `.rodata 0xb01e0` = `{0x707a801e, 7}` | **30 dwords** | 0x7c bytes |
| direct (`x6 == 0`) | `0x707a001f` from `.rodata 0xb0370` = `{0x707a001f, 5}` | **31 dwords** | 0x80 bytes |

Decoding those headers as `pm4_pkt7_hdr(opcode, cnt)` = `0x70000000 | cnt | parity(cnt)<<15 |
(opcode<<16) | parity(opcode)<<23` (see `src/freedreno/common/freedreno_pm4.h:65` in the local tree):

* **opcode = 0x7a (122), payload 30** and **opcode = 0x7a, payload 31** — both parity-check clean.
* `0x7a` is **not** in the local `adreno_pm4.xml` (0x43 = `CP_SET_DRAW_STATE`, 0x3d =
  `CP_MEM_WRITE`, etc.), i.e. it is the vendor/AQE-only dispatch packet. CERTAIN that it is unnamed in
  that register DB.

Payload field map (payload dword index from the byte right after the header):

| # | direct | indirect | src instruction |
|---|---|---|---|
| 0 | `5` | `7` | `.rodata 0xb01e0/0xb0370` second dword |
| 1 | `w3` (x count) | `x6 & 0xffffffff` | 0x97ce34 `stp w3,w4`; 0x97cdcc `stp w6,w8` |
| 2 | `w4` (y count) | `x6 >> 32` | same |
| 3 | `w5` (z count) | `cmd->[0x1a20] & 0xffffffff` | 0x97ce38; 0x97ce4c `str w9,[x8]` |
| 4 | `cmd[0x1a20] lo` | `cmd[0x1a20] hi` | 0x97ce58 `str w10,[x8,#4]` |
| 5 | `cmd[0x1a20] hi` | (dup of 4) | 0x97ce5c `stp w10,w9,[x8,#8]` |
| 6 | `cmd->[0x5734]` (u8) | … | same stp, second half |
| 7 | `0x100` | | 0x97ce64 |
| 8,9 | `size`, `lo(base + 0x2053000 + (w7&1)<<16)` | | 0x97cf4c `stp w13,w14,[x8,#0x14]` |
| 10 | `hi(base + 0x2053000 + (w7&1)<<16)` | | 0x97cf68 |
| 11 | `0x10000` | | 0x97cf68 |
| 12 | flag word `w11` | | 0x97cf60 `stp w11,w13,[x8,#0x24]` |
| 13 | `hi(bo->gpuaddr)` | | 0x97cf60 |
| 14 | `lo(base + 0x1800000)` | | 0x97cf84 `stp w10,w13,[x8,#0x44]` |
| 15 | `size` | | 0x97cf8c |
| 16 | `hi(…0x1800000)` | | 0x97cf8c |
| 17 | `size` | | 0x97cfa0 |
| 18 | `hi(x12)` | | 0x97cf98 |
| 19 | `lo(x12)` | | 0x97cf98 |
| 20 | `hi(x12)` | | 0x97cf98 |
| 21 | `lo(base + 0x1068000)` | | 0x97cf88 `sub x10,x12,w9` then 0x97cf98 |
| 22 | `hi(x13)` | | 0x97cfb0 |
| 23 | `0x40000` | | 0x97cfb0 |
| 24 | `size` | | 0x97cfbc |
| 25 | `lo(base + 0x1850000)` | | 0x97cfbc |
| 26 | `0x800000` | | 0x97cfcc |
| 27 | `lo(base + 0x2050000)` | | 0x97cfcc |
| 28 | `hi(base + 0x2050000)` | | 0x97cfd0 |
| 29 | `0x3000` | | 0x97cfd4 |

The payload table above is my reading of the store sequence 0x97ce40-0x97cfd8; **the *set* of values is
certain** (each is a quoted `mov`/`stp`), **the ordering beyond dword 7 is INFERRED** from the store
displacements and I would re-derive it from the listing before hard-coding it. `x12` at 0x97cf3c is
`*(*(device->[0x1798] + 0x1a80) + 0x1c10)`, an opaque device address; the two `w10`/`w9` sizes come from
the budget arithmetic at 0x97ce98-0x97d074 (it compares `(layout[0x34]*layout[0x10] +
layout[0x38]*layout[0x18]) << 13` against `0xf00000`, and `w3*w4*w5` against `0x2000`).

**How the metadata base gets into the packet:** it does not get in as the T8 base. The packet carries
`bo->gpuaddr` (`x11 = *(bo+0x10)`, 0x97cf34) plus the *region* offsets of §1. The T8/T10/T12 bases
reach the **shader** instead, through constant registers `c8/c10/c12` (see §3), so the packet and the
shader agree only by both being derived from the same `device->[0x27d0]` BO.

---

## 7. Who else touches T8 (`mesh_output_address`)

`mesh_output_address(b, layout, intrin, a, b, is_task)` 0x9b1bbc builds a 32-bit offset for the mesh
output stores:

```
0x9b1bd4  x11 = layout + (is_task ? 0x1d8 : 0x158)      (csel at 0x9b1bf0)
0x9b1bf8  w12 = is_task ? 20 : 12                        (csel at 0x9b1c00)
0x9b1c20  w10 = *(u32*)(layout + w12)                    ; layout[0xc] or layout[0x14]
0x9b1c0c  w9  = const_index[info->index_map[0x52-0x23=0x2f]-1]     ; a per-intrinsic field
0x9b1c10  w8  = const_index[info->index_map[0x0a]-1]               ; COMPONENT
0x9b1c30  w9 &= 0x7f
0x9b1c34  w9 = ldrh [x11 + 2*w9]                          ; the u16 table lookup
0x9b1c44  w9 = w10 + w9 + 4*w8                            ; byte offset
0x9b1c50  imul_imm(a, layout[w12])                        ; a = arg4
0x9b1c64  imul_imm(b, 16)                                 ; b = arg5
0x9b1c78  iadd, then iadd the constant offset
```

So the `+0x158`/`+0x1d8` u16 tables are **per-output-location byte offsets** (indexed by a 7-bit
location constant from the intrinsic), and `layout[0xc]`/`layout[0x14]` are the base of that output
region. INFERRED but well supported: the final value is an address term, `*16` is "per 16-byte slot".

---

## 8. Open questions — what still blocks a reimplementation

1. **The semantic of `C = (layout[0x44]==1) ? 6 : 2*layout[0x44]`.** `layout[0x44] ∈ {1,2,0,3}` (CERTAIN,
   from 0x9ad628-0x9ad64c). The formula is non-monotonic (1→6, 2→4, 3→6, 0→0), so it is not "2 bytes
   per view" or "max(6,2v)". Without knowing what array sits before `+C` in the record, the record's
   first `C` bytes are opaque. **This is the single biggest gap**: it decides where the u16 field lives.
2. **Record stride vs. vertex format.** `layout[0x8]` is the T8 stride *and* is taken from a
   per-vertex-format table (`DRAW_REGS[0xea4/4 + shader->[0x1b8]]`, 0x9ad628-0x9ad62c). Either the
   record genuinely is one vertex-format-sized blob, or two unrelated uses share the field. A
   reimplementation must decide; the binary does not say.
3. **Who writes `c8/c10/c12` — RESOLVED as "no code does".** `P6-AQE-CONST-BASES.md` §1 turns the
   earlier "not found" into an exhaustive negative: the region immediates (`0x1850000`, `0x2050000`,
   `0x1800000`) appear exactly once each in the whole `.text`, all inside the packet emitter, and
   `device+0x27d0` still has only four references. The only const-file write on the mesh path is
   `tu_mesh_draw_begin → tu6_draw_common → tu_emit_consts → tu6_emit_const`, a bulk
   `CP_LOAD_STATE6_FRAG` upload of the bound program's own constants — pipeline data, never an
   address. So the bases are composed by the packet's consumer (CP/AQE firmware, not in the image).
4. **The `flags` block `layout[0x4d..0x54]`.** Six bytes are OR'd into one 32-bit word in the packet
   (0x97ce54-0x97ce90, 0x97d078). I can name each byte's source but not what any bit means.
5. **`cmd->[0x1a20]`** is placed in the packet as a 64-bit address but is never *stored* in the .text
   (the only `#0x1a20` references are the packet load at 0x97ce40 and three unrelated stack slots), so
   it must be filled by a struct copy; identify the field before emitting the packet.
6. **Packet dword ordering past dword 7** (§6) needs a second pass against the listing; several `stp`s
   interleave two independent address computations (`w10`, `w12`, `w13`) and I would not code from the
   table above without re-checking.
7. **The atomic op in T12** (§5) — `_nir_build_global_atomic` is called with `(x1 = addr, x2 =
   ~(1<<bit))` and the opcode is not in the call site I decoded; the "clear bit" reading is inference.
8. **`layout[0x38]` as records-per-workgroup** is used as a multiplier everywhere, which is consistent,
   but its source (`shader->[0x1b6]`, a u16) is consistent with a *local size* too. If it is a local
   size, "max prims per workgroup" is wrong and the table is indexed by workgroup-size rather than
   primitive-count.

## 9. Reproduce

```sh
OBJ=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump
LC_ALL=C $OBJ -d --no-show-raw-insn --start-address=0x9b1220 \
                     --stop-address=0x9b1680 libvulkan_freedreno.so
LC_ALL=C $OBJ -d --no-show-raw-insn --start-address=0x97ccb4 \
                     --stop-address=0x97d0ac libvulkan_freedreno.so
# intrinsic / opcode names: read nir_intrinsic_infos (0xd3cad8, stride 0x88) and
# nir_op_infos (0xd36868, stride 0x38) out of the ELF and deref the name pointer at +0
# register names: grep the a6xx.xml offsets 0x930f/0x9313/0x9b01/0x9b09/0x90c1/0xa006
```

---

## Second pass

Scope: the four blockers from §8, re-derived from the same `libvulkan_freedreno.so`. Nothing above was
changed. Methods added this round: exhaustive immediate-offset scans over every executable section
(`ldr`/`ldrb`/`ldrsb`/`ldrh`/`ldrhs`/`str`/`strb`/`strh` with the imm12 scaling applied per width,
plus `movz`/`movk` imm16), `bl`-target xrefs, and raw `.rodata` reads keyed by vaddr. Tools unchanged
(`llvm-objdump -d --no-show-raw-insn`, `LC_ALL=C`).

New `.rodata` fact used below: the 4-/5-entry dword table the layout writer indexes for the T8 record
stride is **not** inside `DRAW_REGS<8>`; `DRAW_REGS<8>` starts at 0xc0000 and ends at 0xc0a9c, and the
`adrp x3,0xc0000` at 0x9ad5ec is only objdump's nearest-symbol guess. The real target is 0xc0ea4,
which sits in an unnamed `static const` run between `lrz_block_sizes` (0xc0c2c) and `tu6_rop::lookup`
(0xc10c8). Contents:

```
0xc0ea4: 08 00 00 00  06 00 00 00  00 00 00 00  00 00 00 00  08 00 00 00
         [v=0]        [v=1]        [v=2]        [v=3]        [v=4]
```

---

### B1 — `C = (layout[0x44]==1) ? 6 : 2*layout[0x44]`, and what `layout[0x44]` is

**The input, all the way back to SPIR-V.** `layout[0x44]` is one byte of a 4/5-entry table indexed by
`nir_shader + 0x1b8`:

```
0x9ad628  ldrsb x2,[x25,#0x1b8]      ; signed byte, so -1..127 are legal
0x9ad62c  ldr   w3,[x3,x2,lsl #2]    ; x3 = 0xc0ea4  -> layout[0x8], see above
0x9ad630  ubfiz x2,x2,#3,#8          ; x2 = (v & 0xff) * 8
0x9ad634  madd  w14,w3,w12,w14
0x9ad638  lsr   x2,x4,x2             ; x4 = 0x00000003_00000201
0x9ad63c  stp   w1,w3,[x28,#0x4]     ; layout[0x4], layout[0x8]
0x9ad64c  strb  w2,[x28,#0x44]       ; layout[0x44] = byte v of 0x0300000201
```

`0x0000000300000201` is a 5-byte constant folded into a `mov`/`movk` pair (0x9ad5f4, 0x9ad604):
`[1, 2, 0, 3, 0]` for v = 0..4. The *same three instructions* appear a second time at
**0xa0b6c0-0xa0b6d4** inside `tu_compile_shaders`, storing into `tu_shader_key+0x2b` — i.e. the byte is
part of the shader key that later reaches `tu_nir_lower_mesh`. Independent confirmation that the two
sites agree, and that the value is a *code*, not a computed count.

`nir_shader+0x1b8` is written only by the mesh execution-mode handlers in `spirv_to_nir`
(stage check `ldrb w?, [x8,#0x70]; cmp w?, #0x7` = `MESA_SHADER_MESH`, since 7 = MESH and 5 = COMPUTE
in the enum used here):

| SPIR-V mode | value | instruction |
|---|---|---|
| `OutputPrimitivesEXT/NV` = 5270 (0x1496) | → `shader+0x1b6` (u16) | 0xc889f4 `strh w9,[x8,#0x1b6]` (operand from `ldr w9,[x27,#0x10]; ldr w9,[x9]`); reached by `b.eq` at 0xc886a8 |
| `OutputLinesEXT/NV` = 5269 (0x1495) | `shader+0x1b8 = 1` | 0xc88bfc `mov w8,#1` / 0xc88c00 `strb w8,[x9,#0x1b8]`; reached from 0xc8887c `b.eq` |
| `OutputTrianglesEXT/NV` = 5298 (0x14b2) | `shader+0x1b8 = 4` | 0xc88890 `mov w8,#4` / 0xc88894 `strb w8,[x9,#0x1b8]` |
| the block at 0xc88c08 (`cmp w9,#7; b.eq 0xc8907c`) | `shader+0x1b8 = 0` | 0xc8907c `strb wzr,[x8,#0x1b8]` (this is the `OutputPoints`-class arm; the mode number reaches the block through the jump table, not an inline `cmp`) |
| `OutputVertices` = 26 | → `shader+0x1b4` (u16) | 0xc88c80 `strh w9,[x8,#0x1b4]` (INFERRED pairing: it is the only other u16 mesh limit and the block tests `stage==1..3 || ==7`) |

Enum values checked against `spirv/unified1/spirv.h` in the NDK tree, not from memory.

**The formula, four identical sites.** Every site is the same four instructions; there is no fifth form:

| site | instructions |
|---|---|
| `lower_mesh_intrinsic` (RMW path) | 0x9aeca4 `lsl x9,x8,#1` / 0x9aeca8 `cmp w8,#1` / 0x9aecac `mov w8,#6` / 0x9aecb0 `csel x2,x8,x9,eq` → 0x9aecb4 `nir_iadd_imm` |
| `lower_mesh_intrinsic` (alt store path) | 0x9af458-0x9af464 (same four) |
| `lower_mesh_intrinsic` (store path, 0x9af830 block) | 0x9af880-0x9af88c (same four) |
| `emit_mesh_aqe_metadata_init` prologue | 0x9b1234-0x9b1250 (same four, result kept on the stack at `sp+8` and OR'd at 0x9b1438-0x9b143c) |

So `C = 2*v` with `v==1` overridden to 6, i.e. **`C = 2 * (v==1 ? 3 : v)`**. The 16-bit widths that
bracket it are consistent everywhere: the init store materialises a 16-bit constant
(0x9b1500 `mov w2,#0x10` before `nir_load_const_instr_create`) and stores with
`store_global_offset` (874, 0x9b1544); the RMW path loads with
`_nir_build_load_global_offset(b, 1, 16, ...)` (0x9aecf4 `mov w1,#1`, 0x9aecf8 `mov w2,#0x10`) and
manipulates nibbles of that u16 (0x9aed30 `iand 0xf`, 0x9aed40 `ishl 4`, 0x9aed70 `iand ~0xf1`).

**Putting the two tables together** — this is the whole answer, and it is exact:

| v (`shader+0x1b8`) | source | `layout[0x44]` | `C` | `layout[0x8]` (stride) | stride − 2 |
|---|---|---|---|---|---|
| 0 | 0xc8907c (unset/points arm) | 1 | 6 | 8 | 6 |
| 1 | `OutputLinesEXT` | 2 | 4 | 6 | 4 |
| 2 | never written by any handler | 0 | 0 | 0 | −2 |
| 3 | never written | 3 | 6 | 0 | −2 |
| 4 | `OutputTrianglesEXT` | 3 | 6 | 8 | 6 |

`C == layout[0x8] - 2` in both live rows. That is the meaning: **the T8 record is
`[N × u16 vertex slots][u16 metadata word]`, `C` is the byte offset of the metadata word (= 2·N), and
`layout[0x8]` is the record size (= 2·(N+1))**. N = 3 for triangles, 2 for lines, 0 for the
v = 0 arm. The non-monotonicity is not arithmetic, it is the table: the byte code is a *topology
code*, and the topology→slot-count table happens to encode "triangles" twice (v=0 → 1, v=4 → 3)
while the compiler-side expression can only reproduce 2·v, hence the explicit `6` for the `==1` arm.
`2*v` is therefore never "2 bytes per view"; the only values it produces in practice are 0, 4 and 6.

Consistent third witness: `tu_emit_mesh_dispatch_packet` tests the same byte and switches to a
different region-size formula only for `layout[0x44]==1` (0x97cfec `ldrb w9,[x2,#0x44]`,
0x97cff0 `cmp w9,#1`, 0x97cff4 `b.ne`), using `layout[0x45] * layout[0x38] << 17` clamped at
0x78 units (0x97cff8-0x97d014). So the `==1` arm is a real, separately-accounted format, not dead
code — which is why C must special-case it.

What is *not* in the record: nothing in this `.so` ever writes bytes `< C` of a T8 record. The init
pass writes only `[C]` (16-bit zero), the RMW writes only `[C]`. The `C` prefix bytes are therefore
produced outside the driver (AQE/CP side) — see B2.

**CERTAIN** for: the writer chain and its immediates, both tables and all five entries, the four
formula sites, `C = 2·(v==1?3:v)`, and `C = stride − 2` on the two live rows.
**INFERRED** for: the *name* "vertex slots" (the arithmetic shows N u16 slots before the metadata word
and one u16 after; that they hold vertex indices is the only reading that makes N = 3/2 match
triangle/line, but no writer of those slots exists in the driver to prove it), and `OutputVertices` as
the source of `shader+0x1b4`.

---

### B2 — who writes the constant registers `c8`, `c10`, `c12`

**The answer is that this `.so` does not.** That is a hard negative, and it is provable by exhaustion.

`mesh_aqe_pointer(slot)` is, as §3 says, exactly `(u64)load_const_ir3(slot)`; the distinct slots used
are 8 (0x9aecd8, 0x9af48c, 0x9af890, 0x9b1538), 10 (0x9afac8) and 12 (0x9ae920). Those are plain
64-bit const-file dwords. To emit them the driver would need the buffer's GPU address, and the *only*
instructions in the whole binary that touch the BO handle at `device+0x27d0` are:

| addr | instruction | what |
|---|---|---|
| 0x97c474 | `ldr x8,[x21,#0x27d0]` | `tu_mesh_draw_begin`: the lazy-create test |
| 0x97c4f8 | `ldr x1,[x21,#0x27d0]` | `tu_mesh_draw_begin`: arg to `tu_bo_map` |
| 0x97cf1c | `ldr x15,[x12,#0x27d0]` | `tu_emit_mesh_dispatch_packet`: `x11 = *(x15+0x10)` = `bo->gpuaddr`, 0x97cf34 |
| 0x98e064 | `ldr x1,[x19,#0x27d0]` | `tu_DestroyDevice` |

(Four hits for `imm12 = 0x27d0/8` across every executable section; the same scan at other offsets in
the `0x27xx` neighbourhood returns nothing in the mesh code.) The address of the mesh BO therefore
exists in exactly one register flow, `0x97cf34 → p_10/p_11 and p_14 of the dispatch packet`, and
nowhere near a constant-file emitter.

The generic emitters confirm the negative from the other side:

* `tu6_emit_xs_constants(tu_cs*, mesa_shader_stage, const ir3_shader_variant*, unsigned)` at
  0xa05008 — no `tu_device`, no `tu_cmd_buffer`, no BO; called from `r3d_common<6>` only
  (0x916aec/0x916b00 and the two clones) for stages 0 and 4.
* `tu6_emit_const(tu_cs*, tu_geom_consts_type, const ir3_const_state*, unsigned, a6xx_state_block,
  unsigned, unsigned, const unsigned*)` at 0x9d8170 — sources are the pipeline's `ir3_const_state`
  and a caller-supplied `const unsigned *`; still no BO.
* `tu6_emit_load_state` at 0x9e3f88 takes a `tu_device*` but has only two callers (0x9cee18,
  0x9dfff0) and neither is in the mesh path, and `device+0x27d0` is never referenced from either.

So the only place the AQE buffer's address is published is the Type-7 opcode-0x7a packet, which
carries `bo->gpuaddr` plus per-region offsets and sizes (B3). The natural reading is that the CP/AQE
consumes that packet and seeds the shader's const file with the three bases — which is also why the
shader-side helper is *just* a `load_const_ir3` with no address arithmetic of its own: the value it
loads is already the final table address, sub-region offset included.

What that leaves open: the packet carries `bo->gpuaddr` and the *sizes* (`layout[0x34]`,
`layout[0x38]`, `layout[0x10]`, `layout[0x18]`, `layout[0x45]`) but **not** `layout[0x00]` or
`layout[0x0c]`, the offsets that separate T10/T12/T8 inside a view's block — the packet listing never
loads `[x2,#0]` or `[x2,#0xc]`. A reimplementation therefore cannot get the three pointers out of the
packet by replaying this arithmetic alone; it must compute them itself as
`bo_base + per_view_base(W7) + layout_offset` and write them into the shader's constant file
(c8/c10/c12) before launch.

**CERTAIN** that no instruction in this `.so` writes the constant file with these values (four BO
references, all accounted for; the const emitters are pipeline-scoped).
**INFERRED** that the CP/AQE programmes c8/c10/c12 from the 0x7a packet. What would settle it: one
capture of the emitted stream on device (a `CP_LOAD_STATE6_*` with a 0x02073xxx payload, or its
absence), or an unstripped build with the AQE-side source.

---

### B3 — the dispatch payload, dword by dword; and `cmd->[0x1a20]`

**Ordered map.** Stores are listed sorted by byte offset from the packet start (`x9`), not by
instruction order — the emitter writes several `stp`s out of order, which is what made the first
pass's ordering unstable. `p_k` sits at byte `4 + 4k` (one Type-7 header dword, then payload).
`base = bo->gpuaddr`, `E = base + 0x2053000 + ((param7 & 1) << 16)`.

| dword | byte | direct (`x6==0`, 31 dwords) | indirect (`x6!=0`, 30 dwords) | src |
|---|---|---|---|---|
| p0 | 0x04 | `5` | `7` | 2nd dword of `.rodata` 0xb0370 / 0xb01e0 |
| p1 | 0x08 | `w3` grid x | `lo(x6)` = indirect GPU addr | 0x97ce30 / 0x97cdcc |
| p2 | 0x0c | `w4` grid y | `hi(x6)` | 0x97ce30 / 0x97cdcc |
| p3 | 0x10 | `w5` grid z | `lo(cmd[0x1a20])` | 0x97ce38 / 0x97ce4c |
| p4 | 0x14 | `lo(cmd[0x1a20])` | `hi(cmd[0x1a20])` | 0x97ce4c / 0x97ce58 |
| p5 | 0x18 | `hi(cmd[0x1a20])` | `hi(cmd[0x1a20])` (dup of p4) | 0x97ce58 / 0x97ce5c |
| p6 | 0x1c | `hi(cmd[0x1a20])` (dup) | `cmd[0x5734]` (u8) | 0x97ce5c |
| p7 | 0x20 | `cmd[0x5734]` (u8) | `0x100` | 0x97ce5c / 0x97ce64 |
| p8 | 0x24 | `0x100` | `w13` (size, see below) | 0x97ce64 / 0x97cf4c |
| p9 | 0x28 | `w13` (size) | `lo(E)` | 0x97cf4c |
| p10 | 0x2c | `lo(E)` | `hi(E)` | 0x97cf4c / 0x97cf68 |
| p11 | 0x30 | `hi(E)` | `0x10000` | 0x97cf68 |
| p12 | 0x34 | `0x10000` | flag word `w11` | 0x97cf68 / 0x97cf60 |
| p13 | 0x38 | flag word `w11` | `hi(bo->gpuaddr)` | 0x97cf60 |
| p14 | 0x3c | `hi(bo->gpuaddr)` | `0x1800000` | 0x97cf60 / 0x97cf8c |
| p15 | 0x40 | `0x1800000` | `lo(x12 - w9)` | 0x97cf8c |
| p16 | 0x44 | `lo(x12 - w9)` | `lo(x12 - w9)` (dup) | 0x97cf8c / 0x97cfa0 |
| p17 | 0x48 | `lo(x12 - w9)` (dup) | `w9` (size) | 0x97cfa0 |
| p18 | 0x4c | `w9` (size) | `lo(x12)` | 0x97cfa0 / 0x97cf98 |
| p19 | 0x50 | `lo(x12)` | `hi(x12)` | 0x97cf98 |
| p20 | 0x54 | `hi(x12)` | `w10` (size) | 0x97cf98 / 0x97cf84 |
| p21 | 0x58 | `w10` (size) | `lo(base+0x1800000)` | 0x97cf84 |
| p22 | 0x5c | `lo(base+0x1800000)` | `hi(base+0x1800000)` | 0x97cf84 / 0x97cfb0 |
| p23 | 0x60 | `hi(base+0x1800000)` | `0x40000` | 0x97cfb0 |
| p24 | 0x64 | `0x40000` | `lo(base+0x1850000)` | 0x97cfb0 / 0x97cfbc |
| p25 | 0x68 | `lo(base+0x1850000)` | `hi(base+0x1850000)` | 0x97cfbc |
| p26 | 0x6c | `hi(base+0x1850000)` | `0x800000` | 0x97cfbc / 0x97cfcc |
| p27 | 0x70 | `0x800000` | `lo(base+0x2050000)` | 0x97cfcc |
| p28 | 0x74 | `lo(base+0x2050000)` | `hi(base+0x2050000)` | 0x97cfcc / 0x97cfd4 |
| p29 | 0x78 | `hi(base+0x2050000)` | `0x3000` | 0x97cfd4 |
| p30 | 0x7c | `0x3000` | — | 0x97cfd4 |

Relation: **`indirect[k] == direct[k+1]` for all k ≥ 3**, i.e. the indirect form is the direct form
shifted one dword earlier with p1/p2 replaced by the indirect buffer's GPU address and the z-count
dropped. Total sizes confirm the headers: direct `0x14 + 0x6c = 0x80` = 32 dwords, indirect
`0x10 + 0x6c = 0x7c` = 31 dwords.

Notes that matter if you reimplement this:

* The `hi(bo->gpuaddr)` at one slot only (p14 / p13) is not an omission — every other address is
  emitted as lo(+hi) of `base + offset`, and this is the shared high dword for the same 4 GiB window.
* Two exact duplicates exist by construction: p5==p4 (hi of `cmd[0x1a20]`) and p16==p17 — the second
  one is the same `w10` stored twice at `[x8,#0x2c]` and `[x8,#0x34]` with nothing writing `w10` in
  between (0x97cf88 writes the *64-bit* `x10`, and `stp w` takes its low half, so both slots get
  `lo(x12 - w9)`).
* `w9`/`w10` are the two size budgets: `x9 = (layout[0x34]*layout[0x10])<<13`,
  `x10 = (layout[0x38]*layout[0x18])<<13` (0x97ce98 `ldp w14,w15,[x2,#0x34]`, 0x97cea4/0x97cea8
  `umull`, 0x97ceac/0x97ceb0 `lsl #13`), both replaced by `0x780000` when the totals exceed 0xf00000
  and the workgroup product exceeds 0x2000 (0x97cef8-0x97cf00); `x12` is then
  `*(*(cmd->device->[0x1798] + 0x1a80) + 0x1c10) - w10 + 0x1068000` (0x97cf04, 0x97cf2c, 0x97cf3c,
  0x97cf58, 0x97cf7c) and `x10 = x12 - w9` (0x97cf88). INFERRED: a heap-top-minus-budget trick that
  yields two adjacent GPU sinks of exactly the requested sizes; the triples
  `(p15/p16,p17)`,`(p18,p19/p20)`,`(p21,p22/p23)`,`(p24,p25/p26)`,`(p27,p28/p29)` then read as
  (address, size) descriptor pairs.
* `w13` at p8/p9 is `flags ? 0x1000 : (total>>1)` (0x97cf18 `lsr w13,w13,#1`, 0x97cf24
  `cmp w11,#0`, 0x97cf38 `csel w13,w16,w13,ne` with `w16=0x1000`), where `total` is the clamped sum
  from 0x97d020-0x97d06c.

**`cmd->[0x1a20]` — resolved as "never written".** The field is read once, 64-bit:
0x97ce40 `ldr x9,[x0,#0x1a20]` (x0 = `tu_cmd_buffer*`). There is **no store of any width** to
`cmd+0x1a20` anywhere in the executable sections: the imm12 scan for `byteoff 0x1a20` returns only
that load plus three `sp`-relative zero-stores in the giant local struct inside
`vk_physical_device_check_device_features` (0xa24b50 `str xzr,[sp,#0x1a20]` — a stack frame, not the
cmd object; a red herring that the first pass did not have to rule out because it never scanned).
`movz`/`movk` of 0x1a20 also return nothing, so it is not written through a computed offset either.
Same for the companion byte: `cmd[0x5734]` is read at 0x97ce50 (`mov w11,#0x5734; ldrb w9,[x0,x11]`)
and the immediate 0x5734 is materialised by exactly one instruction in the whole binary (0x97ce44).

Consequence: the field is only ever whatever the zero-initialised `tu_cmd_buffer` contains, so the
packet's `cmd[0x1a20]` slots (p4/p5/p6 direct, p3/p4/p5 indirect) and the `cmd[0x5734]` slot
(p7 / p6) are **0** at runtime.

**Retracted: "dead fields" (device, LOG.md `TU_MESH_INJ` bisection).** p4/p5 are one 64-bit address
the CP reads. Writing either dword moves the page-fault address to exactly that value; zero is the
read at VA 0 that has blocked P6. Nothing in `.text` writes the field, which is why it is zero — but
zero is not harmless here, and the port cannot lose "nothing" by emitting it. What the vendor puts
there remains unknown, and no writer exists in its `.text` to copy.

**CERTAIN** for: the ordered map, the `indirect[k]==direct[k+1]` relation, both duplicate pairs, the
byte sizes, and that `cmd+0x1a20`/`cmd+0x5734` have no writer in `.text`.
**INFERRED** for: the (address,size) descriptor reading and the "always 0" runtime value (it follows
from zero-initialisation because *nothing* assigns the field; the only way it is non-zero is a
whole-struct copy from a source that itself has no writer).

---

### B4 — `layout[0x38]`: records per workgroup or a local size?

**Records per workgroup.** Three independent witnesses, and the local-size hypothesis fails on a
negative that can be checked exhaustively.

1. Address arithmetic (CERTAIN). Every T8 access is
   `wgid.x * (layout[0x8] * layout[0x38]) + i * layout[0x8] + C`
   (0x9aec70 `ldr w8,[x21,#0x38]`, 0x9aec7c `mul w1,w9,w8`, 0x9aec80 `mesh_aqe_workgroup_offset`;
   identical at 0x9af424/0x9af434, 0x9af834/0x9af844, 0x9b13f0/0x9b1400). The workgroup's slab is
   `layout[0x8]*layout[0x38]` bytes and `i` runs inside it, so `layout[0x38]` is literally the number
   of records one workgroup owns. Nothing else can be true of a multiplier in that position.

2. Provenance (CERTAIN negative + INFERRED name). `layout[0x38]` ← `shader+0x1b6` (0x9ad620
   `ldrh w12,[x25,#0x1b6]`, stored 0x9ad624). In the entire binary exactly **two** instructions read
   `nir_shader+0x1b6`, both inside `tu_nir_lower_mesh` (0x9ad620, and nothing else outside the SPIR-V
   writer at 0xc889f4). A local workgroup size cannot be that: the launch/CS-state path would have to
   read it to program the grid and the workgroup dimensions, and no other site reads it at all. The
   field is written only by the mesh handler for `OutputPrimitivesEXT` (5270) from the mode's literal
   operand, so it is a mesh *limit*, and the only limit that sizes a per-workgroup record array is
   max primitives per workgroup.

3. The pre-clear loop (CERTAIN). `emit_mesh_aqe_metadata_init`'s bound is its third argument
   (0x9b1244 `mov x25,x2`, compared at 0x9b13b8 `mov x3,x25` → 0x9b13bc `nir_build_alu2(396 uge)`).
   Its two callers pass different things: the mesh prologue passes `layout[0x40]` materialised as a
   u32 constant (0x9ae1f0 `ldr w19,[x28,#0x40]`, 0x9ae208 `str x19,[x0,#0x38]`, def forwarded at
   0x9ae41c), while the per-emit path passes the actual emitted count
   (0x9afab0 `ldr x2,[x20,#0xa8]` = `intrinsic->src[1]`, forwarded at 0x9afabc). So a workgroup's
   record array is sized by `layout[0x38]` and pre-cleared to `layout[0x40]`; both are counts of
   *records*, and `0x40` is a separate field from `0x38` (do not conflate them).

The size budget corroborates the pairing without adding a fourth story: 0x97ce98 `ldp w14,w15,[x2,#0x34]`
loads `layout[0x34]` into `w14` and `layout[0x38]` into `w15`, which are then multiplied by
`layout[0x10]` and `layout[0x18]` respectively (0x97ce9c/0x97cea0) — i.e. `0x34`/`0x38` are treated as
the same *kind* of quantity (per-workgroup item counts), paired with two counts. If `0x38` were a
local size the product would be "invocations × workgroups", which the `<<13` (8 KiB per unit) would
turn into a nonsense budget; as `max_prims × workgroups` it is a coherent metadata size.

Consequence for the indexing model: **the T8 slab is a per-workgroup array of `layout[0x38]` records,
`layout[0x8]` bytes each, and a record's index is `wgid.x * layout[0x38] + i` with `i` bounded by the
emitted count (≤ `layout[0x38]`).** Setting `layout[0x38]` to a local size instead would alias records
across workgroups whenever `max_prims != local_size`, which is the normal case, and would also
mis-size the budget above.

**CERTAIN** for: the role (records per workgroup) and the `0x9ad620` provenance.
**INFERRED** for: the name "max primitives per workgroup" (the SPIR-V mode link is exact, the leap
from `OutputPrimitivesEXT` to this field is by size/role, not by a literal), and for `layout[0x34]`
being "max vertices" (it is only ever consumed by the size budget at 0x97ce98, never in addressing).

---

## Open questions (updated after the second pass)

1. **Nothing writes the AQE pointers in this build.** `c8/c10/c12` are read by the shader and never
   produced by the driver (§B2). The three values must be computed by a port itself as
   `bo_base + per-view base + layout offset`; the packet does not carry `layout[0x00]`/`layout[0x0c]`,
   so the sub-region split has to come from the layout, not from the packet. Still unknown: whether
   the AQE derives them from the packet or holds them fixed. A CP capture settles it.
2. **What `layout[0x40]` is.** It is the pre-clear count at the mesh prologue (0x9ae1f0) and is *not*
   `layout[0x38]`; `layout[0x2c]`/`layout[0x3c]` are two more count-like constants materialised at
   0x9ae190/0x9ae1c0 behind `layout[0x55]`. Which of {max verts, max prims, +1 slack} each one is has
   not been established; only `0x38` is pinned by addressing.
3. **The `C`-byte prefix of a T8 record is written by nobody in this `.so`.** If the AQE does not fill
   it either, the record's first `2·N` bytes are unused and the format is wasteful but harmless; a port
   should still leave them zero.
4. **`cmd->[0x1a20]` and `cmd+0x5734` are dead fields** (no writer anywhere). Emitting zeros is what
   this build does; what the AQE does with them cannot be determined from the binary.
5. **The flags word** `layout[0x4d..0x54]` (OR'd at 0x97ce54-0x97ce90 and 0x97ce84/0x97d07c) is still
   unnamed bit by bit. It is known to gate the `0x1000` region size (0x97cf38) and, via `layout[0x46]`,
   the whole budget-clamp arm (0x97cec8/0x97cfe8).
6. **The exact (address,size) tuple boundaries in the payload** (B3) are an inference from the store
   order and the value provenance; the values themselves are certain. Five 64-bit address-or-size
   groups appear and the pairing above is the only self-consistent split I can construct, but no
   second consumer exists in the binary to cross-check it.
7. **The T12 atomic opcode** is still not decoded (unchanged from the first pass).
8. **Whether `shader+0x1b4` (u16, `OutputVertices`) is read anywhere else** — no, per the exhaustive
   scan; but the compute `LocalSize` handler writes three *32-bit* values at 0x1b4/0x1b8/0x1bc
   (0xc88af0-0xc88af8), which overlaps `0x1b6`/`0x1b8`. A shader is either mesh or compute so the
   overlap is benign in practice, but a port must not model 0x1b4..0x1bf as a single union.

> the four items above that still block code (1, 2, 3, 7) are closed in the third pass below; the
> refreshed work list is at the end of that section.

---

## Third pass

Scope: only the four gaps that were blocking code. No new claims about record semantics; every
statement about *which arm runs* is instruction-addressed, and anything about *intent* is labelled.

Method changes this round:

* the dispatch is read as a **control-flow tree**, not as a linear listing. `lower_mesh_intrinsic` is
  a three-level test (`switch` on `intrinsic`, then on one `const_index` field, then again on
  `intrinsic`), and reading it front-to-back is exactly what hid the selector in passes 1 and 2;
* `.rodata` blobs the draw path copies into the command stream were read by vaddr (`0xae7c0`,
  `0xae7f0`, `0xb0700`, `0xb0058`). One of them is a **CP_SET_DRAW_STATE** template, which the
  immediate-only scans of B2/B3 could not see because the header never appears as a `movk`;
* `nir_intrinsic_infos` (0xd3cad8, stride 0x88) was dereferenced for every opcode the dispatch tests,
  so the op numbers below are named, not guessed.

Two decoder traps, recorded because both bit the earlier passes:

1. `info+0x52` is `index_map[0x2f]` — a **1-based const_index slot number**, so the loader
   `0x9ae70c ldrb w8,[x8,#0x52]` / `0x9ae720 add x8,x25,x8,lsl #2` / `0x9ae734 ldur x8,[x8,#-0x4]`
   (`x25 = intrinsic+0x40`) reads `const_index[index_map[0x2f]-1]` and nothing else.
2. `nir_udiv_imm` at 0x9b1a3c **does not take an immediate**: its body starts with
   `0x9b1a40 ldrb w2,[x1,#0x15]` (the operand's bit size), masks `0x20` against `~(-1<<bits)`, makes
   a constant `clz(rbit(mask)) = 5` and tail-calls `nir_build_alu2(440 udiv…)`. It is the
   compiler's inline expansion of *divide by 32*. The `mov w2,#0x4` at 0x9ae8f8 belongs to the
   **next** call (`nir_imul_imm`), not to the division. §5's "`nir_udiv_imm(x22, 4)`" therefore read
   the index one shift too small; the correct expression is in C2.

---

### C1 — the intrinsic selector

**CERTAIN.** The dispatch value is loaded once, at the top:

```
0x9ae5e8  ldr  w27, [x1, #0x38]     ; w27 = intrinsic->intrinsic   (x1 = nir_intrinsic_instr*)
0x9ae5ec  cmp  w27, #0x298 ; 0x9ae5f0 b.le 0x9ae69c
0x9ae5f4  cmp  w27, #0x33a ; 0x9ae5f8 b.gt 0x9ae6c0
```

The comparison tree (0x9ae5ec … 0x9ae7e8) resolves to this table. Names are
`nir_intrinsic_infos[op].name` read out of the ELF; the address is the arm entry.

| op | dec | `nir_intrinsic_infos` name | arm | note |
|---|---|---|---|---|
| 0x172 | 370 | `load_draw_id` | 0x9ae7ec | builds a `load_const_ir3(0)` = 0 |
| 0x31 | 49 | `barrier` | 0x9ae9c4 | patches `const_index[index_map[0x2c]-1]` (`mov w9,#0x1a57` = infos[49]+0x4f) |
| 0x1ea | 490 | `load_num_workgroups` | 0x9aea54 | |
| 0x2f0 | 752 | `load_workgroup_id` | 0x9ae9ec | |
| 0x2f1 | 753 | `load_workgroup_index` | 0x9ae614 | **rewritten** to `load_workgroup_id`, `0x9ae618 mov w1,#0x2f0` |
| 0x299 | 665 | `load_task_payload` | 0x9aea88 | |
| **0x33b** | **827** | **`set_vertex_and_primitive_count`** | **0x9aead0** | **the T10 arm** |
| **0x1f4** | 500 | **`load_per_primitive_output`** | 0x9ae6d8 | |
| **0x1f6** | 502 | **`load_per_vertex_output`** | 0x9ae6d8 | |
| **0x373** | **883** | **`store_per_primitive_output`** | 0x9ae6d8 | **the T8 and T12 arms** |
| **0x375** | **885** | **`store_per_vertex_output`** | 0x9ae6d8 | |
| else | | | 0x9afea8 | returns 0 (not lowered) |

`0x9ae6c0 cmp w27,#0x33b` / `0x9ae6c4 b.eq 0x9aead0` is the whole T10 selector; `0x9ae6c8 cmp
w27,#0x373` / `0x9ae6cc b.eq 0x9ae6d8`, `0x9ae6d0 cmp w27,#0x375` / `0x9ae6d4 b.ne 0x9afea8` are the
whole T8/T12 selector.

**Second level — one `const_index` field.** Inside the four-op block, the first thing after the
table walk is that field:

```
0x9ae6f8  add  x25, x20, #0x40          ; x25 = &const_index[0]
0x9ae70c  ldrb w8, [x8, #0x52]          ; index_map[0x2f]  -> 1-based slot
0x9ae720  add  x8, x25, x8, lsl #2
0x9ae734  ldur x8, [x8, #-0x4]          ; x8 = const_index[slot-1]      <-- the sub-selector
0x9ae750  and  w9, w8, #0x7e ; cmp #0x16 ; 0x9ae758 b.ne 0x9ae824
0x9ae838  cmp  x9(=w8&0x7f), #0x1c      ; 0x9ae83c b.ne 0x9aebe0
0x9aebf0  cmp  x9, #0x18                ; 0x9aebf4 b.ne 0x9af578
0x9af5a0  cmp  x9, #0x1b                ; 0x9af5a4 b.ne 0x9af6a4
```

For `store_per_primitive_output`/`store_per_vertex_output` that slot is **6** (`index_map` of 883/885
= `{(0,1),(1,3),(7,2),(10,4),(28,5),(47,6)}`), for `load_per_primitive_output` slot **4**, for
`load_per_vertex_output` slot **5** — the decimal 47 and the two adjacent 28/29 are flag numbers,
not slot numbers. The value is masked to 7 bits because the same field indexes the 64-entry u16
offset table in `mesh_output_address` (0x9b1c0c `&0x7f`, 0x9b1c34 `ldrh`).

Arm selection, in full:

| sub-selector (`const_index[flag 0x2f]`) | op gate | arm | what it does |
|---|---|---|---|
| `0x16` / `0x17` (`&0x7e == 0x16`) | any of the four | 0x9ae75c | tag write, **bits 11:8**, no read-modify-write |
| `0x18` | 0x373 or 0x1f4 only (`0x9aebe0`,`0x9aebe4`, `0x9aebe8 b.ne`) | 0x9aebf8 | tag write into **T8** at `C`, plus a shared-memory staging store |
| `0x1b` | 0x373/0x1f4, and the 0x375/0x1f6 mirror | 0x9af588 / 0x9af594 → 0x9af5a0 | specialised store built from `layout[0x8]`/`layout[0x4]` |
| `0x1c` | **0x373 only** (`0x9ae864 cmp w27,#0x373`, `0x9ae86c b.ne 0x9af33c`) | 0x9ae840→0x9ae8b0 | **T12 bitmap atomic** |
| anything else | — | 0x9af6a4 | the ordinary per-output store, via `mesh_output_address` (0x9af6bc) |

The two `layout`-table bases are chosen by the same opcode test at 0x9af578-0x9af59c:
`0x373`/`0x1f4` → `layout+0x1d8` (`0x9af588 add x8,x21,#0x1d8`), `0x375`/`0x1f6` →
`layout+0x158` (`0x9af59c add x8,x8,#0x158`). Since the per-stage split in `mesh_output_address` is
`is_task ? 0x1d8 : 0x158` (§7), that is a second, independent witness that
`store/load_per_primitive_output` is the **task**-stage pair and `..._per_vertex_output` the mesh one.

**Operand lists, in order.** `x22`/`x23` are filled once for the whole block, before the
sub-selector is consumed, at 0x9ae738/0x9ae73c from `x12 = intrinsic+0x70` (so `+0x18` = src[0].ssa,
`+0x38` = src[1].ssa, `+0x58` = src[2].ssa, selected by the same `w9` that distinguishes 0x373 from
0x375):

* `0x373` → `x22 = src[0].ssa`, `x23 = src[1].ssa` (`0x9ae724 csel x9,x11(0x38),x9(0x18),ne` with
  `w9 == 0` only for 0x373)
* `0x375`, `0x1f4`, `0x1f6` → `x22 = src[1].ssa`, `x23 = src[2].ssa`

**T8 4-bit RMW arm (sub-selector ≠ 0x16/0x17/0x18/0x1b/0x1c, i.e. the `0x18`-adjacent block and the
0x9af424 / 0x9af834 copies — all four sites are the same instruction shape):**

```
emitted, in this order
 1. shared-memory staging store (the record tag is also parked in shared memory):
    0x9aec08  nir_imul_imm(x22, 4)                     -> j = 4*idx
    0x9aec0c  ldr w2,[x21,#0x28]                       ; layout[0x28]  (a shared-mem base)
    0x9aec18  nir_iadd_imm(j, layout[0x28])            -> a
    0x9aec3c  mov x2, a
    0x9aec64  ldr x23, [x20, #0x88]                    ; value operand = src[0].ssa
    0x9aec6c  _nir_build_store_shared(b, x1=src[0], x2=a, idx@x3)
 2. address:  0x9aec70 ldr w8,[x21,#0x38] (layout[0x38]) ; 0x9aec74 ldr w9,[x21,#0x8] (layout[0x8])
              0x9aec7c mul w1,w9,w8 ; 0x9aec80 mesh_aqe_workgroup_offset(w1)   -> wgid.x*stride*per_wg
              0x9aec94 nir_imul_imm(x22, layout[0x8])                          -> idx*stride
              0x9aecb0 csel C = (layout[0x44]==1) ? 6 : 2*layout[0x44]
              0x9aecc8 iadd(wgid_term, C) then nir_build_alu2(256 iadd)         -> off
 3. 0x9aecd8/0x9aed98  mesh_aqe_pointer(8)              -> base8
 4. 0x9aecfc  _nir_build_load_global_offset(b, flags=1, bits=16, base8(x3), off(x4), indices 0xae0a0/0xb0058)
 5. 0x9aed20  nir_channel(loaded, 0)
    0x9aed30  nir_iand_imm(..., 0xf)
    0x9aed40  nir_ishl_imm(..., 4)
    0x9aed60  nir_build_alu1(376 u2u16) when bit_size != 16
    0x9aed70  nir_iand_imm(loaded, 0xffffff0f)
    0x9aed88  nir_build_alu2(300 ior)
 6. 0x9af564  _nir_build_store_global_offset(x1=value, x2=base8, x3=off, ...)
```

i.e. `T8[base8 + wgid.x*(layout[8]*layout[0x38]) + idx*layout[8] + C]` 16-bit RMW where
`bits 7:4 <- (src[0] & 0xf)`. The `0x16` variant is the same with `0x9af4ec nir_ishl_imm(...,8)` and
**no** `iand ~0xf0` (0x9af500-0x9af52c), so it writes `bits 11:8`.

Two more `layout` fields become visible in this arm and are not in §2's table: `layout[0x28]` and
`layout[0x1c]`/`layout[0x20]`.

* `0x9ae794 ldr w8,[x21,x8]` with `x8 = (v==0x16) ? 0x1c : 0x20` — compared as a **mask**
  (`ands x24, ~(-1<<bits), layout[0x1c or 0x20]`, 0x9ae784-0x9ae7a8). So `layout[0x1c]`/`layout[0x20]`
  are per-variant u32 masks for the two nibble positions. **INFERRED** (the value is used as a mask,
  the name is not in the binary).
* `layout[0x24]` (0x9ae854 `ldr w2,[x21,#0x24]`) offsets the T12 staging store, `layout[0x28]`
  (0x9aec0c) the T8 staging store — two adjacent u32 shared-memory base offsets. **INFERRED** as
  shared-mem offsets (they are added to `4*idx` and consumed by `store_shared`).

**T10 arm (op 0x33b `set_vertex_and_primitive_count`, entry 0x9aead0):**

```
0x9aead0..0x9aeb40  guard + bookkeeping: needs src[0] and src[1] to be 32-bit
                    (0x9aead4/0x9aeae4 ldrb [def+0x15] vs #0x5 -> bits==32),
                    0x9aeb28 mul of nir_shader local size (ldrh +0x178/+0x17a/+0x17c) -> w24,
                    0x9aeb38 strb w8(=1),[x21,#0x55]           ; layout[0x55] = 1
                    0x9aeb40 b.lo 0x9afab0 when the local size product < 2
0x9afaa0            nir_build_alu2(264 ieq) ; 0x9afaac nir_push_if
0x9afab0  x2 = [x20,#0xa8] = src[1].ssa
0x9afabc  emit_mesh_aqe_metadata_init(b, layout, limit=src[1])          <-- the live pre-clear
0x9afac8  mesh_aqe_pointer(10)                     -> ptr10
0x9afad8  mesh_aqe_workgroup_offset(4)             -> wgid.x*4
0x9afb28  nir_intrinsic_instr_create(343 load_const_ir3), const_index[BASE]=1   (0x9afb74)
0x9afb88  nir_imul_imm(c1, 4)
0x9afb9c  nir_build_alu2(256 iadd)                  -> wgid.x*4 + 4*c1
0x9afba4  x25 = [x20,#0xa8] = src[1].ssa            (the value)
0x9afbb4  nir_intrinsic_instr_create(874 store_global_offset)
0x9afbdc  src[0].ssa = src[1].ssa (value) ; src[1] = ptr10 ; src[2] = the offset
```

So the T10 write is `store_global_offset(value = src[1], base = c10, offset = 4*(wgid.x + c1))`, 32-bit
(§5 confirmed, plus the `c1` term now attributed to `load_const_ir3(1)` at 0x9afb28-0x9afb74).

**T12 arm (op 0x373, sub-selector 0x1c, entry 0x9ae840 → 0x9ae870):**

```
0x9ae844  nir_imul_imm(x22=src[0].ssa, 4)
0x9ae854  ldr w2,[x21,#0x24]                       ; layout[0x24]
0x9ae860  nir_iadd_imm(...)                        -> a = 4*src[0] + layout[0x24]
0x9ae870  ldr w8,[x20,#0x38] (op) ; 0x9ae878 ldr x21,[x20,#0x88]  ; value = src[0].ssa
0x9ae8b0  _nir_build_store_shared(b, x1=src[0], x2=a, idx = {0xae370 pair, align=4,
                                            write_mask = const_index[index_map[1]-1]})
0x9ae8c0  nir_channel(src[0], 0) ; 0x9ae8cc nir_push_if
0x9ae8d8  mesh_aqe_workgroup_offset(0x20)          -> wgid.x*32
0x9ae8ec  udiv-by-32 expansion (see trap 2)         -> src[0]/32
0x9ae8fc  nir_imul_imm(..., 4)                      -> dword offset
0x9ae910  nir_build_alu2(256 iadd)                  -> wgid.x*32 + (src[0]/32)*4
0x9ae91c  mesh_aqe_pointer(12)                      -> ptr12
0x9ae940  nir_build_alu1(378 u2u64) when bit size != 64 ; 0x9ae958 iadd -> addr
0x9ae968  nir_imm_int(1) ; 0x9ae97c nir_iand_imm(src[0], 0x1f)
0x9ae990  nir_build_alu2(303 ishl)                  -> 1 << (src[0] & 31)
0x9ae9a0  nir_build_alu1(296 inot)                  -> ~(1 << bit)
0x9ae9b0  _nir_build_global_atomic(b, x1=addr, x2=value)
```

**CERTAIN** for the whole of C1: selector addresses, all opcode→name mappings, the arm table, the
sub-selector slot numbers, and the operand provenance. **INFERRED** only for the *meaning* of the
sub-selector values (`0x16/0x18/0x1b/0x1c` = four reserved output-slot/offset codes the AQE
treats specially) and of `layout[0x1c]/[0x20]/[0x24]/[0x28]`. What settles those: the caller that
builds these intrinsics — the SPIR-V/GLSL mesh-output lowering, which sets that `const_index` field
before `lower_mesh_intrinsic` ever sees it.

---

### C2 — the T12 atomic: `global_atomic`, atomic-op index = 6

**CERTAIN, and it is not the call site that carries it.** `_nir_build_global_atomic` builds the
instruction itself and hard-codes both the intrinsic opcode and the atomic op:

```
0x9b1b34  mov  w1, #0xb3                 ; 179 = nir_intrinsic_global_atomic
0x9b1b40  bl   nir_intrinsic_instr_create
0x9b1b44  ldrb w2,[x19,#0x14] ; 0x9b1b54 strb w2,[x0,#0x3c]   ; num_components = value's
0x9b1b68  stp  xzr, x21, [x22, #0x80]    ; src[0].ssa = x1   (the address)
0x9b1b84  stp  xzr, x19, [x22, #0xa0]    ; src[1].ssa = x2   (the value)
0x9b1b98  ldrb w9,[x8,#0x36]             ; index_map[19] = ACCESS
0x9b1ba0  stur wzr,[x9,#-0x4]            ; const_index[ACCESS] = 0
0x9b1ba4  mov  w9, #0x6
0x9b1ba8  ldrb w8,[x8,#0x5d]             ; index_map[58]
0x9b1bb0  stur w9,[x8,#-0x4]             ; const_index[flag 58] = 6
```

`global_atomic`'s `index_map` is `{(19,1),(58,2)}` — two const indices, `ACCESS` and one more at flag
58. So:

* **intrinsic opcode 179 = `nir_intrinsic_global_atomic`** (CERTAIN, `0x9b1b34`);
* **atomic op = 6** (CERTAIN, `0x9b1ba4`/`0x9b1bb0`);
* operand order: `src[0] = address`, `src[1] = value` (CERTAIN: 0x9b1b68 puts `x1` in src[0] and
  0x9b1b84 puts `x2` in src[1], and the call at 0x9ae9ac/0x9ae9a4 passes `x1 = address` (the `iadd`
  result) and `x2 = value` (the `inot` result)).

**`6` = `NIR_ATOMIC_OP_AND` — INFERRED**, from the enum order
`INC, DEC, ADD, IMIN, UMAX, IMAX, AND, OR, XOR, EXCH, CMPXCHG, UMIN` (0..11). It is *not* a free
choice, because the value operand proves the operation: the shader computes `~(1 << (x & 31))`
(0x9ae988-0x9ae9a0) and the only atomic op for which an inverted single-bit mask is meaningful is
**AND** — with that operand the instruction clears exactly one bit of one dword; `OR` would set
every other bit, `EXCH`/`CMPXCHG`/`IMIN`… are excluded by the operand count. So even if the enum
numbering were off, the operation is a bit-clear. What settles the *name* definitively: a 27.0
`nir.h` (`nir_atomic_op`) or a capture showing the ir3 `ATOMIC_AND` encoding.

Corrected bitmap arithmetic (fixes §5 / trap 2):
`addr = c12 + wgid.x*32 + (x/32)*4`, `bit = x & 31`, `atomicAnd(addr, ~(1<<bit))`, where `x = src[0]`
(the per-primitive element index). That is exactly the doc's original reading — the `udiv` proved to
be a `/32`, not a `/4`, so §5's numbers stand; only the claim "`nir_udiv_imm(x22, 4)`" was wrong.

---

### C3 — `layout[0x40]` is never written: the pre-clear loop is dead in the vendor build

**CERTAIN, by exhaustion over the two objects that can see the struct.**

1. `tu_nir_lower_mesh` takes the layout as arg 2 and immediately makes it `x28`
   (`0x9aca5c mov x28,x1`, saved at `0x9aca64 str x1,[sp,#0x1c0]`) and the *first* thing it does with
   it is `0x9ad478 mov x0,x28` / `0x9ad480 mov w2,#0x258` / `0x9ad484 bl memset` — the whole 0x258
   bytes are zeroed before any field is set.
2. Every store in the function (143 of them) with a base-relative immediate in `0x30..0x4c` is
   accounted for: `0x9ad61c [x28,#0x34]`, `0x9ad624 [x28,#0x38]`, `0x9ad64c [x28,#0x44]`,
   `0x9adb3c [x28,#0x48]`, `0x9adc5c [x28,#0x30]`, `0x9ad584 [x28,#0x4c]`. **Nothing writes byte
   0x40**, and nothing writes a wider field that would span it (the vector stores that fill
   `0x57..0x156` and the two u16 tables start at 0x57: `0x9ad524 stur q2,[x28,#0x57]`,
   `0x9ad51c [x28,#0x67]`, `0x9ad510 [x28,#0x77]`, `0x9ad508 [x28,#0x87]`, `0x9ad558 [x28,#0x97]`,
   `0x9ad554 [x28,#0xa7]`, `0x9ad538 [x28,#0xb7]`, `0x9ad530 [x28,#0xc7]`, then
   `0x9ad548 str q2,[x17,#0xd7]!` with `x17 = x28` (0x9ad49c) and `0x9ad54c add x0,x17,#0x81`).
3. The two instructions that *look* like writes, `0x9ae364 stp xzr,xzr,[x28,#0x40]` and
   `0x9ae3f4 stp xzr,xzr,[x28,#0x40]`, are not: at both sites `x28` has just been overwritten with
   the return value of `nir_alu_instr_create` (`0x9ae354 mov x28,x0`, `0x9ae3e0 mov x28,x0`); the
   layout pointer is parked in `x19`/`x21` and restored at 0x9ae370 / 0x9ae408. They zero the ALU
   instruction's `src[]`/`dest` block.

The only reads of the field are the two count loads, at `0x9ae1f0 ldr w19,[x28,#0x40]` and the
duplicate on the other `layout[0x55]` path `0x9ae318 ldr w19,[x28,#0x40]`, both strictly after the
memset and with `x28 == layout` (`0x9ae178 mov x28,x21`, checked against `layout[0x55]` at 0x9ae180).

In the caller (one call site only: `0xa0c25c bl 0x9aca2c`; `layout = sp + 0x60 + 0x1088`,
`0xa0c244 add x9,sp,#0x60`, `0xa0c250 mov w8,#0x1088`, `0xa0c258 add x1,x9,x8`):

* no store anywhere in 0xa0b378-0xa0c25c targets `sp+0x10e8..0x133f` (the whole layout), at any width;
* the one `str w8,[x20,#0x40]` in the range, `0xa0b578`, is **not** the layout: `x20` is the pipeline
  feedback/statistics record (`0xa0b524 str w8,[x20,#0x30]`, `0xa0b538 str x8,[x20,#0x38]` and
  `0xa0b58c str x8,[x20,#0x48]` hold `os_time_get_nano` deltas), and it stores the constant 1.

**Consequence for a port.** The bound is a compile-time constant 0, so the prologue call
`0x9ae41c emit_mesh_aqe_metadata_init(b, layout, layout[0x40])` emits a loop with `0` iterations —
the T8 pre-clear *never runs*. The only zeroing of T8 is the whole-BO `memset(bo->map, 0,
0x2073000)` at creation (0x97c9e0), and the only live pre-clear is the per-emit call with the real
count (`0x9afab0 ldr x2,[x20,#0xa8]` → 0x9afabc). A reimplementation can delete the prologue loop
entirely; keeping it with bound 0 is a no-op either way. **CERTAIN** for the writes/reads; **INFERRED**
that this is an upstream bug rather than a deliberate "no prologue clear" flag (nothing selects the
other behaviour, so it cannot be a flag).

---

### C4 — where the AQE bases come from: the packet, and the two CP_SET_DRAW_STATE templates

§B2 proved the driver never *computes* the three bases. This pass found the missing half: the mesh
path does emit a CP-controlled state load — just not a const-file write with an address in it.

**CERTAIN: two Type-7 `CP_SET_DRAW_STATE` (opcode 0x43) packets are emitted in the mesh path.**

`tu_mesh_draw_begin` (0x97c438) copies a 16-byte template out of `.rodata` and fills it in:

```
0x97c5bc  ldr  q0, [x10, #0x7c0]        ; x10 = 0xae000 -> .rodata 0xae7c0
0x97c5c8  str  q0, [x9]                 ; dwords {0x70438006, 0x1d720000, 0, 0}
0x97c5d0  ldr  x10, [x20, #0x1990]      ; 64-bit address
0x97c5d4  ldr  x11, [x20, #0x1998]      ; low 16 bits = dword count, bit 16 = "valid"
0x97c5f4  str  w13, [x9, #0x18]         ; dword 6 = hi(addr)
0x97c604  stp  w11, w10, [x9, #0x10]    ; dword 4 = 0x02610000|flags|len, dword 5 = lo(addr)
```

and `tu_mesh_draw_end` (0x97d0ac) builds the same shape inline from a different field:

```
0x97d174  mov  w9, #0x8003 ; 0x97d180 movk w9,#0x7043,lsl#16      ; 0x70438003, cnt 3
0x97d188  ldr  x10, [x20, #0x54d0]      ; 64-bit address
0x97d194  ldr  x9,  [x20, #0x54d8]      ; low 16 = count, bit 16 = flag
0x97d1b0  mov  w13, #0x1d000000 ; 0x97d1c8 orr w9,w11,w12
0x97d1c4  stp  w10, w9, [x8, #0x8]      ; {addr lo, addr hi+len word}
```

Both are 3-dword descriptors `{type/len word, address lo, address hi}`, so the packet means "execute
the PM4 blob at this GPU address". `cmd+0x54d0`/`0x54d8` is written by
`tu_emit_draw_state<8>` (`0x9cbaa0 str x8,[x19,#0x54d0]`, `0x9cbaac str x9,[x19,#0x54d8]`), and
`tu6_draw_common<8>` (0x97d240, called by `tu_mesh_draw_begin` at 0x97c494) calls both
`tu_emit_draw_state<8>` and `tu_emit_consts<8>`. That is the chain by which the mesh stage's constant
file is uploaded: `tu_emit_consts` → `tu6_emit_const` → CP_LOAD_STATE6 inside the blob → executed by
the CP when it hits the 0x70438003 packet.

**CERTAIN negative on the other side:** the values in that upload come from `ir3_const_state`
(§B2's three emitters take no BO and no `tu_cmd_buffer`), and **the AQE buffer's address never
appears as an immediate anywhere**: the strings `0x2073000`, `0x2053000`, `0x1068000` do not occur in
any instruction outside `tu_emit_mesh_dispatch_packet` (0x97cf70/0x97cfa4/0x97cfb4 are the only
occurrences of their region offsets at all), and `device+0x27d0` still has exactly four references.
So slots 8/10/12 are uploaded as whatever the const state holds (the layout-derived values, not an
address) and nothing driver-side ever turns the BO into a pointer.

**INFERRED (strong): the mechanism the payload implies is "the packet alone".** The opcode-0x7a
payload is, apart from grid dimensions and a flag word, *only* a description of the AQE buffer:
`hi(bo->gpuaddr)` at one shared slot, and five `(address, size)` descriptors —
`(x12-w9, w9)`, `(x12, w10)`, `(base+0x1800000, 0x40000)`, `(base+0x1850000, 0x800000)`,
`(base+0x2050000, 0x3000)` — plus the double-buffered per-view block
`base+0x2053000+((param7&1)<<16)` with its own size (B3). A consumer that must fill three 64-bit
const slots has everything it needs in that list and nothing else: absolute lo/hi per region, a size
per region, the shared high dword for the 4 GiB window, and the view-parity block for the per-view
base. That is the only reading under which the payload's shape (address+size triples, one shared
`hi`) is not redundant. So: **the AQE computes each base from the descriptor at a fixed position in
the packet and writes it into the launch's constant file** — the driver's own CP_LOAD_STATE6 upload
is then either overwritten or irrelevant for those three slots.

What is **UNRESOLVED** and would need a capture or the AQE source: (a) which positional descriptor
is T8 vs T10 vs T12 — the sizes do not disambiguate it (`w9`/`w10` are budget-clamped
`(count*stride)<<13` values, and 0x800000 / 0x3000 are round numbers); (b) whether the AQE patches
the const file the driver uploaded or supplies its own; (c) whether the per-view base is the
`0x2053000` parity block or a descriptor. A single on-device capture of the const file at a mesh
dispatch (or of the HLSQ writes with `0x0207xxxx` values) settles all three.

---

### Corrections to the earlier passes (found while answering the four questions)

| where | was | is |
|---|---|---|
| §5, opening paragraph | `nir_udiv_imm(x22, 4)` | the helper at 0x9b1a3c is a specialised **divide-by-32** (`ushr 5`); the `mov w2,#0x4` at 0x9ae8f8 is `nir_imul_imm`'s argument |
| §2, `+0x10` / `+0x18` | "workgroup count X / Y?" (read only by the packet) | also used as **strides** in the store path: `0x9af730 ldr w2,[x21,x26]` with `x26 = (op==0x373)?0x18:0x10` feeding `nir_imul_imm(x22, …)`; consistent with B3's `(stride × count) << 13` budget |
| B2/B3 | "the mesh draw path never touches a constant-file register, so the packet is the only channel" | the path *does* have a state channel — two `CP_SET_DRAW_STATE` packets (`0x70438006` from `.rodata 0xae7c0` in begin, `0x70438003` inline in end) that execute driver-built blobs; the const-file upload rides in those, but carries no BO address |
| B2's "what would settle it" | one capture of a `CP_LOAD_STATE6_*` with a `0x02073xxx` payload | narrow it to: a capture of the **const file contents** at dispatch, since the CP_LOAD_STATE6 exists but is pipeline data |
| §2, `0x57..0x157` | all `0xff` | first byte is `0xd7`-relative: `0x9ad524 stur q2,[x28,#0x57]` … `0x9ad548 str q2,[x17,#0xd7]!` with `x17 = x28`; the run is `0x57..0x156` as documented, but the *last* 0x80 bytes of it (0xd7 on) are written through `x17` |

---

## Open questions (updated after the third pass)

Closed this round: the intrinsic selector (C1), the T12 atomic opcode (C2), `layout[0x40]` (C3), and
the constant-file channel (C4).

1. **The four reserved sub-selector codes (`0x16/0x17`, `0x18`, `0x1b`, `0x1c`).** The mechanism is
   exact (const_index slot 6 for the store pair, slot 4/5 for the loads, masked to 7 bits), the
   *provenance* is not: these are set by the mesh-output lowering before `lower_mesh_intrinsic` runs,
   so the value is a layout/offset code the fork chose, not something the binary computes. To close:
   read the caller that creates `store_per_primitive_output` and see what it stores in that slot.
2. **Which packet descriptor is T8, which T10, which T12.** C4 pins the *mechanism* (AQE derives the
   bases from the payload) but not the mapping. A capture of the const file at a mesh dispatch
   settles it, and so would the AQE firmware.
3. **`layout[0x1c]/[0x20]/[0x24]/[0x28]`** — two nibble masks and two shared-memory base offsets, read
   as immediates/address terms (C1) but not written anywhere in `.text`; they are zero always, like
   `0x40`? Not checked. If they are zero the staging stores all alias at offset 0, which would be
   surprising; worth the same exhaustive scan.
4. **The `C`-byte prefix of a T8 record is still written by nobody**, and the prologue pre-clear is
   dead (C3), so a 16-bit zero at `+C` for the *emitted* count is the only initialisation a port
   needs — but note the *first* record of each workgroup is only covered if the shader runs the
   per-emit clear before its first RMW (it does: `0x9afabc` precedes every store arm).
5. **The flags word** `layout[0x4d..0x54]` and the meaning of the `0x1d70/0x1d72/0x0261` halves of the
   CP_SET_DRAW_STATE descriptors are still unnamed bit by bit; the descriptor format (3 dwords,
   address lo/hi) is certain, the field split inside dword 0 is not.
6. **`cmd+0x1990` has no writer**, exactly like `cmd+0x1a20` (§B3): the first of the two descriptors
   in the begin packet is therefore `{0x1d720000, 0, 0}` — a null state group. Emitting it as-is is
   what the vendor build does; a port must not "fix" it into a real address without knowing what the
   AQE expects there.
7. **`cmd->[0x1a20]` / `cmd[0x5734]` dead fields** (unchanged from B3) and the exact `(address,size)`
   tuple boundaries in the 0x7a payload (unchanged from B3's item 6) — both still need one capture.

## Fourth pass

Scope: the single question that was still open — **which pass creates `store_per_vertex_output` (885)
/ `store_per_primitive_output` (883) and chooses the 0x16/0x17/0x18/0x1b/0x1c sub-selector**. Answer:
**it is upstream `nir_lower_io()`, not driver code.** The driver-side mesh pass is a *consumer* only.
Everything below is instruction-addressed; the two "intent" claims left over are labelled.

Method: four exhaustive scans of `.text` (0x8e1040, file 0x8dd040, `vaddr = offset + 0x4000`):
every MOVZ/MOVN/MOVK, every ADRP, every ADD/SUB-imm and every literal word equal to 0x373/0x375;
plus ADR (which is how the callback is actually referenced — see D5.3); plus a byte scan of the whole
file for an 8-byte pointer to `lower_mesh_intrinsic`.

---

### D1 — the creator: `emit_store()`, a static helper inside `nir_lower_io`

**CERTAIN.** The whole image materialises 883/885 in exactly two adjacent instructions and nowhere
else (the 0x373/0x375 words that appear in `cmp` at 0x9acf64…0x9ae864 and 0x9af578…0x9af718 are tests,
not creations):

```
0xb97d3c  mov  w8, #0x373        ; = 883 store_per_primitive_output
0xb97d40  mov  w9, #0x375        ; = 885 store_per_vertex_output
0xb97d44  mov  w21, wzr
0xb97d48  csel w1, w9, w8, eq    ; eq = (tst x8,#0x10000) == 0  -> per_vertex, else per_primitive
```

These are instructions 0x34…0x40 of `emit_store` (0xb97ccc … 0xb98100), a static helper of
`nir_lower_io` (0xb93ea0 … 0xb96750). Its callers are the two store paths in that function
(0xb95dc8, 0xb9646c). Op→name and index_map for the whole 0x370 block, read out of
`nir_intrinsic_infos` (0xd3cad8, stride 0x88):

| op | name | index_map (flag→1-based slot) |
|---|---|---|
| 0x371 881 | `store_output` | 0→1, 7→2, 1→3, 10→4, 28→5, 47→6 |
| 0x373 883 | `store_per_primitive_output` | same six |
| 0x375 885 | `store_per_vertex_output` | same six |
| 0x376 886 | `store_per_view_output` | same six |
| 0x377 887 | `store_pixel_local` | six + 18(`FORMAT`)→6, so 47→7 |

The complete op-selection ladder, in order of the source (`emit_store`, all CERTAIN):

| # | gate | addr | op |
|---|---|---|---|
| 0 | default preset on entry | 0xb97ce4 | **887** `store_pixel_local` — survives gates 1–2 |
| 1 | `(var->data & 0x3ffffff) == 0x8000` | 0xb97d0c/0xb97d20 | keep 887 |
| 2 | `== 0x10000` | 0xb97d24/0xb97d28 | keep 887 |
| 3 | `array_index == NULL` | 0xb97d2c → 0xb97d50 | **881** `store_output` |
| 4 | the `per_view` test — `tbnz w8,#0xf` on the word at `var+0x2c` (INFERRED: it is the arm that yields 886, which only source order puts before `per_primitive`) | 0xb97d34 → 0xb97d5c | **886** `store_per_view_output` |
| 5 | else, `tst #0x10000` (per_primitive) | 0xb97d38 … 0xb97d48 | **883** if set, else **885** |

i.e. exactly the source's `if (!array_index) store_output; else if (per_view) store_per_view_output;
else if (per_primitive) store_per_primitive_output; else store_per_vertex_output` — the driver adds
nothing. **This is why the mesh path never had to "choose" the sub-selector: the selector is the
variable's own `location`.**

**const_index writes, each with the flag id it indexes** (`index_map` base = infos+0x23, i.e. byte
`0x23+flag`; `+0x23`=flag0 `BASE`, `+0x24`=flag1 `WRITE_MASK`, `+0x2a`=flag7 `RANGE`,
`+0x2d`=flag10 `COMPONENT`, `+0x3f`=flag28 `SRC_TYPE`, `+0x52`=flag47 `IO_SEMANTICS`; the ids were
checked against the generated `nir_intrinsics.h` where `IO_SEMANTICS` is the 48th enum member):

| const_index | value written | addr |
|---|---|---|
| `BASE` (flag 0 → slot 1) | `var->data.driver_location` (`[var+0x4c]`) | 0xb97e1c/0xb97e24 |
| `RANGE` (7 → 2) | `type_size(type)` (the `blr` at 0xb97dfc) | 0xb97e2c/0xb97e34 |
| `COMPONENT` (10 → 4) | the `component` argument (=`var->data.location_frac`) | 0xb97e38/0xb97e40 |
| `SRC_TYPE` (28 → 5) | 9th argument, `&0xff` | 0xb97e44/0xb97e4c |
| `WRITE_MASK` (1 → 3) | 8th argument, `&0xffff` | 0xb97e54/0xb97e60 |
| `IO_SEMANTICS` (47 → 6) | 64-bit `nir_io_semantics` (2 slots) | 0xb980a8/0xb980b0 |

**The io_semantics packing is the answer to the whole question** (0xb97f54 … 0xb97fa0, CERTAIN):

```
0xb97f54  ldr  w13, [x20, #0x3c]     ; var->data.<flag word>
0xb97f5c  ldr  w11, [x9, #0xf4]      ; per-shader flag word (stage/gs-stream term)
0xb97f68  and  w8, w12, #0x7f        ; w12 = var->data.location, masked to 7 bits
0xb97f70  bfi  w8, w0, #7, #6        ; semantics.num_slots  = get_number_of_slots(var), bits 7..12
```

`nir_io_semantics` is `location:7` at bit 0 and `num_slots:6` at bit 7 (nir.h), so the value the
`lower_mesh_intrinsic` dispatch masks with `&0x7e` / `&0x7f` is **`io_semantics.location`**, i.e.
`var->data.location` — a `gl_varying_slot` — and `num_slots` rides above it at bits 7..12 (which is
why `0x9ad01c ubfx w19, w22, #7, #6` in the live scan reads it back with the same 7-bit mask).

**Operand layout of the emitted store** (CERTAIN, `x21 = instr+0x70`, each `nir_src` 0x20 bytes,
`.ssa` at +0x18, so `src[0].ssa`=+0x88, `src[1].ssa`=+0xa8, `src[2].ssa`=+0xc8):

```
0xb97de4  str  x27, [x21, #0x18]        ; src[0].ssa = data/value
0xb97e88  stp  xzr, x24, [x25, #0xa0]   ; src[1].ssa = array_index   (vertex or primitive index)
0xb97f14  str  x23, [x9, #0x18]         ; src[2].ssa = byte offset, x9 = instr+0x70+2*0x20
```

and the slot number `w26` is 2 when `array_index != NULL` (0xb97e80) and 1 otherwise (0xb97ea4), which
is how the same function serves `store_output` and the arrayed forms.

---

### D2 — the five selectors are `gl_varying_slot` numbers, not fork-private codes

The 1st−3rd passes called `0x16/0x17/0x18/0x1b/0x1c` "reserved output-slot codes". They are plain
`gl_varying_slot` values (CERTAIN as numbers: `shader_enums.h` in the build tree, and the frontend
assignments below; INFERRED only where it says "so this arm serves <builtin>"):

| value | `gl_varying_slot` | note |
|---|---|---|
| 0x15 = 21 | `PRIMITIVE_ID` | not special-cased; counted, then the ordinary store |
| **0x16 = 22** | **`LAYER`** | alias-free |
| **0x17 = 23** | **`VIEWPORT`** | alias-free |
| **0x18 = 24** | **`PRIMITIVE_SHADING_RATE`** (= alias of `FACE`) | `vtn_variables.c:1257-1262` maps `SpvBuiltInPrimitiveShadingRateKHR` to it **for MESH** |
| 0x19/0x1a = 25/26 | `PNTC`, `TESS_LEVEL_OUTER`/`PRIMITIVE_COUNT` | untouched |
| **0x1b = 27** | **`PRIMITIVE_INDICES`** (= alias of `TESS_LEVEL_INNER`) | `vtn_variables.c:1270-1275` maps `Primitive{Point,Line,Triangle}IndicesEXT` here |
| **0x1c = 28** | **`CULL_PRIMITIVE`** (= alias of `BOUNDING_BOX0`) | `vtn_variables.c:1289-1291` maps `SpvBuiltInCullPrimitiveEXT` here |
| 0x20+ = 32+ | `VAR0…` | all user varyings → the ordinary per-output path |

The `TESS_LEVEL_INNER`/`BOUNDING_BOX0` aliases are irrelevant in a mesh shader (no tess, no TCS-style
bbox outputs), so the five codes are unambiguous there. The per-primitive/per-view gating that selects
883 vs 885 vs 886 comes from the frontend: `SpvDecorationPerPrimitiveNV` and friends set
`var->data.per_primitive` (`vtn_variables.c:1549,1612`), and the indices builtins get it
unconditionally:

> `case SpvBuiltInPrimitive{Point,Line,Triangle}IndicesEXT: … var_data->per_primitive = true;`
> (`vtn_variables.c:1450-1459`, comment: *"Not defined as per-primitive in the EXT, but they behave
> like per-primitive outputs… They may still require special treatment in the backend"*)

That comment is the fork's charter: 883 with location 27 is "gl_PrimitiveTriangleIndicesEXT" and the
AQE wants it stored somewhere other than the record it would naturally go to.

**Which arm serves which builtin** (INFERRED, from the arm's own arithmetic in C1 plus the ALIAS
argument above; what would settle it: a dump of the NIR that reaches `lower_mesh_intrinsic` for one
triangle mesh shader, or the fork's patch for `lower_mesh_intrinsic`):

* `0x16`/`0x17` → the two nibble tags in the T8 record, bits 7:4 and 11:8 (0x9ae75c, and the
  `0x9af4ec`/`0x9af500` "no `iand ~0xf0`" variant). LAYER and VIEWPORT are the only two per-primitive
  builtins that are ≤16-bit enum-ish values the AQE would pack in nibbles.
* `0x18` → T8 tag write at `C` plus the shared-memory staging store (0x9aebf8). Shading rate is a
  per-primitive value the AQE has to hand to the raster stage — the one per-primitive builtin whose
  value is not a small enum, hence "tag + staging copy" rather than a nibble.
* `0x1b` → the dedicated store built from `layout[0x8]`/`layout[0x4]` (0x9af588/0x9af594), gated for
  **both** 0x373 and 0x375. Both are real: EXT writes it per-primitive (883), while the NV
  `OpWritePackedPrimitiveIndices4x8NV` path builds a plain arrayed var with the same location and no
  `per_primitive` flag (`spirv_to_nir.c:6101-6130`, `var->data.location = VARYING_SLOT_PRIMITIVE_INDICES`
  with an array type) → 885.
* `0x1c` → the T12 bitmap atomic (0x9ae840), 883-only. Cull is a per-primitive bool; a per-workgroup
  256-bit "keep" bitmap that the shader *clears* is exactly `gl_CullPrimitiveEXT`, and it is the only
  one of the five that is not a value to be stored but a bit to be flipped.
* everything else (0x0 Position, 0x0c PointSize, 0x11..0x14 clip/cull distance, 0x15 PrimitiveID,
  0x20+ user varyings) → the ordinary per-output store through `mesh_output_address` (0x9af6a4/0x9af6bc).

Corroboration that the fork itself thinks in these terms: the metadata scan inlined in
`tu_nir_lower_mesh` reads the same slot with the same masks and only ever tests these locations
(0x9acf7c … 0x9ad0fc):

```
0x9acf7c  ldrb w9, [x9, #0x52]     ; index_map[47] = 6   -> const_index[5] = io_semantics
0x9acf84  ldur x22, [x8, #-0x4]    ; the 64-bit semantics word
0x9acf88  and  w8, w22, #0x7f      ; location
0x9acf8c  cmp  w8, #0x1b ; b.eq    ; PRIMITIVE_INDICES stores are SKIPPED here (no per-location table)
0x9acf94  cmp  w25, #0x373 ; ccmp w25, w19(500) ...  ; gate = per-primitive op only
0x9acfa0  cmp  w8, #0x16 -> [sp+0x28c] = 1
0x9acfc0  cmp  w8, #0x17 -> [sp+0x288] = 1
0x9acfe0  cmp  w8, #0x1c -> [sp+0x284] = 1
0x9ad008  cmp  w8, #0x15 -> ++[sp+0x210]            ; PRIMITIVE_ID count
0x9ad01c  ubfx w19, w22, #7, #6                     ; num_slots, same bitfield as D1
0x9ad044  sub  w8, w8, #0x11 ; cmp #0x3 ; b.hi      ; locations 17..20 (clip/cull dist)
0x9ad054  lsr  w19, w8, #2                          ; -> (num_slots+3)/4, vec4 rounding
```

i.e. three per-workgroup booleans (`LAYER` seen, `VIEWPORT` seen, `CULL` seen) and a per-primitive-id
counter, feeding the layout that the AQE tables are sized from. **INFERRED** that these booleans are
`layout[0x4d..0x54]` — what settles it: the layout struct offsets in the fork's `tu_shader.h`.

---

### D3 — pipeline order: creation happens *before* the driver's pass runs

**CERTAIN**, call sites inside `tu_compile_shaders` (0xa0b378 … 0xa0d0b4), in address order:

```
0xa0b418…  tu_spirv_to_nir            (per stage)
0xa0b90c   tu_nir_prepare_mesh        (0x9ab30c)   -> loads view_index fixup, see first pass
0xa0b934…  tu_lower_nir  x7           (0xa0842c)   -> inside it: 0xa08d30 bl ir3_nir_lower_io
                                     ir3_nir_lower_io (0xa7ccd4): 0xa7ccf8 bl nir_lower_io(shader, mode=0xc /*in|out*/, ...)
                                     nir_lower_io -> emit_store -> 883/885 with io_semantics
0xa0bca0   nir_recompute_io_bases / nir_opt_varyings_bulk (bulk, cross-stage)
0xa0bf60…  nir_lower_task_shader, tu_nir_lower_task, nir_lower_compute_system_values, nir_opt_idiv_const
0xa0c25c   tu_nir_lower_mesh         (0x9aca2c)
0xa0cc90…  tu_shader_create          (0xa09304)   -> ir3_finalize_nir / variants
```

and inside `tu_nir_lower_mesh` the consumer is wired up at 0x9adbe0/0x9adc74:

```
0x9adbe0  adr  x1, 0x9ae5b0        ; lower_mesh_intrinsic
0x9adbe4  mov  w2, #0x83           ; nir_metadata flags
0x9adbe8  mov  x3, x28             ; void *payload = tu_nir_lower_mesh's own frame
0x9adc74  bl   0x9ab3a4            ; nir_shader_intrinsics_pass (local copy of the pass driver)
```

So the split is clean and there is nothing for a port to "also do": **`nir_lower_io` turns
`store_deref` on `gl_MeshVerticesEXT` / `gl_MeshPrimitivesEXT` / `gl_Primitive*IndicesEXT` into
883/885 using only the variable's metadata; `tu_nir_lower_mesh` then rewrites those intrinsics into
AQE-visible stores, atomics and the T8/T10/T12 writes.** The task's premise — "somewhere a pass
rewrites `gl_MeshVerticesEXT` stores *into* 883/885" — is only half right: the pass that does it is
`nir_lower_io()`, i.e. **upstream-shared NIR** (`src/compiler/nir/nir_lower_io.c`).

---

### D4 — the mapping table: one row per store form the lowering actually receives

`location` below is `io_semantics.location` = `var->data.location`. `idx` = `src[1].ssa` (vertex or
primitive number), `off` = `src[2].ssa` (byte offset inside the vertex/primitive record),
`comp` = `const_index[COMPONENT]`, `mask` = `const_index[WRITE_MASK]`.

| # | form | intrinsic | created at | gating in `emit_store` | selector | operands | arm in `lower_mesh_intrinsic` |
|---|---|---|---|---|---|---|---|
| 1 | per-vertex, ordinary (Position, PointSize, clip/cull dist, `VARn`) | **885** | 0xb97d48 | `array_index && !per_view && !per_primitive` | `location` ∈ {0, 0x0c, 0x11..0x14, ≥0x20} | `src[0]`=value, `src[1]`=idx, `src[2]`=off, `comp`, `mask`, `BASE`=driver_location | 0x9af6a4 → `mesh_output_address` (0x9af6bc) |
| 2 | per-vertex, `gl_PrimitiveIndicesNV` (NV packed path) | **885** | 0xb97d48 | same, but `per_primitive` **not** set by vtn | `location`=**0x1b** | same | 0x9af594 → 0x9af5a0 (layout+0x158, stride = `layout[0x8]`) |
| 3 | per-primitive, ordinary (`VARn`, PrimitiveID) | **883** | 0xb97d48 | `array_index && per_primitive` | `location` ∈ {0x15, ≥0x20} | same | ordinary (0x9af6a4), or the `PrimitiveID` count path if 0x15 |
| 4 | per-primitive `gl_Layer` | **883** | 0xb97d48 | `array_index && per_primitive` | **0x16** | same | 0x9ae75c, T8 nibble bits 7:4 (`&0x7e == 0x16`) |
| 5 | per-primitive `gl_ViewportIndex` | **883** | 0xb97d48 | same | **0x17** | same | 0x9ae75c, T8 nibble bits 11:8 (same `&0x7e` group) |
| 6 | per-primitive `gl_PrimitiveShadingRateEXT` | **883** | 0xb97d48 | same | **0x18** | same | 0x9aebf8, T8 write at `C` + shared staging |
| 7 | per-primitive `gl_PrimitiveTriangleIndicesEXT` | **883** | 0xb97d48 | same | **0x1b** | same (`src[0]` = the uvec3) | 0x9af588 → 0x9af5a0 (layout+0x1d8) |
| 8 | per-primitive `gl_CullPrimitiveEXT` | **883** | 0xb97d48 | same | **0x1c** | same | 0x9ae840 → T12 bitmap `atomicAnd(~(1<<(src[0]&31)))` |
| 9 | per-view output | 886 | 0xb97d60 | `array_index && per_view` | any | same | **not handled** — dispatch has no 886 arm, so it stays an intrinsic (see Q3) |
| 10 | non-arrayed output | 881 | 0xb97d58 | `!array_index` | any | `src[0]`=value, `src[1]`=off | **not handled** — a mesh output declared without an array dimension would silently escape the lowering |

Row 1's selector set is inferred from `shader_enums.h` + `vtn_variables.c` (gl_Position→0,
gl_PointSize→0x0c, gl_ClipDistance→0x11/0x12, gl_CullDistance→0x13/0x14, user→VAR0+). Rows 4–8 are
the five values C1 found in the dispatch, now with provenance. Row 9/10 are the two forms the
lowering *drops on the floor* — worth guarding in a port rather than emulating.

---

### D5 — corrections to earlier passes

1. **C1's operand provenance is wrong for `0x373`.** The `csel`s at 0x9ae6f0/0x9ae700 compute
   `w9 = (op == 0x373) || (op == 0x375)` — i.e. "is a store" — and both `csel`s then pick
   `+0x38` (=`src[1].ssa`): **both** store ops read their record index from `src[1]`, exactly like
   `emit_store` writes it (D1). C1's "`0x373` → `x22 = src[0].ssa`" came from reading the two
   `csel`s as an opcode test; `src[0]` is the *value*. (Consequence: nothing in the T12 arm is
   anomalous — `x22` is the primitive index for 883 and for 885 alike.) **CERTAIN.**
2. **`nir_intrinsic_infos` lives in `.data.rel.ro`, not in identity-mapped `.rodata`.** Its vaddr is
   0xd3cad8 but its file offset is `vaddr − 0x8000` (section `.data.rel.ro`: vaddr 0xcea1c0, offset
   0xce21c0). Reading at the vaddr yields plausible-looking `PERF_SP_*` strings from `.rodata` — a
   trap for anyone re-deriving opcode names. Every name in D1 was read with the −0x8000 mapping.
3. **`lower_mesh_intrinsic` is referenced only by `ADRx` at 0x9adbe0**, not by `BL`/`B`/`ADRP` and not
   by any pointer in `.data`. Symbol-xref scans that look at `bl` targets will declare the whole
   function dead; it is not. (An 8-byte scan for 0x9ae5b0 across the file hits only `.symtab`.)
4. §4/§5's "the shader writes T8 through a tag" now has an owner: the tag *value* is the store's
   `src[0]`, the tag *position* is `idx*stride + C`, and the "reserved code" that selects which
   nibble/tag is written is just `gl_Layer` vs `gl_ViewportIndex` vs the shading-rate case.

---

### D6 — what a port must emit

Given the above, a port does not choose these selectors at all; it has to reproduce the *inputs* to
`nir_lower_io`'s decision, or — if it emits the intrinsics directly — copy D1's const_index layout
exactly:

* **Declare mesh outputs arrayed.** `array_index` is what makes `emit_store` leave `store_output`;
  no array dimension means 881 and the AQE lowering will ignore the store. Per-vertex outputs live in
  the `gl_MeshVerticesEXT` array; per-primitive ones must carry `var->data.per_primitive = true`.
* **Set `var->data.location` to the `gl_varying_slot`**, not to a driver slot: 0x1b for
  `gl_PrimitiveTriangleIndicesEXT` (and set `per_primitive`, as `vtn_variables.c` does), 0x1c for
  `gl_CullPrimitiveEXT`, 0x16/0x17 for Layer/Viewport, 0x18 for PrimitiveShadingRate, ≥0x20 for user
  varyings, 0 for Position. The AQE lowering keys on these exact five numbers.
* **`io_semantics.location` must survive as-is** — it is 7 bits, so it must reach the intrinsic
  unmasked/munused; `num_slots` sits at bits 7..12 and the lowering reads it back with `ubfx #7,#6`
  for its per-location slot table (clip/cull distances get `(num_slots+3)/4`).
* **Fill the other const indices normally**: `BASE = var->data.driver_location`, `RANGE = type_size`,
  `COMPONENT = location_frac`, `WRITE_MASK`, `SRC_TYPE`. The lowering reads `COMPONENT` and
  `WRITE_MASK` in the T8/T12 arms (0x9ad094/0x9ad098) to know which bits of the record are live.
* **Operand order is fixed**: `src[0]` value, `src[1]` vertex/primitive index, `src[2]` byte offset.
  A port that swaps `src[0]`/`src[1]` (as C1's misreading implied) will compute the T12 bitmap bit
  from the *value* and the T8 address from the wrong element.
* Rows 9 and 10 of D4 are not lowered: do not rely on per-view mesh outputs, and never emit a mesh
  output store without an array index.

---

## Open questions (updated after the fourth pass)

Closed: the sub-selector provenance (old item 1) and the store/load operand numbering.
The selectors are `gl_varying_slot` numbers carried in
`io_semantics.location`, produced by upstream `nir_lower_io`'s `emit_store` from ordinary variable
metadata — not fork-private codes, and not chosen by any driver pass.

1. **Closed: the odd `src[2]` read on the load side is a dead load.** `num_srcs` in
   `nir_intrinsic_infos` (byte +8 of each 0x88-byte record) is **3 for 883/885 and 2 for 881/500/502**,
   so the `x23 = src[2].ssa` at 0x9ae73c is one slot past a 2-source instruction — and it is never
   consumed: 0x9ae784 overwrites `x23` with the `nir_imul_imm` result before the first use, and no
   read of the loaded register survives. The usable numbering is therefore uniform — the element
   index is `src[1].ssa` for the stores (0x9ae724 `csel` → +0x38) and `src[0].ssa` for the loads, and
   `src[0]`/`src[1]` carry the value/offset respectively.
2. *Carry-forward correction, not a question:* the earlier "record index = `src[0]`" reading of the
   T8/T12 arms is wrong; it is `src[1]` (D5.1). Anything
   downstream that was derived from the old reading (e.g. the "T12 bit index = src[0]" sentence in §5)
   should be re-read as "bit index = `src[1]`".
3. **`store_per_view_output` (886) is unhandled** by `lower_mesh_intrinsic` — `tu_nir_lower_mesh`
   itself is called with a `bool` 3rd argument (0x9aca54, from `tu_compile_shaders`), which may gate
   multiview mesh. Not decoded: whether the vendor simply never enables `per_view` for mesh, or
   rejects it earlier. A pipeline with multiview + mesh would tell.
4. **`layout[0x4d..0x54]` vs the three scan booleans** (`[sp+0x284/0x288/0x28c]` = CULL/VIEWPORT/LAYER
   seen, and the PRIMITIVE_ID count at `[sp+0x210]`): almost certainly the same fields, but the layout
   struct offsets are not readable out of this image (the fork's `tu_shader.h` is not in the tree —
   `src/freedreno` in `Adreno-Tools-Drivers/turnip_workdir/mesa` contains **no** mesh/AQE code at all, so the vendor tree is
   patched beyond it).
5. Items 2–7 of the third-pass list are unchanged: T8/T10/T12 descriptor identity, the never-written
   `layout[0x1c]/[0x20]/[0x24]/[0x28]`, the `C`-byte prefix, the flags word, and the two dead command
   fields — all still want one capture.

## Fifth pass

Scope: only the three arms D4 rows 4–7 left unimplemented — `0x16/0x17` (layer/viewport), `0x18`
(primitive shading rate), `0x1b` (primitive indices). No record semantics are re-litigated here.

Method: full linear disassembly of `lower_mesh_intrinsic` (0x9ae5b0 … 0x9afec8, 1 606 instructions) plus
`_nir_build_store_shared` (0x9b1854), `_nir_build_load_global_offset` (0x9b0ad4),
`_nir_build_store_global_offset` (0x9b0cb8), the layout writer in `tu_nir_lower_mesh`
(0x9ad480 … 0x9adc74) and `nir_op_infos` (0xd36868, stride 0x38, file offset vaddr−0x8000) for the op
numbers. Every arm below was reached by walking the branch graph from 0x9ae5b0, not by eyeballing
proximity; each entry edge is quoted.

---

### E1 — LAYER/VIEWPORT: one block, two edges; `0x16` is the shift-by-8 one

The conflict is real but small: the third pass read "`0x9af4c8`-`0x9af52c` tests selector == 0x16" and
concluded "shift 8 ⇒ bits 11:8"; the fourth pass assigned `0x16 → 7:4, 0x17 → 11:8`. Both describe the
same eleven instructions. The listing decides it.

**Entry (CERTAIN).** `0x9ae750 and w9, w8, #0x7e` / `0x9ae754 cmp w9, #0x16` / `0x9ae758 b.ne 0x9ae824`.
One test admits *both* 0x16 and 0x17 (and, unreachably, 0x96/0x97 — the value is re-masked to 7 bits at
0x9ae768 `and w28, w8, #0x7f`). The pair then splits twice *inside* the block:

**(a) which layout field — the staging bias.**
```
0x9ae774  cmp  w28, #0x16
0x9ae778  mov  w8, #0x20
0x9ae77c  mov  w9, #0x1c
0x9ae788  csel x8, x9, x8, eq        ; 0x16 -> 0x1c, 0x17 -> 0x20
0x9ae794  ldr  w8, [x21, x8]        ; layout[0x1c] or layout[0x20]
```
**0x16 reads `layout[0x1c]`, 0x17 reads `layout[0x20]`.** That is the first binding witness.

**(b) which shift.** The store block is 0x9af3dc … 0x9af574; it is entered from `0x9aebb8 b.eq 0x9af3dc`
(layout field == 0) and by fall-through from `0x9af3d8 b.ne 0x9aebbc` (field != 0, store op):
```
0x9af4c0  bl   _nir_build_load_global_offset   ; 1 x 16-bit read at base8 + wgid + idx*stride + C
0x9af4c8  mov  x0, x19 ; 0x9af4cc mov x1, x24 ; 0x9af4d4 nir_channel(src[0].ssa, 0)
0x9af4d8  cmp  w28, #0x16
0x9af4e0  b.ne 0x9af500
0x9af4ec  mov  w2, #0x8
0x9af4f0  bl   nir_ishl_imm(value, 8)          ; ONLY for selector 0x16
0x9af508  b.eq 0x9af520                        ; (bit_size == 16 already)
0x9af518  bl   nir_build_alu1(376 u2u16)
0x9af528  bl   nir_build_alu2(300 ior)         ; old | shifted
```
The `0x17` edge branches to `0x9af500`, which skips the shift and feeds the channel straight into the
`u2u16`/`ior`.

**CERTAIN: `0x16` = LAYER → bits 15:8 (byte 1); `0x17` = VIEWPORT → bits 15:0 (byte 0 for any value
< 256).** There is no 4-bit field here, and **neither edge masks the old word** — the value is OR'd into the
16-bit word exactly as it came out of the 16-bit load. The only `iand` on a loaded T8 word in the whole
function is `0x9aed70 mov w2, #-0xf1` (0xffffff0f), which belongs to the **0x18** arm (E2).

**Why both earlier passes went wrong.** The third pass saw two RMW shapes — one with `iand 0xf`/`ishl 4`/
`iand ~0xf0`, one with `ishl 8`/no mask — and assumed they were two copies of *one* arm. They are two
different arms that merely converge on one `store_global_offset` call (0x9af570; the 0x18 arm reaches it
with `0x9aedc0 b 0x9af564`). From "same arm, shift 8 instead of 4, no mask" the "bits 11:8" was inferred
from a field width that does not exist in this arm. The fourth pass then took the `0x18` arm's 7:4 and
attached it to `0x16`.

**Corollary — `layout[0x1c]/[0x20]` are not masks.** C1 called them per-variant masks because 0x9ae7a4
`ands x24, x9, x8` looks like a mask test. It is a zero test on a staging bias: the field is reconstructed
as a constant (0x9af36c `nir_load_const_instr_create` … 0x9af3c8 `nir_build_alu2(256 iadd)`) and added to
`4*idx` (0x9ae76c `nir_imul_imm(...,4)`), and the zero edge simply skips the add — the block then stages at
`4*idx + 0`. Four adjacent u32s, 0x1c/0x20/0x24/0x28, are the layer / viewport / cull / shading-rate
staging bases (0x24 = C2's T12 arm at 0x9ae854; 0x28 = E2). INFERRED for the "base" name, CERTAIN that the
value is added to a shared-memory address and consumed by `store_shared`.

**UNRESOLVED, and it matters for a port:** VIEWPORT's `ior` is 16 bits wide over the same word 0x18 writes
at 7:4. A primitive with `gl_ViewportIndex >= 16` *and* a shading rate corrupts the rate nibble, in either
order. Either the vendor assumes viewport < 16 in mesh shaders, or the two outputs are never live together.
What would settle it: one capture with both written, or the AQE tag-layout document. Do not "fix" the
overlap in a port; reproduce it and note it.

---

### E2 — PRIMITIVE_SHADING_RATE (0x18): 16-bit RMW at `C`, bits 7:4; staging at `4*idx + layout[0x28]`

**Entry (CERTAIN).** `0x9aebe0 cmp w27,#0x373` / `0x9aebe4 b.eq 0x9aebf0` / `0x9aebe8 cmp w27,#0x1f4` /
`0x9aebec b.ne 0x9af594`; `0x9aebf0 cmp x9,#0x18` / `0x9aebf4 b.ne 0x9af578`. The arm serves 883 (store)
and 500 (load) — the per-primitive pair, never 885.

**Three parts, all CERTAIN:**

1. **shared staging (0x9aebf8 … 0x9aec6c).**
```
0x9aec04  mov  w23, #0x4                 ; access = 4
0x9aec08  nir_imul_imm(x22, 4)           ; x22 = record index (src[1].ssa for 883, D5.1)
0x9aec0c  ldr  w2, [x21, #0x28]          ; layout[0x28]
0x9aec18  nir_iadd_imm(4*idx, layout[0x28])
0x9aec64  ldr  x23, [x20, #0x88]         ; value = src[0].ssa
0x9aec6c  bl   _nir_build_store_shared
```
   indices struct at `x29-0xd0`: base 0 and align_mul 4 from the template at 0xb0700
   (`04 00 00 00 00 00 00 00`, copied to +0x00 and +0x10 by 0x9aec48/0x9aec54), `+0x08 = 4` (access,
   0x9aec60 `stp w23, w8`), `+0x0c = write_mask` taken from the *incoming* store's own `WRITE_MASK`
   (0x9aec50 `ldrb w8,[x8,#0x24]` = `index_map[1]`, 0x9aec5c `ldur`). The staged value is the raw
   `src[0]` at its own width (32), **not** the masked nibble: 4 bytes per primitive.

2. **T8 read-modify-write (0x9aec70 … 0x9aed88).** Address built at 0x9aec70-0x9aecd0
   (`wgid.x*(layout[8]*layout[0x38]) + idx*layout[8]`, then `+ C` with the same
   `C = (layout[0x44]==1) ? 6 : 2*layout[0x44]` at 0x9aeca4-0x9aecb0), 16-bit load at 0x9aecfc
   (`w2 = 0x10`), then:
```
0x9aed20  nir_channel(loaded, 0)
0x9aed2c  mov  w2, #0xf
0x9aed30  nir_iand_imm(value, 0xf)
0x9aed3c  mov  w2, #0x4
0x9aed40  nir_ishl_imm(..., 4)
0x9aed4c  cmp  w8, #0x10 ; 0x9aed60 nir_build_alu1(376 u2u16)
0x9aed70  mov  w2, #-0xf1              ; 0xffffff0f
0x9aed74  nir_iand_imm(old, 0xffffff0f)
0x9aed88  nir_build_alu2(300 ior)
```
   ⇒ `new = (old & 0xffffff0f) | ((value & 0xf) << 4)`. **Field: bits 7:4, everything else preserved.**

3. **T8 store.** `0x9aedc0 b 0x9af564` → the common tail: `mesh_aqe_pointer(8)` as base (0x9aecd8),
   `_nir_build_store_global_offset(value=x22, base=base8, offset=x21, indices=x4)` (0x9af570), with the
   store template at 0xae0a0 (`base 0, mask 0, access 4, align_mul 2`, the last from
   `0x9af550 ldr d1,[0x9b0058]` = `02 00 00 00`). **Width: 16 bits** — the value def is the `u2u16` of the
   `ior`, and `align_mul = 2` on both the load (0xae370: `base 0, access 4, align_mul 2, align_offset 2`)
   and the store. `write_mask` is derived (template 0 → `0x9b0db4 ~(-1<<num_components)` = 1).

**Refutation of the fourth pass on `layout[0x28]`: it has a writer.** 0x9adc54 `stp w8, w9, [x28, #0x28]`
in `tu_nir_lower_mesh`. So do 0x1c (0x9adc1c `stp w11, w8, [x28,#0x18]`), 0x20 (0x9adc48
`stp w12, w9, [x28,#0x20]`) and 0x24 (same `stp`). They are the tail of a running-region chain:
```
0x9adbfc  stp w17, w10, [x28,#0x10]
0x9adc1c  stp w11, w8,  [x28,#0x18]    ; +0x1c = align4(running)
0x9adc48  stp w12, w9,  [x28,#0x20]    ; +0x20, +0x24
0x9adc54  stp w8,  w9,  [x28,#0x28]    ; +0x28, +0x2c
0x9adc5c  str w8, [x28,#0x30]          ; align64([0x2c] + 0x47)
0x9adc60  ldr w9,[x25,#0x16c] ; 0x9adc68 cmp ; 0x9adc70 str w8,[x25,#0x16c]
```
i.e. four cumulative region ends, each used as the start of the next staging sub-buffer, with the last one
folded back into `shader->[0x16c]` (the size 0x9ad600/0x9ad614 later read). INFERRED that they are region
*ends* rather than region *sizes* (both fit the align4/align8/align64 arithmetic); CERTAIN that they are
written, which is what a port needs in order to stop treating `layout[0x28]` as unknown.

---

### E3 — PRIMITIVE_INDICES (0x1b): three u16 lanes + a preserved word, not an 8-bit pack

**Entry (CERTAIN).** `0x9af578 cmp w27,#0x373` / `0x9af57c b.eq 0x9af588` / `0x9af580 cmp w27,#0x1f4` /
`0x9af584 b.ne 0x9af594`; 0x9af588 `add x8, x21, x9, lsl #1` + `#0x1d8` (per-primitive table), 0x9af594/
0x9af598/0x9af59c `#0x158` (per-vertex table); then `0x9af5a0 cmp x9,#0x1b` / `0x9af5a4 b.ne 0x9af6a4`.
The table choice survives only as the shared-memory base of a per-location u16 table — the *body* never
reads it. Both store ops reach it (883 and 885). Note the body is **0x9af5a8 … 0x9afa70**, not
0x9af5a0-0x9af6a4: 0x9af6a4 is just the first of the two shared tails.

**(a) address.**
```
0x9af5a8  ldr  w2, [x21, #0x8]                     ; layout[0x8]
0x9af5b4  bl   nir_imul_imm(x22, layout[0x8])      ; idx * stride
0x9af5b8  ldr  w2, [x21, #0x4]                     ; layout[0x4]
0x9af5c4  bl   nir_iadd_imm(..., layout[0x4])       ; + region size
...
0x9af834  ldr w8,[x21,#0x38] ; 0x9af838 ldr w9,[x21,#0x8] ; 0x9af840 mul w1,w9,w8
0x9af844  bl   mesh_aqe_workgroup_offset            ; wgid.x * (stride * per_wg)
0x9af854  bl   nir_imul_imm(x22, layout[0x8])       ; idx * stride (again)
0x9af86c  bl   nir_build_alu2(256 iadd)             ; wgid term + idx*stride
0x9af8a4  bl   nir_iadd_imm(..., C)                 ; C = (layout[0x44]==1)?6:2*v
```
`layout[0x8]` is the per-record stride (written 0x9ad63c from `DRAW_REGS[0xea4/4 + shader->[0x1b8]]`,
§2) and **`layout[0x4]` is the same word as `layout[0x0]`**: `align64(shader->[0x16c] + 0x3f)`, computed at
0x9ad600-0x9ad60c and stored by `0x9ad63c stp w1, w3, [x28, #0x4]`. So the indices table sits at
`base8 + region_size` and uses the metadata record stride. (CERTAIN values; INFERRED "second table".)

**(b) the pack — 16-bit lanes, chosen by `layout[0x44]`.**
```
0x9af5c8  ldr  x27, [x20, #0x88]        ; value = src[0].ssa (the uvec3)
0x9af5dc  nir_channel(x27, 0) ; u2u16 if bit_size != 16      (0x9af604)
0x9af610  nir_imm_intN_t(0, 16)         ; default lane
0x9af61c  cmp  w8, #2 ; 0x9af628 b.lo 0x9af830
0x9af638  nir_channel(x27, 1) ; u2u16
0x9af660  cmp  w8, #3 ; 0x9af668 b.ne 0x9af834
0x9af678  nir_channel(x27, 2) ; u2u16
0x9af950  cmp w8,#3  -> 0x9af984 nir_build_alu4(447, c0, c1, c2, old)
0x9af95c  cmp w8,#2  -> 0x9af96c nir_build_alu3(446, c0, c1, old)
0x9af9d4  otherwise  -> 0x9af9f0 nir_build_alu4(447, c0, c0, c0, old)
```
`nir_op_infos[446] = "vec3"`, `[447] = "vec4"` (read out of the ELF). **There is no 8-bit packing at
all**: each channel of the `uvec3` becomes its own **16-bit lane** (`u2u16`, op 376), and the value stored
is a `vec4` for `layout[0x44]==3`, a `vec3` for `==2`, and a `vec4` with c0 triplicated for 0/1.
That is the "packing decision" a port would otherwise have guessed as `pack_32_4x8`; it is not.

**(c) read-modify-write, store, staging.**
```
0x9af8d4  _nir_build_load_global_offset(1x16, base8, off+C)     ; preserved lane
0x9af8e0  ldr  w8, [shader, #0xd8] ; 0x9af8e4 cbz -> skip
0x9af904  _nir_build_load_const_ir3(0) (indices 0x2100000000)
0x9af910  nir_ishl_imm(..., 8) ; u2u16 ; 0x9af948 nir_build_alu2(300 ior)
0x9afa48  _nir_build_store_global_offset(value=packed, base=base8, offset = off /* no C */)
0x9afa6c  _nir_build_store_shared(value=packed, addr = idx*layout[8] + layout[4])
```
Width: **`num_components` × 16 bits = 48 or 64 bits**, `align_mul = 2` (template 0xae0a0 =
`00…00 04 00 00 00` → base 0, mask 0, access 4, align 2), `write_mask` derived =
`(1 << num_components) - 1` (0x9b0db4). The global store's `ACCESS` is 4 when any of
`layout[0x4d]&1`, `[0x4e]&1`, `[0x4f]&1`, or `[0x51] != 0`, else 0 (0x9afa14-0x9afa8c); the shared
staging copy uses `access = 2` (0x9afa4c `mov w8,#2` → struct +0x10) and an address **without** the wgid
term (x23 = 0x9af5cc, `idx*stride + layout[0x4]`).

**Two asymmetries to carry into a port.**

1. The read is at `off + C`, the write at `off`. For `layout[0x44]` ∈ {1,2,3} (C = 6, 4, 6) that is exactly
   "rewrite lanes 0..N-1 and preserve the 16-bit word at C", which is self-consistent. For
   `layout[0x44]==0` (C = 0) the word read at `off` is discarded and `old` is written to lane 3 — a
   combination the vendor probably never builds. UNRESOLVED how `layout[0x44]==0` is meant to behave.
2. The `shader+0xd8` guard is a real conditional: when that word is nonzero the preserved lane is first
   OR'd with `load_const_ir3(0) << 8` (0x9af8e8-0x9af948). INFERRED: an 8-bit-shifted copy of constant
   slot 0 in the spare lane; what would settle it is the fork's `nir.h` at offset 0xd8, or a dump with the
   flag both ways. Note it is a *constant-register* value, not `src[0]`.

---

### Corrections to earlier passes (fifth pass)

1. **D4 rows 4/5** (`0x16 → 7:4`, `0x17 → 11:8`) are wrong: `0x16 → 15:8`, `0x17 → 15:0`. The third pass's
   selector binding was right and its field width wrong; the fourth pass inverted both.
2. **C1's "`layout[0x1c]/[0x20]` are per-variant u32 masks"** — they are the layer/viewport shared-staging
   biases, added to `4*idx`, with a zero-skip rather than a mask test.
3. **C1's "0x18 = tag write into T8 at C plus a shared-memory staging store"** is correct as far as it
   goes; the missing quantities are now: 16-bit T8 store, field bits 7:4, staging `4*idx + layout[0x28]`
   at 32 bits with `access = 4`.
4. **Fourth-pass open question 5, "the never-written `layout[0x1c]/[0x20]/[0x24]/[0x28]`"** — refuted;
   all four are written at 0x9adc1c / 0x9adc48 / 0x9adc54.
5. **D4 row 7, "a uvec3 of 8-bit indices"** — no 8-bit pack exists; lanes are 16-bit and the store is
   48/64 bits.

---

## Open questions (updated after the fifth pass)

Closed this round: the LAYER/VIEWPORT nibble binding (E1 — it is not a nibble at all), the 0x18
width/bit/staging base plus the `layout[0x28]` writer (E2), and the 0x1b packing arithmetic (E3).

1. **VIEWPORT vs shading rate share bits 7:4** of the 16-bit T8 word (E1). Settle with a capture whose
   mesh shader writes both, or the AQE tag-layout document.
2. **`layout[0x44]==0` with a 0x1b store** reads at `off+0` and preserves lane 3 from there (E3.1).
   Probably unreachable; a pipeline that reports `layout[0x44]==0` and writes
   `PrimitiveTriangleIndicesEXT` would decide it.
3. **`nir_shader+0xd8`** — the guard around the `<<8` insertion in the 0x1b arm (E3.2). Identity unknown
   from the image; the fork's `nir.h` or a two-way dump would settle it.
4. **`layout[0x4d..0x51]`** now have a second, concrete use: they select the indices store's `ACCESS`
   (0x9afa14-0x9afa8c). §2 still calls them unnamed feature bits.
5. **Staging readers.** All five per-primitive outputs are copied into shared memory
   (`4*idx + layout[0x1c/0x20/0x24/0x28]`; indices use `idx*layout[8] + layout[4]`). Who consumes that
   staging — the AQE, a second draw, or a spill path — is still unknown, and it is the difference between
   "cheap store" and "load-bearing".
6. **The region chain 0x10…0x30** (E2) is decoded only as arithmetic; the sub-region names remain guesses,
   as does "region end" vs "region size".
7. `store_per_view_output` (886) and non-arrayed `store_output` (881) are still unhandled
   (fourth-pass item 3 and D4 rows 9/10) — unchanged, and still worth a guard rather than an emulation.
8. Third-pass items 2–7 unchanged: T8/T10/T12 descriptor identity, the `C`-byte prefix, the flags word,
   the two dead command fields.

## Sixth pass — the staging-base chain, shape only

Disassembled `0x9adbf0-0x9adc60` inside `tu_nir_lower_mesh`. The chain is a cumulative region
allocator: each field is the previous end rounded up, and the four staging bases are consecutive
aligned ends.

| instruction | effect |
|---|---|
| `0x9adbfc stp w17, w10, [x28,#0x10]` | `layout[0x10] = w17`, `layout[0x14] = w10` |
| `0x9adc1c stp w11, w8, [x28,#0x18]` | `layout[0x18] = w11`, `layout[0x1c] = align4(w12+3)` |
| `0x9adc48 stp w12, w9, [x28,#0x20]` | `layout[0x20] = align4(w12)`, `layout[0x24] = align4(w9)` |
| `0x9adc54 stp w8, w9, [x28,#0x28]` | `layout[0x28] = align4(w8)`, `layout[0x2c] = align8(w10)` |
| `0x9adc5c str w8, [x28,#0x30]` | `layout[0x30] = align64(w10+0x47)` |

CERTAIN: the field sequence, the alignments (4, 4, 4, 8, 64), and that `0x1c`/`0x20`/`0x24`/`0x28` are
the four staging bases the output arms read.

NOT yet recovered: the input expressions (`w11`, `w12`, `w9`, `w10`, `w13`, `w14`, `w17`), which are
computed earlier in the 0x1b84-byte function. Without them only the alignment skeleton can be ported,
and a base of `align4(unknown)` is worth no more than the zero it replaces — so the four staging
stores keep aliasing at `4*idx` until those inputs are decoded.

### Sixth pass, addendum — two of the input expressions

Disassembling back to `0x9adbb0` resolves the tail of the chain:

| instruction | effect |
|---|---|
| `0x9adbcc orr w14, w14, #0x3f` + `0x9adbd0 madd w13, w17, w13, w14` | `w13 = w17*w13 + (w14 | 0x3f)` |
| `0x9adbec and w10, w13, #0xffffffc0` | `w10 = align64(w13)` — this is the "region end / output base" pair already recorded |
| `0x9adbd8 lsl w14, w12, #2` + `0x9adbf4 csel w13, w14, wzr, ne` | staging size = flag ? `w12*4` : 0 |
| `0x9adbf0 madd w12, w11, w12, w10` | `w12 = w11*w12 + w10` (the next region starts after the previous) |

CERTAIN: the two `madd`/`csel` forms and the `| 0x3f` bias before the align64 — this is the same
expression already recorded for `layout[0x00]/[0x0c]`, reached twice.

STILL MISSING: where `w11` and `w12` come from (the per-region counts/strides) and `w9`/`w15`/`w17`
(the feature flags). They are set further back, and each step back costs another window of a
0x1b84-byte function.

### Sixth pass, second addendum — the loop tail that produces w11

`0x9adb14-0x9adb40`, immediately after the output-table store `strh w17,[x28,x0,lsl#1]`:

| instruction | effect |
|---|---|
| `0x9adb24 add w11, w11, #0xf` + `0x9adb30 and w11, w11, #0xfffffff0` | `w11 = align16(w11 + 15)` — a running region size, 16-byte granular |
| `0x9adb28 and w0, w16, #0xfffffffe` + `0x9adb2c and w16, w16, #0xfe` | counts rounded to even |
| `0x9adb34 add w17, w17, w16, lsl #4` | table offset advances 16 bytes per slot, as the table fill already showed |
| `0x9adb38 add w2, w2, w0` | running element count += even-rounded count |
| `0x9adb14/0x9adb3c strb w2,[x28,#0x47]`, `strb w0,[x28,#0x48]` | two more layout flag bytes written from these counts |

So `w11` is a **running size accumulated 16-byte-aligned**, and the 16-byte slot granularity is
consistent with the output table's `+0x10` step. `w12` — the multiplicand in
`0x9adbf0 madd w12, w11, w12, w10` — is still not pinned: it is live across the whole loop and is
read before any of the three windows examined so far define it.

### Seventh pass — w12, the gates, and the chain ported

`w12` is **`shader[0x1b6]`, i.e. `nir->info.mesh.max_primitives_out`**, and the same register holds
it from its load to the `madd`; nothing between rewrites it.

| instruction | effect |
|---|---|
| `0x9ad620 ldrh w12,[x25,#438]` + `0x9ad624 str w12,[x28,#0x38]` | `w12 = max_primitives_out`, also `layout[0x38]` |
| `0x9adbf0 madd w12,w11,w12,w10` | `w12 = <0x1d8 table total> * max_primitives_out + <0x14>` |

No branch in `0x9ad620-0x9adbf0` and no `bl` interrupts that range, and no other branch in the
function targets `0x9ad620-0x9adc60`, so `w12` at the `madd` is that load. The three partners:

| value | definition | site |
|---|---|---|
| `w13` (madd's addend base) | `shader[0x1b4]` = `max_vertices_out` | `0x9ad618 ldrh w13,[x25,#436]` |
| `w11` (madd's multiplier) | the `0x1d8` table's total: `mov w11,wzr` then `+0x10` / `+4*comps` per entry | `0x9ad5fc`; `0x9ad694`, `0x9ad6f8` |
| `w17` (`layout[0x10]`) | the `0x158` table's total: `+0x10` per slot, `+4` for PointSize | `0x9adab8`-`0x9adb10` |

So `layout[0x10]`/`0x18` are record **strides**, not workgroup counts: the size budget multiplies
them by `max_vertices`/`max_prims` (`0x97ce9c umull x9,w14,w13` with `w14=[x2,#52]`, `w13=[x2,#16]`;
`0x97cea0` the sibling with `[x2,#56]`/`[x2,#24]`). That corrects the `wg_count_x`/`wg_count_y`
naming the earlier passes carried.

The chain, with `M = w11*w12 + align64(w17*w13 + (w14|0x3f))`:

| field | value | sites |
|---|---|---|
| `0x10` | `w17` | `0x9adbfc stp w17,w10` |
| `0x14` | `align64(w17*max_vertices + (output_base-expr \| 0x3f))` | `0x9adbd0`, `0x9adbec` |
| `0x18` | `w11` | `0x9adc1c stp w11,w8` |
| `0x1c` | `align4(M + 3)` | `0x9adbf0`, `0x9adc08`, `0x9adc14` |
| `0x20` | `align4(0x1c + (LAYER ? 4*max_prims : 0))` | `0x9adbf4 csel`, `0x9adc10`, `0x9adc38` |
| `0x24` | `align4(0x20 + (VIEWPORT ? 4*max_prims : 0))` | `0x9adc00 csel`, `0x9adc18`, `0x9adc40` |
| `0x28` | `align4(0x24 + (CULL_PRIMITIVE ? 4*max_prims : 0))` | `0x9adc0c csel`, `0x9adc24`, `0x9adc34` |
| `0x2c` | `align8(0x28 + (PRIMITIVE_SHADING_RATE ? 4*max_prims+7 : 4))` | `0x9adc28`-`0x9adc4c` |
| `0x30` | `align64(0x2c + 0x47)`; `shader[0x16c] = max(shared_size, 0x30)` | `0x9adc50`-`0x9adc70` |

The four `csel` predicates are **varying-slot bits of the mask word at `shader[0xc8]`**
(`0x9accc0 ldr x27,[x25,#200]` then `0x9accc8/0x9acccc/0x9acce8/0x9accd0 ubfx` bits 22/23/28/24):
`VARYING_SLOT_LAYER` = 22, `_VIEWPORT` = 23, `_PRIMITIVE_SHADING_RATE` (= `_FACE`) = 24,
`_CULL_PRIMITIVE` (= `_BOUNDING_BOX0`) = 28. So the mask is `per_primitive_outputs`, and the LAYER
test ORs in `shader[0xd8] != 0` (`0x9ad4a8 ldr w10,[x25,#216]`, `0x9adb74/0x9adb7c`,
`0x9adbd4 tst w10,#1`) — an offset probe against this tree's `nir.h` puts `info.per_primitive_outputs`
at `nir_shader+0xc8` and `info.view_mask` at `+0xd8` (both structs hold `shared_size` at `0x16c`, so
the two low offsets coincide). **Open question 3 is therefore answered: `nir_shader+0xd8` is
`info.view_mask`.**

Two gates still skip the `0x9adb14-0x9adb40` block, which is the only place `w11` is `align16`'d and
`w17` gains `16 * <per-primitive entry count>`: `0x9adb18 tbz w26,#0` (arg3 bit 0) and
`0x9adb1c tbz w20,#0`, where `w20 = [sp,#528]`, a bool the intrinsic scan sets at `0x9ad008-0x9ad014`
when an op `0x1f4`/`0x373` store with an inner op `!= 0x15` is present. A lowering without those
arguments (this tree's) takes both branches, so `layout[0x18]` is the raw `0x1d8` total and
`layout[0x10]` carries no reservation.

Ported as `tu_mesh_layout_fill_regions()` in `tu_mesh_aqe.cc`, called from
`tu_mesh_layout_fill()`; the mask is built from `tu_mesh_output_usage`'s per-primitive flags because
this tree's fill runs before the `nir_lower_io()` that `nir_gather_info()` counts the mask from. The
four bases are asserted monotone and disjoint for a synthetic case in
`src/freedreno/vulkan/tests/mesh_output_table_test.cc`.

### Eighth pass — the remaining code items, and where the port now stops

Two items on the port's open list closed in the tree this pass; the third is named precisely and
stays closed on purpose.

**1. `shader+0xd8` is `info.view_mask`, and the PRIMITIVE_INDICES insertion is ported.**
The guard at `0x9af8e0 ldr w8,[x25,#0xd8]` / `0x9af8e4 cbz` is the same field the LAYER gate ORs in
(`0x9ad4a8`, `0x9adb74`, seventh pass), so E3.2's trigger is a multiview shader, not a mystery flag.
The arm is `old |= u2u16(load_const_ir3(0) << 8)` (`0x9af904` load, `0x9af910` shift, u2u16,
`0x9af948` ior) — constant slot 0, the same c0 word `aqe_global_workgroup_index` uses as the
per-workgroup bias (`0x9b02dc`). Ported in `t8_primitive_indices_store()` under
`b->shader->info.view_mask != 0`.

**2. Shared size grows to the layout bound.** `0x9adc60-0x9adc70` folds `layout[0x30]` back into
`shader[0x16c]`: `shared_size = max(shared_size, staging_limit)`. Ported at the end of
`tu_nir_lower_mesh()`, before ir3 finalizes.

**3. The stage itself.** `tu_nir_lower_mesh` consumes 827/883/885 and leaves only generic NIR
(global/shared stores, `load_workgroup_id`, `load_const_ir3`), so the lowering half is complete.
What is not: ir3's compilation of the MESH stage. Our tree's `tu_pipeline_builder_compile_shaders()`
refuses any stage >= `MESA_SHADER_STAGES` before it can index the per-stage arrays, so a mesh
pipeline can never reach the lowering, and `tu6_emit_variant()` has no mesh/task arm. The vendor
closes this with ir3 code that leaves no symbols in the stripped `.so` (all 25-30 P6 symbols are
`tu_*`; there is no `ir3_*mesh*`), i.e. the vendor's ir3 variant carries mesh state (AQE prologue,
`set_vertex_and_primitive_count` handling, the 0x158/0x1d8 output tables) that this tree's ir3
does not. Lifting the refusal without that would put MESH NIR into `emit_instructions()`'s
UNREACHABLE, or worse, compile it as something that writes no metadata — the silent-corruption
case the refusal exists to prevent. So the refusal stays; it is the last item and it is an ir3
port, not a NIR one.
