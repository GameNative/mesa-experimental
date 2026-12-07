/*
 * Copyright © 2026 Mesa contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef TU_MESH_AQE_H
#define TU_MESH_AQE_H

#include <stdbool.h>
#include <stdint.h>

struct tu_bo;
struct tu_cs;
struct tu_device;

/*
 * AQE mesh dispatch packet.
 *
 * This is the Type-7 "opcode 0x7a" packet that the vendor driver emits once per
 * view when a mesh/task pipeline is launched. 0x7a is not in adreno_pm4.xml, so
 * there is no register description for it; the layout below is reconstructed
 * from libvulkan_freedreno.so (rutabaga v3) and documented dword by dword in
 * P6-MESH-DECODE.md, section "B3 — the dispatch payload, dword by dword".
 *
 * The packet only publishes the AQE buffer's GPU address plus a set of region
 * offsets/sizes; it does not carry the T8/T10/T12 base pointers that the
 * shaders read from c8/c10/c12 (those are a separate const-file write).
 */

#define TU_MESH_AQE_PKT_OPCODE 0x7a

/* Payload dword counts, not counting the Type-7 header dword.
 *
 *   direct   : 31 dwords -> 4 + 31 * 4 = 0x80 bytes, header 0x707a001f
 *   indirect : 30 dwords -> 4 + 30 * 4 = 0x7c bytes, header 0x707a801e
 *
 * The indirect form is the direct form shifted one dword earlier with p1/p2
 * replaced by the indirect buffer's GPU address, see
 * tu_mesh_aqe_build_indirect().
 */
#define TU_MESH_AQE_DIRECT_DWORDS   31
#define TU_MESH_AQE_INDIRECT_DWORDS 30

/* Payload dword 0 selects the form. The vendor emitter reads these from the
 * second dword of its .rodata templates at 0xb0370 / 0xb01e0.
 */
#define TU_MESH_AQE_SELECTOR_DIRECT   5
#define TU_MESH_AQE_SELECTOR_INDIRECT 7

/* Region offsets inside the "mesh_aqe_memory" BO (size 0x02073000), from the
 * immediates the packet adds to bo->gpuaddr (P6-MESH-DECODE.md section 1).
 */
#define TU_MESH_AQE_REGION_B 0x01800000 /* "B (start)" */
#define TU_MESH_AQE_REGION_C 0x01850000 /* "C" */
#define TU_MESH_AQE_REGION_D 0x02050000 /* "D" */
#define TU_MESH_AQE_REGION_E 0x02053000 /* "E", per-view, 2 x 64 KiB */

/* Per-view stride applied to region E: (view_parity & 1) << 16. Region E is
 * double buffered by view index parity, not by view index.
 */
#define TU_MESH_AQE_VIEW_STRIDE 0x10000

/* Literal payload constants (0x97ce64, 0x97cf68, 0x97cfb0, 0x97cfcc, 0x97cfd4). */
#define TU_MESH_AQE_CONST_100    0x100
#define TU_MESH_AQE_CONST_10000  0x10000
#define TU_MESH_AQE_CONST_40000  0x40000
#define TU_MESH_AQE_CONST_800000 0x800000
#define TU_MESH_AQE_CONST_3000   0x3000

/*
 * The device-wide "mesh_aqe_memory" BO (P6-MESH-DECODE.md section 1).
 *
 *   size          0x02073000   0x97c4c0 mov w3,#0x3000 / 0x97c4d0 movk #0x207
 *   iova          == size      0x97c4f0 tu_bo_init_new_explicit_iova(..., size, ...)
 *   alloc flags   9            0x97c4dc mov w6,#0x9 -> ALLOW_DUMP|INTERNAL_RESOURCE
 *   mem property  7            0x97c4d8 mov w5,#0x7 -> DL|HOST_VISIBLE|HOST_COHERENT
 *   name                       0x76c56 "mesh_aqe_memory"
 *
 * This is a 34 MiB, always-resident, device-lifetime allocation. That is what
 * the vendor driver does; it is not an optimisation of anything, and it is not
 * lazily freed between draws.
 *
 * Note that the vendor keeps the BO pointer at device+0x27d0 and reads
 * bo->gpuaddr from bo+0x10; in this tree the tu_bo field holding the GPU
 * address is called "iova" (tu_knl.h), so packet input bo_gpuaddr is
 * bo->iova.
 */
