/*
 * Copyright © 2026 Mesa contributors
 * SPDX-License-Identifier: MIT
 */

#include "tu_mesh_aqe.h"

#include <assert.h>
#include <stddef.h>
#include <string.h>

#include "freedreno_pm4.h"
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
static_assert(offsetof(struct tu_mesh_shader_layout, wg_count_x) == 0x10, "");
static_assert(offsetof(struct tu_mesh_shader_layout, wg_count_y) == 0x18, "");
static_assert(offsetof(struct tu_mesh_shader_layout, count_a) == 0x2c, "");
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
 * C == stride - 2 on both live rows. The raw byte constant's 5th byte is 0
 * while the B1 summary table gives 3 for v == 4 (OutputTrianglesEXT); the
 * table below follows B1, and the discrepancy is noted rather than resolved.
 */
static const uint32_t topology_record_stride[5] = { 8, 6, 0, 0, 8 };
static const uint8_t topology_fmt_class[5] = { 1, 2, 0, 3, 3 };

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

uint32_t
tu_mesh_layout_record_c(const struct tu_mesh_shader_layout *layout)
{
   /* C = (v == 1) ? 6 : 2 * v, i.e. csel x2,x8,x9,eq with x8 = 6 and x9 = 2*v
    * at 0x9aecac-0x9aecb0 and the three siblings. */
   const uint32_t v = layout->fmt_class;

   return v == 1 ? 6 : 2 * v;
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
   bo = dev->mesh_aqe_bo;

   mtx_unlock(&dev->mesh_aqe_mtx);

   return bo;
}

bool
tu_mesh_draw_begin(struct tu_device *dev, struct tu_mesh_draw_state *state)
{
   state->aqe_bo = tu_mesh_aqe_bo_get(dev);
   state->view_parity = 0;

   /* The vendor also requires a bound mesh pipeline here; nothing in this tree
    * can have one, so the AQE buffer being available is the whole condition. */
   return state->aqe_bo != NULL;
}

void
tu_mesh_draw_end(struct tu_mesh_draw_state *state)
{
   /* tu_mesh_draw_end<8> (0x97d0ac, 0x194 bytes) has not been decoded, so this
    * asserts nothing about it. The BO is device-lifetime and is released by
    * tu_DestroyDevice, not here. */
   state->aqe_bo = NULL;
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
    * Both are zero while the layout is zero, which is the current state.
    *
    * NOT applied: the vendor clamps each to 0x780000 when
    * ((w9 + w10) > 0xf00000) && (grid_x * grid_y * grid_z > 0x2000)
    * (0x97cef8-0x97cf00). The decode does not establish whether the clamp
    * replaces the individual budgets or the sum they feed, so no clamp is
    * emitted; a guessed 0x780000 here would point the AQE at 7.5 MiB of
    * memory the layout never claimed. */
   d->metadata_size =
      ((uint32_t) layout->max_vertices * layout->wg_count_x) << 13;
   d->primitive_size =
      ((uint32_t) layout->max_prims * layout->wg_count_y) << 13;

   /* Opaque heap-top address (x12, 0x97cf3c); no counterpart in this tree. */
   d->sink_addr = 0;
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
   /* x10 at 0x97cf88: 64-bit subtraction, but only the low half is stored. */
   const uint64_t sink_minus_w9 = d->sink_addr - d->metadata_size;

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

   /* p16 / p15 and p17 / p16: lo(x12 - w9), stored twice from the same 64-bit
    * register (0x97cf88 then 0x97cfa0); the high half is never emitted.
    */
   p[12] = lo32(sink_minus_w9);
   p[13] = lo32(sink_minus_w9);

   /* p18 / p17: w9, the first size budget (0x97cfa0). */
   p[14] = d->metadata_size;

   /* p19 / p18, p20 / p19: x12 itself, lo then hi (0x97cf98). */
   p[15] = lo32(d->sink_addr);
   p[16] = hi32(d->sink_addr);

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
