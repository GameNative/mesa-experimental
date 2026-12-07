/*
 * Copyright © 2026 Mesa contributors
 * SPDX-License-Identifier: MIT
 */

/*
 * Mesh/task NIR lowering for the AQE metadata tables (P6).
 *
 * The vendor's rutabaga v3 driver emulates VK_EXT_mesh_shader with a CP-side
 * "AQE" that reads a per-workgroup metadata block the shaders write. This file
 * contains the shader-side half: the NIR builders that produce those writes,
 * each transcribed from one function of libvulkan_freedreno.so and cited by
 * instruction address against docs/port-rutabaga-v27/P6-MESH-DECODE.md.
 *
 * Read that document before changing anything here. In particular §B2: nothing
 * in the vendor binary writes the three constant-file pointers the shaders read
 * (c8/c10/c12), so an AQE metadata write is only meaningful once a port
 * publishes those bases itself. A wrong write here corrupts a table that the
 * CP consumes, and looks exactly like a driver bug somewhere else.
 */

#include "tu_nir_lower_mesh.h"

#include <assert.h>

#include "nir/nir_builder.h"

/*
 * mesh_aqe_pointer: `(u64)load_const_ir3(slot)`.
 *
 * The vendor builds the load_const_ir3 by hand (0x9b16d0) with a u32 zero as
 * its only operand, then nir_def_init(&def, instr, 2, 32) so the def is one
 * 64-bit value and stores the slot into const_index[BASE] (0x9b1724), and
 * finally tail-calls nir_build_alu1(b, 332 pack_64_2x32, def) at 0x9b1744.
 * nir_load_const_ir3(b, 2, 32, ...) + nir_pack_64_2x32() is that sequence.
 */
nir_def *
tu_mesh_aqe_pointer(nir_builder *b, unsigned slot)
{
   nir_def *pair = nir_load_const_ir3(b, 2, 32, nir_imm_int(b, 0),
                                      .base = slot);

   return nir_pack_64_2x32(b, pair);
}

/*
 * task_aqe_pointer, 0x9b0bf0..0x9b0cb8: identical to 0x9b1680 apart from the
 * caller-supplied slot (0x9b0c94 `str w20,[x8,#0x3c]`), so it is the same
 * builder and is kept as a separate symbol only to mirror the vendor's two
 * entry points.
 */
nir_def *
tu_task_aqe_pointer(nir_builder *b, unsigned slot)
{
   return tu_mesh_aqe_pointer(b, slot);
}

/*
 * mesh_aqe_workgroup_offset, 0x9b1748..0x9b1854: wgid.x * stride.
 *
 * load_workgroup_id produces a uvec3 (0x9b1784 nir_def_init(..., 3, 32)); the
 * helper narrows it with a 1-component `mov` (0x9b17ec) and multiplies by the
 * stride (0x9b1848 nir_imul_imm). nir_channel() is that narrowing, so the
 * result is a scalar u32 -- which is what every caller's scalar `iadd` needs.
 */
nir_def *
tu_mesh_aqe_workgroup_offset(nir_builder *b, uint32_t stride)
{
   nir_def *wgid = nir_load_workgroup_id(b);

   return nir_imul_imm(b, nir_channel(b, wgid, 0), stride);
}

/*
 * The T8 record base for record @p index, i.e. the arithmetic at
 * 0x9aec70-0x9aecc8 (and the three identical runs at 0x9af424, 0x9af834 and
 * 0x9b13f0) *without* the +C term:
 *
 *   layout[0x38] * layout[0x8]   -> the workgroup slab size   (0x9aec7c mul)
 *   mesh_aqe_workgroup_offset()  -> wgid.x * slab             (0x9aec80)
 *   index * layout[0x8]          -> record offset in the slab (0x9aec94)
 *
 * [0x8] is the per-record stride, [0x38] the number of records per workgroup
 * (P6 §B4: three witnesses, the local-size reading is excluded).
 *
 * The consumers differ in which end they address: the tag/RMW arms add C, the
 * PRIMITIVE_INDICES store starts here and only its 16-bit read adds C (E3c).
 */
static nir_def *
t8_record_base_offset(nir_builder *b,
                      const struct tu_mesh_shader_layout *layout,
                      nir_def *index)
{
   nir_def *slab = tu_mesh_aqe_workgroup_offset(
      b, tu_mesh_aqe_t8_slab_stride(layout));

   return nir_iadd(b, slab, nir_imul_imm(b, index, layout->record_stride));
}

