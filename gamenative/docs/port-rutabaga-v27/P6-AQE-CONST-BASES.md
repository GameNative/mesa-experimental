# P6 — AQE const bases, the 0x7a packet, and the "prebuilt" mesh program state

Static re-derivation against the vendor binary only.

* spec: `/data/workspace/Hacking/drivers/Turnip-Rutabaga-v3/libvulkan_freedreno.so`
  (ELF aarch64, md5 `781061c5fbde0c349bf29726e5c77140`), `.text` VMA = file offset + 0x4000,
  `.rodata` VMA == file offset (readelf §, verified).
* tooling: `llvm-objdump -d --no-show-raw-insn` (LLVM 23.1.5), `llvm-nm -C`, whole-`.text`
  dump kept at `$TMP/full.txt` for the immediate scans.
* Nothing here is from memory or from a device run; every value is either a quoted instruction or
  marked UNKNOWN. Where a claim is an interpretation of an address/size the phrase used is
  INFERRED, and the next measurement is named.

---

## 0. Verdict

| question | answer |
|---|---|
| Does any code write const slots c8..c13? | **No.** No instruction computes an AQE address; the three region immediates exist only inside `tu_emit_mesh_dispatch_packet`. The only const-file write in the mesh path is the bulk `CP_LOAD_STATE6_FRAG` upload of the bound program's const window, whose data contains no AQE pointer. |
| Then who fills c8/c10/c12? | The 0x7a packet consumer (CP/AQE firmware — not in this image). INFERRED, but now with a specific candidate field set: the three in-BO `(addr64, size32)` tuples at payload dwords 22..30. |
| What is pipeline+0x2b0? | A `tu_draw_state` (`{u64 iova; u16 size; bool writeable;}`) built **at pipeline create** by running the ordinary draw-state emitters into a stack `tu_cs` and copying the result into a sub-stream. `tu_mesh_draw_begin` **points the CP at it** (draw-state group 2) and does not rebuild it. |
| Is there a register that marks the program as mesh/AQE? | No dedicated bit. The mesh path reprograms six A8XX registers that are all *graphics-pipeline* registers (PC_CNTL, VPC_PC_CNTL, PC_STEREO_RENDERING_CNTL, VPC_STEREO_RENDERING_VIEWMASK, VPC_UNKNOWN_CNTL, VFD_CNTL_6) and binds the program in the **VS_BINNING** group. The strongest "mesh mode" candidate is `VPC_UNKNOWN_CNTL (0x9313)`, nonzero for the duration of the draw and cleared in `end`. |
| The fault `status=0x0060ab1f` | **RETRACTED — see §5.** It reads like `(value << 16) | register` and 0x0060 is `CS_STATE|CS_UAV`, so this was reported as the cause; a device run with the mesh stage compiled as a *graphics* variant moved the register to `SP_VS_CNTL_0` (0xa800) and left the high half at 0x0060. The high half is a fixed error code, not the value written. The protected-mode write is downstream noise from the page fault at VA 0, which remains unexplained. |

---

## 1. Q1 — is there *any* writer of c8..c13 in the mesh path?

### 1.1 What the shader side asks for (recap, re-verified)

`mesh_aqe_pointer(nir_builder*, unsigned slot)` @ 0x9b1680:

```
0x9b16a4  nir_load_const_instr_create(b->shader, 1, 32)      ; the (unused) offset operand, 0
0x9b16d0  nir_intrinsic_instr_create(shader, 343 /load_const_ir3/)
0x9b16f0  nir_def_init(&def, 2 components, 32)               ; one u64
0x9b1724  str w20,[x8,#0x3c]     ; const_index[info->index_map[BASE]-1] = slot  (x8 = +(0x23))
0x9b1744  nir_build_alu1(op 332) ; pack the 2x32 into u64
```

So the shader's value is *exactly* the 64-bit const-file content at `slot`, with no arithmetic of
its own. Slots used by the mesh lowering: **8** (0x9aecd8, 0x9af48c, 0x9af890, 0x9b1538),
**10** (0x9afac8), **12** (0x9ae920). Two dwords each ⇒ **c8..c13**.

### 1.2 Negative proof: the address never exists as a value

Exhaustive scans over the whole `.text` dump (1,069,647 instructions):

| immediate | occurrences |
|---|---|
| `0x1850000` | **1** — `0x97cfa4 mov w10,#0x1850000` (packet emitter) |
| `0x2050000` | **1** — `0x97cfb4 mov w12,#0x2050000` (packet emitter) |
| `0x1800000` | 13, of which only `0x97cf70` is AQE-related (the rest are `0x18000000`/`-0x18000000` immediates in unrelated code) |
| `0x2073000` (BO iova) | 0 as a single immediate; assembled only at `0x97c4c0/0x97c4d0` (BO alloc size) and `0x97c9d4/0x97c9dc` (the memset length) |
| `0x2053000` (region E) | 0 as a single immediate; `0x97cf0c mov w14,#0x3000` + `0x97cf10 movk w14,#0x205,lsl#16` |
| `0x1068000` | 0; assembled `0x97cf6c mov w13,#0x8000` + `0x97cf74 movk w13,#0x106,lsl#16` |

