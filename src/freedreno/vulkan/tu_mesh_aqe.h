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
struct nir_shader;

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

/* The A0/A1 staging regions (packet tuples {A0, w9} and {A1, w10}) come from
 * one device-lifetime BO here. w9/w10 are the pipeline's own budgets:
 * (max_vertices * per_vertex_stride) << 13 and
 * (max_prims * per_primitive_stride) << 13, so 16 MiB covers every layout this
 * driver can currently produce; tu_emit_mesh_aqe_packet() refuses a draw whose
 * two budgets do not fit rather than publishing an address past the end.
 */
#define TU_MESH_AQE_STAGING_SIZE 0x1000000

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
 * Fields are populated by tu_mesh_layout_init() (constants) and
 * tu_mesh_layout_fill() (the vendor's shader-derived prologue). Everything
 * else stays zero and carries a comment naming its vendor writer; a wrong
 * non-zero value here points the hardware at memory it must not touch, a zero
 * does not.
 */
#define TU_MESH_LAYOUT_SIZE 0x258

struct __attribute__((packed)) tu_mesh_shader_layout
{
   /* 0x00: (shader->[0x16c] + 0x3f) & ~0x3f, 0x9ad600-0x9ad614.
    * 0x04: the same value again, 0x9ad63c (stp w1,w3,[x28,#0x4]).
    * Both are filled by tu_mesh_layout_fill() from nir->info.shared_size. */
   uint32_t region_end;      /* 0x00 */
   uint32_t region_end_dup;  /* 0x04 */

   /* 0x08: per-record stride in T8. CERTAIN access, value from the 5-entry
    * table at 0xc0ea4 {8,6,0,0,8} indexed by shader+0x1b8 (0x9ad628-0x9ad62c).
    * Every T8 access multiplies by it (0x9b13f4, 0x9aec74, 0x9af428, 0x9af838).
    * tu_mesh_layout_fill() passes nir->info.mesh.primitive_type to
    * tu_mesh_layout_set_topology(), which carries the CERTAIN table. */
   uint32_t record_stride;   /* 0x08 */

   /* 0x0c: ((shader->[0x16c]+0x3f | 0x3e) + stride*shader->[0x1b6]) & ~0x3f,
    * 0x9ad610-0x9ad654; used as the output region base by mesh_output_address
    * (0x9b1c20) and as the +0x14 sibling below.
    * Filled by tu_mesh_layout_fill(). */
   uint32_t output_base;     /* 0x0c */

   /* 0x10: the per-vertex output stride -- the byte size of one vertex's
    * output record, i.e. the total of the 0x158 table (16 bytes per full
    * slot, 4 for PointSize). CERTAIN: 0x9adbfc stp w17,w10,[x28,#0x10],
    * where w17 is the running byte offset of the table fill that ends at
    * 0x9adab8-0x9adb10 (see tu_mesh_layout_fill_output_offsets()).
    * Multiplied by layout[0x34] (max_vertices) in the size budget at
    * 0x97ce9c `umull x9,w14,w13` with w14 = [x2,#52] and w13 = [x2,#16]:
    * the per-vertex staging region's byte size. Filled by
    * tu_mesh_layout_fill_regions(). */
   uint32_t per_vertex_stride;  /* 0x10 */

   /* 0x14: end of the per-vertex staging region and base of the
    * per-primitive one: align64(w17 * shader[0x1b4] +
    * (output_base-expression | 0x3f)), 0x9adbd0 madd w13,w17,w13,w14 +
    * 0x9adbec and w10,w13,#0xffffffc0. It is the dword the task arm of
    * mesh_output_address uses as base and stride (0x9b1bf8 csel picks
    * +0x14, 0x9b1c20 loads it), which is why it is the task analogue of
    * output_base. Filled by tu_mesh_layout_fill_regions(). */
   uint32_t primitive_region_base;  /* 0x14 */

   /* 0x18: the per-primitive output stride -- the byte size of one
    * primitive's output record, i.e. the total of the 0x1d8 table (4 bytes
    * per component). CERTAIN: 0x9adc1c stp w11,w8,[x28,#0x18], w11 being
    * the running byte offset of the 0x1d8 fill (0x9ad690/0x9ad6f8).
    * Multiplied by layout[0x38] (max_prims) in the size budget at 0x97cea0
    * `umull x10,w15,w16` with w15 = [x2,#56] and w16 = [x2,#24]: the
    * per-primitive staging region's byte size. Filled by
    * tu_mesh_layout_fill_regions(). */
   uint32_t per_primitive_stride;  /* 0x18 */

   /* 0x1c..0x28: the four shared-memory staging bases for the per-primitive
    * outputs, one per reserved gl_varying_slot (E-corollary):
    *
    *   0x1c LAYER                 0x9ae788 csel x8,x9,x8,eq -> 0x9ae794 ldr
    *   0x20 VIEWPORT              0x9ae794 (the other csel arm)
    *   0x24 CULL_PRIMITIVE        0x9ae854 ldr w2,[x21,#0x24]
    *   0x28 PRIMITIVE_SHADING_RATE 0x9aec0c ldr w2,[x21,#0x28]
    *
    * Each is added to 4*index and handed to _nir_build_store_shared, so they
    * are shared-memory byte offsets, not sizes. All four come out of the
    * running-region chain at 0x9adbfc-0x9adc54:
    *
    *   0x1c = align4(per_primitive_stride*max_prims + layout[0x14] + 3)
    *          (0x9adbf0 madd w12,w11,w12,w10 ; 0x9adc08 add w8,w12,#3 ;
    *           0x9adc14 and w8,w8,#0xfffffffc ; 0x9adc1c stp w11,w8)
    *   0x20 = align4(0x1c + (LAYER written      ? 4*max_prims : 0))
    *   0x24 = align4(0x20 + (VIEWPORT written   ? 4*max_prims : 0))
    *   0x28 = align4(0x24 + (CULL_PRIMITIVE     ? 4*max_prims : 0))
    *
    * The three additions are 0x9adbf4/0x9adc00/0x9adc0c csel wN,w14,wzr,ne
    * with w14 = 4*max_prims (0x9adbd8 lsl w14,w12,#2), gated by bits 22/23/28
    * of shader[0xc8] (0x9accc8/0x9acccc/0x9acce8 ubfx of the mask at
    * [x25,#200], per_primitive_outputs: VARYING_SLOT_LAYER / _VIEWPORT /
    * _CULL_PRIMITIVE), the LAYER one OR'd with "shader[0xd8] != 0"
    * (0x9ad4a8/0x9adb78/0x9adbd4), i.e. a nonzero view_mask. A varying the
    * shader does not write gets a zero-length region, so unwritten bases
    * coincide -- correct, and the reason the four are asserted monotone rather
    * than strictly increasing.
    * Filled by tu_mesh_layout_fill_regions(). */
   uint32_t layer_staging_base;         /* 0x1c */
   uint32_t viewport_staging_base;      /* 0x20 */
   uint32_t cull_staging_base;          /* 0x24 */
   uint32_t shading_rate_staging_base;  /* 0x28 */

   /* 0x2c: end of the per-primitive staging area, align8(0x28 +
    * (PRIMITIVE_SHADING_RATE written ? 4*max_prims + 7 : 4)): 0x9adc28 add
    * w10,w14,#7 ; 0x9adc2c tst w1,w27,lsr#24 ; 0x9adc30 mov w11,#4 ;
    * 0x9adc3c csel ; 0x9adc44 add w10,w8,w10 ; 0x9adc4c and w9,w10,#~7 ;
    * 0x9adc54 stp w8,w9,[x28,#0x28]. The vendor then uses it as a constant
    * value on the layout[0x55]==1 path (0x9ae190 ldr w19,[x28,#44] feeding
    * nir_load_const), which is why older notes called it "count A"; the
    * arithmetic here shows it is a byte bound, so it keeps that name only as
    * a reader-side alias. */
   uint32_t staging_end;     /* 0x2c */

   /* 0x30: align64(0x2c + 0x47), 0x9adc50 add w10,w9,#0x47 ; 0x9adc58 and
    * w8,w10,#0xffffffc0 ; 0x9adc5c str w8,[x28,#48]. The vendor then grows
    * shared_size to cover it -- 0x9adc60 ldr w9,[x25,#364] ; 0x9adc68 cmp ;
    * 0x9adc6c csel w8,w9,w8,hi ; 0x9adc70 str w8,[x25,#364] -- i.e.
    * shader[0x16c] = max(shared_size, layout[0x30]). */
   uint32_t staging_limit;   /* 0x30 */

   /* 0x34: shader+0x1b4 (u16, max_vertices_out), 0x9ad61c.
    * Only ever consumed by the size budget (0x97ce98), never in addressing.
    * Filled by tu_mesh_layout_fill(). */
   uint32_t max_vertices;    /* 0x34 */

   /* 0x38: shader+0x1b6 (u16, max_primitives_out), 0x9ad620. CERTAIN
    * role: the number of T8 records one workgroup owns — every T8 access is
    * wgid.x*(layout[0x8]*layout[0x38]) + i*layout[0x8] + C (B4).
    * Filled by tu_mesh_layout_fill(). */
   uint32_t max_prims;       /* 0x38 */

   /* 0x3c: read at 0x9ae1c0 on the layout[0x55]!=1 path (the sibling of the
    * 0x2c staging_end read at 0x9ae190). Not written by the region chain, so
    * nothing decoded gives it a value. */
   uint32_t count_b;         /* 0x3c */

   /* 0x40: the pre-clear bound passed as the 3rd argument of
    * emit_mesh_aqe_metadata_init at the mesh prologue (0x9ae1f0, 0x9ae41c).
    * Explicitly NOT layout[0x38] (B4 witness 3).
    * Left zero: the vendor writes no value into this field anywhere in
    * tu_nir_lower_mesh (0x9aca2c-0x9ae5b0) and tu_compile_shaders does not
    * either, so the vendor's prologue loop bound is always 0 — see
    * tu_mesh_layout_fill(). */
   uint32_t preclear_count;  /* 0x40 */

   /* 0x44: topology code, the byte at 8*v of the 5-byte constant
    * 0x0300000201 indexed by shader+0x1b8 (0x9ad5f4/0x9ad604, 0x9ad628-0x9ad64c).
    * CERTAIN value; it selects the T8 metadata word offset
    * C = (v==1) ? 6 : 2*v (four sites, B1).
    * Filled by tu_mesh_layout_fill() via tu_mesh_layout_set_topology(). */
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

   /* 0x158: u16[64] per-output-location byte offsets for the mesh (per-vertex)
    * namespace, pre-filled 0xffff (0x9ad574-0x9ad59c) and rewritten by the
    * scan at 0x9adb08 (builtins 1..0x1f), 0x9adb58 (Position) and 0x9adba4
    * (PointSize), plus 0x9ada98 for user varyings. Read by mesh_output_address
    * (0x9b1c34, x11 = layout+0x158 when is_task == 0). 0xffff is the CERTAIN
    * "no location" initial value. Entries are byte offsets into the vertex
    * record with 16-byte granularity, except PointSize (4). Filled by
    * tu_mesh_layout_fill_output_offsets(). */
   uint16_t output_offset[64];      /* 0x158 */

   /* 0x1d8: the same table for the per-primitive ("task") namespace
    * (x11 = layout+0x1d8), pre-filled 0xffff and rewritten at 0x9ad68c /
    * 0x9ad6e0. Entries are byte offsets with 4*components granularity. */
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
 * Called by tu_mesh_layout_fill() with nir->info.mesh.primitive_type, which is
 * exactly the code the SPIR-V execution-mode handlers write to shader+0x1b8
 * (B1: POINTS 0, LINES 1, TRIANGLES 4).
 */
void tu_mesh_layout_set_topology(struct tu_mesh_shader_layout *layout,
                                 int topology);

/**
 * Fill the shader-derived half of the layout, i.e. the vendor's
 * tu_nir_lower_mesh prologue at 0x9ad5e8-0x9ad654 plus the region chain at
 * 0x9adbd0-0x9adc70:
 *
 *   0x00/0x04  (shader[0x16c] + 0x3f) & ~0x3f, twice
 *   0x08       the 0xc0ea4 stride table indexed by shader[0x1b8]
 *   0x0c       ((shader[0x16c] + 0x3f | 0x3e) + stride*shader[0x1b6]) & ~0x3f
 *   0x10/0x14  per-vertex stride, align64(stride*max_vertices + 0xc | 0x3f)
 *   0x18/0x1c..0x28  per-primitive stride and the four staging bases
 *   0x2c/0x30  the staging area's align8 end and its align64(+0x47) limit
 *   0x34       shader[0x1b4]  (u16)
 *   0x38       shader[0x1b6]  (u16)
 *   0x44       the 0x0300000201 byte at shader[0x1b8]
 *
 * shader[0x16c] is taken to be nir->info.shared_size: it is the only
 * size-valued field in that part of shader_info that the region arithmetic can
 * consume, and the offset coincides with shared_size in this tree. INFERRED,
 * not proven: the vendor's shader_info is not byte-identical to ours (its mesh
 * limits sit at 0x1b4/0x1b6/0x1b8, ours at 0x1bc/0x1be/0x1c0), so the vendor
 * could have added its 8-byte difference before or after 0x16c. The region
 * chain below inherits that assumption through output_base, and nothing else.
 *
 * layout[0x40] (preclear_count) is deliberately not written: no store to it
 * exists in the vendor's filler, nor in the caller that owns the layout.
 */
void tu_mesh_layout_fill(struct tu_mesh_shader_layout *layout,
                         const struct nir_shader *nir);

/* One byte per gl_varying_slot 0..63, i.e. the width of the tables the vendor
 * indexes with `location & 0x7f`. */
#define TU_MESH_OUTPUT_LOCATIONS 64

/**
 * The per-location input to the two output-offset tables: which varying slots
 * the shader uses in each namespace, and how many components each slot holds.
 *
 * These four u8[64] arrays are literally the vendor's stack arrays in
 * tu_nir_lower_mesh: per-vertex used = (x29-0x50), per-vertex components =
 * (x29-0xd0), per-primitive used = (x29-0x90), per-primitive components =
 * (sp+0x310) (all zeroed at 0x9accf0-0x9acd08, filled by the instruction scan
 * at 0x9acf24-0x9ad0f8). The vendor builds them from the 883/885/500/502
 * intrinsics, which only exist after nir_lower_io(); this tree fills them from
 * the shader's output variables instead, because tu_mesh_layout_fill() runs
 * before that lowering. The information is the same: which locations the
 * per-vertex and per-primitive namespaces use.
 *
 * `comps` is the component count of the slot, capped at 4, and 4 for the
 * continuation slots of a multi-slot varying (the vendor's memset(.., 4, ..)
 * at 0x9ad0f8) -- so "comps == 4" means "a full 16-byte slot".
 */
struct tu_mesh_output_usage
{
   uint8_t per_vertex_used[TU_MESH_OUTPUT_LOCATIONS];
   uint8_t per_vertex_comps[TU_MESH_OUTPUT_LOCATIONS];
   uint8_t per_primitive_used[TU_MESH_OUTPUT_LOCATIONS];
   uint8_t per_primitive_comps[TU_MESH_OUTPUT_LOCATIONS];
};

/**
 * Build @p usage from @p nir's output variables. Locations at or above 64 are
 * ignored (the tables are u16[64]); VARYING_SLOT_PRIMITIVE_INDICES (0x1b) is
 * skipped because the vendor's own scan skips it (0x9acf8c `cmp w8,#0x1b`)
 * -- that varying is stored by the dedicated arm at 0x9af5a0, not through
 * either table.
 */
void tu_mesh_output_usage_from_nir(struct tu_mesh_output_usage *usage,
                                   const struct nir_shader *nir);

/**
 * The two running totals of the tables below, i.e. the vendor's w17 (mesh) and
 * w11 (task) at the point where the region chain consumes them
 * (0x9adbf0/0x9adc1c). Handed back so tu_mesh_layout_fill_regions() cannot
 * derive the strides from a different packing than the tables use.
 */
struct tu_mesh_table_size
{
   uint32_t per_vertex;    /* w17: layout[0x10] */
   uint32_t per_primitive; /* w11: layout[0x18] */
};

/**
 * Write the two per-location offset tables: layout[0x158] (per-vertex, 16-byte
 * slots, PointSize 4) and layout[0x1d8] (per-primitive, 4*components slots).
 * Both are running byte offsets; a location the shader does not use keeps the
 * 0xffff tu_mesh_layout_init() put there. Addresses in tu_mesh_aqe.cc.
 *
 * Returns the two totals, i.e. the record strides the region chain needs.
 */
struct tu_mesh_table_size tu_mesh_layout_fill_output_offsets(
   struct tu_mesh_shader_layout *layout,
   const struct tu_mesh_output_usage *usage);

/**
 * The staging-base chain, i.e. the vendor's 0x9adbd0-0x9adc70, which writes
 * layout[0x10..0x30] as a cumulative region allocator: each field is the
 * previous region's end rounded up, and the four per-primitive staging bases
 * are consecutive aligned ends.
 *
 * @p per_vertex_stride       w17, from tu_mesh_table_size::per_vertex
 * @p per_primitive_stride    w11, from tu_mesh_table_size::per_primitive
 * @p per_primitive_outputs   shader[0xc8] (nir->info.per_primitive_outputs):
 *                            the gl_varying_slot mask deciding which of the
 *                            four per-primitive staging regions exist
 *                            (LAYER/VIEWPORT/CULL_PRIMITIVE/
 *                            PRIMITIVE_SHADING_RATE = slots 22/23/28/24)
 * @p view_mask               shader[0xd8] (nir->info.view_mask): nonzero adds
 *                            the LAYER region even when only multiview, not
 *                            gl_Layer, asks for it (0x9adb78-0x9adbd4)
 *
 * Layout[0x00..0x0c] (and therefore output_base) must already be filled: the
 * chain's first term is w17*max_vertices + (the output_base expression | 0x3f),
 * and the `| 0x3f` makes the pre-mask low bits irrelevant, so output_base is
 * all it needs.
 *
 * The vendor's second argument-dependent arm -- 0x9adb18 `tbz w26,#0` and
 * 0x9adb1c `tbz w20,#0`, which align16 the per-primitive stride and add
 * 16 * per-primitive-record-count to the per-vertex stride -- is not
 * reproduced: both tests need cross-stage/per-view arguments that this tree's
 * tu_nir_lower_mesh() does not take, so both are false and the vendor skips the
 * block as well. See tu_mesh_layout_fill_regions() in tu_mesh_aqe.cc.
 */
void tu_mesh_layout_fill_regions(struct tu_mesh_shader_layout *layout,
                                 uint32_t per_vertex_stride,
                                 uint32_t per_primitive_stride,
                                 uint64_t per_primitive_outputs,
                                 uint32_t view_mask);

/**
 * The byte offset C of a T8 record's 16-bit metadata word:
 * C = (layout[0x44] == 1) ? 6 : 2 * layout[0x44], derived at four sites
 * (0x9aecac-0x9aecb4, 0x9af458-0x9af464, 0x9af880-0x9af88c, 0x9b1234-0x9b1250)
 * and equal to layout[0x08] - 2 on both live topology rows (B1).
 */
uint32_t tu_mesh_layout_record_c(const struct tu_mesh_shader_layout *layout);

/*
 * The AQE output arms' address arithmetic, as plain host functions.
 *
 * These are the *same expressions* the NIR builders in tu_nir_lower_mesh.cc
 * emit (the builders call the constant-factor helpers below), so a host test
 * can assert them for synthetic layouts without linking NIR. Every input a
 * shader would compute at run time -- wgid.x and the vertex/primitive index --
 * is a parameter here; every input the driver knows at compile time comes from
 * @p layout, exactly as in the lowering.
 *
 * The one piece a host check cannot execute is the NIR itself (the SSA graph
 * tu_nir_lower_mesh.cc builds from these numbers); that needs a NIR link and a
 * GPU-side layout, so only the arithmetic is asserted.
 */

/**
 * The T8 slab stride, layout[0x8] * layout[0x38]: the byte size of one
 * workgroup's record array (0x9aec7c `mul w1,w9,w8`, and the three sibling
 * sites; B4 witness 1).
 */
uint32_t tu_mesh_aqe_t8_slab_stride(const struct tu_mesh_shader_layout *layout);

/**
 * Byte offset of record @p index's 16-bit metadata word in T8, i.e.
 *
 *   wgid_x * tu_mesh_aqe_t8_slab_stride() + index * layout[0x8] + C
 *
 * -- what tu_mesh_aqe_t8_record_offset() builds in NIR (0x9aec70-0x9aecb4).
 */
uint32_t tu_mesh_aqe_t8_record_byte_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t wgid_x,
   uint32_t index);

/**
 * The same address without the +C term: the record base, which is where the
 * PRIMITIVE_INDICES store lands (0x9af834-0x9af86c; the 16-bit read is one C
 * further on, 0x9af8a4).
 */
uint32_t tu_mesh_aqe_t8_record_base_byte_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t wgid_x,
   uint32_t index);