nir_def *
tu_mesh_aqe_t8_record_offset(nir_builder *b,
                             const struct tu_mesh_shader_layout *layout,
                             nir_def *index)
{
   return nir_iadd_imm(b, t8_record_base_offset(b, layout, index),
                       tu_mesh_layout_record_c(layout));
}

/*
 * mesh_output_address, 0x9b1bbc..0x9b1d74.
 *
 * The two u16[64] tables are adjacent in the layout -- mesh at 0x158, task at
 * 0x1d8 -- and the vendor masks the location with 0x7f (0x9b1c30) before the
 * host-side `ldrh [x11 + 2*w9]` (0x9b1c34). Indexing through one flat pointer
 * reproduces that read exactly, including an index of 64..127 spilling into
 * the neighbouring table.
 */
nir_def *
tu_mesh_output_address(nir_builder *b,
                       const struct tu_mesh_shader_layout *layout,
                       uint32_t location, uint32_t component,
                       nir_def *index_a, nir_def *index_b, bool is_task)
{
   /* 0x9b1bd4 (csel at 0x9b1bf0): the table, and 0x9b1bf8 (csel at 0x9b1c00)
    * the layout dword that acts as both base and stride. For the mesh stage
    * that dword is layout[0x0c]; for task it is layout[0x14], the end of the
    * per-vertex staging region and therefore the base of the per-primitive
    * one (0x9adbfc stp w17,w10,[x28,#0x10]).
    */
   const uint16_t *table = is_task ? layout->task_output_offset
                                   : layout->output_offset;
   const uint32_t base =
      is_task ? layout->primitive_region_base : layout->output_base;

   /* 0x9b1c44: w9 = w10 + table[loc & 0x7f] + 4 * component. */
   const uint32_t constant =
      base + (uint32_t) table[location & 0x7f] + 4 * component;

   /* 0x9b1c50/0x9b1c64/0x9b1c78: a * layout[w12] + b * 16 + the constant. */
   nir_def *offset = nir_iadd(b, nir_imul_imm(b, index_a, base),
                              nir_imul_imm(b, index_b, 16));

   return nir_iadd_imm(b, offset, constant);
}

/*
 * emit_mesh_aqe_metadata_init, 0x9b1220..0x9b1680: the T8 zero fill.
 *
 * The vendor's loop is a nir_loop over a local glsl_uint named
 * "aqe_metadata_primitive" (0x9b12dc deref, 0x9b1300 load_deref), broken by
 * uge(n, limit) (0x9b13bc), storing a 16-bit zero (0x9b1508) through
 * store_global_offset (0x9b1544) with access = ACCESS_VOLATILE
 * (0x9b1594-0x9b15e4 patch const_index[] with 4).
 *
 * The write mask deviates: the vendor derives it from the loop counter's bit
 * size, which yields ~0 for a u32 counter, but nir_validate rejects a write
 * mask wider than the stored component count (nir_validate.c:959), so a
 * 1-component mask is used. Same store for a u16 value.
 */
void
tu_emit_mesh_aqe_metadata_init(nir_builder *b,
                               const struct tu_mesh_shader_layout *layout,
                               nir_def *limit)
{
   assert(b->impl != NULL);

   /* The base pointer is hoisted out of the loop: 0x9b1538 calls
    * mesh_aqe_pointer(8) once, inside the body, but it is loop invariant, and
    * the vendor's own later pass (ir3) hoists it anyway.
    */
   nir_def *base = tu_mesh_aqe_pointer(b, TU_MESH_AQE_CONST_SLOT_T8);
   nir_def *wgid = tu_mesh_aqe_workgroup_offset(
      b, tu_mesh_aqe_t8_slab_stride(layout));
   const uint32_t c = tu_mesh_layout_record_c(layout);

   nir_variable *counter = nir_local_variable_create(
      b->impl, glsl_uint_type(), "aqe_metadata_primitive");
   nir_store_var(b, counter, nir_imm_int(b, 0), 0x1);

   nir_push_loop(b);
   {
      nir_def *n = nir_load_var(b, counter);

      /* 0x9b13bc nir_build_alu2(396 uge) + jump(3) -> break. */
      nir_if *done = nir_push_if(b, nir_uge(b, n, limit));
      {
         nir_jump(b, nir_jump_break);
      }
      nir_pop_if(b, done);

      /* 0x9b1400 wgid slab + 0x9b1414 n * stride + 0x9b14d8 C. */
      nir_def *offset = nir_iadd(b, wgid,
                                 nir_imul_imm(b, n, layout->record_stride));
      offset = nir_iadd_imm(b, offset, c);

      nir_store_global_offset(b, nir_imm_zero(b, 1, 16), base, offset,
                              .write_mask = 0x1,
                              .access = ACCESS_VOLATILE,
                              .align_mul = 2, .align_offset = 0,
                              .offset_shift = 0);

      /* 0x9b1640 n = n + 1; 0x9b1654 store_var. */
      nir_store_var(b, counter, nir_iadd_imm(b, n, 1), 0x1);
   }
   nir_pop_loop(b, NULL);
}

