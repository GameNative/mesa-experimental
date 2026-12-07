> pin `Turnip-Rutabaga-v3 @ libvulkan_freedreno.so` md5 `781061c5fbde0c349bf29726e5c77140`, `.text` 0x8e1040 + 0x4041a8
> method: `llvm-objdump -d --no-show-raw-insn` (NDK 29) on the two ranges plus every call site; `.rodata`
> templates read out of the ELF by vaddr→file-offset, not guessed. Every claim below carries the address
> that produces it. `CERTAIN` = the instruction is quoted; `INFERRED` = named from arithmetic or from the
> only reading that fits; `OPEN` = not decided, with the test that would settle it.

# P6 — `tu_mesh_draw_begin` / `tu_mesh_draw_end` decoded

This is the draw-path half of the AQE work (`P6-MESH-DECODE.md` is the shader/table half). It answers the
one question the port is blocked on: **how a mesh program gets bound**. Short answer: *not* by
`tu_emit_program_state`, and *not* by the opcode-0x7a packet. The bound graphics pipeline prebuilds a
`tu_draw_state` at `pipeline+0x2b0`; `tu_CmdBindPipeline` memcpy's it into `cmd+0x1990`; `tu_mesh_draw_begin`
re-emits it as `CP_SET_DRAW_STATE` **GROUP_ID 2** right before the AQE dispatch packet (§6).

## 0. Symbols (from `.symtab`, demangled)

```
_ZL18tu_mesh_draw_beginIL4chip8EEPK21tu_mesh_shader_layoutP13tu_cmd_bufferP5tu_cs    0x97c438 size 0x64c
   -> tu_mesh_shader_layout const *tu_mesh_draw_begin<8>(tu_cmd_buffer *, tu_cs *)
_ZL16tu_mesh_draw_endIL4chip8EEvP13tu_cmd_bufferP5tu_cs                              0x97d0ac size 0x194
   -> void tu_mesh_draw_end<8>(tu_cmd_buffer *, tu_cs *)
```

**The guessed 4-argument `tu_mesh_draw_end(cmd, cs, layout, unsigned)` is wrong** — the mangled name is
`void(tu_cmd_buffer*, tu_cs*)`, it reads no layout at all, and nothing in its body touches `[x2..x7]`.
The layout returns from `begin` only, and `begin` takes exactly `(cmd, cs)`.

`cs` is not passed by the caller either: it is `cmd + 0xd928`, materialised at every call site
(`0x94a0a8 mov w25,#0xd928` / `0x94a0b8 add x1,x0,x25`, and identically at `0x94a1a4`/`0x94a1b0`).
So the mesh path owns an embedded `struct tu_cs` inside `tu_cmd_buffer`.

## 1. Control flow at the call sites (this fixes the semantics of both functions)

`tu_CmdDrawMeshTasksEXT<8>` (0x94a0a0, 0xe0 bytes) is the whole story:

```
94a0d4  bl tu_mesh_draw_begin(cmd, cmd+0xd928)
94a0d8  cbz x0,          -> return          ; NULL layout = abort the draw
94a0dc  ldr x8,[x19,#0x1968]                ; x8 = cmd->[0x1968]
94a0e8  ldr w24,[x8,#0x1fc]                 ; view mask
94a0ec  cmp w24,#1 ; csinc w27,w24,wzr,hi   ; w27 = max(view_mask,1)   ("iter")
94a0f4  rbit w8,w27 ; clz w2,w8             ; w2 = index of lowest set bit
94a0f8  add x0,x19,#0xd928 ; mov w1,w24 ; mov w3,wzr
94a108  bl tu_emit_mesh_view_state(cs, view_mask, ffs(view_mask), view_index)
94a12c  bl tu_emit_mesh_dispatch_packet(cmd, cs, layout, x, y, z, iter&1, 0)
94a130  sub w8,w27,#1 ; ands w27,w8,w27     ; clear lowest set bit, loop while != 0
94a160  b  tu_mesh_draw_end(cmd, cs)        ; tail call, once, after the loop
```

Consequences, all CERTAIN:

* `begin` runs **once per `CmdDrawMeshTasks*`**, `draw_end` once, and the **per-view loop lives between
  them**: one opcode-0x7a dispatch packet per set bit of the view mask, each preceded by a per-view
  register triple from `tu_emit_mesh_view_state` (§5).
* The indirect form (0x94a180) is the same shape with an inner loop over `drawCount`
  (`0x94a258 add x21,x21,#1; cmp x21,x25; b.ne`) — and `begin`/`end` still bracket the *whole* outer loop.
* `begin` returning NULL is the "no mesh pipeline" signal; the caller skips the draw. In the vendor body
  NULL is only produced on error (§3, path E), so a port that returns NULL when the pipeline has no mesh
  stage is a behavioural superset and is safe.
* `cmd->[0x1968]` is read again *by the caller*, straight after `begin` — it is the only place the view
  mask comes from (§6.2).

## 2. `tu_mesh_draw_begin` — instruction walk

Register conventions inside the body: `x20 = cmd`, `x19 = cs`, `x21 = device` until `0x97c5c0`, then
`x21 = cmd->[0x1968]` for the rest of the function (device is no longer needed). `x8/x9/x10` are the
current write pointer (`cs->cur`, `[cs+0x8]`) and its advanced copies.