/**
 * The LAYER (shift 8) and VIEWPORT (shift 0) 16-bit tag word:
 *
 *   new = old | (u16)(value << shift)
 *
 * Neither arm masks the old word (E1: the only `iand` on a loaded T8 word in
 * lower_mesh_intrinsic is the 0x18 arm's 0xffffff0f at 0x9aed70).
 */
uint16_t tu_mesh_aqe_tag_word(uint16_t old, uint32_t value, unsigned shift);

/**
 * The PRIMITIVE_SHADING_RATE (0x18) word, 0x9aed20-0x9aed88:
 *
 *   new = (old & 0xffffff0f) | ((value & 0xf) << 4)
 *
 * i.e. bits 7:4 replaced, every other bit preserved.
 */
uint16_t tu_mesh_aqe_shading_rate_word(uint16_t old, uint32_t value);

/**
 * The shading-rate shared-memory staging offset, 0x9aec08-0x9aec18:
 * 4 * index + layout[0x28]. One u32 per primitive, access 4. The base on its
 * own is what the NIR builder adds to its own 4*index term.
 */
uint32_t tu_mesh_aqe_shading_rate_staging_base(
   const struct tu_mesh_shader_layout *layout);
uint32_t tu_mesh_aqe_shading_rate_staging_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t index);