/*
 * The 16-bit T8 tag read-modify-write shared by three arms (E1/E2).
 *
 *   load  : 0x9aecfc / 0x9af4c0  nir_build_load_global_offset(b, 1, 16, ...)
 *   field : 0x9aed20 / 0x9af4d4  nir_channel(value, 0)
 *           0x9aed30             iand 0xf -- only when @p field_mask != 0
 *           0x9aed40 / 0x9af4ec  ishl shift
 *           0x9aed60 / 0x9af518  nir_build_alu1(376 u2u16) when bit_size != 16
 *   clear : 0x9aed70             iand 0xffffff0f -- only when @p field_mask != 0
 *   merge : 0x9aed88 / 0x9af528  ior
 *   store : 0x9af570 / 0x9aedc0  store_global_offset, 16-bit, align_mul 2
 *
 * The two forms are the decode's two arms and must not be unified: the
 * 7:4 field (field_mask 0xf, shift 4) clears its bits first, while the
 * LAYER/VIEWPORT tags (field_mask 0) OR the value into the loaded word
 * untouched, so a non-zero old word or a value >= 16 spills instead of being
 * masked away. That is what E1 says the vendor emits; reproduce it.
 *
 * The payload reaches the word through channel 0 only (nir_channel, the
 * vendor's own narrowing); the value is widened to the word's width with
 * u2u16 after the shift, which is why a LAYER above 0xff loses its top bits
 * and a VIEWPORT above 0xffff truncates.
 */
static void
t8_tag_rmw(nir_builder *b, const struct tu_mesh_shader_layout *layout,
           nir_def *index, nir_def *payload, unsigned shift,
           uint32_t field_mask)
{
   assert(shift != 0 || field_mask == 0);
   assert(field_mask == 0 || field_mask == 0xf);

   nir_def *base = tu_mesh_aqe_pointer(b, TU_MESH_AQE_CONST_SLOT_T8);
   nir_def *offset = tu_mesh_aqe_t8_record_offset(b, layout, index);

   nir_def *old =
      nir_load_global_offset(b, 1, 16, base, offset, .align_mul = 2);

   nir_def *value = nir_channel(b, payload, 0);

   if (field_mask != 0)
      value = nir_iand_imm(b, value, field_mask);

   if (shift != 0)
      value = nir_ishl_imm(b, value, shift);

   value = nir_u2u16(b, value);

   nir_def *cleared =
      field_mask != 0
         ? nir_iand_imm(b, old, ~(uint64_t) (field_mask << shift))
         : old;

   nir_store_global_offset(b, nir_ior(b, cleared, value), base, offset,
                           .write_mask = 0x1,
                           .access = ACCESS_VOLATILE,
                           .align_mul = 2, .align_offset = 0,
                           .offset_shift = 0);
}

/*
 * PRIMITIVE_SHADING_RATE, 883 only (0x9aebe0/0x9aebe8 gate it to the ops 883
 * and 500). Three parts, all decoded in E2:
 *
 * 1. shared staging, 0x9aec08-0x9aec6c: 4 * index + layout[0x28], align_mul 4,
 *    access 4 (0x9aec04 `mov w23,#0x4`), write_mask from the incoming store's
 *    own WRITE_MASK (0x9aec50 ldrb [x8,#0x24] = index_map[1]), and the *raw*
 *    src[0] at its own width -- not the masked nibble, so 4 bytes/primitive.
 * 2. the T8 word, bits 7:4 (t8_tag_rmw with shift 4, field_mask 0xf).
 * 3. its 16-bit store at the same offset, align_mul 2 (0x9aedc0 -> 0x9af564).
 *
 * The layout[0x28] writer is the tail of the running-region chain at
 * 0x9adbfc-0x9adc54, now reproduced by tu_mesh_layout_fill_regions(): the base
 * is the align4 end of the per-primitive staging area plus the regions of the
 * per-view outputs ordered before it, so the 4-byte-per-primitive staging
 * cannot alias the layer/viewport/cull arrays.
 */
