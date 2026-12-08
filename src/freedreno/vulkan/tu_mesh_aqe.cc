/*
 * Copyright © 2026 Mesa contributors
 * SPDX-License-Identifier: MIT
 */

#include "tu_mesh_aqe.h"

#include <assert.h>
#include <stddef.h>
#include <string.h>

#include "nir/nir.h"
#include "freedreno_pm4.h"
#include "tu_cmd_buffer.h"
#include "tu_cs.h"
#include "tu_device.h"
#include "tu_knl.h"

/*
 * Offsets inside tu_mesh_shader_layout, asserted against the decode table in
 * P6-MESH-DECODE.md section 2 (which quotes the instruction behind each one).
 * The struct is packed, so these are also the vendor .so's offsets.
 */
static_assert(sizeof(struct tu_mesh_shader_layout) == TU_MESH_LAYOUT_SIZE,
              "sizeof(tu_mesh_shader_layout) == 0x258 (memset at 0x9ad480)");
static_assert(offsetof(struct tu_mesh_shader_layout, region_end) == 0x00, "");
static_assert(offsetof(struct tu_mesh_shader_layout, region_end_dup) == 0x04, "");
static_assert(offsetof(struct tu_mesh_shader_layout, record_stride) == 0x08, "");
static_assert(offsetof(struct tu_mesh_shader_layout, output_base) == 0x0c, "");
static_assert(offsetof(struct tu_mesh_shader_layout, per_vertex_stride) == 0x10, "");
static_assert(offsetof(struct tu_mesh_shader_layout, primitive_region_base) == 0x14,
              "");
static_assert(offsetof(struct tu_mesh_shader_layout, per_primitive_stride) == 0x18, "");
static_assert(offsetof(struct tu_mesh_shader_layout, layer_staging_base) == 0x1c,
              "");
static_assert(offsetof(struct tu_mesh_shader_layout, viewport_staging_base) == 0x20,
              "");
static_assert(offsetof(struct tu_mesh_shader_layout, cull_staging_base) == 0x24,
              "");
static_assert(offsetof(struct tu_mesh_shader_layout,
                      shading_rate_staging_base) == 0x28, "");
static_assert(offsetof(struct tu_mesh_shader_layout, staging_end) == 0x2c, "");
static_assert(offsetof(struct tu_mesh_shader_layout, staging_limit) == 0x30, "");
static_assert(offsetof(struct tu_mesh_shader_layout, max_vertices) == 0x34, "");
static_assert(offsetof(struct tu_mesh_shader_layout, max_prims) == 0x38, "");
static_assert(offsetof(struct tu_mesh_shader_layout, count_b) == 0x3c, "");
static_assert(offsetof(struct tu_mesh_shader_layout, preclear_count) == 0x40, "");
static_assert(offsetof(struct tu_mesh_shader_layout, fmt_class) == 0x44, "");
static_assert(offsetof(struct tu_mesh_shader_layout, unknown_45) == 0x45, "");
static_assert(offsetof(struct tu_mesh_shader_layout, flag_46) == 0x46, "");
static_assert(offsetof(struct tu_mesh_shader_layout, flag_47) == 0x47, "");
static_assert(offsetof(struct tu_mesh_shader_layout, flag_48) == 0x48, "");
static_assert(offsetof(struct tu_mesh_shader_layout, sentinel_49) == 0x49, "");
static_assert(offsetof(struct tu_mesh_shader_layout, mask_4b) == 0x4b, "");
static_assert(offsetof(struct tu_mesh_shader_layout, mask_4c) == 0x4c, "");
static_assert(offsetof(struct tu_mesh_shader_layout, flag_4d) == 0x4d, "");
static_assert(offsetof(struct tu_mesh_shader_layout, flag_54) == 0x54, "");
static_assert(offsetof(struct tu_mesh_shader_layout, flag_55) == 0x55, "");
static_assert(offsetof(struct tu_mesh_shader_layout, flag_56) == 0x56, "");
static_assert(offsetof(struct tu_mesh_shader_layout, invalid_entry) == 0x57, "");
static_assert(offsetof(struct tu_mesh_shader_layout, output_offset) == 0x158, "");
static_assert(offsetof(struct tu_mesh_shader_layout, task_output_offset) == 0x1d8, "");

/*
 * The two CERTAIN lookup tables behind layout[0x08] and layout[0x44].
 *
 *   record stride: static const at 0xc0ea4 = {8, 6, 0, 0, 8}, indexed by
 *                  shader+0x1b8 at 0x9ad628-0x9ad62c.
 *   fmt_class:     the 5-byte constant 0x0300000201 (0x9ad5f4/0x9ad604),
 *                  shifted right by 8*v at 0x9ad630-0x9ad638.
 *
 * B1 reconciles the two: the record is [N x u16 vertex slots][u16 metadata
 * word], C = 2*N is the metadata word offset and the stride is 2*(N+1), and
 * C == stride - 2 on both live rows. The constant's bytes are
 * {01, 02, 00, 00, 03} for v = 0..4; B1's summary table prints 3 for v == 3,
 * but the byte is 0 (0x0300000201 >> 24 & 0xff == 0). v == 3 is never written
 * by any SPIR-V handler, so the difference is unreachable; the table below
 * follows the constant.
 */
static const uint32_t topology_record_stride[5] = { 8, 6, 0, 0, 8 };
static const uint8_t topology_fmt_class[5] = { 1, 2, 0, 0, 3 };

void
tu_mesh_layout_init(struct tu_mesh_shader_layout *layout)
{
   /* 0x9ad480: memset(layout, 0, 0x258). */
   memset(layout, 0, sizeof(*layout));

   /* 0x9ad494: sturh w8(0xffff), [x28,#0x49]. */
   layout->sentinel_49 = 0xffff;

   /* 0x9ad548-0x9ad59c: str q2 with q2 = -1 -> 0xff fill. */
   memset(layout->invalid_entry, 0xff, sizeof(layout->invalid_entry));

   /* 0x9ad574-0x9ad59c and 0x9ad6e0: both u16[64] tables pre-filled 0xffff. */
   for (unsigned i = 0; i < 64; i++) {
      layout->output_offset[i] = 0xffff;
      layout->task_output_offset[i] = 0xffff;
   }
}

void
tu_mesh_layout_set_topology(struct tu_mesh_shader_layout *layout,
                            int topology)
{
   /* Anything outside the table is left zero rather than clamped: the vendor
    * indexes a 5-entry table with a signed byte (ldrsb at 0x9ad628), and v == 2
    * and v == 3 are never written by any SPIR-V handler (B1). */
   if (topology < 0 || topology > 4)
      return;

   layout->record_stride = topology_record_stride[topology];
   layout->fmt_class = topology_fmt_class[topology];
}