/**
 * PRIMITIVE_INDICES (0x1b), E3. The store form is chosen by layout[0x44]:
 *
 *   lanes == 4, channels == 3   vec4(c0, c1, c2, old)   fmt_class 3
 *   lanes == 3, channels == 2   vec3(c0, c1, old)       fmt_class 2
 *   lanes == 4, channels == 1   vec4(c0, c0, c0, old)   fmt_class 0/1
 *
 * "channels" is how many channels of the stored uvec3 the vendor converts
 * (0x9af5dc channel 0 always, 0x9af638 channel 1 when fmt >= 2, 0x9af678
 * channel 2 when fmt == 3); "lanes" is the width of the vec3/vec4 the store
 * value becomes (0x9af95c vec3 / 0x9af950 and 0x9af9d4 vec4).
 */
uint32_t tu_mesh_aqe_primitive_indices_lanes(
   const struct tu_mesh_shader_layout *layout);
uint32_t tu_mesh_aqe_primitive_indices_channels(
   const struct tu_mesh_shader_layout *layout);

/**
 * PRIMITIVE_INDICES global store offset, 0x9af834-0x9af86c:
 * wgid_x * slab + index * layout[0x8], with no C (the store writes the whole
 * vec3/vec4 from the record base). The 16-bit preserved word is read at this
 * offset + C.
 */