`struct tu_cs` offsets are confirmed against `src/freedreno/vulkan/tu_cs.h` (same field order, same widths):
`+0x08 cur`, `+0x10 reserved_end`, `+0x18 end`, `+0x30 mode`, `+0x3c status`, `+0x48 entry_count`,
`+0x4c entry_capacity`, `+0x28 device`. Every "reserve / no space / status" branch below is the inlined
`tu_cs_reserve()` (`tu_cs.h:452-472`) with three copies (fast path, `tu_cs_reserve_space` slow path, and the
`cs->status != VK_SUCCESS` fail sink). They are bookkeeping, not state: **all of them are collapsed in the
tables below**, and only the fail-sink target is listed separately (§3.E).

| addr | instruction | what |
|---|---|---|
| 0x97c438-0x97c460 | `sub sp,sp,#0x50` … `ldr x21,[x0,#0x1798]` | prologue; `x21 = cmd->device` |
| 0x97c444/0x97c460 | `mov w8,#0x4df2` … `strb w9,[x0,x8]` | **`cmd->[0x4df2] = 1`** before anything else — a bool in `cmd` just past the pipeline-state blob (`0x1970+0x3480 = 0x4df0`). Nothing else in the binary writes 0x4df2. Name OPEN (§9.1) |
| 0x97c44c/0x97c464/0x97c470 | `mov w23,#0x2a08` `add x0,x21,x23` `bl mtx_lock` | lock `device+0x2a08` (a `mtx_t`, not the `device+0x4860` pattern used elsewhere) |
| 0x97c474/0x97c478 | `ldr x8,[x21,#0x27d0]` `cbz x8,0x97c4bc` | lazy-create test on the `mesh_aqe_memory` BO slot |
| 0x97c47c/0x97c480 | `bl mtx_unlock` | BO already exists → unlock and continue |
| 0x97c4bc-0x97c4f0 | `mov w3,#0x3000`/`movk w3,#0x207,lsl#16`; `mov w5,#0x7`; `mov w6,#0x9`; `adrp x8,0x76000`+`#0xc56`; `bl tu_bo_init_new_explicit_iova` | `tu_bo_init_new_explicit_iova(device, &device->[0x27d0], NULL, 0x02073000, 7, 9, NULL, "mesh_aqe_memory")` (string at .rodata 0x76c56) |
| 0x97c4f4 | `cbnz w0,0x97c50c` | alloc failed → error path E |
| 0x97c4f8-0x97c504 | `ldr x1,[x21,#0x27d0]` `bl tu_bo_map` | map the new BO |
| 0x97c508 | `cbz w0,0x97c9d0` | map ok → zero-fill tail label §3.D |
| 0x97c50c-0x97c560 | `bl mtx_unlock`; `__vk_errorf(cmd, res, …, 0x25b8, 0x6d3af)`; `ldr w9,[x20,#0x5a4]`; `str w8,[x20,#0x5a4]` | error path E: unlock, report, store the *first* error into `cmd+0x5a4`, `return NULL` |
| 0x97c494 | `bl tu6_draw_common<8>(cmd, cs, 0, 0)` | **emits the normal draw-common state block first** (see §6.1) — `w2=0, w3=0` |
| 0x97c4a0 | `bl tu_cs_reserve_space(cs, 7)` | 7 dwords = the §2.P1 packet (1 header + 6 payload) |
| 0x97c564-0x97c5ac | `ldr x9,[x19,#0x18]`…`cset w8,eq` | inlined `tu_cs_reserve(7)` bookkeeping; `w8 = "have a reservation"` |

### 2.1 The one Type-7 packet in `begin` (P1)

Two descriptors in one `CP_SET_DRAW_STATE` (opcode 0x43). The first is a **constant template** copied
verbatim from `.rodata 0xae7c0` = `{0x70438006, 0x1d720000, 0, 0}` (16-byte `ldr q0`/`str q0`), the second
is filled in:

```
97c5b4  ldr  x9,[x19,#0x8]          ; p = cs->cur
97c5bc  ldr  q0,[x10,#0x7c0]        ; x10 = 0xae000  -> {0x70438006,0x1d720000,0,0}
97c5c4  add  x10,x9,#0x10
97c5c8  str  q0,[x9]                ; dwords 0..3
97c5cc  str  x10,[x19,#0x8]
97c5d0  ldr  x10,[x20,#0x1990]      ; state.iova
97c5d4  ldr  x11,[x20,#0x1998]      ; state.size(u16) | writeable<<16
97c5d8  cmp  x10,#0x0
97c5dc  and  x12,x11,#0xffff
97c5e0  ccmp x12,#0x0,#0x4,ne
97c5e4  csel w12,w13,wzr,eq         ; w13 = 0x20000  = DISABLE
97c5e8  lsr  x13,x10,#32            ; hi(iova)
97c5ec  bfxil w12,w11,#0,#16        ; count = size
97c5f0  mov  w11,#0x2610000
97c5f4  str  w13,[x9,#0x18]         ; dword 6 = hi(iova)
97c5f8  orr  w11,w12,w11
97c5fc  ldr  w12,[x20,#0x3ec]       ; VkProvokingVertexMode (see P2)
97c604  stp  w11,w10,[x9,#0x10]     ; dword 4 = flags|count, dword 5 = lo(iova)
97c640  add  x10,x9,#0x1c
97c648  str  x10,[x19,#0x8]         ; cur += 7 dwords
```

Decoding dword0 as `CP_SET_DRAW_STATE` (bitfields from `src/freedreno/registers/adreno/adreno_pm4.xml:1140`:
`COUNT` 0..15, `DIRTY` 16, `DISABLE` 17, `DISABLE_ALL_GROUPS` 18, `LOAD_IMMED` 19, `BINNING` 20, `GMEM` 21,
`SYSMEM` 22, `GROUP_ID` 24..29):