void
tu_mesh_output_usage_from_nir(struct tu_mesh_output_usage *usage,
                              const struct nir_shader *nir)
{
   memset(usage, 0, sizeof(*usage));

   /* The vendor walks the NIR for the 883/885 store and 500/502 load
    * intrinsics (0x9acf24-0x9acf74) because its scan runs after
    * nir_lower_io(). Here the same information is read off the output
    * variables, which exist before that lowering: 883/885 differ only in the
    * variable's per_primitive bit (D1/D2: emit_store tests it at 0xb97d38).
    */
   /* The variable walk below only sees anything if this runs before
    * nir_lower_io(); in this tree it runs after, so the output variables have
    * already been replaced by the 883/885 store intrinsics and the walk finds
    * none -- measured on the Odin 3 as "no out variables at all" while
    * outputs_written was 0x108000001. The two masks nir_lower_io leaves in
    * nir->info carry the same information, so seed the usage from them first
    * and let the walk refine the component counts when it does see a variable.
    */
   {
      const uint64_t per_vertex =
         nir->info.outputs_written & ~nir->info.per_primitive_outputs;

      for (unsigned loc = 0; loc < TU_MESH_OUTPUT_LOCATIONS; loc++) {
         if (loc == VARYING_SLOT_PRIMITIVE_INDICES)
            continue;

         const uint64_t bit = UINT64_C(1) << loc;
         /* PointSize is the one 4-byte builtin; everything else this can see
          * through the mask is a full 16-byte slot. */
         const uint8_t comps = loc == VARYING_SLOT_PSIZ ? 1 : 4;

         if (per_vertex & bit) {
            usage->per_vertex_used[loc] = 1;
            usage->per_vertex_comps[loc] = comps;
         }
         if (nir->info.per_primitive_outputs & bit) {
            usage->per_primitive_used[loc] = 1;
            usage->per_primitive_comps[loc] = comps;
         }
      }
   }

   nir_foreach_variable_in_shader(var, nir) {
      if (!(var->data.mode & nir_var_shader_out))
         continue;

      const int location = var->data.location;
      if (location < 0 || location >= TU_MESH_OUTPUT_LOCATIONS)
         continue;

      /* 0x9acf8c `and w8,w22,#0x7f; cmp w8,#0x1b; b.eq`: PRIMITIVE_INDICES is
       * skipped by the vendor's scan, so it never enters the flag arrays and
       * never gets a table entry (its store is the 0x9af5a0 arm). */
      if (location == VARYING_SLOT_PRIMITIVE_INDICES)
         continue;

      /* Mesh outputs are arrayed (the array index is the vertex/primitive
       * number, D6), so the varying's own type is the array element. */
      const struct glsl_type *type = var->type;
      while (glsl_type_is_array(type))
         type = glsl_get_array_element(type);

      if (!glsl_type_is_scalar(type) && !glsl_type_is_vector(type) &&
          !glsl_type_is_matrix(type))
         continue;

      /* 0x9ad0b8-0x9ad0d0: the component count is
       * 32 - clz(write_mask << component), i.e. the highest component the
       * store touches plus one. A variable-level description can only give the
       * slot width: 4 for vec4 and for every matrix column, 1 for a float. */
      const unsigned cl_size = glsl_get_cl_size(type);
      const unsigned slots = DIV_ROUND_UP(cl_size, 16);
      unsigned comps = MIN2(cl_size, 16u) / 4;

      if (comps > 4)
         comps = 4;

      uint8_t *used = var->data.per_primitive ? usage->per_primitive_used
                                              : usage->per_vertex_used;
      uint8_t *comps_by_loc = var->data.per_primitive
                                 ? usage->per_primitive_comps
                                 : usage->per_vertex_comps;

      for (unsigned i = 0; i < slots; i++) {
         const unsigned loc = location + i;

         if (loc >= TU_MESH_OUTPUT_LOCATIONS)
            break;

         used[loc] = 1;
         /* 0x9ad068 memset(used + loc, 1, num_slots) and 0x9ad0f8
          * memset(comps + loc + 1, 4, num_slots - 1): a continuation slot is
          * marked 4, which is what makes it count as a full 16-byte slot. */
         comps_by_loc[loc] = MAX2(comps_by_loc[loc], i == 0 ? comps : 4u);
      }
   }
}

/*
 * The two output-offset tables, tu_nir_lower_mesh 0x9ad658-0x9adbcc.
 *
 * Both are running byte offsets into an output record; the value is only ever
 * consumed as `layout[0x0c] + table[location & 0x7f] + 4 * component` plus
 * `16 * (src[2] >> 4)` (mesh_output_address, 0x9b1c44-0x9b1c78), so a table
 * entry is the byte offset of one 16-byte block of that record.
 *
 * ---- task table, layout[0x1d8] (0x9ad658-0x9ad6fc), per-primitive ----------
 *
 * 0x9ad658 mov w2,#0x10c / 0x9adac8 cmp x2,#0x12c: index i = x2 - 0xec, i.e.
 *         the 32 user varying locations 0x20..0x3f.
 * 0x9ad670 ldrb [x29-0x90 + i] == 1   ; per-primitive used flag
 * 0x9ad680 ldrb [sp+0x310 + i] == 4   ; per-primitive components
 * 0x9ad68c strh w11,[x28,x2,lsl #1]   ; task[i] = w11  (x28 = layout)
 * 0x9ad694 add w11,w11,#0x10          ; += 16
 *
 * So user varyings whose slot is a full vec4 are placed first, in location
 * order, one 16-byte block each.
 *
 * 0x9ad6a0/0x9ad6b8: second pass over i = 0..0x3f.
 * 0x9ad6d0 ldrsh w7,[x6,#0x1d8] ; 0x9ad6d4 cmn w7,#1 ; 0x9ad6d8 b.ne
 *         -> only while the entry is still 0xffff, so the vec4 varyings placed
 *            by the first pass keep their offsets.
 * 0x9ad6e0 strh w11,[x6,#0x1d8]       ; task[i] = w11
 * 0x9ad6ec lsl w19,w7,#2              ; 4 * components
 * 0x9ad6f0 cmp w7,#0 ; csel w6,w5(16),w19,eq
 * 0x9ad6f8 add w11,w6,w11             ; += (comps ? 4*comps : 16)
 *
 * The rest of the locations are therefore packed by component count in
 * ascending location order, with 0 (flag set, no component count recorded)
 * still getting a whole 16-byte block.
 *
 * ---- mesh table, layout[0x158] (0x9ada4c-0x9adbcc), per-vertex -------------
 *
 * 0x9ada4c ubfiz w17,w2,#4,#8   ; w17 = 16 * <packed-varying slot count>
 * 0x9ada7c ldrb w5,[x29-0x50 + 0x20 + i] == 1   ; per-vertex used flag
 * 0x9ada88 ldrb w5,[x29-0xd0 + 0x20 + i]        ; per-vertex components
 * 0x9ada8c orr w5,w5,#0x4 ; cmp w5,#4 ; b.ne    ; only comps 0 or 4
 * 0x9ada98 strh w17,[x1,x0,lsl #1]   ; x1 = layout+0x198 -> mesh[0x20+i]
 * 0x9adaa0 add w17,w17,#0x10
 *
 * then 0x9adabc-0x9adb10 over i = 1..0x1f skipping 0x0c:
 * 0x9adad4 ldrb [x29-0x50 + i] == 1            ; per-vertex used flag
 * 0x9adb08 strh w17,[x28,x0,lsl #1]            ; mesh[i] = w17
 * 0x9adb0c add w17,w17,#0x10                   ; every builtin is 16 bytes
 *
 * then Position and PointSize, the two locations the loop skipped:
 * 0x9adb44 ldrb [x29-0x50] ; 0x9adb58 strh w17,[x28,#0x158] ; +0x10
 * 0x9adb68 ldrb [x29-0x44] ; 0x9adba4 strh w17,[x28,#0x170] ; +0x04
 * (0x170 - 0x158 = 0x18 = 2 * 0x0c, i.e. entry 0x0c = VARYING_SLOT_PSIZ.)
 *
 * So the mesh table is the mirror image in placement — user varyings first,
 * then the builtins in ascending location order, then Position, then
 * PointSize — but every entry is a 16-byte block except PointSize's 4 bytes.
 *
 * ---- not reproduced --------------------------------------------------------
 *
 * 1. The two arms guarded by 0x9ad700 `cbz w22,0x9ad7b4` and 0x9adb18
 *    `tbz w26,#0`. w22 is tu_nir_lower_mesh's 4th argument (0x9aca50
 *    `mov w22,w3`), a bitmask of user-varying locations that the caller
 *    (0xa0c1c8-0xa0c204) accumulates from per-varying *load* intrinsics; w26 is
 *    its 3rd argument (0x9aca54), a bool. Both are cross-stage linkage inputs
 *    that turn on the dedup pass (0x9ad7b4-0x9ada4c) and a slot reservation.
 *    This tree's tu_nir_lower_mesh() has neither argument, so the cbz/tbz arms
 *    are the ones taken, which is what is implemented here. The dedup pass
 *    itself only writes layout's byte tables (layout[0x20+i], layout[0x60+i])
 *    and its own stack arrays, never a u16 offset table.
 * 2. The 16 * <packed slot count> base of the mesh table (0x9ada4c), because
 *    that count comes from the dedup pass above. With no cross-stage link it
 *    is zero. Its effect is only to leave room for sub-vec4 user varyings,
 *    which the same arm then does not give a mesh table entry at all
 *    (0x9ada8c only accepts comps 4).
 */