uint32_t tu_mesh_aqe_primitive_indices_byte_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t wgid_x,
   uint32_t index);

/**
 * PRIMITIVE_INDICES shared staging offset, 0x9af5a8-0x9af5c4:
 * index * layout[0x8] + layout[0x4]. No wgid term -- the staging copy is
 * per workgroup, not per grid (E3c).
 */
uint32_t tu_mesh_aqe_primitive_indices_staging_base(
   const struct tu_mesh_shader_layout *layout);
uint32_t tu_mesh_aqe_primitive_indices_staging_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t index);

/**
 * The PRIMITIVE_INDICES global store's access qualifier, 0x9afa14-0x9afa8c:
 * 4 (ACCESS_VOLATILE) when any of layout[0x4d] & 1, layout[0x4e] & 1,
 * layout[0x4f] & 1, or layout[0x51] != 0, else 0. Returned as the raw vendor
 * constant so the header stays enum-free; 4 is ACCESS_VOLATILE in
 * shader_enums.h:1103.
 */
uint32_t tu_mesh_aqe_primitive_indices_store_access(
   const struct tu_mesh_shader_layout *layout);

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
   struct tu_bo *staging_bo; /* the A0/A1 staging BO, or NULL */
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
 * end: 0x97d0ac: VPC_UNKNOWN_CNTL (0x9313) = 0 and the vertex-buffer draw
 * state re-armed; the AQE BO itself is device-lifetime (tu_DestroyDevice).
 */