| dword | value | meaning |
|---|---|---|
| 0 | `0x70438006` | Type-7, opcode **0x43 CP_SET_DRAW_STATE**, count **6** = two 3-dword descriptors |
| 1 | `0x1d720000` | desc A word0: `GROUP_ID(29) | BINNING|GMEM|SYSMEM | DISABLE`, `COUNT = 0` |
| 2,3 | `0, 0` | desc A addr = 0 → "cancel whatever group 29 holds" |
| 4 | `0x02610000 | DISABLE? | size` | desc B word0: `GROUP_ID(2) | DIRTY | GMEM|SYSMEM`, `COUNT = cmd[0x1998]&0xffff`, `DISABLE` iff `iova==0 || size==0` |
| 5,6 | `lo/hi(cmd[0x1990])` | desc B address = the prebuilt draw state (§6.1) |

`0x02610000` bits: 16 = DIRTY, 21 = GMEM, 22 = SYSMEM, 24..29 = 2. `0x1d720000`: 17 = DISABLE, 20..22 = all
three passes, 24..29 = 29. `GROUP_ID == id` is the same convention `tu_cs_emit_draw_state` uses
(`0x935b50 bfi w9,w1,#24,#6`), so ids are plain `enum tu_draw_state` values (see §9.2 for why 2 and 29
cannot be mapped onto the local enum with certainty).

### 2.2 The four/five Type-4 register writes (P2-P6)

`pm4_pkt4_hdr(reg,cnt) = (4<<28) | cnt | parity(cnt)<<7 | (reg&0x3ffff)<<8 | parity(reg)<<27`
(`common/freedreno_pm4.h:54`). Every header below decodes cleanly with `cnt = 1` and the stated register, so
each is exactly two dwords `{header, value}`.

```
97c5fc  ldr  w12,[x20,#0x3ec]       ; VkProvokingVertexMode
97c62c  cmp  w12,#1
97c634  csel x11,x11,x10,eq         ; x11 = (mode==1) ? 0x100 : 0x10000
97c638  lsr  x10,x11,#7
97c63c  and  x12,x10,#0x2
97c644  orr  x24,x12,x11,lsr #14    ; w24 = (mode==1) ? 2 : 4
...
97c710  mov  w11,#0xf01
97c71c  movk w11,#0x4893,lsl#16     ; 0x48930f01  (reg 0x930f, cnt 1)
97c724  stp  w11,w24,[x8]           ; P2: VPC_PC_CNTL = w24
```

`0x48930f01` → reg `(0x48930f01>>8)&0x3ffff = 0x930f`. Register names/widths from
`registers/adreno/a6xx.xml` (A8XX rows):

| P | addr | quoted packet | register | value source |
|---|---|---|---|---|
| P2 | 0x97c724 (single site; both cs->mode paths merge at 0x97c70c) | `stp w11,w24,[x8]`, `w11 = 0x48930f01` | **0x930f `VPC_PC_CNTL`** (a6xx.xml:3036, A8XX) | `cmd[0x3ec] == 1 ? 2 : 4` = `PROVOKING_VTX_LAST` / `D3D_VERTEX_ORDERING` (a6xx_pc_cntl bits 1 and 2). `cmd[0x3ec]` is `VkProvokingVertexMode`: written by `vk_common_CmdSetProvokingVertexModeEXT` at **0xa539d4** (`str w1,[x0,#0x3ec]`) |
| P3 | 0x97c74c (+0x97c7f0 dup) | `stp w8,w23,[x9]`, `w8 = 0x409b0901` | **0x9b09 `PC_STEREO_RENDERING_CNTL`** (a6xx.xml:3458, A8XX) | computed from the view mask, below |
| P4 | 0x97c8c4/0x97c8c8 | `add w10,w20,#0xc00` ; `stp w10,w22,[x9,#8]` | **0x9b0d `PC_STEREO_RENDERING_VIEWMASK`** (a6xx.xml:3461) | `w22` = view mask. The header is computed as `w20 + 0xc00` — `w20` is `0x489b0101`, the header for 0x9b01, and `0xc<<8 = 0xc00` turns it into the header for **0x9b01+0xc = 0x9b0d**. Only on the `view_mask != 0` path |
| P5 | 0x97c968 | `stp w8,w22,[x10]`, `w8 = 0x4090c101` | **0x90c1 `VPC_STEREO_RENDERING_VIEWMASK`** (a6xx.xml:3040) | same `w22` view mask. Only on the `view_mask != 0` path |
| P6 | 0x97c81c/0x97c828 | `stp w9,w20,[x8]`, `w9 = 0x40931301` | **0x9313 `VPC_UNKNOWN_CNTL`** (a6xx.xml:3259, A8XX-only name; A6XX-A7XX called it `VPC_DS_CLIP_CULL_CNTL_V2`) | flag word, below |
| P7 | 0x97c9a8-0x97c9b0 | `ldr d0,[x8,#0x7f0]` ; `str d0,[x9],#8` → `.rodata 0xb07f0 = {0x48a00601, 0xfc00}` | **0xa006 `VFD_CNTL_6`** (a6xx.xml:3576), value `0xfc00` | constant, gated by `layout[0x44] == 1` |

P3's value — `view_mask = m = [x21+0x1fc]` (0x97c610), `n = m ? 32-clz(m|1) : 0` (0x97c614-0x97c628,
i.e. bit length), then (0x97c70c-0x97c730):

```
n > 1  ->  PC_STEREO_RENDERING_CNTL = 3 | (n << 2)     ; ENABLE|DISABLEMULTIPOS|VIEWS(n)
n <= 1 ->  0
```