struct tu_mesh_table_size
tu_mesh_layout_fill_output_offsets(
   struct tu_mesh_shader_layout *layout,
   const struct tu_mesh_output_usage *usage)
{
   struct tu_mesh_table_size size;
   unsigned offset;

   /* ---- layout[0x158]: per-vertex namespace ---- */
   offset = 0;

   /* 0x9ada4c-0x9adaa8: user varyings, full 16-byte slots only. */
   for (unsigned loc = VARYING_SLOT_VAR0; loc < TU_MESH_OUTPUT_LOCATIONS; loc++) {
      if (!usage->per_vertex_used[loc] || usage->per_vertex_comps[loc] != 4)
         continue;

      layout->output_offset[loc] = offset;
      offset += 16;
   }

   /* 0x9adabc-0x9adb10: builtins 1..0x1f, skipping Position and PointSize. */
   for (unsigned loc = 1; loc < VARYING_SLOT_VAR0; loc++) {
      if (loc == VARYING_SLOT_POS || loc == VARYING_SLOT_PSIZ)
         continue;

      if (!usage->per_vertex_used[loc])
         continue;

      layout->output_offset[loc] = offset;
      offset += 16;
   }

   /* 0x9adb44-0x9adb5c: Position. */
   if (usage->per_vertex_used[VARYING_SLOT_POS]) {
      layout->output_offset[VARYING_SLOT_POS] = offset;
      offset += 16;
   }

   /* 0x9adb68-0x9adba8: PointSize, the one 4-byte entry. */
   if (usage->per_vertex_used[VARYING_SLOT_PSIZ]) {
      layout->output_offset[VARYING_SLOT_PSIZ] = offset;
      offset += 4;
   }

   /* 0x9adbf0's multiplicand: the mesh table's total, i.e. the per-vertex
    * record stride the region chain multiplies by max_vertices. The vendor
    * carries it in w17 from 0x9adab8 through 0x9adbfc. */
   size.per_vertex = offset;

   /* ---- layout[0x1d8]: per-primitive namespace ---- */
   offset = 0;

   /* 0x9ad658-0x9ad69c: user varyings with a full 16-byte slot first. */
   for (unsigned loc = VARYING_SLOT_VAR0; loc < TU_MESH_OUTPUT_LOCATIONS; loc++) {
      if (!usage->per_primitive_used[loc] ||
          usage->per_primitive_comps[loc] != 4)
         continue;

      layout->task_output_offset[loc] = offset;
      offset += 16;
   }

   /* 0x9ad6a0-0x9ad6fc: everything else, packed by component count. */
   for (unsigned loc = 0; loc < TU_MESH_OUTPUT_LOCATIONS; loc++) {
      if (!usage->per_primitive_used[loc])
         continue;

      if (layout->task_output_offset[loc] != 0xffff)
         continue;

      layout->task_output_offset[loc] = offset;
      offset += usage->per_primitive_comps[loc]
                   ? 4 * usage->per_primitive_comps[loc]
                   : 16;
   }

   /* w11 at 0x9adc1c: the task table's total, i.e. the per-primitive record
    * stride the chain multiplies by max_prims. (The vendor's 0x9adb30
    * align16(w11 + 15) is inside the 0x9adb18 `tbz w26,#0` block, which its
    * own code skips for a lowering without the cross-stage argument; see
    * tu_mesh_layout_fill_regions().) */
   size.per_primitive = offset;

   return size;
}