`device+0x27d0` (the BO handle) still has exactly four references: 0x97c474, 0x97c4f8, 0x97cf1c,
0x98e064. There is no fifth, and none is near a const emitter. **CERTAIN negative**: this `.so`
never materialises `base + region` anywhere except as the packet payload.

### 1.3 What *does* write the const file in the mesh path

Chain (all addresses verified):

```
tu_mesh_draw_begin<8> 0x97c438
  0x97c494  bl tu6_draw_common<8>           0x97d240
             0x97dc18  bl tu_emit_consts<8> 0x97eaa4
                        -> tu6_emit_const  0x9d8170
```

`tu6_emit_const` is the only const-file writer reachable from the mesh draw. Its two emission
paths both build **CP_LOAD_STATE6_FRAG** (opcode 0x32):

* inline form: header built at `0x9d82c0-0x9d82cc` (`mov w12,#0x8005; movk w12,#0x7032,lsl#16`
  = `0x70328005`), payload word at `0x9d8350` = `(dst & 0x3fff) | (state_block<<18) |
  ((ndwords>>2)<<22) | 0x4000`, then `memcpy` of the caller's data at `0x9d836c`;
* bulk form: header `0x7032....` at `0x9d8328`/`0x9d8368`, `memcpy` at `0x9d836c`,
  `cs->cur += 4*ndwords` at `0x9d8374`.

The **destination offset is not an AQE slot**: it comes from the pipeline's `ir3_const_state`

```
0x9d818c  x8 = *(device+0x1a80); x8 = *(x8+0x20b8); ldrb w8,[x8+0x2ed]   ; chip feature
0x9d81ac  mov w9,#0x24 ; 0x9d81a8 mov w8,#0x1c     -> const_state[0x24] or [0x1c]
0x9d81b0  csel x8,x9,x8,ne
0x9d81b4  ldr w22,[x2,x8]                          ; DST_OFF (dwords)
...
0x9d8218  mov w8,#0xdc ; 0x9d821c mov w9,#0xcc     -> const_state[0xdc] or [0xcc]
0x9d8228  ldr w22,[x2,x8]                          ; DST_OFF (dwords), other bank
```