static void
t8_shading_rate_store(nir_builder *b,
                      const struct tu_mesh_shader_layout *layout,
                      nir_intrinsic_instr *intr)
{
   nir_def *value = intr->src[0].ssa;
   nir_def *index = intr->src[1].ssa;

   nir_def *staging =
      nir_iadd_imm(b, nir_imul_imm(b, index, 4),
                   tu_mesh_aqe_shading_rate_staging_base(layout));

   nir_store_shared(b, value, staging,
                    .base = 0,
                    .access = ACCESS_VOLATILE,
                    .write_mask = nir_intrinsic_write_mask(intr),
                    .align_mul = 4, .align_offset = 0);

   t8_tag_rmw(b, layout, index, value, 4, 0xf);
}

/*
 * tu_nir_prepare_mesh, 0x9ab30c: one call to nir_lower_compute_system_values
 * with the 16-byte options struct at .rodata 0xae260 (`40 00 00 00`, zeroes):
 * lower_workgroup_id_to_index only.
 */
bool
tu_nir_prepare_mesh(nir_shader *nir)
{
   const nir_lower_compute_system_values_options opts = {
      .lower_workgroup_id_to_index = true,
   };

   return nir_lower_compute_system_values(nir, &opts);
}

/*
 * t8_primitive_indices_store: the pack, the RMW and the two stores.
 *
 *   lanes = 4 / 3 / 4 by layout[0x44]   (0x9af95c vec3, 0x9af950/0x9af9d4 vec4)
 *   channels = 3 / 2 / 1                (0x9af5dc, 0x9af638, 0x9af678 u2u16)
 *
 * There is no 8-bit pack: every channel becomes its own 16-bit lane, and the
 * last lane is the *preserved* word read at record_base + C:
 *
 *   fmt 3: vec4(c0, c1, c2, old)   stride 8, C 6
 *   fmt 2: vec3(c0, c1, old)       stride 6, C 4
 *   fmt 0/1: vec4(c0, c0, c0, old)
 *
 * The store is at the record base and the read one C further on (0x9afa48 /
 * 0x9af8d4), which is self-consistent for the two live rows: the stored vec4
 * covers lanes 0..2 and the word at C, i.e. exactly the record.
 *
 * Staging: the same packed value to shared memory at index * layout[0x8] +
 * layout[0x4], access 2 (0x9afa4c `mov w8,#2`), no wgid term.
 *
 * The `old | (load_const_ir3(0) << 8)` insertion (0x9af8e4-0x9af948) is
 * reproduced under its real guard: `0x9af8e0 ldr w8,[shader,#0xd8]` /
 * `0x9af8e4 cbz` reads info.view_mask (proved at 0x9ad4a8 / 0x9adb74 in the
 * seventh pass, and by the struct-offset probe in P6 E3.2), so the arm is a
 * multiview path: when the shader carries a view mask, constant slot 0 --
 * c0, the same word aqe_global_workgroup_index reads as the per-workgroup
 * bias (0x9b02dc) -- is shifted into the spare lane at bits 15:8. The vendor
 * loads slot 0, shifts left by 8 (0x9af910), truncates to u16, and ORs it into
 * the preserved word (0x9af948). It is a constant-register value, not src[0].
 */