void
tu_mesh_layout_fill_regions(struct tu_mesh_shader_layout *layout,
                            uint32_t per_vertex_stride,
                            uint32_t per_primitive_stride,
                            uint64_t per_primitive_outputs,
                            uint32_t view_mask)
{
   const uint32_t max_vertices = layout->max_vertices;   /* w13 */
   const uint32_t max_prims = layout->max_prims;         /* w12 */

   /* 0x9adbd0 madd w13,w17,w13,w14 ; 0x9adbec and w10,w13,#0xffffffc0.
    *
    * w17 is the per-vertex record stride and w13 max_vertices, so the product
    * is the per-vertex staging region's payload; w14 is the pre-mask
    * output_base expression, which reaches here with `orr #0x3f` applied
    * (0x9adbcc) -- the low six bits of output_base are already zero, so
    * `output_base | 0x3f` is that same operand. The result is the region's
    * align64 end and the per-primitive region's base. */
   const uint32_t primitive_region_base =
      (per_vertex_stride * max_vertices + (layout->output_base | UINT32_C(0x3f))) &
      ~UINT32_C(0x3f);

   layout->per_vertex_stride = per_vertex_stride;          /* 0x9adbfc w17 */
   layout->primitive_region_base = primitive_region_base;  /* 0x9adbfc w10 */
   layout->per_primitive_stride = per_primitive_stride;    /* 0x9adc1c w11 */

   /* 0x9adbf0 madd w12,w11,w12,w10 ; 0x9adc08 add w8,w12,#3 ;
    * 0x9adc14 and w8,w8,#0xfffffffc ; 0x9adc1c stp w11,w8,[x28,#0x18].
    * A zero-stride namespace contributes zero, so a shader with no
    * per-primitive outputs puts the layer base at the per-vertex end. */
   uint32_t base =
      (per_primitive_stride * max_prims + primitive_region_base + 3) & ~UINT32_C(3);

   layout->layer_staging_base = base;                      /* 0x1c */

   /* 0x9adbd8 lsl w14,w12,#2 ; 0x9adbf4/0x9adc00/0x9adc0c csel wN,w14,wzr,ne.
    *
    * Each of these three tests bit 0 of a value the vendor builds from the mask
    * word at shader+0xc8 and the word at shader+0xd8:
    *
    *   0x9accc8 ubfx w8,w27,#22,#1 -> [sp,#652] -> 0x9ad488 ldrb w15
    *   0x9adb74 cmp w10,#0 ; cset w10,ne ; 0x9adb7c orr w10,w15,w10
    *   0x9adbd4 tst w10,#1  ; 0x9adbf4 csel w13,w14,wzr,ne   (LAYER)
    *   0x9acccc ubfx w9,w27,#23,#1 -> [sp,#648] -> 0x9ad490 ;
    *   0x9adbf8 cmp w9,#0   ; 0x9adc00 csel w9,w14,wzr,ne    (VIEWPORT)
    *   0x9acce8 ubfx w8,w27,#28,#1 -> [sp,#644] -> 0x9ad498 ;
    *   0x9adc04 cmp w8,#0   ; 0x9adc0c csel w10,w14,wzr,ne   (CULL_PRIMITIVE)
    *
    * with x27 = 0x9accc0 ldr x27,[x25,#200] and w10 = 0x9ad4a8
    * ldr w10,[x25,#216] (only ever compared against zero).
    *
    * Bits 22/23/28 of the word at shader+0xc8 are VARYING_SLOT_LAYER,
    * _VIEWPORT and _CULL_PRIMITIVE, i.e. a per-primitive output mask;
    * shader+0xd8 is our info.view_mask (tu_mesh_aqe.cc's offset probe: this
    * tree's nir_shader has info at 0x30 and view_mask at 0xd8, and both structs
    * put shared_size at 0x16c, so the two low offsets coincide). So each region
    * exists when its varying is written, and the LAYER one also when the view
    * mask is nonzero -- P6-MESH-DECODE.md open question 3, narrowed here.
    *
    * The caller passes the mask from the same scan that filled the 0x1d8 table
    * rather than nir->info.per_primitive_outputs, because tu_mesh_layout_fill()
    * runs before the nir_lower_io() that turns those stores into the
    * per-primitive intrinsics nir_gather_info() counts. See
    * tu_mesh_output_usage_from_nir() for why the two sets are the same.
    */
   const uint32_t elem = 4 * max_prims;
   uint64_t pv = per_primitive_outputs;

   if (view_mask != 0)
      pv |= UINT64_C(1) << VARYING_SLOT_LAYER;

   if (pv & (UINT64_C(1) << VARYING_SLOT_LAYER))
      base += elem;
   layout->viewport_staging_base = base & ~UINT32_C(3);     /* 0x20 */

   if (pv & (UINT64_C(1) << VARYING_SLOT_VIEWPORT))
      base += elem;
   layout->cull_staging_base = base & ~UINT32_C(3);         /* 0x24 */

   if (pv & (UINT64_C(1) << VARYING_SLOT_CULL_PRIMITIVE))
      base += elem;
   layout->shading_rate_staging_base = base & ~UINT32_C(3);  /* 0x28 */

   /* 0x9adc28 add w10,w14,#0x7 ; 0x9adc2c tst w1,w27,lsr#24 ; 0x9adc30
    * mov w11,#4 ; 0x9adc3c csel w10,w10,w11,ne -- bit 24 of the same mask
    * (VARYING_SLOT_PRIMITIVE_SHADING_RATE, the FACE alias) picks the 4-byte
    * region plus the 7-byte packing slack over a flat 4; 0x9adc44/0x9adc4c
    * then align it to 8. */
   base += (pv & (UINT64_C(1) << VARYING_SLOT_PRIMITIVE_SHADING_RATE))
              ? elem + 7
              : 4;
   layout->staging_end = base & ~UINT32_C(7);                /* 0x2c */

   /* 0x9adc50 add w10,w9,#0x47 ; 0x9adc58 and w8,w10,#0xffffffc0 ;
    * 0x9adc5c str w8,[x28,#48] -- the shared-memory high-water mark, which
    * 0x9adc60-0x9adc70 folds back into shader[0x16c]. */
   layout->staging_limit = (layout->staging_end + UINT32_C(0x47)) & ~UINT32_C(0x3f); /* 0x30 */
}