and the length from `w3` (the caller's cap) clamped at `0x9d8234-0x9d823c`; the data is the
caller's `const uint32_t *` (x6/x1). That is a **bulk copy of the stage's whole const window
starting at DST_OFF**, so dwords 8..13 *are* covered by the upload — with whatever the const data
holds, which is pipeline constant data (push consts / driver params), never an address.

**New correction to P6-MESH-DECODE §B2**: `tu6_emit_xs_constants` (0xa05008) is **not** on the
mesh path at all — its only call sites are 0x916aec/0x916b00 (`r3d_common<6>`), 0x91a080/0x91a094
(`r3d_common<7>`), 0x91da74/0x91da88 (`r3d_common<8>`). The mesh path's const upload is
`tu_emit_consts<8>` → `tu6_emit_const`, i.e. the *draw-state* const upload, which is exactly why it
lands inside the group-2 blob.

### 1.4 Answer

**No code in this image writes c8..c13 with AQE addresses.** Two channels are possible in
principle and neither is used: (a) a dedicated `CP_LOAD_STATE6*` — absent (§1.2), (b) a baked
const in the program's const data — impossible without the address, and absent. Therefore the value
the shader reads at c8/c10/c12 can only be supplied by whoever consumes the 0x7a packet.

---

## 2. Q2 — the 0x7a packet, dword by dword, and where the bases must come from

`tu_emit_mesh_dispatch_packet<8>` @ 0x97ccb4,
args `(cmd_buffer*, tu_cs*, layout*, u32 w3, u32 w4, u32 w5, u64 x6, u32 w7)`.
Two `.rodata` templates: `0xb0370 = {0x707a001f, 5}` (direct), `0xb01e0 = {0x707a801e, 7}`
(indirect) — both read verbatim from the file, parity check on `cnt=31`/`30` and `opcode=0x7a`
passes. Cursor arithmetic: direct `x8 = pkt+0x14`, indirect `x8 = pkt+0x10`; both end with
`x8 += 0x6c` (`0x97cfd8`), giving 0x80 / 0x7c bytes total.

### 2.1 Direct form (header `0x707a001f`, 32 dwords)

| dw | value | emitted at |
|---|---|---|
| 0 | `0x707a001f` (opcode 0x7a, cnt 31) | 0x97ce34 (`str d0,[x8]`, d0 from .rodata 0xb0370) |
| 1 | `5` (form selector) | 0x97ce34 |
| 2 | `w3` = grid X | 0x97ce30 `stp w3,w4,[x8,#8]` |
| 3 | `w4` = grid Y | 0x97ce30 |
| 4 | `w5` = grid Z | 0x97ce38 `str w5,[x8,#0x10]` |
| 5 | lo(`cmd->[0x1a20]`) | 0x97ce4c |
| 6 | hi(`cmd->[0x1a20]`) | 0x97ce58 |
| 7 | hi(`cmd->[0x1a20]`) — duplicate | 0x97ce5c `stp w10,w9,[x8,#8]` |
| 8 | `*(u8*)(cmd+0x5734)` | 0x97ce5c |
| 9 | `0x100` | 0x97ce64 |
| 10 | `w13` = region size (`0x1000` if flags, else `total>>1`) | 0x97cf4c `stp w13,w14,[x8,#0x14]` |
| 11 | lo(base + `0x2053000` + `(w7&1)<<16`) | 0x97cf4c |
| 12 | hi(same) | 0x97cf68 `stp w14,w13,[x8,#0x1c]` |
| 13 | `0x10000` | 0x97cf68 |
| 14 | flag word `w11` | 0x97cf60 `stp w11,w13,[x8,#0x24]` |
| 15 | hi(base) — the shared high dword | 0x97cf60 |
| 16 | `0x1800000` | 0x97cf8c `stp w14,w10,[x8,#0x2c]` |
| 17 | lo(A0), `A0 = D - size_b - size_a` | 0x97cf8c |
| 18 | **hi(A0)** (`0x97cf94 lsr x10,x10,#32`) | 0x97cfa0 `stp w10,w9,[x8,#0x34]` |
| 19 | `size_a` = `w9` | 0x97cfa0 |
| 20 | lo(A1), `A1 = D - size_b` | 0x97cf98 `stp w12,w14,[x8,#0x3c]` |
| 21 | hi(A1) | 0x97cf98 |
| 22 | `size_b` = `w10` | 0x97cf84 `stp w10,w13,[x8,#0x44]` |
| 23 | lo(base + `0x1800000`) | 0x97cf84 |
| 24 | hi(base + `0x1800000`) | 0x97cfb0 `stp w12,w9,[x8,#0x4c]` |
| 25 | `0x40000` | 0x97cfb0 |
| 26 | lo(base + `0x1850000`) | 0x97cfbc `stp w10,w9,[x8,#0x54]` |
| 27 | hi(base + `0x1850000`) | 0x97cfbc |
| 28 | `0x800000` | 0x97cfcc `stp w9,w10,[x8,#0x5c]` |
| 29 | lo(base + `0x2050000`) | 0x97cfcc |
| 30 | hi(base + `0x2050000`) | 0x97cfd4 `stp w11,w9,[x8,#0x64]` |
| 31 | `0x3000` | 0x97cfd4 |

`D = *(*(device+0x1a80) + 0x1c10)` (0x97cf2c/0x97cf3c), `A0 < A1 < D` — a downward bump
allocator. `base` = `*(bo+0x10)` = bo iova (0x97cf34). `size_a = (layout[0x34]*layout[0x10])<<13`,
`size_b = (layout[0x38]*layout[0x18])<<13` (0x97ce98-0x97ceb0), each clamped to `0x780000` when
`size_a+size_b > 0xf00000` **and** `grid_x*grid_y*grid_z > 0x2000` and `layout[0x46] != 0`
(0x97cec4-0x97cf00).

**Grouping (INFERRED, and the only grouping that makes every dword accounted for):**
`{u64 addr, u32 size}` descriptors, one per region —

| region | addr dwords | size dword | where it points |
|---|---|---|---|
| E (per-view) | 11,12 | 13 = `0x10000` (stride) + 10 = `w13` | inside the BO at `+0x2053000 + parity<<16` |
| A0 | 17,18 | 19 = `size_a` | ordinary device memory (bump-allocated below `D`) |
| A1 | 20,21 | 22 = `size_b` | ordinary device memory, above A0 |
| B | 23,24 | 25 = `0x40000` | inside the BO at `+0x1800000` |
| C | 26,27 | 28 = `0x800000` | inside the BO at `+0x1850000` |
| D | 29,30 | 31 = `0x3000` | inside the BO at `+0x2050000` |

Dwords 14/15/16 form the header block `{flags, hi(base) shared, 0x1800000}`. **The anomaly to
keep flagged** is dword 16: its value is `0x1800000`, i.e. region B's *offset* rather than an
address or a size, sitting between `hi(base)` and `lo(A0)`. What the consumer does with it is
UNKNOWN; the next measurement is a capture of the AQE's register writes (or the AQE firmware
itself).