#define TU_MESH_AQE_BO_SIZE 0x02073000
#define TU_MESH_AQE_BO_IOVA 0x02073000

/*
 * tu_mesh_shader_layout — the per-pipeline mesh contract.
 *
 * sizeof == 0x258, CERTAIN: `memset(layout, 0, 0x258)` at 0x9ad480. The struct
 * is a compile-time product: tu_compile_shaders allocates it on the stack,
 * passes it to tu_nir_lower_mesh (0xa0c25c), which fills most of it, and the
 * draw path reads it back later.
 *
 * Packed on purpose: several members sit at odd offsets (0x49 is a u16), which
 * is only possible because the struct has alignment 1. Every offset is
 * asserted in tu_mesh_aqe.cc against the decode table (§2 and B1/B4).
 *
 * Fields are populated only where the decode establishes the value without
 * needing mesh NIR. Everything else stays zero and carries a TODO naming the
 * writer; a wrong non-zero value here points the hardware at memory it must
 * not touch, a zero does not.
 */
#define TU_MESH_LAYOUT_SIZE 0x258

struct __attribute__((packed)) tu_mesh_shader_layout
{
   /* 0x00: align64(shader->[0x16c] + 0x3f), 0x9ad600-0x9ad614.
    * 0x04: the same value again, 0x9ad63c (stp w1,w3,[x28,#0x4]).
    * Both come from a compiled mesh shader's nir_shader+0x16c.
    * TODO(mesh NIR): written by tu_nir_lower_mesh (0x9ad600-0x9ad654). */
   uint32_t region_end;      /* 0x00 */
   uint32_t region_end_dup;  /* 0x04 */

   /* 0x08: per-record stride in T8. CERTAIN access, value from the 5-entry
    * table at 0xc0ea4 {8,6,0,0,8} indexed by shader+0x1b8 (0x9ad628-0x9ad62c).
    * Every T8 access multiplies by it (0x9b13f4, 0x9aec74, 0x9af428, 0x9af838).
    * TODO(mesh NIR): tu_mesh_layout_set_topology() carries the CERTAIN table;
    * it is not called until a mesh shader exists to supply the topology code. */
   uint32_t record_stride;   /* 0x08 */

   /* 0x0c: align64((shader->[0x16c]+0x3f|0x3e) + stride*shader->[0x1b6]),
    * 0x9ad600-0x9ad654; used as the output region base by mesh_output_address
    * (0x9b1c20) and as the +0x14 sibling below.
    * TODO(mesh NIR): tu_nir_lower_mesh. */
   uint32_t output_base;     /* 0x0c */

   /* 0x10: multiplied by 0x34 in the size budget at 0x97ce9c. INFERRED to be a
    * per-axis workgroup count.
    * TODO(mesh NIR): not written in the analysed range of the vendor .so
    * either; the draw path / lowered shader must supply it. */
   uint32_t wg_count_x;      /* 0x10 */

   uint32_t unknown_14;      /* 0x14: never referenced in the decoded range */

   /* 0x18: multiplied by 0x38 in the size budget at 0x97cea0.
    * TODO(mesh NIR): see wg_count_x. */
   uint32_t wg_count_y;      /* 0x18 */

   uint32_t unknown_1c[4];   /* 0x1c..0x2b */