static void
t8_primitive_indices_store(nir_builder *b,
                           const struct tu_mesh_shader_layout *layout,
                           nir_intrinsic_instr *intr)
{
   nir_def *value = intr->src[0].ssa;
   nir_def *index = intr->src[1].ssa;

   const uint32_t lanes = tu_mesh_aqe_primitive_indices_lanes(layout);
   const uint32_t channels = tu_mesh_aqe_primitive_indices_channels(layout);
   const uint32_t write_mask = (1u << lanes) - 1;

   /* 0x9af5c8-0x9af678: the first `channels` channels, each widened to u16.
    * The lanes past them repeat channel 0 (fmt 0/1) -- the vendor never reads
    * channels 1/2 there (0x9af61c b.lo / 0x9af660 b.ne). */
   nir_def *lane[3];
   for (uint32_t i = 0; i < channels; i++)
      lane[i] = nir_u2u16(b, nir_channel(b, value, i));
   for (uint32_t i = channels; i < 3; i++)
      lane[i] = lane[0];

   nir_def *base = tu_mesh_aqe_pointer(b, TU_MESH_AQE_CONST_SLOT_T8);
   nir_def *offset = t8_record_base_offset(b, layout, index);

   /* 0x9af8a4: the preserved 16-bit word, one C past the record base. */
   nir_def *old = nir_load_global_offset(
      b, 1, 16, base,
      nir_iadd_imm(b, offset, tu_mesh_layout_record_c(layout)),
      .align_mul = 2);

   /* 0x9af8e0-0x9af948: multiview only (info.view_mask != 0). Slot 0 of the
    * constant file is OR'd into the preserved lane at bits 15:8. */
   if (b->shader->info.view_mask != 0) {
      nir_def *bias = nir_load_const_ir3(b, 1, 32, nir_imm_int(b, 0),
                                         .base = 0);

      old = nir_ior(b, old, nir_u2u16(b, nir_ishl_imm(b, bias, 8)));
   }

   nir_def *packed = lanes == 3 ? nir_vec3(b, lane[0], lane[1], old)
                                : nir_vec4(b, lane[0], lane[1], lane[2], old);

   /* 0x9afa48: 48 or 64 bits at the record base, align_mul 2, write_mask
    * (1 << num_components) - 1 (0x9b0db4). The access qualifier is layout-
    * derived: 4 when LAYER/VIEWPORT/CULL were seen or flag 0x51 is set
    * (0x9afa14-0x9afa8c), else 0. */
   nir_store_global_offset(
      b, packed, base, offset,
      .write_mask = write_mask,
      .access = (enum gl_access_qualifier)
         tu_mesh_aqe_primitive_indices_store_access(layout),
      .align_mul = 2, .align_offset = 0, .offset_shift = 0);

   /* 0x9afa6c: the same packed value to shared memory, access 2. */
   nir_def *staging =
      nir_iadd_imm(b, nir_imul_imm(b, index, layout->record_stride),
                   tu_mesh_aqe_primitive_indices_staging_base(layout));

   nir_store_shared(b, packed, staging,
                    .base = 0,
                    .access = ACCESS_RESTRICT,
                    .write_mask = write_mask,
                    .align_mul = 2, .align_offset = 0);
}

/*
 * T10, 0x9afac8-0x9afbd4: one u32 per workgroup.
 *
 *   mesh_aqe_pointer(10)                                 0x9afac8
 *   mesh_aqe_workgroup_offset(4)   -> wgid.x * 4          0x9afad8
 *   nir_imul_imm(load_const_ir3(1), 4)                    0x9afb88
 *   iadd                          -> 4*wgid.x + 4*c1      0x9afb9c
 *   store_global_offset(count)                            0x9afbb4
 *
 * The 4*c1 term is aqe_global_workgroup_index's `c1 * c0 + x` (0x9b0230) with
 * only its c1 multiplier surviving here, i.e. a per-workgroup bias from the
 * constant file. It is reproduced as decoded rather than assumed to be zero.
 */
static void
t10_write_count(nir_builder *b, nir_def *count)
{
   nir_def *base = tu_mesh_aqe_pointer(b, TU_MESH_AQE_CONST_SLOT_T10);
   nir_def *c1 = nir_load_const_ir3(b, 1, 32, nir_imm_int(b, 0), .base = 1);
   nir_def *offset = nir_iadd(b, tu_mesh_aqe_workgroup_offset(b, 4),
                              nir_imul_imm(b, c1, 4));

   nir_store_global_offset(b, count, base, offset,
                           .write_mask = 0x1,
                           .access = ACCESS_VOLATILE,
                           .align_mul = 4, .align_offset = 0,
                           .offset_shift = 0);
}

/*
 * T12 operands, 0x9ae8d8-0x9ae9b0:
 *
 *   mesh_aqe_workgroup_offset(0x20)                 0x9ae8d8
 *   divide by 32 then imul_imm(.., 4)               0x9ae8ec / 0x9ae8fc
 *   iadd    -> wgid.x * 32 + (x / 32) * 4           0x9ae910
 *   mesh_aqe_pointer(12)                            0x9ae920
 *   u2u64, iadd                                     0x9ae940 / 0x9ae958
 *   nir_imm_int(1) << (x & 0x1f), inot               0x9ae968-0x9ae9a0
 *
 * The divide is by 32: the helper at 0x9b1a3c masks ~(-1 << bits) with 0x20 and
 * passes clz(rbit(mask)) = 5 to nir_build_alu2(udiv), i.e. a shift, and the
 * imul_imm(4) turns the bit index into the dword index (third-pass decoder
 * trap 2; §5's "udiv by 4" was the misreading).
 */