### 2.2 Indirect form (header `0x707a801e`, 31 dwords)

`d0 = 0x707a801e` (0x97cdc8), `d1 = 7`, `d2 = lo(x6)` / `d3 = hi(x6)` (0x97cdcc), and then
`indirect[N] == direct[N+1]` for every N ≥ 4. Our port's `out[k] = direct[k+1] (k>=3, payload
indexing)` is the same statement and is correct (verified against 0x97cdd4 → 0x97ce40).

### 2.3 The flags word (dwords 14) — composition, CERTAIN

```
0x97ce54  ldrb w11,[layout+0x4d]
0x97ce68..0x97ce90  tbnz/tbz bit0 of layout[0x4d],[0x4e],[0x4f],[0x50],[0x52],[0x53]
       if any set:  0x97ce94 mov w11,#1                      -> flags = 1 exactly
       else:        0x97d078 ldrb w9,[layout+0x54]; w11 = w9 | w19   (w19 = layout[0x4b]|layout[0x4c], 0x97ccb8-0x97cd28)
```
So the upper bits of `layout[0x54]` reach the packet **only** in the "none of the six bytes set"
case. Per-bit meaning still UNKNOWN (P6-MESH-DECODE §B4).

### 2.4 Where our port's fields land, and the two real deviations

`tu_mesh_aqe.h::tu_mesh_aqe_dispatch` → payload indices (p = dword-1 in the direct form):

| our field | our p | dword | vendor dword | OK? |
|---|---|---|---|---|
| selector | p0 | 1 | 1 | ✓ |
| grid_x/y/z | p1..p3 | 2..4 | 2..4 | ✓ |
| (dead `cmd[0x1a20]`, `cmd[0x5734]`) | p4..p7 | 5..8 | 5..8 | ✓ (zeros; see §2.5) |
| `TU_MESH_AQE_CONST_100` | p8 | 9 | 9 | ✓ |
| `region_size` | p9 | 10 | 10 | ✓ (value zero here) |
| region E | p10,p11 | 11,12 | 11,12 | ✓ |
| `CONST_10000` | p12 | 13 | 13 | ✓ |
| `flags` | p13 | 14 | 14 | ✓ (zero) |
| (hi(base)) | p14 | 15 | 15 | ✓ |
| `REGION_B` offset | p15 | 16 | 16 | ✓ |
| `sink_minus_w9` | p16 | 17 | 17 (lo A0) | ✓ |
| `sink_minus_w9` **again** | p17 | 18 | 18 = **hi(A0)** | ✗ **deviation** (`0x97cf94 lsr x10,x10,#32` then `0x97cfa0`) |
| `metadata_size` (w9) | p18 | 19 | 19 | ✓ |
| `sink_addr` lo/hi | p19,p20 | 20,21 | 20,21 | ✓ (`sink` is the vendor's A1 = `D - size_b`, not the `D` the comment assumes) |
| `primitive_size` (w10) | p21 | 22 | 22 | ✓ |
| base+0x1800000 | p22,p23 | 23,24 | 23,24 | ✓ |
| 0x40000 | p24 | 25 | 25 | ✓ |
| base+0x1850000 | p25,p26 | 26,27 | 26,27 | ✓ |
| 0x800000 | p27 | 28 | 28 | ✓ |
| base+0x2050000 | p28,p29 | 29,30 | 29,30 | ✓ |
| 0x3000 | p30 | 31 | 31 | ✓ |

Two things to record (not to fix here):
1. **dword 18** must be the *high* half of `A0`; the port writes the low half twice.
2. `sink_addr` is not "an opaque heap top with no counterpart" — the vendor value is
   `A1 = D - size_b` (a bump allocation *below* `D`) and `A0 = A1 - size_a`; both are ordinary
   device allocations of `size_b`/`size_a` bytes. Zeroing them means the packet describes two
   regions at address 0.

### 2.5 `cmd+0x1a20` — no writer in `.text`, but not a dead field

`cmd+0x1a20` and `cmd+0x5734` have no writer in `.text` (only the loads 0x97ce40/0x97ce50), so both
are zero at runtime and re-emitting zeros is what the vendor build does.

**Corrected on device (LOG.md, the `TU_MESH_INJ` bisection).** p4/p5 — the `cmd[0x1a20]` pair — are
one 64-bit address that the CP dereferences: changing either dword moves the page-fault address to
exactly the value written, and zero is what produces the read at VA 0. The scan below is still
right that nothing in `.text` writes the field; the conclusion drawn from it was wrong. A field with
no writer is a field that is zero, and a zero pointer is a fault, not a harmless value.

### 2.6 Consequence for c8/c10/c12

The packet contains **exactly three in-BO `(addr,size)` tuples** (B, C, D) plus the per-view E
block and two ordinary-memory staging tuples. Region sizes vs. the BO layout:

| region | offset | tuple size | gap to next region |
|---|---|---|---|
| B | 0x1800000 | 0x40000 | 0x50000 |
| C | 0x1850000 | 0x800000 | 0x800000 (exact) |
| D | 0x2050000 | 0x3000 | 0x3000 (exact) |
| E | 0x2053000 | 0x10000 | — |

C and D tile their gaps exactly; B's tuple is the smaller of 0x40000 vs. the 0x50000 gap (the extra
0x10000 is unaccounted). **INFERRED (strong):** the three const bases are the B/C/D tuple
addresses; the AQE needs only `lo/hi` per tuple and the tuples are the only dwords in the packet
that are absolute addresses into the AQE BO with a size attached.