   /* 0x2c: count A, read at 0x9ae190 on the layout[0x55]==1 path.
    * TODO(mesh NIR): which of {max verts, max prims, +1 slack} this is has not
    * been established (P6-MESH-DECODE.md open question 2). */
   uint32_t count_a;         /* 0x2c */
   uint32_t unknown_30;      /* 0x30 */

   /* 0x34: shader+0x1b4 (u16, INFERRED = OutputVertices), 0x9ad61c.
    * Only ever consumed by the size budget (0x97ce98), never in addressing.
    * TODO(mesh NIR): tu_mesh_layout_set_limits(). */
   uint32_t max_vertices;    /* 0x34 */

   /* 0x38: shader+0x1b6 (u16, OutputPrimitivesEXT = 5270), 0x9ad620. CERTAIN
    * role: the number of T8 records one workgroup owns — every T8 access is
    * wgid.x*(layout[0x8]*layout[0x38]) + i*layout[0x8] + C (B4).
    * TODO(mesh NIR): tu_mesh_layout_set_limits(). */
   uint32_t max_prims;       /* 0x38 */

   /* 0x3c: count B, read at 0x9ae1c0 on the layout[0x55]!=1 path.
    * TODO(mesh NIR): see count_a. */
   uint32_t count_b;         /* 0x3c */

   /* 0x40: the pre-clear bound passed as the 3rd argument of
    * emit_mesh_aqe_metadata_init at the mesh prologue (0x9ae1f0, 0x9ae41c).
    * Explicitly NOT layout[0x38] (B4 witness 3).
    * TODO(mesh NIR): undecoded, open question 2. */
   uint32_t preclear_count;  /* 0x40 */

   /* 0x44: topology code, one byte of the 5-entry constant 0x0300000201
    * indexed by shader+0x1b8 (0x9ad628-0x9ad64c). CERTAIN value; it selects
    * the T8 metadata word offset C = (v==1) ? 6 : 2*v (four sites, B1).
    * The vendor also stores it in tu_shader_key+0x2b (0xa0b6c0-0xa0b6d4).
    * TODO(mesh NIR): filled by tu_mesh_layout_set_topology(). */
   uint8_t fmt_class;        /* 0x44 */

   uint8_t unknown_45;       /* 0x45: multiplied by 0x38 at 0x97cff8 */
   uint8_t flag_46;          /* 0x46: bool at 0x97cec4, gates the clamp arm */
   uint8_t flag_47;          /* 0x47: 0x9adb14, no reader decoded */
   uint8_t flag_48;          /* 0x48: 0x9adb3c, no reader decoded */

   /* 0x49: u16 0xffff, CERTAIN: 0x9ad494 sturh w8(0xffff),[x28,#0x49]. */
   uint16_t sentinel_49;     /* 0x49 */

   /* 0x4b / 0x4c: masks derived from bits of shader+0x190, read as the first
    * thing the packet does (0x97ccb8 / 0x97cd20, ldrb).
    * TODO(mesh NIR): the bit extraction is decoded (0x9ad500-0x9ad5e4,
    * 0x9ad584) but its inputs are shader fields, so both stay zero. */
   uint8_t mask_4b;          /* 0x4b */
   uint8_t mask_4c;          /* 0x4c */

   /* 0x4d..0x54: eight feature bytes OR'd into the packet flag word
    * (0x97ce54-0x97ce90, 0x97d078). CERTAIN that they are read; the per-byte
    * bit position and every bit's meaning are undecoded (open question 5),
    * so tu_mesh_aqe_dispatch_fill() emits zeros for the whole word.
    * TODO(mesh NIR): tu_nir_lower_mesh writes these at 0x9ad4a0-0x9ad4ec. */
   uint8_t flag_4d;
   uint8_t flag_4e;
   uint8_t flag_4f;
   uint8_t flag_50;
   uint8_t flag_51;
   uint8_t flag_52;
   uint8_t flag_53;
   uint8_t flag_54;