void
tu_mesh_aqe_t12_bitmap_operands(nir_builder *b, nir_def *index,
                                nir_def **addr, nir_def **value)
{
   nir_def *base = tu_mesh_aqe_pointer(b, TU_MESH_AQE_CONST_SLOT_T12);
   nir_def *dword = nir_imul_imm(b, nir_udiv_imm(b, index, 32), 4);
   nir_def *offset = nir_iadd(b, tu_mesh_aqe_workgroup_offset(b, 0x20), dword);
   nir_def *bit = nir_iand_imm(b, index, 0x1f);

   *addr = nir_iadd(b, base, nir_u2u64(b, offset));
   *value = nir_inot(b, nir_ishl(b, nir_imm_int(b, 1), bit));
}

/*
 * The T12 atomic, 0x9ae9b0: `atomicAnd(addr, ~(1 << (x & 31)))`, one element
 * per primitive.
 *
 * The two const indices are decoded in P6 C2 (inside _nir_build_global_atomic,
 * 0x9b1b34-0x9b1bb0):
 *
 *   intrinsic op              = 179 nir_intrinsic_global_atomic  (0x9b1b34)
 *   const_index[ACCESS]       = 0                                (0x9b1ba0)
 *   const_index[ATOMIC_OP]    = 6                                (0x9b1ba4/0x9b1bb0)
 *
 * 6 is nir_atomic_op_iand in this tree: src/compiler/nir/nir.h:1344-1362
 * enumerates iadd=0, isub=1, imin=2, umin=3, imax=4, umax=5, iand=6. (The
 * decode's enum order differs but its "6 = AND" conclusion is the same, and
 * the ~(1 << bit) operand only makes sense as a bit clear.) The ACCESS
 * qualifier is 0; this tree's gl_access_qualifier has no ACCESS_NONE
 * enumerator, so 0 is spelled as a cast.
 */
static void
t12_clear_bit(nir_builder *b, nir_def *index)
{
   nir_def *addr, *value;

   tu_mesh_aqe_t12_bitmap_operands(b, index, &addr, &value);

   nir_global_atomic(b, 32, addr, value,
                     .access = (enum gl_access_qualifier) 0,
                     .atomic_op = nir_atomic_op_iand);
}

/*
 * The ordinary per-output store, 0x9af6a4 -> mesh_output_address (0x9af6bc).
 *
 * mesh_output_address() takes two index terms -- `a * layout[w12]` (0x9b1c50)
 * and `b * 16` (0x9b1c64) -- and the intrinsic supplies exactly two, src[1] the
 * vertex/primitive number and src[2] the byte offset inside the record. The
 * record number is `a`; `b` is the 16-byte slot the byte offset selects, which
 * is the only assignment in which the *16 term is a byte quantity derived from
 * the intrinsic's own operands.
 *
 * INFERRED: the registers the vendor passes as mesh_output_address' 4th and
 * 5th arguments at 0x9af6bc are not in the decoded range, and neither is the
 * const_index patch of the store itself. The base is c8 because every output
 * address this lowering computes is an offset into that same region.
 */
static void
t8_output_store(nir_builder *b, const struct tu_mesh_shader_layout *layout,
                nir_intrinsic_instr *intr, bool is_task)
{
   const unsigned location = nir_intrinsic_io_semantics(intr).location;
   const unsigned component = nir_intrinsic_component(intr);
   nir_def *value = intr->src[0].ssa;
   nir_def *index = intr->src[1].ssa;
   nir_def *slot = nir_ushr_imm(b, intr->src[2].ssa, 4);
   nir_def *offset = tu_mesh_output_address(b, layout, location, component,
                                            index, slot, is_task);
   nir_def *base = tu_mesh_aqe_pointer(b, TU_MESH_AQE_CONST_SLOT_T8);

   nir_store_global_offset(b, value, base, offset,
                           .write_mask = nir_intrinsic_write_mask(intr),
                           .access = (enum gl_access_qualifier) 0,
                           .align_mul = 4, .align_offset = 0,
                           .offset_shift = 0);
}