struct tu_cmd_buffer;
bool tu_mesh_draw_begin(struct tu_device *dev, struct tu_mesh_draw_state *state);
void tu_mesh_draw_end(struct tu_cmd_buffer *cmd, struct tu_cs *cs,
                      struct tu_mesh_draw_state *state);

/**
 * Bind the mesh program for the following AQE packet.
 *
 * tu_mesh_draw_begin() re-emits the pipeline's prebuilt mesh program state as
 * descriptor B of a CP_SET_DRAW_STATE (0x97c5f4 header, 0x97c604 iova) right
 * before the opcode-0x7a dispatch. The vendor's state lives at pipeline+0x2b0,
 * which is draw-state slot 2 (VS_BINNING in this tree's enum); the flags it
 * uses are DIRTY|GMEM|SYSMEM, not BINNING, so tu_cs_emit_draw_state() cannot
 * emit it. This helper emits the same descriptor shape for a state this tree
 * built itself (the mesh stage compiles as a compute variant, so the state
 * carries the SP_CS_* block).
 *
 * @p state is the mesh shader's tu_draw_state (tu_shader::state). If it is
 * empty the descriptor is emitted disabled, as the vendor does (0x97c5e8
 * csel).
 */
void tu_mesh_emit_program_state(struct tu_cs *cs,
                                const struct tu_draw_state *state);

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
    * i.e. max_vertices/max_prims times the two record strides
    * tu_mesh_layout_fill_regions() writes, so they are the two staging
    * regions' byte sizes. The vendor then clamps each to 0x780000 when the
    * combined total exceeds 0xf00000 and the workgroup product exceeds 0x2000
    * (0x97cef8-0x97cf00); that arm is not applied here (see
    * tu_mesh_aqe_dispatch_fill()).
    */
   uint32_t metadata_size;  /* w9 */
   uint32_t primitive_size; /* w10 */

   /* GPU address of the A0 staging region: the base of the two ordinary-memory
    * regions the packet publishes as {addr64, size32} tuples, A0 = size_a =
    * metadata_size bytes and A1 = primitive_size bytes immediately after it.
    * (Vendor: A0 = D - size_b - size_a, A1 = D - size_b, with D a general-heap
    * top at *(*(device+0x1a80)+0x1c10); this tree has no such heap, so the two
    * regions live in mesh_aqe_staging_bo and A0 is that BO's base.) Zero means
    * no staging memory: the packet describes two regions at address 0, which
    * is what the CP faults on.
    */
   uint64_t staging_iova;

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