   /* 0x55: selects the count source at 0x9ae180; written by
    * lower_mesh_intrinsic (0x9aeb38). 0x56: bool at 0x9adc78 (0x9afd04).
    * TODO(mesh NIR). */
   uint8_t flag_55;
   uint8_t flag_56;

   /* 0x57..0x157 inclusive (0x101 bytes): "invalid entry" table, filled with
    * 0xff (CERTAIN: 0x9ad548-0x9ad59c, str q2 with q2 = -1). */
   uint8_t invalid_entry[0x158 - 0x57];

   /* 0x158: u16[64] per-output-location byte offsets for the mesh stage,
    * pre-filled 0xffff (0x9ad574-0x9ad59c) and rewritten by strh at 0x9adb58 /
    * 0x9adba4. Read by mesh_output_address (0x9b1c34, x11 = layout+0x158 when
    * is_task == 0). 0xffff is the CERTAIN "no location" initial value. */
   uint16_t output_offset[64];      /* 0x158 */

   /* 0x1d8: the same table for the task stage (x11 = layout+0x1d8), pre-filled
    * 0xffff and rewritten at 0x9ad6e0. */
   uint16_t task_output_offset[64]; /* 0x1d8 */
};

/**
 * Zero the layout and apply only the constants the decode pins without NIR:
 * the 0x49 sentinel and the two 0xffff-filled u16 tables. This is the
 * tu_mesh_shader_layout equivalent of the vendor's
 * `memset(layout, 0, 0x258)` at 0x9ad480 followed by its two fill loops.
 */
void tu_mesh_layout_init(struct tu_mesh_shader_layout *layout);

/**
 * Fill the fields derived from the mesh shader's topology code, i.e. the
 * vendor's shader+0x1b8: layout[0x08] (record stride) and layout[0x44]
 * (fmt_class), from the two CERTAIN tables at 0xc0ea4 and the 5-byte constant
 * 0x0300000201. @p topology is the vendor code, 0..4; anything else leaves both
 * fields zero.
 *
 * No caller yet: the code comes from spirv_to_nir's OutputTrianglesEXT /
 * OutputLinesEXT / OutputPointsEXT handlers, and there is no mesh shader path
 * in this tree.
 */
void tu_mesh_layout_set_topology(struct tu_mesh_shader_layout *layout,
                                 int topology);

/**
 * The byte offset C of a T8 record's 16-bit metadata word:
 * C = (layout[0x44] == 1) ? 6 : 2 * layout[0x44], derived at four sites
 * (0x9aecac-0x9aecb4, 0x9af458-0x9af464, 0x9af880-0x9af88c, 0x9b1234-0x9b1250)
 * and equal to layout[0x08] - 2 on both live topology rows (B1).
 */
uint32_t tu_mesh_layout_record_c(const struct tu_mesh_shader_layout *layout);

/**
 * Get the device-wide "mesh_aqe_memory" BO, creating, mapping and zeroing it on
 * first use under a device mutex (0x97c44c-0x97c9e0). Returns NULL if the
 * allocation failed. The BO lives until the device is destroyed.
 */
struct tu_bo *tu_mesh_aqe_bo_get(struct tu_device *dev);

/**
 * Per-draw AQE state, i.e. what tu_mesh_draw_begin()/tu_mesh_draw_end() carry
 * across the view loop of one draw.
 */
struct tu_mesh_draw_state
{
   struct tu_bo *aqe_bo;   /* device-wide mesh_aqe_memory, or NULL */
   uint32_t view_parity;   /* iteration & 1, the region E selector */
};

/**
 * Begin/end bracketing for a mesh draw.
 *
 * begin: create/map/zero the AQE BO if needed and hand it back (the vendor
 * function at 0x97c438 does this under a device mutex, then bails out with NULL
 * unless a mesh pipeline is bound; there is no such pipeline here, so the only
 * admission test is that the BO could be allocated).
 *
 * end: 0x97d0ac (0x194 bytes) is not decoded, so nothing is asserted about its
 * body; there is deliberately no guesswork here beyond dropping the reference.
 */