/*
 * lower_mesh_intrinsic's dispatch, 0x9ae5b0..0x9aff4c.
 *
 * Level 1 is the intrinsic op, level 2 io_semantics.location; both are quoted
 * in the header and in P6 C1/D2. The vendor op numbers are 827/883/885, this
 * tree enumerates the same three intrinsics at 849/907/909 (the generated
 * nir_intrinsics.h under build-v27-android), so the switch keys on the enum
 * names -- that is the whole point of the fourth pass: the selector is a real
 * NIR intrinsic plus a real gl_varying_slot, not a fork-private code.
 */
static bool
lower_mesh_intrinsic(nir_builder *b,
                     const struct tu_mesh_shader_layout *layout,
                     nir_intrinsic_instr *intr)
{
   switch (intr->intrinsic) {
   case nir_intrinsic_set_vertex_and_primitive_count:
      /* 0x9aead0 -> 0x9afab0: the T10 arm. src[1] is the primitive count
       * (nir_intrinsics.py: "the final total vertex, primitive and decomposed
       * primitive counts"), which is what the vendor stores at 0x9afbb4.
       *
       * The vendor also re-runs emit_mesh_aqe_metadata_init(b, layout,
       * src[1]) here, inside the `ieq`-guarded block at 0x9afaa0-0x9afabc.
       * That guard compares a product of the shader's local sizes (0x9aeb28)
       * with something the decode does not name, so the per-emit preclear is
       * not reproduced; only the prologue's (dead, bound 0) clear is.
       */
      t10_write_count(b, intr->src[1].ssa);
      return true;

   case nir_intrinsic_store_per_primitive_output: /* 0x373, task table */
   case nir_intrinsic_store_per_vertex_output:    /* 0x375, mesh table */
      break;

   case nir_intrinsic_store_per_view_output: /* 0x376 */
      /* No arm in the vendor's dispatch (D4 row 9, open question 3): a
       * per-view mesh output stays an intrinsic. */
      return false;

   case nir_intrinsic_store_output: /* 0x371 */
      /* Non-arrayed: nir_lower_io never made it a per-vertex or per-primitive
       * store, and the vendor's dispatch has no arm for it either (D4 row 10),
       * so it escapes the AQE metadata silently. Left alone deliberately. */
      return false;

   default:
      /* Includes load_per_primitive_output (500) and load_per_vertex_output
       * (502): the vendor routes them through the same sub-selector block
       * (0x9ae6d8) but they define a value rather than storing one, so
       * lowering them means rewriting a def. Not done here. */
      return false;
   }

   const bool is_task =
      intr->intrinsic == nir_intrinsic_store_per_primitive_output;
   const unsigned location = nir_intrinsic_io_semantics(intr).location;
   nir_def *value = intr->src[0].ssa;
   nir_def *index = intr->src[1].ssa;

   switch (location) {
   case VARYING_SLOT_LAYER:    /* 0x16 */
   case VARYING_SLOT_VIEWPORT: /* 0x17 */
      /* One test covers the pair (0x9ae750 `and w9,w8,#0x7e; cmp #0x16`), and
       * inside the block the two are separated only by the shift: 0x9af4d8
       * `cmp w28,#0x16` / 0x9af4e0 `b.ne` skips the `ishl 8` for the 0x17 edge
       * (E1).
       *
       *   0x16 LAYER    -> bits 15:8   (value << 8)
       *   0x17 VIEWPORT -> bits 15:0   (value as-is)
       *
       * Neither OR masks the loaded word, and there is no nibble here at all --
       * the "7:4 + iand ~0xf0" shape belongs to the 0x18 arm only (0x9aed70).
       *
       * KNOWN OVERLAP, left as-is deliberately: a VIEWPORT OR'd at bits 15:0
       * covers the 7:4 shading-rate field of the same word, so a primitive with
       * gl_ViewportIndex >= 16 written together with a shading rate corrupts the
       * rate nibble, in either order (E1, open question 1). That is what the
       * vendor emits; do not "fix" it here.
       */
      t8_tag_rmw(b, layout, index, value,
                 location == VARYING_SLOT_LAYER ? 8 : 0, 0);
      return true;

   case VARYING_SLOT_PRIMITIVE_SHADING_RATE: /* 0x18 */
      if (!is_task)
         break; /* the vendor gates this arm to 883/load (0x9aebe0/0x9aebe8) */

      t8_shading_rate_store(b, layout, intr);
      return true;

   case VARYING_SLOT_PRIMITIVE_INDICES: /* 0x1b */
      /* Both store ops reach it (0x9af578: 883 -> table 0x1d8, 0x9af594: 885 ->
       * 0x158). Note that the table choice only survives as the *shared-memory*
       * base of a per-location u16 table; the body never reads it (E3), so the
       * store itself is identical for the two ops. */
      t8_primitive_indices_store(b, layout, intr);
      return true;

   case VARYING_SLOT_CULL_PRIMITIVE: /* 0x1c */
      /* 0x9ae864 `cmp w27,#0x373` / 0x9ae86c `b.ne 0x9af33c`: 883 only.
       * The value is not a stored payload -- it is a per-workgroup keep bit
       * that the shader clears. */
      if (!is_task)
         return false;
      t12_clear_bit(b, index);
      return true;

   default:
      break;
   }

   /* 0x15 PRIMITIVE_ID, Position/PointSize, clip/cull distances and VAR0+ all
    * land here, as does 0x18 on the per-vertex op. */
   t8_output_store(b, layout, intr, is_task);
   return true;
}