Which of B/C/D is T8 vs T10 vs T12 is **UNKNOWN**. The sizes argue: T12 is 32 bytes/workgroup and
T10 is 4 bytes/workgroup, so a *common* max-workgroup count would need T12 = 8x T10; the only pair
with that shape is B (0x40000 → 8192 wgs at 32 B) and D (0x3000 → 3072 wgs at 4 B) — same order of
magnitude, whereas D as T12 would be only 384 workgroups. Working hypothesis (UNKNOWN, not
established): **C = T8 (8 MiB primitive metadata), B = T12 (32 B/wg bitmap, 8192 wgs),
D = T10 (4 B/wg counter, 3072 wgs)**. Next measurement: one capture of the shader-visible const
file at a mesh dispatch (c8..c13 as 3 u64), or the AQE firmware image.

---

## 3. Q3 — what is at `pipeline+0x2b0`

**A `tu_draw_state`**, i.e. `{u64 iova; u16 size; bool writeable;}` at `+0x2b0` / `+0x2b8`
(P6-DRAW-BEGIN §6.1). Built **at pipeline create**, not at draw time:

```
tu_pipeline_builder_build<7> (0x9e4cf0)                    ; same code shape in the <8> instance
  0x9e75d4  mov w9,#0x7101 ; 0x9e75d8 movk w9,#0x40a8,lsl#16 ; stp w9,w20,[x8],#8
            ^ a Type-4 write header (reg 0xa871) written into a *stack* tu_cs (x29-0xf8)
  0x9e760c...  .rodata 0xafd58 {0x48a98801,0x80000000}, 0xafd60 {0x40a9ab01,0x2100}
  0x9e7768  bl tu6_emit_vpc_varying_modes<8>
  0x9e7884  bl tu_cs_end_sub_stream
  0x9e7834  bl tu_cs_begin_sub_stream_aligned(...)   ; 0x9e784c/0x9e786c memcpy the dwords
  0x9e78bc  str x8,[x21,#0x2b0]      ; iova
  0x9e78cc  str x9,[x21,#0x2b8]      ; size | writeable<<16
  0x9e78d0  str xzr,[x21,#0x2a0] ; strh wzr,[x21,#0x2a8] ; strb wzr,[x21,#0x2aa]   ; VS slot left empty
```

So the blob is produced by the **same emitters a normal draw uses** (VPC modes, program state,
etc.), serialised into a sub-stream once, and cached in the pipeline. Consume side:

```
bind:  0x93ea48 ldr x8,[pipeline+0x288] ; 0x93ea4c str x8,[cmd+0x1968]
       0x93ea60..0x93ea70 memcpy(cmd+0x1970, pipeline+0x290, 0x3480)   ; cmd+0x1990 = pipeline+0x2b0
draw:  tu6_draw_common      -> group 2  <- cmd[0x1990]
       0x97c5d0  ldr x10,[cmd+0x1990] ; 0x97c5d4 ldr x11,[cmd+0x1998]
       0x97c604  stp w11,w10,[x9,#0x10]   ; CP_SET_DRAW_STATE descriptor B
```

**`tu_mesh_draw_begin` does not re-emit it** — it re-issues the *descriptor* for group 2 with a
runtime count and `DIRTY|GMEM|SYSMEM`, i.e. it makes the CP execute the cached PM4 blob. The blob's
dword content is not decoded here (it is the ordinary graphics program state, produced at pipeline
create), but two of its words are known from the emitter (§5: `SP_MODE_CNTL`, `SP_UPDATE_CNTL`).

Descriptor flags, decoded against `adreno_pm4.xml:1140-1152` (`COUNT` 0..15, `DIRTY` 16,
`DISABLE` 17, `DISABLE_ALL_GROUPS` 18, `LOAD_IMMED` 19, `BINNING` 20, `GMEM` 21, `SYSMEM` 22,
`GROUP_ID` 24..29):