void
tu_mesh_layout_fill(struct tu_mesh_shader_layout *layout,
                    const struct nir_shader *nir)
{
   /* 0x9ad5e8 ldr w12,[x25,#0x16c]: x25 is the shader. Taken as shared_size,
    * the only size-valued field the region arithmetic can consume; the exact
    * vendor field is INFERRED (see tu_mesh_layout_fill's header comment). */
   const uint32_t shared = nir->info.shared_size;

   /* 0x9ad600 add w14,w12,#0x3f ; 0x9ad60c and w1,w14,#0xffffffc0 ;
    * 0x9ad614 str w1,[x28] ; 0x9ad63c stp w1,w3,[x28,#0x4].
    * Note there is no second +0x3f: the add and the mask are the whole align.
    */
   layout->region_end = (shared + 0x3f) & ~UINT32_C(0x3f);
   layout->region_end_dup = layout->region_end;

   /* 0x9ad628 ldrsb x2,[x25,#0x1b8] ; 0x9ad62c ldr w3,[x3,x2,lsl #2] with
    * x3 = 0xc0ea4 ; 0x9ad638 lsr x2,x4,x2 with x4 = 0x0300000201 ; stored at
    * 0x9ad63c (stride) and 0x9ad64c (fmt class). primitive_type holds the
    * same values the SPIR-V handlers write to shader+0x1b8.
    */
   tu_mesh_layout_set_topology(layout, nir->info.mesh.primitive_type);

   /* 0x9ad618 ldrh w13,[x25,#0x1b4] -> 0x9ad61c str w13,[x28,#0x34] ;
    * 0x9ad620 ldrh w12,[x25,#0x1b6] -> 0x9ad624 str w12,[x28,#0x38].
    */
   layout->max_vertices = nir->info.mesh.max_vertices_out;
   layout->max_prims = nir->info.mesh.max_primitives_out;

   /* 0x9ad610 orr w14,w14,#0x3e ; 0x9ad634 madd w14,w3,w12,w14 ;
    * 0x9ad650 and w2,w14,#0xffffffc0 ; 0x9ad654 str w2,[x28,#0xc].
    * w3 is the record stride, w12 max_prims.
    */
   layout->output_base =
      (((shared + 0x3f) | 0x3e) +
       layout->record_stride * layout->max_prims) & ~UINT32_C(0x3f);

   /* layout[0x40] is not written: 0x9ad480-0x9ad6e0 contains no store to it,
    * and the only reader (0x9ae1f0, the prologue preclear bound) therefore
    * loads the memset zero. This reproduces the vendor .so rather than
    * inventing a bound; see the field comment in tu_mesh_aqe.h. */

   /* 0x9ad658-0x9adbcc: the two per-location output-offset tables. The vendor
    * does this between the prologue arithmetic and the intrinsic pass, from
    * its own scan of the shader; see tu_mesh_layout_fill_output_offsets(). */
   struct tu_mesh_output_usage usage;

   tu_mesh_output_usage_from_nir(&usage, nir);
   const struct tu_mesh_table_size size =
      tu_mesh_layout_fill_output_offsets(layout, &usage);

   /* 0x9adbd0-0x9adc70: the staging-base chain, which consumes the two tables'
    * totals as the record strides and the per-primitive output mask as the
    * region gates. It runs after the tables in the vendor too (0x9adc1c/
    * 0x9adbfc are past the 0x9adb10 end of the table fill). The mask is built
    * from the scan above so it is the same set the vendor reads at shader+0xc8
    * after nir_lower_io(); see tu_mesh_layout_fill_regions(). */
   uint64_t per_primitive_outputs = 0;

   for (unsigned loc = 0; loc < TU_MESH_OUTPUT_LOCATIONS; loc++) {
      if (usage.per_primitive_used[loc])
         per_primitive_outputs |= UINT64_C(1) << loc;
   }

   tu_mesh_layout_fill_regions(layout, size.per_vertex, size.per_primitive,
                               per_primitive_outputs, nir->info.view_mask);
}

uint32_t
tu_mesh_layout_record_c(const struct tu_mesh_shader_layout *layout)
{
   /* C = (v == 1) ? 6 : 2 * v, i.e. csel x2,x8,x9,eq with x8 = 6 and x9 = 2*v
    * at 0x9aecac-0x9aecb0 and the three siblings. */
   const uint32_t v = layout->fmt_class;

   return v == 1 ? 6 : 2 * v;
}

/*
 * The AQE output arms' arithmetic. See the prototypes in tu_mesh_aqe.h for the
 * instruction addresses; these are the host-side twins of the NIR expressions
 * in tu_nir_lower_mesh.cc, and the lowering calls them for every factor that
 * is known at compile time (slab stride, C, lanes/channels, staging bases,
 * access) so the two cannot drift apart silently.
 */

uint32_t
tu_mesh_aqe_t8_slab_stride(const struct tu_mesh_shader_layout *layout)
{
   /* 0x9aec7c mul w1, w9, w8 with w9 = layout[0x8], w8 = layout[0x38]. */
   return layout->record_stride * layout->max_prims;
}

uint32_t
tu_mesh_aqe_t8_record_base_byte_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t wgid_x, uint32_t index)
{
   /* 0x9aec80 mesh_aqe_workgroup_offset(slab) + 0x9aec94 imul_imm(index,
    * layout[0x8]) + 0x9aecc8 iadd. */
   return wgid_x * tu_mesh_aqe_t8_slab_stride(layout) +
          index * layout->record_stride;
}

uint32_t
tu_mesh_aqe_t8_record_byte_offset(const struct tu_mesh_shader_layout *layout,
                                  uint32_t wgid_x, uint32_t index)
{
   /* + C at 0x9aecb4 (and 0x9af8a4 for the PRIMITIVE_INDICES read). */
   return tu_mesh_aqe_t8_record_base_byte_offset(layout, wgid_x, index) +
          tu_mesh_layout_record_c(layout);
}

uint16_t
tu_mesh_aqe_tag_word(uint16_t old, uint32_t value, unsigned shift)
{
   /* 0x9af4ec ishl 8 (LAYER) / the 0x17 edge skips it; u2u16 at 0x9af518;
    * ior at 0x9af528. No mask on `old` on either edge (E1). */
   return (uint16_t) (old | (uint16_t) (value << shift));
}

uint16_t
tu_mesh_aqe_shading_rate_word(uint16_t old, uint32_t value)
{
   /* 0x9aed30 iand 0xf, 0x9aed40 ishl 4, 0x9aed70 iand 0xffffff0f, 0x9aed88
    * ior. */
   return (uint16_t) ((old & UINT32_C(0xffffff0f)) | ((value & 0xf) << 4));
}

uint32_t
tu_mesh_aqe_shading_rate_staging_base(
   const struct tu_mesh_shader_layout *layout)
{
   /* 0x9aec0c ldr w2,[x21,#0x28]. */
   return layout->shading_rate_staging_base;
}

uint32_t
tu_mesh_aqe_shading_rate_staging_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t index)
{
   /* 0x9aec08 imul_imm(index, 4) + 0x9aec18 iadd_imm(layout[0x28]). */
   return 4 * index + tu_mesh_aqe_shading_rate_staging_base(layout);
}

uint32_t
tu_mesh_aqe_primitive_indices_lanes(const struct tu_mesh_shader_layout *layout)
{
   /* 0x9af95c (fmt == 2 -> vec3) / 0x9af950 and 0x9af9d4 (vec4). */
   return layout->fmt_class == 2 ? 3 : 4;
}

uint32_t
tu_mesh_aqe_primitive_indices_channels(
   const struct tu_mesh_shader_layout *layout)
{
   /* 0x9af5dc channel 0 always, 0x9af638 channel 1 when fmt >= 2
    * (0x9af61c cmp w8,#2 ; b.lo skips it), 0x9af678 channel 2 when fmt == 3
    * (0x9af660 cmp w8,#3 ; b.ne skips it). */
   if (layout->fmt_class >= 3)
      return 3;
   return layout->fmt_class == 2 ? 2 : 1;
}

uint32_t
tu_mesh_aqe_primitive_indices_byte_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t wgid_x, uint32_t index)
{
   /* 0x9af834/0x9af838 mul, 0x9af844 workgroup offset, 0x9af854 imul_imm,
    * 0x9af86c iadd -- and *no* iadd_imm(C): the store starts at the record
    * base (0x9afa48), while the 16-bit preserved word is read at base + C
    * (0x9af8a4). */
   return tu_mesh_aqe_t8_record_base_byte_offset(layout, wgid_x, index);
}