bool
tu_mesh_lower_intrinsic(nir_builder *b,
                        const struct tu_mesh_shader_layout *layout,
                        nir_intrinsic_instr *intr)
{
   b->cursor = nir_before_instr(&intr->instr);

   if (!lower_mesh_intrinsic(b, layout, intr))
      return false;

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
lower_mesh_intrinsic_cb(nir_builder *b, nir_intrinsic_instr *intr, void *data)
{
   return tu_mesh_lower_intrinsic(
      b, static_cast<const struct tu_mesh_shader_layout *>(data), intr);
}

/*
 * tu_nir_lower_mesh, 0x9aca2c..0x9ae5b0.
 *
 * The prologue of the vendor function fills the layout from the compiled
 * shader (0x9ad480-0x9ad6e0); that half is not ported, so @p layout comes in
 * already populated by tu_mesh_layout_init()/tu_mesh_layout_set_topology() and
 * the fields the vendor would compute are the caller's responsibility.
 *
 * The pre-clear call is the mesh prologue's (0x9ae1f0: layout[0x40] as a u32
 * constant, then emit_mesh_aqe_metadata_init at 0x9ae41c). It is skipped when
 * preclear_count or record_stride is zero, which is the only safe thing to do
 * with a layout that names no records: a non-zero bound with a zero stride
 * would write the same u16 limit times per workgroup.
 *
 * The live half is the intrinsic rewrite, wired the way the vendor wires it:
 * 0x9adbe0 `adr x1,0x9ae5b0` (lower_mesh_intrinsic) / 0x9adbe4 `mov w2,#0x83`
 * (nir_metadata_control_flow) / 0x9adc74 `bl nir_shader_intrinsics_pass`.
 */
bool
tu_nir_lower_mesh(nir_shader *nir, struct tu_mesh_shader_layout *layout)
{
   if (nir->info.stage != MESA_SHADER_MESH &&
       nir->info.stage != MESA_SHADER_TASK)
      return false;

   bool progress = false;

   if (layout->preclear_count != 0 && layout->record_stride != 0 &&
       layout->max_prims != 0 && nir->info.stage == MESA_SHADER_MESH) {
      nir_function_impl *impl = nir_shader_get_entrypoint(nir);
      nir_builder b = nir_builder_at(nir_before_cf_list(&impl->body));

      tu_emit_mesh_aqe_metadata_init(&b, layout,
                                     nir_imm_int(&b, layout->preclear_count));
      progress = true;
   }

   progress |= nir_shader_intrinsics_pass(nir, lower_mesh_intrinsic_cb,
                                          nir_metadata_control_flow, layout);

   /* 0x9adc60-0x9adc70: shader[0x16c] = max(shared_size, layout[0x30]) --
    * the staging regions live in shared memory, so the layout's byte bound
    * grows the workgroup's shared size. Decoded CERTAIN (ldr [x25,#0x16c],
    * cmp, str) and needed before ir3 finalizes the shader. */
   if (nir->info.stage == MESA_SHADER_MESH &&
       layout->staging_limit > nir->info.shared_size)
      nir->info.shared_size = layout->staging_limit;

   return progress;
}