matching `a6xx_stereo_rendering_cntl` (`ENABLE` bit0, `DISABLEMULTIPOS` bit1, `VIEWS` bits 2..6,
a6xx.xml:3021). Using the *bit length* rather than popcount means the vendor assumes the mask is contiguous
from bit 0; a port should say `VIEWS = util_last_bit(m)` and not `popcount`.

P6's value — `w20` rebuilt at 0x97c75c-0x97c78c from four bytes of the same object, then written:

```
b275 = [x21+0x275], b276 = [x21+0x276], b277 = [x21+0x277], b279 = [x21+0x279]   (all u8)
bit0 = 1
bit2 = (b275 & 1) ? 0 : (b276 != 0)
bit1 = b277 & 1
bit3 = b279 & 1
```

Because the layout sits at `x21+0x228` (§3), `+0x275/+0x276/+0x277/+0x279` are exactly
`layout[0x4d]/[0x4e]/[0x4f]/[0x51]` — the "feature bits" of `P6-MESH-DECODE.md` §2 that also feed the
dispatch packet's flag word. `layout[0x50]` (+0x278) is *not* read here. What these three bits mean to the
hardware is OPEN (§9.3); what is CERTAIN is the arithmetic.

### 2.3 Branch table for `begin`

| branch | targets | meaning |
|---|---|---|
| `0x97c478 cbz x8` | take → 0x97c4bc, fall → 0x97c47c | BO exists? no → create |
| `0x97c4f4 cbnz w0`, `0x97c508 cbz w0` | 0x97c50c / 0x97c9d0 | `tu_bo_init_new_explicit_iova` / `tu_bo_map` failure vs success |
| **0x97c9d0** | `ldr x8,[x21,x24]` (`x24=0x27d0`) ; `ldr x0,[x8,#0x18]` (`bo->map`) ; `memset(map,0,0x2073000)` ; `b 0x97c47c` | zero-fill the whole AQE buffer **while still holding the lock**, then unlock. Reached only on first use |
| 0x97c4a4 `cbnz w8` | → 0x97c9ec | `cs->status != 0` → the **fail sink**: `ldr x9,[0xd7e018]` (GOT slot = `tu_cs_fail_sink`), `cur = sink`, `reserved_end = sink+0x10000`, then continue as if emitted |
| 0x97c4ac `cbz w8` | → 0x97c564 | `cs->mode == TU_CS_MODE_GROW` → inlined fast path; else assume the caller reserved |
| 0x97c4b0 / 0x97c5a4 / 0x97c6a0 / 0x97c704 / 0x97c7fc / 0x97c8b8 / 0x97c8c0 / 0x97c92c / 0x97c9a4 | | per-packet `tu_cs_reserve` triple; the `csel w8,eq` results only choose fast path vs `tu_cs_reserve_space` |
| **0x97ca04, 0x97ca10, 0x97ca28, 0x97ca38, 0x97ca4c, 0x97ca5c, 0x97ca70** | 0x97ca04 → `stp w20,w24,[0xd859f0]`; others → `stp wX,wY,[0xd859f0+…]` then `x8 = *(0xd7e018)`, `reserved_end = x8+0x10000` | **fail-sink duplicates of each emit**, one per site. They re-execute the same two stores against the global 64 KiB sink so a failed `tu_cs` still advances consistently. Pure error-path; a port can drop them entirely (or `assert`) |
| 0x97c758 `cbnz w22` | → 0x97c8b4 | `view_mask != 0` → emit P4+P5, then fall back into the flag computation at 0x97c97c |
| 0x97c6c4/0x97c794/0x97c838 `cbz/cbnz` on `cs->mode` | | same reserve triple |
| **0x97c830** `ldr w10,[x21,#0x26c]; cmp w10,#1; b.ne 0x97c874` | fall → P7, taken → plain return | `layout[0x44] == 1` (the `fmt_class` whose `C = 6`) is the *only* condition for the `VFD_CNTL_6 = 0xfc00` write |
| 0x97c53c/0x97c544 `mov x0,xzr` | → 0x97c874 / epilogue | `return NULL` |

### 2.4 What `begin` returns

**`return (const tu_mesh_shader_layout *)(cmd->[0x1968] + 0x228)`** — CERTAIN:

* `0x97c784 add x0,x21,#0x228` is the only place a non-zero `x0` is formed after the prologue;
  `x21 = cmd->[0x1968]` from `0x97c5c0`.
* It is carried across the reserve calls (`0x97c804 mov x22,x0` … `0x97c818 mov x0,x22`) and both epilogues
  (0x97c874, 0x97c9a8) return with it intact; `0x97c990 mov x20,x0`/`0x97c9a4 mov x0,x20` is the same value
  on the P7 path.
* Cross-check that `+0x228` really is the layout: `begin` reads `[x21+0x26c]` and `[x21+0x275..0x279]`, and
  `0x228+0x44 = 0x26c`, `0x228+0x4d = 0x275` — i.e. the bytes it reads are `layout[0x44]` (`fmt_class`) and
  `layout[0x4d..0x51]` (feature bits), both already documented as such in `P6-MESH-DECODE.md` §2. With
  `sizeof(layout) == 0x258` the layout occupies `+0x228..+0x480` inside that object.

So the layout is **not** looked up through the pipeline at draw time; it is *embedded* in the object
`cmd->[0x1968]` points at, and the view mask lives 0x2c bytes before it, at `+0x1fc`.

## 3. `tu_mesh_draw_end` — instruction walk

Only two state writes plus an optional trace call; it never touches the layout.