uint32_t
tu_mesh_aqe_primitive_indices_staging_base(
   const struct tu_mesh_shader_layout *layout)
{
   /* 0x9af5b8 ldr w2,[x21,#0x4]: layout[0x4], the same word as layout[0x0]
    * (0x9ad63c stp w1,w3,[x28,#0x4]) -- the end of the shared-memory region
    * the AQE metadata lives in. */
   return layout->region_end_dup;
}

uint32_t
tu_mesh_aqe_primitive_indices_staging_offset(
   const struct tu_mesh_shader_layout *layout, uint32_t index)
{
   /* 0x9af5a8/0x9af5b4 imul_imm(index, layout[0x8]) + 0x9af5c4
    * iadd_imm(layout[0x4]). */
   return index * layout->record_stride +
          tu_mesh_aqe_primitive_indices_staging_base(layout);
}

uint32_t
tu_mesh_aqe_primitive_indices_store_access(
   const struct tu_mesh_shader_layout *layout)
{
   /* 0x9afa14-0x9afa8c. The four inputs are the LAYER/VIEWPORT/CULL "seen"
    * booleans and flag 0x51; the access constant is 4 (ACCESS_VOLATILE). */
   const bool volatile_store = (layout->flag_4d & 1) || (layout->flag_4e & 1) ||
                               (layout->flag_4f & 1) || layout->flag_51 != 0;

   return volatile_store ? 4 : 0;
}

struct tu_bo *
tu_mesh_aqe_bo_get(struct tu_device *dev)
{
   struct tu_bo *bo;

   /* 0x97c44c-0x97c470: the vendor serialises this on the device mutex at
    * device+0x2a08. A dedicated mutex has the same role without depending on a
    * struct offset that this tree does not share. */
   mtx_lock(&dev->mesh_aqe_mtx);

   if (dev->mesh_aqe_bo == NULL) {
      /* 0x97c474: ldr x8,[x21,#0x27d0]; cbz x8 -> create.  Argument order is
       * remapped to this tree's tu_bo_init_new_explicit_iova(); the vendor's
       * mem_property 7 and alloc flags 9 are spelled out rather than folded into
       * tu_bo_init_new() (which would also pass align 0 / client_iova 0 and so
       * lose the explicit iova that ties the packet offsets to the BO). */
      VkResult result = tu_bo_init_new_explicit_iova(
         dev, NULL, &dev->mesh_aqe_bo, TU_MESH_AQE_BO_SIZE,
         0, TU_MESH_AQE_BO_IOVA,
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
         (enum tu_bo_alloc_flags) (TU_BO_ALLOC_ALLOW_DUMP |
                                   TU_BO_ALLOC_INTERNAL_RESOURCE),
         NULL, "mesh_aqe_memory");

      if (result != VK_SUCCESS) {
         dev->mesh_aqe_bo = NULL;
         mtx_unlock(&dev->mesh_aqe_mtx);
         return NULL;
      }

      /* 0x97c504: tu_bo_map, then 0x97c9e0: memset(bo->map, 0, 0x2073000).
       * The BO is 34 MiB and always resident; that is the vendor's design, not
       * an optimisation, and the zeroing is a one-off at first mesh draw. */
      result = tu_bo_map(dev, dev->mesh_aqe_bo, NULL);
      if (result != VK_SUCCESS) {
         tu_bo_finish(dev, dev->mesh_aqe_bo);
         dev->mesh_aqe_bo = NULL;
         mtx_unlock(&dev->mesh_aqe_mtx);
         return NULL;
      }

      memset(dev->mesh_aqe_bo->map, 0, TU_MESH_AQE_BO_SIZE);
   }

   /* No submit-time reference is taken, and none is needed: the BO is bound to
    * the VM at creation (explicit iova) and lives until tu_DestroyDevice(), so
    * it is never reallocated the way vis_stream_bo is. That is also the pattern
    * for global_bo/tess_bo, which the command stream reaches by address only.
    */
   /* The two staging regions the packet publishes (A0/A1). One BO, allocated
    * once and kept for the device's lifetime: the vendor bump-allocates these
    * from its general heap per draw, but this tree has no equivalent heap, and
    * a per-draw allocation would cost a BO plus a map on every mesh draw. The
    * sizes come from the pipeline's layout (w9/w10 in the packet), so the BO
    * has to cover the largest layout used; a draw whose sizes do not fit is
    * refused rather than pointed at memory that is not there. */
   if (dev->mesh_aqe_staging_bo == NULL) {
      VkResult result = tu_bo_init_new(
         dev, &dev->vk.base, &dev->mesh_aqe_staging_bo,
         TU_MESH_AQE_STAGING_SIZE,
         (enum tu_bo_alloc_flags) (TU_BO_ALLOC_ALLOW_DUMP |
                                   TU_BO_ALLOC_INTERNAL_RESOURCE),
         "mesh_aqe_staging");

      if (result != VK_SUCCESS) {
         dev->mesh_aqe_staging_bo = NULL;
         mtx_unlock(&dev->mesh_aqe_mtx);
         tu_bo_finish(dev, dev->mesh_aqe_bo);
         dev->mesh_aqe_bo = NULL;
         return NULL;
      }
   }

   bo = dev->mesh_aqe_bo;

   mtx_unlock(&dev->mesh_aqe_mtx);

   return bo;
}

bool
tu_mesh_draw_begin(struct tu_device *dev, struct tu_mesh_draw_state *state)
{
   state->aqe_bo = tu_mesh_aqe_bo_get(dev);
   state->staging_bo = dev->mesh_aqe_staging_bo;
   state->view_parity = 0;

   /* The vendor also requires a bound mesh pipeline here; nothing in this tree
    * can have one, so the AQE buffer being available is the whole condition. */
   return state->aqe_bo != NULL && state->staging_bo != NULL;
}

void
tu_mesh_draw_end(struct tu_cmd_buffer *cmd, struct tu_cs *cs,
                 struct tu_mesh_draw_state *state)
{
   /* 0x97d0ac (0x194 B): clear VPC_UNKNOWN_CNTL (0x9313, .rodata 0xafba0 = 0)
    * at 0x97d11c, then re-arm the vertex-buffer draw state (0x97d1c4/0x97d1d0;
    * the vendor's group id 29, this tree's TU_DRAW_STATE_VB). */
   tu_cs_emit_pkt4(cs, 0x9313, 1);
   tu_cs_emit(cs, 0);
   /* tu_cs_emit_draw_state() writes only the group descriptor; the caller owns
    * the CP_SET_DRAW_STATE header.  Emitting the payload without it makes the
    * CP read the descriptor's first dword as a packet header -- measured as
    * "CP | Protected mode error | WRITE | addr=0x0ab1f" and a page fault at 0.
    * One group, so three dwords.
    */
   tu_cs_emit_pkt7(cs, CP_SET_DRAW_STATE, 3);
   tu_cs_emit_draw_state(cs, TU_DRAW_STATE_VB, cmd->state.vertex_buffers);

   state->aqe_bo = NULL;
}