| packet | dword | value | decode |
|---|---|---|---|
| begin, desc A (.rodata 0xae7c0) | 0 | `0x1d720000` | GROUP_ID 29, DIRTY, DISABLE, GMEM, SYSMEM, COUNT 0, addr 0 |
| begin, desc B | 0 | `0x02610000 \| cnt \| (empty?0x20000:0)` | GROUP_ID **2**, DIRTY, GMEM, SYSMEM (+DISABLE when the state is empty), runtime COUNT |
| end (0x97d174-0x97d1c8) | 0 | `0x1d000000 \| (0x710000 or 0x700000) \| cnt \| (empty?0x20000:0)` | GROUP_ID 29, BINNING\|GMEM\|SYSMEM, DIRTY if `cmd[0x54d8]` bit16 |

(`0x710000` = `0x700000 | 0x10000`; the `0x10000` is `DIRTY`, taken from bit 16 of
`cmd+0x54d8` at 0x97d198 `tst x9,#0x10000`.)

Our port emits only descriptor B for the program state (no group-29 disable descriptor) — see §5.

---

## 4. Q4 — is the program marked as mesh/AQE, and what is missing?

### 4.1 No mesh bit; instead a graphics-pipeline register set

The mesh path writes **no** `SP_MODE_CNTL`, no `HLSQ_*_CNTL`, no new `CP_SET_*`. `SP_MODE_CNTL`
(0xab00) occurs in exactly one place in `.text` — inside `tu_emit_program_state<8>` at 0x9e9c60,
with value `5` or `0xd`, which is the ordinary graphics setting. The registers that *are* written
by `tu_mesh_draw_begin<8>`, in stream order:

| reg | a8xx name (`a6xx.xml`) | value | site |
|---|---|---|---|
| — | `CP_SET_DRAW_STATE(6)` (2 descriptors) | see §3 | 0x97c5c8 |
| 0x9b01 | `PC_CNTL` | `w24 = (cmd[0x3ec]==1) ? 2 : 4` | 0x97c658 / 0x97c6a8 (header `0x489b0101`) |
| 0x930f | `VPC_PC_CNTL` | same `w24` | 0x97c724 (header `0x48930f01`) |
| 0x9b09 | `PC_STEREO_RENDERING_CNTL` | `0` or `3 \| bitlen(view_mask)<<2` | 0x97c744 / 0x97c7f0 / 0x97c8a4 (header `0x409b0901`) |
| 0x90c1 | `VPC_STEREO_RENDERING_VIEWMASK` | `view_mask` | 0x97c968 (header `0x4090c101`) |
| 0x9313 | `VPC_UNKNOWN_CNTL` | `1 \| (layout[0x4f]<<1) \| (((layout[0x4d]&1) \|\| layout[0x4e])<<2) \| (layout[0x51]<<3)` — the two shifted bytes are u8 and are OR'd in unshifted-masked, so they also spill into bits 1..8 and 3..10 | 0x97c81c (header `0x40931301`) |
| 0xa006 | `VFD_CNTL_6` | `0xfc00` | 0x97c9ac (`.rodata 0xb07f0 = {0x48a00601, 0xfc00}`), gated on `layout[0x44]==1` (0x97c820/0x97c838) |
| 0xab78, 0xab79, 0x9b0d, 0x90c1 | unnamed / `PC_STEREO_RENDERING_VIEWMASK` | per-view draw/view index, `1<<view` | `tu_emit_mesh_view_state` 0x97caf4/0x97cb2c/0x97cba8/0x97cc48 |
| 0x9313 | `VPC_UNKNOWN_CNTL` | `0` | `tu_mesh_draw_end` 0x97d108/0x97d11c |
| — | `CP_SET_DRAW_STATE(3)` group 29 = VB state | — | 0x97d174-0x97d1c8 |

Note on 0xab78/0xab79: still absent from the register DB, but on A8XX the range
`0xab30..0xabaf` is `SP_SHARED_CONSTANT_GFX[128]` (`a6xx.xml:4977`), so those two offsets fall
**inside the graphics shared-constant window** (indices 0x48/0x49). INFERRED: the per-view state
pushes draw/view indices into shared constants, not into the const file.

**Best candidate for "this is an AQE/mesh launch"**: `VPC_UNKNOWN_CNTL (0x9313)` set nonzero for
the lifetime of the draw and cleared in `end` (0x97c81c vs 0x97d11c). Second:
`PC_STEREO_RENDERING_CNTL (0x9b09)` carries the packed view count. Third, structural rather than a
bit: the program is bound in draw-state **group 2 (`VS_BINNING`)** with `DIRTY|GMEM|SYSMEM`
instead of group 1 (`VS`) — the AQE is handed the program through the vertex-style slot. INFERRED
(no field in the register DB says "mesh").