```
97d0b0  ldr  w8,[x1,#0x3c] ; cbnz -> 0x97d218      ; cs->status fail sink
97d0c8  ldr  w8,[x19,#0x30] ; cbnz -> 0x97d108     ; mode != GROW: already reserved
97d0d0-0x97d0f8                                    ; inlined tu_cs_reserve(2)
97d108  adrp x8,0xaf000
97d114  ldr  d0,[x8,#0xba0]                        ; .rodata 0xafba0 = {0x40931301, 0x00000000}
97d11c  str  d0,[x9],#8                            ; P1: VPC_UNKNOWN_CNTL = 0
97d120  str  x9,[x19,#0x8]
97d124  bl   tu_cs_reserve_space(cs, 4)            ; 1 header + 3 payload
97d188  ldr  x10,[x20,#0x54d0]                     ; state.iova
97d194  ldr  x9,[x20,#0x54d8]                      ; state.size | writeable<<16
97d198  tst  x9,#0x10000                           ; writeable?
97d1a0  csel w11,w12,w11,eq                        ; 0x700000 : 0x710000   (+LOAD_IMMED when writeable)
97d1a4  cmp  x10,#0x0 ; ccmp x13,#0x0,#0x4,ne
97d1bc  csel w12,w12,wzr,eq                        ; DISABLE if iova==0 || size==0
97d1b0  mov  w13,#0x1d000000
97d1b4  bfxil w11,w9,#0,#16                        ; count = size
97d1c4  stp  w10,w9,[x8,#0x8]                      ; addr lo / addr hi
97d1d0  str  w9,[x8,#0x4]                          ; desc word0
97d174  mov  w9,#0x8003 ; movk w9,#0x7043,lsl#16   ; 0x70438003 = CP_SET_DRAW_STATE cnt 3
```

| P | addr | register / opcode | value source |
|---|---|---|---|
| P1 | 0x97d114-0x97d11c | Type-4, reg **0x9313 `VPC_UNKNOWN_CNTL`**, value **0** | constant from `.rodata 0xafba0` = `0x40931301, 0` — undoes the feature-bit word that `begin` OR'd in |
| P2 | 0x97d174-0x97d1d0 | Type-7 **0x43 CP_SET_DRAW_STATE**, count **3** (one descriptor): word0 = `0x1d000000 | (writeable ? 0x710000 : 0x700000) | DISABLE? | size`, addr = `cmd[0x54d0]/[+8]` | `GROUP_ID(29)`, `BINNING|GMEM|SYSMEM`, `+LOAD_IMMED` iff `tu_draw_state.writeable`; count `= cmd[0x1998]-style size` |
| P3 | 0x97d1cc-0x97d214 | `__trace_end_draw(&cmd->[0x1810], *cmd[0x1810], cs)` | only if `*cmd[0x1810] != 0` **and** bit 3 of `*(0xd859f0-relative GOT slot)` is set — the u_trace/perfetto teardown, not GPU state |

`cmd+0x54d0`/`+0x54d8` are the `cmd->state.vertex_buffers` draw state: `tu_emit_draw_state<8>` fills exactly
those two 8-byte slots after calling `tu6_emit_vertex_input<8>`
(`0x9cba58 bl tu6_emit_vertex_input` … `0x9cbaa0 str x8,[x19,#0x54d0]`, `0x9cbaac str x9,[x19,#0x54d8]`).
So **`draw_end` re-arms the ordinary vertex-buffer state group for whatever is drawn next**, and clears the
mesh feature word. It undoes nothing else — no BO teardown, no lock, no `cmd[0x4df2]` reset (that flag is
left set; whatever consumes it must be looked for outside these two functions → §9.1).

Note the asymmetry: `begin` emits desc word0 with a hard-coded `DIRTY` (0x02610000) and never LOAD_IMMED;
`draw_end` emits `DIRTY` **never** and `LOAD_IMMED` iff `writeable`. Both differ from `tu_cs_emit_draw_state`
(0x935b34: `DIRTY` iff `writeable`), which is why a port must not just call `tu_cs_emit_draw_state` for these
two packets and expect the same bits.

## 4. State-write counts

**10 distinct state writes** (each with its own address):

| # | function | destination | addr |
|---|---|---|---|
| 1 | begin | CP_SET_DRAW_STATE desc A → group 29 DISABLE | 0x97c5c8 (template dwords 1..3) |
| 2 | begin | CP_SET_DRAW_STATE desc B → group 2 = `cmd[0x1990]` | 0x97c5f4/0x97c604 |
| 3 | begin | VPC_PC_CNTL (0x930f) | 0x97c724 |
| 4 | begin | PC_STEREO_RENDERING_CNTL (0x9b09) | 0x97c74c (+0x97c7f0 dup) |
| 5 | begin | PC_STEREO_RENDERING_VIEWMASK (0x9b0d) | 0x97c8c8 (cond: view_mask != 0) |
| 6 | begin | VPC_STEREO_RENDERING_VIEWMASK (0x90c1) | 0x97c968 (cond: view_mask != 0) |
| 7 | begin | VPC_UNKNOWN_CNTL (0x9313) | 0x97c828 |
| 8 | begin | VFD_CNTL_6 (0xa006) = 0xfc00 | 0x97c9b0 (cond: layout[0x44]==1) |
| 9 | end | VPC_UNKNOWN_CNTL (0x9313) = 0 | 0x97d11c |
| 10 | end | CP_SET_DRAW_STATE → group 29 = `cmd[0x54d0]` | 0x97d1c4/0x97d1d0 |