void
tu_mesh_emit_program_state(struct tu_cs *cs, const struct tu_draw_state *state)
{
   /* 0x97c5f4/0x97c604: one CP_SET_DRAW_STATE descriptor, GROUP_ID 2,
    * DIRTY|GMEM|SYSMEM, disabled when the state is empty (0x97c5e8 csel).
    *
    * COUNT is the number of dwords the CP executes from this descriptor, and
    * tu_draw_state.size is already in dwords (tu_cs.h).  A fixed count
    * truncates the program's draw state: measured, the compute-compiled mesh
    * variant carries 42 dwords, so a literal 3 would run a prefix of it. */
   const uint32_t flags =
      CP_SET_DRAW_STATE__0_COUNT(state->size) |
      CP_SET_DRAW_STATE__0_GROUP_ID(2) |
      CP_SET_DRAW_STATE__0_DIRTY |
      CP_SET_DRAW_STATE__0_GMEM |
      CP_SET_DRAW_STATE__0_SYSMEM |
      ((!state->size || !state->iova) ? CP_SET_DRAW_STATE__0_DISABLE : 0);

   tu_cs_emit_pkt7(cs, CP_SET_DRAW_STATE, 3);
   tu_cs_emit(cs, flags);
   tu_cs_emit_qw(cs, state->iova);
}

void
tu_mesh_aqe_dispatch_fill(struct tu_mesh_aqe_dispatch *d,
                          const struct tu_mesh_shader_layout *layout,
                          struct tu_bo *aqe_bo)
{
   /* The packet carries bo->gpuaddr (x11 = *(bo+0x10) at 0x97cf34); in this
    * tree that is bo->iova. */
   d->bo_gpuaddr = aqe_bo != NULL ? aqe_bo->iova : 0;

   /* Flag word: the vendor ORs layout[0x4d..0x54] into one dword
    * (0x97ce54-0x97ce90, 0x97d078). The per-byte bit position and every bit's
    * meaning are undecoded, so nothing is OR'd in. 0 is the only value that
    * cannot misprogram the AQE. */
   d->flags = 0;

   /* w13 = flags ? 0x1000 : (total >> 1). "total" (0x97d020-0x97d06c) is
    * undecoded; named field, zero. */
   d->region_size = 0;

   /* The two size budgets, formula CERTAIN (0x97ce98-0x97ceb0):
    *   w9  = (layout[0x34] * layout[0x10]) << 13
    *   w10 = (layout[0x38] * layout[0x18]) << 13
    * i.e. max_vertices * the per-vertex record stride and max_prims * the
    * per-primitive one: the two staging regions' byte sizes, now that
    * tu_mesh_layout_fill_regions() fills those strides.
    *
    * NOT applied: the vendor clamps each to 0x780000 when
    * ((w9 + w10) > 0xf00000) && (grid_x * grid_y * grid_z > 0x2000)
    * (0x97cef8-0x97cf00). The decode does not establish whether the clamp
    * replaces the individual budgets or the sum they feed, so no clamp is
    * emitted; a guessed 0x780000 here would point the AQE at 7.5 MiB of
    * memory the layout never claimed. */
   d->metadata_size =
      ((uint32_t) layout->max_vertices * layout->per_vertex_stride) << 13;
   d->primitive_size =
      ((uint32_t) layout->max_prims * layout->per_primitive_stride) << 13;

   /* A0/A1 staging bases are the caller's (tu_emit_mesh_aqe_packet passes the
    * device's staging BO); tu_mesh_aqe_dispatch_fill() cannot derive them from
    * the layout alone. Filled in by the caller, zeroed here.
    *
    * Device history: with this field zero the packet announces two staging
    * regions at address 0, and the CP faults reading VA 0 on the first mesh
    * dispatch with a non-zero grid. Making it a real allocation is the fix;
    * the earlier bracketing runs (bo, bo + primitive_region_base,
    * bo + staging_limit, bo + TU_MESH_AQE_BO_SIZE) all faulted because a
    * second half of this 64-bit pair was still the low dword, i.e. the
    * address itself was garbage regardless of what the low half said.
    */
   d->staging_iova = 0;
}

/*
 * Dword map of the AQE mesh dispatch packet, Type-7 opcode 0x7a.
 *
 * "direct" is the form with three grid counts, "indirect" takes the counts from
 * an indirect buffer.  Both share one 27-dword tail:
 *
 *   tail[0]  -> direct p4  / indirect p3
 *   ...
 *   tail[26] -> direct p30 / indirect p29
 *
 * The only structural difference is that the indirect form drops the z count and
 * replaces p1/p2 with the indirect buffer's 64-bit GPU address, i.e.
 * indirect[k] == direct[k+1] for all k >= 3 (P6-MESH-DECODE.md, B3).
 */

static_assert(TU_MESH_AQE_DIRECT_DWORDS == 31,
              "direct payload is 31 dwords (0x80 bytes with the header)");
static_assert(TU_MESH_AQE_INDIRECT_DWORDS == 30,
              "indirect payload is 30 dwords (0x7c bytes with the header)");
static_assert(TU_MESH_AQE_DIRECT_DWORDS - 1 == TU_MESH_AQE_INDIRECT_DWORDS,
              "indirect form is the direct form shifted one dword earlier");
static_assert(TU_MESH_AQE_DIRECT_DWORDS - 4 == TU_MESH_AQE_INDIRECT_DWORDS - 3,
              "both forms share the same 27-dword tail (indirect[k] == direct[k+1], k >= 3)");

/* Small helper so the 64-bit address splits read like the listing. */
static inline uint32_t
lo32(uint64_t v)
{
   return (uint32_t) v;
}

static inline uint32_t
hi32(uint64_t v)
{
   return (uint32_t) (v >> 32);
}

/**
 * Fill the tail shared by both forms: 27 dwords, starting at direct p4 /
 * indirect p3.  @p p points at the first tail dword.
 */