### 4.2 What our `tu_mesh_draw_begin` / `tu_mesh_emit_program_state` do *not* write

Ours (`tu_mesh_aqe.cc:740`, `tu_mesh_aqe.cc:772`, `tu_cmd_buffer.cc:10013`): the AQE BO, one
`CP_SET_DRAW_STATE(3)` for group 2 pointing at the *compute* state, the per-view writes
(0xab78/0xab79/0x9b0d/0x90c1, matching), `end` clears 0x9313 and re-arms the VB state with a 3-dword
packet.

Missing relative to the vendor, complete list:

1. `PC_CNTL (0x9b01)` = 2|4.
2. `VPC_PC_CNTL (0x930f)` = 2|4.
3. `PC_STEREO_RENDERING_CNTL (0x9b09)` = 0 | `3|n<<2`.
4. `VPC_STEREO_RENDERING_VIEWMASK (0x90c1)` in `begin` (= the full view mask; ours is only written
   per view as `1<<view`).
5. `VPC_UNKNOWN_CNTL (0x9313)` — we write only the `0` in `end`, never the nonzero flags word.
6. `VFD_CNTL_6 (0xa006)` = `0xfc00` when `layout[0x44]==1`.
7. The group-29 `DISABLE` descriptor (desc A) that precedes desc B.
8. The program state itself: ours is the compute-variant state (`SP_CS_*`, `SP_UPDATE_CNTL=0x60`);
   the vendor's is the graphics program state from `tu_emit_program_state<8>` (0x9e9070), which
   writes `SP_MODE_CNTL (0xab00) = 5|0xd` (0x9e9c60) and `SP_UPDATE_CNTL (0xab1f) = 0x1f|0`
   (0x9e9c80) — graphics stage bits only, never `CS_STATE`.

---

## 5. Q5 — decoding `CP | Protected mode error | WRITE | addr=0x0ab1f | status=0x0060ab1f`

`0xab1f` is a real, named register: **`SP_UPDATE_CNTL`** (`a6xx.xml:4931` A7XX / `:4954` A8XX;
"clears pending loads queued up by CP_LOAD_STATE6"). The status word splits exactly as
`(value << 16) | register`:

* register = `0xab1f` = `SP_UPDATE_CNTL`;
* value = `0x0060` = `CS_STATE (bit 5) | CS_UAV (bit 6)`.

`0x60` is not a coincidence: it is *precisely* what this tree emits for a compute variant —

```
tu_shader.cc:2481  crb.add(SP_UPDATE_CNTL(CHIP, .cs_state = true, .cs_uav = true, ...));
```

whereas the vendor's graphics program-state emitter writes `0x1f` (`VS|HS|DS|GS|FS`, 0x9e9c80) or
`0` — never `0x60`. (Also note `CS_UAV` / bit 6 is not even defined for A8XX: that variant of the
register documents bits 0..5 only, `a6xx.xml:4954-4970`.)

So the CP executed a register write of `SP_UPDATE_CNTL = 0x60`, i.e. the **compute** program config
of the mesh shader, and that write was refused. The prior, separate message (`GPU PAGE FAULT:
addr = 0`, `FAULTING BLOCK: CP (read translation fault)`) is a *read* at GPU VA 0 by the CP — the
packet's A0/A1/sink descriptors point at address 0 in our stream (§2.4), and the argv is only
plausible if the AQE followed them.

Two mechanisms can produce the protection error, and this image cannot separate them:

* (a) kgsl holds `SP_UPDATE_CNTL` in its CP protection set, so a write to it must come from the
  path the vendor uses (a state group executed by `CP_SET_DRAW_STATE` from the pipeline's prebuilt
  blob) and not from an inline compute program config emitted at draw time;
* (b) it is a secondary symptom: after the VA-0 read fault the CP is in fault handling and reports
  the next register write as a protected-mode error.

Established: the register and the value. UNKNOWN: which of (a)/(b).

**RETRACTION (device run, same day).** Both measurements this section asked for were taken, and the
mechanism is (b). A0/A1 are now real allocations (the staging BO), and the mesh stage was recompiled
as a *graphics* variant so its program state emits `SP_VS_*` instead of `SP_CS_*`. Result:

```
compute state:   WRITE addr=0x0ab1f (SP_UPDATE_CNTL)   status=0x0060ab1f
graphics state:  WRITE addr=0x0a800 (SP_VS_CNTL_0)     status=0x0060a800
```

The reported register follows whatever program state is bound, while the high half stays `0x0060` —
so the high half is a **fixed error code, not the value being written** (a real `SP_VS_CNTL_0` write
carries an instruction length, never 0x60). The protected-mode write is therefore downstream noise
from the page fault, and the compute-vs-graphics program state is not the cause. The graphics-variant
build was reverted: it changed the reported register, not the fault.