Plus, inside `begin`, the wholesale `tu6_draw_common<8>` call at **0x97c494** which emits its own
`CP_SET_DRAW_STATE` with `cnt = 0x5a` (30 descriptors, header `0x7043805a` at 0x97deb8) — including a second
copy of the group-2 descriptor from `cmd+0x1990` (0x97df5c) and the group-1 descriptor from `cmd+0x1980`
(0x97df24). A port that already has `tu6_draw_common` gets those for free.

Non-packet side effects: `cmd[0x4df2]=1` (0x97c460), mutex lock/unlock around the BO create/zero, and the
one-time `memset(0x2073000)`.

## 5. `tu_emit_mesh_view_state` — for completeness (already ported, but it is the per-view half)

`void tu_emit_mesh_view_state<8>(tu_cs *cs, unsigned view_mask, unsigned view_index, unsigned n)`
(symbol at 0x97ca84, verified by the call sites above). Four Type-4 writes, in order:

| addr | register | value |
|---|---|---|
| 0x97caf4-0x97cb00 | reg from `0x40ab7801` → 0xab78 | `w3` (4th arg) |
| 0x97cb2c / 0x97cb80 | reg from `0x48ab7901` → 0xab79 | `view_index`, only if `view_mask != 0`; afterwards `1u << view_index` is kept |
| 0x97cba8 / 0x97cbf4 | reg from `0x489b0d01` → **0x9b0d `PC_STEREO_RENDERING_VIEWMASK`** | `1u << view_index` |
| 0x97cc48 | `0x4090c101` → **0x90c1 `VPC_STEREO_RENDERING_VIEWMASK`** | `1u << view_index` |

Registers 0xab78/0xab79 are not in this tree's `a6xx.xml` (A8XX gap) → OPEN, name only.

## 6. The program-binding mechanism (the answer to the blocking question)

### 6.1 The chain, end to end

```
pipeline create:  tu_pipeline_builder_build<7> (0x9e4cf0)
   0x9e7820/0x9e7834  tu_cs_begin_sub_stream_aligned(&pipeline->[0x48], size, 1, &sub_cs)
   0x9e783c-0x9e786c  memcpy of pre-encoded PM4 dwords (built in a 64 KiB global scratch at 0xd859f0,
                      e.g. 0x9e75d4 stp {0x40a87101, v} ; 0x9e762c str d0,[..] from .rodata 0xafd58/0xafd60)
   0x9e7884/0x9e78b4  tu_cs_end_sub_stream -> {iova, size, writeable}
   0x9e78bc  str x8,[x21,#0x2b0]      ; pipeline->[0x2b0] = iova   (x21 = the tu_pipeline; INFERRED
   0x9e78cc  str x9,[x21,#0x2b8]      ;  = size | writeable<<16      from the {+0x2a0,+0x2b0} triple shape
   0x9e78d0  str xzr,[x21,#0x2a0] / strh wzr,[x21,#0x2a8] / strb wzr,[x21,#0x2aa]
                                      ; of tu_draw_state, confirmed by the bind-time memcpy below)

bind:             tu_CmdBindPipeline (0x93e860)
   0x93ea48  ldr x8,[x20,#0x288] ; str x8,[x19,#0x1968]     ; cmd->[0x1968] = *(pipeline+0x288)
   0x93ea60-0x93ea70 memcpy(cmd+0x1970, pipeline+0x290, 0x3480)
                                      ; -> cmd+0x1980 = pipeline+0x2a0, cmd+0x1990 = pipeline+0x2b0

draw:             tu_mesh_draw_begin
   0x97c494  tu6_draw_common(cmd, cs, 0, 0)   ; emits group 1 <- cmd[0x1980], group 2 <- cmd[0x1990]
   0x97c5c8  CP_SET_DRAW_STATE(6)             ; desc A: DISABLE group 29
                                              ; desc B: group 2 = {cmd[0x1990], cmd[0x1998] size}
```

`cmd+0x1990` is a plain `struct tu_draw_state` (`tu_cs.h:79`: `{u64 iova; u16 size; bool writeable;}`),
which is why `begin` can take lo/hi of `[0x1990]` as a 64-bit address and mask `[0x1998]` with `0xffff`
(count) while bit 16 of the same 64-bit load is `writeable`.

### 6.2 Why group 2 and not the 0x7a packet

* The opcode-0x7a dispatch packet carries **only** grid dimensions and descriptors of the AQE BO
  (`P6-MESH-DECODE.md` §B3) — no program address. So the program cannot come from there.
* `tu_cs_emit_draw_state<8>` (0x935a50) proves group id == `enum tu_draw_state` value (`bfi w9,w1,#24,#6`),
  and its switch gives id 1/2/6/7/8/12 the `BINNING|GMEM|SYSMEM` mask — i.e. **1 = VS, 2 = VS_BINNING** in
  the vendor enum, matching `tu6_draw_common`, which emits group 1 from `cmd[0x1980]` and group 2 from
  `cmd[0x1990]` with `csel w13,0x2110000,0x2610000,eq` on `cmd[0x1968]==0` (0x97df78-0x97df8c): BINNING-only
  normally, GMEM|SYSMEM|DIRTY when a mesh-like object is bound.
* Therefore a mesh pipeline puts its program blob in the **VS_BINNING slot** (`pipeline+0x2b0`), leaves the
  VS slot (`pipeline+0x2a0`) empty, and `begin` re-issues group 2 with `GMEM|SYSMEM|DIRTY` so the CP has it
  latched when the AQE dispatch arrives. **INFERRED** (from the slot identity + the empty VS slot): the blob
  content is the mesh stage's program+constant upload, i.e. the mesh shader is bound *as a vertex-style
  stage*, not as `SP_CS_*`. The blob's dword content is not decoded here → OPEN (§9.4).