bool tu_mesh_draw_begin(struct tu_device *dev, struct tu_mesh_draw_state *state);
void tu_mesh_draw_end(struct tu_mesh_draw_state *state);

/**
 * Everything the packet needs. Inputs come from tu_mesh_shader_layout and from
 * the AQE BO; tu_mesh_aqe_dispatch_fill() populates the layout/BO-derived half
 * and the caller adds the dispatch-specific half (grid counts or indirect
 * address, and the region E parity).
 */
struct tu_mesh_aqe_dispatch
{
   /* GPU address of the device-wide "mesh_aqe_memory" BO (base). */
   uint64_t bo_gpuaddr;

   /* Indirect form only: GPU address of the three-count indirect buffer
    * (param6 in the vendor emitter). Ignored by the direct form.
    */
   uint64_t indirect_gpuaddr;

   /* Direct form only: the three dispatch counts (w3/w4/w5). */
   uint32_t grid_x;
   uint32_t grid_y;
   uint32_t grid_z;

   /* Flag word (w11). The vendor code ORs layout[0x4d..0x54] into it at
    * 0x97ce54-0x97ce90; the per-bit packing of those bytes is not recovered,
    * so tu_mesh_aqe_dispatch_fill() leaves it zero.
    */
   uint32_t flags;

   /* Region size (w13): flags ? 0x1000 : (total >> 1), 0x97cf18-0x97cf38.
    * The clamped sum behind "total" (0x97d020-0x97d06c) is undecoded, so this
    * stays zero with a named field rather than a guessed constant.
    */
   uint32_t region_size;

   /* The two per-view size budgets (w9/w10, 0x97ce98-0x97ceb0):
    *   metadata_size  = (layout[0x34] * layout[0x10]) << 13
    *   primitive_size = (layout[0x38] * layout[0x18]) << 13
    * Both are zero while the corresponding layout fields are zero. The vendor
    * then clamps each to 0x780000 when the combined total exceeds 0xf00000 and
    * the workgroup product exceeds 0x2000 (0x97cef8-0x97cf00); that arm is not
    * applied here (see tu_mesh_aqe_dispatch_fill()).
    */
   uint32_t metadata_size;  /* w9 */
   uint32_t primitive_size; /* w10 */

   /* Opaque "heap top" GPU address (x12 at 0x97cf3c). In the vendor driver it
    * is *(*(device->[0x1798] + 0x1a80) + 0x1c10) - primitive_size + 0x1068000;
    * that chain has no counterpart in this tree, so this stays zero.
    */
   uint64_t sink_addr;

   /* iteration & 1 from tu_CmdDrawMeshTasksEXT; only bit 0 is used. */
   uint32_t view_parity;
};

/**
 * Fill the layout- and BO-derived inputs of @p d: bo_gpuaddr from the AQE BO,
 * the two size budgets from the layout, and zeros for the three pieces the
 * decode does not establish (flags, region_size, sink_addr). The dispatch
 * specific members are left untouched.
 */
void tu_mesh_aqe_dispatch_fill(struct tu_mesh_aqe_dispatch *d,
                               const struct tu_mesh_shader_layout *layout,
                               struct tu_bo *aqe_bo);

/* Build the raw payload (no Type-7 header) into @p out. */
void tu_mesh_aqe_build_direct(uint32_t *out,
                              const struct tu_mesh_aqe_dispatch *d);
void tu_mesh_aqe_build_indirect(uint32_t *out,
                                const struct tu_mesh_aqe_dispatch *d);

/* Build and emit the whole packet (header + payload) into @p cs. */
void tu_emit_mesh_dispatch_packet(struct tu_cs *cs,
                                  const struct tu_mesh_aqe_dispatch *d,
                                  bool indirect);

#endif /* TU_MESH_AQE_H */