What survives from this section: `0xab1f` is `SP_UPDATE_CNTL` and `0xa800` is `SP_VS_CNTL_0`. What
does not: that 0x0060 was the value this tree wrote.

---

## 6. The const values that must be written (the deliverable, stated exactly)

The shader does `load_const_ir3(slot)` with **no arithmetic of its own** (0x9b1680), so the value
in the const file must already be the final table base. Since `mesh_aqe_memory` is created with an
**explicit iova equal to its size** (0x02073000; 0x97c4f0 `tu_bo_init_new_explicit_iova` with
`size = iova = 0x02073000`), those values are constants:

| const dwords | slot | candidate value | source |
|---|---|---|---|
| c8\|c9 | 8 | `0x038C3000` = base + 0x1850000 (region C, 0x800000 B) — *most likely T8* | packet dwords 26,27 |
| c10\|c11 | 10 | `0x040C3000` = base + 0x2050000 (region D, 0x3000 B) — *candidate T10* | packet dwords 29,30 |
| c12\|c13 | 12 | `0x03873000` = base + 0x1800000 (region B, 0x40000 B) — *candidate T12* | packet dwords 23,24 |
| (E, if the base is view-relative) | — | `0x040C6000 + (parity<<16)` | packet dwords 11,12 |

**The assignment of C/B/D to slots 8/10/12 is UNKNOWN** (ranked by size plausibility only, §2.6);
what is certain is the *set* `{0x03873000, 0x038C3000, 0x040C3000}` and that the two dwords of each
slot must be `{lo, hi}` of one of those three values. Writing them requires a `CP_LOAD_STATE6*`
(ST6_CONSTANTS) at dword offsets 8..13 for the mesh program's state block, after
`tu6_draw_common` and before the 0x7a packet (which is what P6-DRAW-BEGIN §7 item 4 already says) —
this image contains no such write, so the AQE is expected to do it.

---

## 7. Corrections this pass makes to the existing docs

1. **§B2 "the const emitters are pipeline-scoped"**: `tu6_emit_xs_constants` is not on the mesh
   path at all (only `r3d_common<6/7/8>` calls it, 0x916aec/0x91a080/0x91da74); the mesh path's
   const upload is `tu_emit_consts<8>` → `tu6_emit_const` (0x97dc18 → 0x9d8170).
2. **§B3 payload table**: the tail dwords as tabulated in §2.1 differ from the earlier list in the
   grouping (dword 16 = `0x1800000` between `hi(base)` and `lo(A0)`, dword 13 = `0x10000`, dwords
   10..13 are the per-view descriptor) — every value is unchanged, the addresses are new.
3. **port field notes**: `sink_addr` is *not* an opaque heap top; the vendor value is
   `A1 = D - size_b`, with `A0 = A1 - size_a` (a downward bump allocator, so both are ordinary
   device allocations). Packet dword 18 must be `hi(A0)`, not a repeat of `lo(A0)`
   (`tu_mesh_aqe.cc:942-943`).
4. **OPEN item "pipeline+0x2b0"**: it is a `tu_draw_state` filled at pipeline create by running the
   ordinary emitters into a stack `tu_cs` (0x9e75d4-0x9e78d8), not a bespoke PM4 blob.
5. **§9.5 / DRAW-BEGIN §9.1 "the four view/stereo registers"**: `0x9b01`/`0x930f`/`0x9b09`/`0x9313`
   /`0xa006` are *not* written by our port at all — the earlier note that they are "already ported"
   applies to `tu_emit_mesh_view_state` only (0xab78/0xab79/0x9b0d/0x90c1).

---

## 8. Reproduce

```sh
SO=/data/workspace/Hacking/drivers/Turnip-Rutabaga-v3/libvulkan_freedreno.so
llvm-objdump -d --no-show-raw-insn --start-address=0x97c438 --stop-address=0x97d240 $SO   # begin/view/packet/end
llvm-objdump -d --no-show-raw-insn --start-address=0x9d8170 --stop-address=0x9d83b8 $SO   # tu6_emit_const
llvm-objdump -d --no-show-raw-insn --start-address=0x9e9070 --stop-address=0x9e9cd0 $SO   # tu_emit_program_state<8>
llvm-objdump -d --no-show-raw-insn --start-address=0x9e7500 --stop-address=0x9e7900 $SO   # pipeline+0x2b0 build
# .rodata templates are byte-identical to their vaddr (readelf -S: .rodata off == addr):
#   0xb0370 {0x707a001f,5}  0xb01e0 {0x707a801e,7}  0xae7c0 {0x70438006,0x1d720000}
#   0xafba0 {0x40931301,0}  0xb07f0 {0x48a00601,0xfc00}
```