static void
tu_mesh_aqe_fill_tail(uint32_t *p, const struct tu_mesh_aqe_dispatch *d)
{
   const uint64_t region_e = d->bo_gpuaddr + TU_MESH_AQE_REGION_E +
                             (uint64_t) (d->view_parity & 1) *
                                TU_MESH_AQE_VIEW_STRIDE;
   /* A0/A1, the two ordinary-memory staging regions. The vendor computes them
    * downwards from its heap top: A1 = D - w10 (0x97cf88 `sub x10,x12,w9` for
    * A0, 0x97cf3c for D) and A0 = A1 - w9, so A0 and A1 are adjacent, size_a
    * then size_b. Here they are two halves of mesh_aqe_staging_bo, in the same
    * order and with the same sizes.
    */
   const uint64_t a0 = d->staging_iova;
   const uint64_t a1 = d->staging_iova + d->metadata_size;

   /* p4 / p3: lo(cmd->[0x1a20]).
    * Dead field: nothing in the vendor .text ever writes cmd+0x1a20, so the
    * load at 0x97ce40 always sees the zero-initialised cmd_buffer value.  Emit
    * zero (P6-MESH-DECODE.md, B3 "cmd->[0x1a20] — resolved as never written").
    */
   p[0] = 0;

   /* p5 / p4: hi(cmd->[0x1a20]) — same dead field. */
   p[1] = 0;

   /* p6 / p5: hi(cmd->[0x1a20]) again.  The vendor store pair at 0x97ce5c
    * writes hi twice (p5 == p6 by construction); reproduced literally.
    */
   p[2] = 0;

   /* p7 / p6: cmd->[0x5734], a u8 read at 0x97ce50.
    * Dead field: the only instruction materialising 0x5734 in the whole binary
    * is that load, so the byte is always zero.  Emit zero.
    */
   p[3] = 0;

   /* p8 / p7: 0x100 (0x97ce64). */
   p[4] = TU_MESH_AQE_CONST_100;

   /* p9 / p8: w13, the region size (0x97cf4c). */
   p[5] = d->region_size;

   /* p10 / p9, p11 / p10: region E, base + 0x2053000 + ((parity & 1) << 16). */
   p[6] = lo32(region_e);
   p[7] = hi32(region_e);

   /* p12 / p11: 0x10000 (0x97cf68). */
   p[8] = TU_MESH_AQE_CONST_10000;

   /* p13 / p12: the flag word w11 (0x97cf60).  Layout bits are OR'd into it;
    * see the note on struct tu_mesh_aqe_dispatch::flags.
    */
   p[9] = d->flags;

   /* p14 / p13: hi(bo->gpuaddr) only (0x97cf34 -> 0x97cf60).  Not an omission:
    * this is the shared high dword for the 4 GiB window that also contains
    * base+0x1800000/0x1850000/0x2050000, whose lo/hi pairs appear further down.
    */
   p[10] = hi32(d->bo_gpuaddr);

   /* p15 / p14: 0x1800000 (0x97cf8c, the low half of the region B start). */
   p[11] = lo32(TU_MESH_AQE_REGION_B);

   /* p16 / p15 and p17 / p16: lo(A0) at 0x97cf8c then hi(A0) at 0x97cfa0
    * (`0x97cf94 lsr x10,x10,#32` is what makes the second store the high half;
    * both dwords used to be written from the low half, a port bug fixed here).
    */
   p[12] = lo32(a0);
   p[13] = hi32(a0);

   /* p18 / p17: w9, the first size budget (0x97cfa0). */
   p[14] = d->metadata_size;

   /* p19 / p18, p20 / p19: A1 itself, lo then hi (0x97cf98 stores w12 then
    * `lsr x14,x12,#32`, i.e. the pair is the full 64-bit address).
    */
   p[15] = lo32(a1);
   p[16] = hi32(a1);

   /* p21 / p20: w10, the second size budget (0x97cf84). */
   p[17] = d->primitive_size;

   /* p22 / p21, p23 / p22: base + 0x1800000 (region B). */
   p[18] = lo32(d->bo_gpuaddr + TU_MESH_AQE_REGION_B);
   p[19] = hi32(d->bo_gpuaddr + TU_MESH_AQE_REGION_B);

   /* p24 / p23: 0x40000 (0x97cfb0). */
   p[20] = TU_MESH_AQE_CONST_40000;

   /* p25 / p24, p26 / p25: base + 0x1850000 (region C). */
   p[21] = lo32(d->bo_gpuaddr + TU_MESH_AQE_REGION_C);
   p[22] = hi32(d->bo_gpuaddr + TU_MESH_AQE_REGION_C);

   /* p27 / p26: 0x800000 (0x97cfcc). */
   p[23] = TU_MESH_AQE_CONST_800000;

   /* p28 / p27, p29 / p28: base + 0x2050000 (region D). */
   p[24] = lo32(d->bo_gpuaddr + TU_MESH_AQE_REGION_D);
   p[25] = hi32(d->bo_gpuaddr + TU_MESH_AQE_REGION_D);

   /* p30 / p29: 0x3000 (0x97cfd4). */
   p[26] = TU_MESH_AQE_CONST_3000;
}

/**
 * Fill the full direct-form payload (31 dwords, no header).
 */
static void
tu_mesh_aqe_fill_direct(uint32_t *p, const struct tu_mesh_aqe_dispatch *d)
{
   /* p0: form selector. */
   p[0] = TU_MESH_AQE_SELECTOR_DIRECT;

   /* p1..p3: the three grid counts (w3/w4/w5, 0x97ce30-0x97ce38). */
   p[1] = d->grid_x;
   p[2] = d->grid_y;
   p[3] = d->grid_z;

   tu_mesh_aqe_fill_tail(&p[4], d);
}

void
tu_mesh_aqe_build_direct(uint32_t *out, const struct tu_mesh_aqe_dispatch *d)
{
   tu_mesh_aqe_fill_direct(out, d);
}

void
tu_mesh_aqe_build_indirect(uint32_t *out, const struct tu_mesh_aqe_dispatch *d)
{
   uint32_t direct[TU_MESH_AQE_DIRECT_DWORDS];

   tu_mesh_aqe_fill_direct(direct, d);

   /* p0: form selector. */
   out[0] = TU_MESH_AQE_SELECTOR_INDIRECT;

   /* p1/p2: lo/hi of the indirect buffer's GPU address (0x97cdcc).  The z
    * count disappears: the indirect form has no grid_z slot.
    */
   out[1] = lo32(d->indirect_gpuaddr);
   out[2] = hi32(d->indirect_gpuaddr);

   /* p3..p29: the shared tail, i.e. indirect[k] == direct[k + 1] for k >= 3. */
   for (unsigned k = 3; k < TU_MESH_AQE_INDIRECT_DWORDS; k++)
      out[k] = direct[k + 1];
}

void
tu_emit_mesh_dispatch_packet(struct tu_cs *cs,
                             const struct tu_mesh_aqe_dispatch *d,
                             bool indirect)
{
   uint32_t payload[TU_MESH_AQE_DIRECT_DWORDS];
   unsigned cnt;

   if (indirect) {
      tu_mesh_aqe_build_indirect(payload, d);
      cnt = TU_MESH_AQE_INDIRECT_DWORDS;
   } else {
      tu_mesh_aqe_build_direct(payload, d);
      cnt = TU_MESH_AQE_DIRECT_DWORDS;
   }

   /* pm4_pkt7_hdr() derives both parity bits from cnt/opcode; check the two
    * constants the vendor .rodata templates carry so a miscount cannot slip in.
    */
   assert(pm4_pkt7_hdr(TU_MESH_AQE_PKT_OPCODE, TU_MESH_AQE_DIRECT_DWORDS) ==
          0x707a001f);
   assert(pm4_pkt7_hdr(TU_MESH_AQE_PKT_OPCODE, TU_MESH_AQE_INDIRECT_DWORDS) ==
          0x707a801e);

   tu_cs_emit_pkt7(cs, TU_MESH_AQE_PKT_OPCODE, cnt);
   tu_cs_emit_array(cs, payload, cnt);
}