### 6.3 What is read from the bound pipeline / cmd, and through which field

| what | how it is reached | addr |
|---|---|---|
| mesh program draw state | `cmd[0x1990]` (`iova`) + `cmd[0x1998]` (`size`,`writeable`) ← `pipeline[0x2b0]` ← pipeline create | 0x97c5d0/0x97c5d4; 0x93ea60; 0x9e78bc |
| the object that owns the layout + view mask | `cmd[0x1968]` ← `pipeline[0x288]` at bind | 0x97c5c0; 0x93ea48 |
| `tu_mesh_shader_layout` | `cmd[0x1968] + 0x228` — returned to the caller and passed to `tu_emit_mesh_dispatch_packet` | 0x97c784, 0x94a118 |
| view mask (u32) | `cmd[0x1968] + 0x1fc` | 0x97c610, 0x94a0e8, 0x94a1e0 |
| `layout[0x44]` (`fmt_class`) | `+0x26c` | 0x97c820 |
| `layout[0x4d],[0x4e],[0x4f],[0x51]` | `+0x275,+0x276,+0x277,+0x279` | 0x97c75c-0x97c788 |
| provoking-vertex mode | `cmd[0x3ec]` (`VkProvokingVertexMode`) | 0x97c5fc |
| VB draw state (for restore) | `cmd[0x54d0]`/`[0x54d8]` ← `tu_emit_draw_state<8>` | 0x97d188/0x97d194; 0x9cbaa0 |
| trace context | `cmd[0x1810]` | 0x97d1cc |
| device / AQE BO | `cmd[0x1798]` → `device[0x27d0]` | 0x97c440/0x97c474 |

Nothing is read from `cmd` between `+0x1a00` and `+0x4df0` except the two draw-state slots, and nothing is
read from the pipeline struct directly at draw time (the pipeline is only read at bind).

## 7. What a port must supply

1. **A GPU-resident prebuilt draw state per mesh pipeline**, addressable at draw time without touching the
   pipeline: `{u64 iova; u16 size; bool writeable}` at `cmd+0x1990` (in the vendor: a memcpy at bind from
   `pipeline+0x2b0`). It must contain what the CP needs to make the mesh program runnable in a vertex-style
   slot — the vendor builds it with `tu_cs_begin_sub_stream_aligned` + `tu_cs_end_sub_stream` at pipeline
   create, so the natural port is "build the mesh stage's `tu_draw_state` at pipeline create and stash it in
   the pipeline, then copy it into the cmd at bind".
2. **An enum slot for it.** The vendor reuses the VS_BINNING id (2) with `DIRTY|GMEM|SYSMEM`. If the port's
   `tu_draw_state` enum has no free id, group 2 is the compatible choice (it is what `tu6_draw_common`
   already emits from `cmd[0x1980]/[0x1990]`).
3. **The `cmd` layout**, at minimum: a `tu_cs` at `cmd+0xd928`, the draw-state pair at `cmd+0x1980`/`0x1990`
   (pipeline-cached) and `cmd+0x5430..` (per-draw), `cmd+0x54d0` (VB), `cmd+0x1968` (shader object with the
   embedded layout at +0x228 and view mask at +0x1fc), `cmd+0x3ec` (provoking vertex), `cmd+0x1810`
   (trace), `cmd+0x4df2` (mesh flag), `cmd+0x5a4` (sticky first error).
4. **No constant-file base is supplied by these two functions.** `c8/c10/c12` are still the AQE's job
   (`P6-MESH-DECODE.md` §B2); `begin`/`end` never write a const slot. A port that intends to seed them
   itself must do it *after* `tu6_draw_common` and *before* the opcode-0x7a packet, and cannot rely on
   these functions for it.
5. **The four "view/stereo" registers** (`0x930f`, `0x9b09`, `0x9b0d`, `0x90c1`) and `VPC_UNKNOWN_CNTL`
   (`0x9313`) are A8XX-only rows in `a6xx.xml`; `VPC_UNKNOWN_CNTL`'s field layout is unknown, so the port
   must reproduce the words verbatim (`1 | b277<<1 | …`) rather than "set fields".

## 8. What a reimplementation must do (ordered call sequence)

```
tu_mesh_draw_begin(cmd, cs):
 1. cmd->state.mesh = true                                # cmd[0x4df2] = 1
 2. lock device->mesh_aqe_mutex                            # device+0x2a08
    if (!device->mesh_aqe_bo) {
       rc = tu_bo_init_new_explicit_iova(dev, &dev->mesh_aqe_bo, NULL, 0x02073000,
                                         7 /*TU_BO_ALLOC_*/, 9, NULL, "mesh_aqe_memory");
       if (rc) goto fail;                        # unlock, vk_errorf, record first error, return NULL
       rc = tu_bo_map(dev, dev->mesh_aqe_bo, NULL);
       if (rc) goto fail;
       memset(dev->mesh_aqe_bo->map, 0, 0x02073000);      # under the lock, once
    }
    unlock
 3. tu6_draw_common(cmd, cs, 0, 0)                          # normal draw state, incl. group 1 and group 2
 4. tu_cs_reserve_space(cs, 7)
 5. emit CP_SET_DRAW_STATE(6):
       { GROUP_ID(29) | BINNING|GMEM|SYSMEM | DISABLE | COUNT(0), 0, 0 }
       { GROUP_ID(2) | DIRTY | GMEM|SYSMEM | COUNT(size) [| DISABLE],
         lo(cmd->state.mesh_state.iova), hi(...) }
 6. emit VPC_PC_CNTL       = (cmd->state.provoking_vertex == 1) ? 2 : 4
 7. emit PC_STEREO_RENDERING_CNTL = (n = bitlen(view_mask)) > 1 ? (3 | n<<2) : 0
 8. if (view_mask) { emit PC_STEREO_RENDERING_VIEWMASK = view_mask;
                     emit VPC_STEREO_RENDERING_VIEWMASK = view_mask; }
 9. emit VPC_UNKNOWN_CNTL  = 1 | layout[0x4f]<<1 | (layout[0x4d]==0 && layout[0x4e])<<2 | layout[0x51]<<3
10. if (layout[0x44] == 1) emit VFD_CNTL_6 = 0xfc00
11. return &layout                                     # == cmd->[0x1968] + 0x228

  [caller] for each set bit v of view_mask:
              tu_emit_mesh_view_state(cs, view_mask, v, v)
              tu_emit_mesh_dispatch_packet(cmd, cs, layout, x, y, z, iter&1, indirect_va)

tu_mesh_draw_end(cmd, cs):
 1. emit VPC_UNKNOWN_CNTL = 0
 2. emit CP_SET_DRAW_STATE(3): { GROUP_ID(29) | BINNING|GMEM|SYSMEM | (writeable?LOAD_IMMED:0)
                                 | COUNT(size) [| DISABLE], lo, hi }   # cmd->state.vertex_buffers
 3. u_trace_end_draw(&cmd->trace, cmd->trace_id, cs)        # if tracing
```

## 9. OPEN

1. **`cmd+0x4df2`** — a byte set to 1 by `begin` (0x97c460) and cleared by nothing in either function (nor
   anywhere else: one store in the whole `.text`). Name and consumer unknown. *Would settle it:* the
   submit-time code that tests `cmd+…0x4df2`, or the vendor `tu_cmd_state` header.
2. **The enum values 2 and 29.** 2 is provably `VS_BINNING` (position 2 in
   `tu_cs_emit_draw_state<8>`'s switch, and `tu6_draw_common` emits it from the VS_BINNING slot), but 29 has
   no anchor: `draw_end` gives it the *vertex-buffer* state, whose local id is 9, and
   `tu_cs_emit_draw_state` still contains a case for id 31, so the vendor enum is both longer and differently
   ordered than the local one. *Would settle it:* the vendor `enum tu_draw_state`, or a capture showing
   which group the AQE path re-executes.
3. **Semantics of `VPC_UNKNOWN_CNTL` (0x9313) bits 1..3.** The values are three `tu_mesh_shader_layout`
   feature bits (0x4d,0x4e,0x4f,0x51); what the register does with them is unknown (the local `a6xx.xml`
   names the A8XX row but defines no fields).
4. **The content of the prebuilt draw state at `pipeline+0x2b0`.** It is built at pipeline create
   (0x9e7800-0x9e78cc) as a memcpy of dwords produced by the same reg-write helpers, and it is *not*
   `tu6_emit_vs` being called at draw time. Which `SP_*`/`PC_*`/`CP_LOAD_STATE6` sequence it holds — i.e.
   whether the mesh stage is bound with `SP_VS_*` (my INFERRED reading, consistent with the empty VS slot
   and with the `.rodata a8xx_mesh_passthrough_vs` blob at 0xc1154) or with `SP_CS_*` — is not decoded.
   *Would settle it:* dump the BO backing `pipeline+0x2b0` at create time, or read the pipeline-create
   region 0x9e5f00-0x9e78d0 in full.
5. **`0xab78`/`0xab79`** (the first two registers of `tu_emit_mesh_view_state`) are absent from the local
   `a6xx.xml` A8XX rows, so they are named by number only.
6. **Why `begin` re-emits group 2 that `tu6_draw_common` already emitted 0x300 bytes earlier.** The second
   copy is bit-identical (`0x02610000`); the only effect is re-latching with `DIRTY`. Harmless, but a port
   may drop it and lose nothing observable — unless the AQE dispatch requires the group to be the *last*
   state packet before it, which a capture would show.
7. **`cmd+0x1968`'s type.** It is `*(pipeline+0x288)`, is dereferenced for a const-state shape by
   `tu6_const_size` (0x980494: `+0x174/+0x178/+0x180/+0x1d4/+0x1f4`) *and* holds the view mask at `+0x1fc`
   plus the `tu_mesh_shader_layout` at `+0x228`. That combination is consistent with "per-pipeline shader
   object" but the struct is not identified.

## 10. Reproduce

```sh
OBJ=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-objdump
LC_ALL=C $OBJ -d --no-show-raw-insn --start-address=0x97c438 --stop-address=0x97ca84 libvulkan_freedreno.so
LC_ALL=C $OBJ -d --no-show-raw-insn --start-address=0x97d0ac --stop-address=0x97d240 libvulkan_freedreno.so
LC_ALL=C $OBJ -d --no-show-raw-insn --start-address=0x94a0a0 --stop-address=0x94a2ac libvulkan_freedreno.so
LC_ALL=C $OBJ -t libvulkan_freedreno.so | grep -i mesh          # the real signatures
# .rodata templates by vaddr->file offset (section headers), not by 'objdump -s':
#   0xae7c0 {0x70438006,0x1d720000,0,0}   0xafba0 {0x40931301,0}   0xb07f0 {0x48a00601,0xfc00}
# Type-4 header check:  cnt = v&0x7f, reg = (v>>8)&0x3ffff   (freedreno_pm4.h:54)
# CP_SET_DRAW_STATE bitfields: registers/adreno/adreno_pm4.xml:1140
# A8XX register names: grep -n 'offset="0x930f"' etc. in registers/adreno/a6xx.xml
```
