/* Host-side check for the AQE layout arithmetic.
 *
 * Two halves:
 *
 *  1. tu_mesh_layout_fill_output_offsets(): links the real
 *     src/freedreno/vulkan/tu_mesh_aqe.cc (host compile) and feeds it a small
 *     synthetic usage table standing in for a mesh shader with a few outputs.
 *     Validates that both tables hold real, monotone, in-range byte offsets
 *     instead of the 0xffff initial value.
 *
 *  2. The address arithmetic of the four mesh output arms (LAYER 0x16,
 *     VIEWPORT 0x17, PRIMITIVE_SHADING_RATE 0x18, PRIMITIVE_INDICES 0x1b):
 *     T8 record/slab/field offsets, the two 16-bit tag word forms, the
 *     shading-rate RMW and staging offset, and the indices lane/channel
 *     selection with its store, read (+C) and staging addresses.
 *
 *     What this does NOT execute is the NIR the lowering builds: that needs a
 *     NIR link and a GPU-side layout, and this harness links only
 *     tu_mesh_aqe.cc. So the check pins the arithmetic, and the NIR builders
 *     in tu_nir_lower_mesh.cc obtain every compile-time factor of those
 *     expressions from the helpers asserted here -- slab stride, C, lanes,
 *     channels, staging bases and the access qualifier are function calls, not
 *     literals copied into the builder.
 */
#include "tu_mesh_aqe.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compiler/shader_enums.h"

static int failures;

#define CHECK(cond, ...)                                \
   do {                                                 \
      if (!(cond)) {                                    \
         printf("FAIL: " __VA_ARGS__);                  \
         printf("\n");                                  \
         failures++;                                    \
      }                                                 \
   } while (0)

static void
dump(const char *name, const struct tu_mesh_shader_layout *layout, bool task)
{
   printf("%s:", name);
   for (unsigned i = 0; i < 64; i++) {
      const unsigned v = task ? layout->task_output_offset[i]
                              : layout->output_offset[i];
      if (v != 0xffff)
         printf(" [%u]=%u", i, v);
   }
   printf("\n");
}

/*
 * The four mesh output arms' address arithmetic, on synthetic layouts.
 *
 * "tri" is the triangle row of both tables (B1): fmt_class 3, record stride 8,
 * C = 6 = stride - 2. "lines" is the line row: fmt_class 2, stride 6, C = 4.
 * layout[0x38] (records per workgroup) and layout[0x4] (the shared-memory
 * region end the indices table sits at) are set to round numbers so a wrong
 * term is visible rather than absorbed.
 */
static void
check_aqe_output_arms(void)
{
   struct tu_mesh_shader_layout tri, lines;

   tu_mesh_layout_init(&tri);
   tu_mesh_layout_set_topology(&tri, 4); /* OutputTrianglesEXT */
   tri.max_prims = 8;
   tri.region_end_dup = 0x100;
   tri.shading_rate_staging_base = 0x40;

   tu_mesh_layout_init(&lines);
   tu_mesh_layout_set_topology(&lines, 1); /* OutputLinesEXT */
   lines.max_prims = 4;
   lines.region_end_dup = 0x80;
   lines.shading_rate_staging_base = 0;

   /* The two live rows of B1: C == stride - 2, and the stride/C pair comes from
    * the topology tables rather than from anything the test invented. */
   CHECK(tri.record_stride == 8 && tri.fmt_class == 3, "tri row %u/%u",
         tri.record_stride, tri.fmt_class);
   CHECK(lines.record_stride == 6 && lines.fmt_class == 2, "lines row %u/%u",
         lines.record_stride, lines.fmt_class);
   CHECK(tu_mesh_layout_record_c(&tri) == 6, "tri C = %u",
         tu_mesh_layout_record_c(&tri));
   CHECK(tu_mesh_layout_record_c(&lines) == 4, "lines C = %u",
         tu_mesh_layout_record_c(&lines));
   CHECK(tu_mesh_layout_record_c(&tri) == tri.record_stride - 2, "tri C/stride");
   CHECK(tu_mesh_layout_record_c(&lines) == lines.record_stride - 2,
         "lines C/stride");

   /* ---- T8 slab and record offsets (all four arms share this) ---- */
   CHECK(tu_mesh_aqe_t8_slab_stride(&tri) == 64, "tri slab = %u",
         tu_mesh_aqe_t8_slab_stride(&tri));
   CHECK(tu_mesh_aqe_t8_slab_stride(&lines) == 24, "lines slab = %u",
         tu_mesh_aqe_t8_slab_stride(&lines));

   /* wgid 2, record 3: 2*64 + 3*8 + 6. */
   CHECK(tu_mesh_aqe_t8_record_byte_offset(&tri, 2, 3) == 158,
         "tri record off = %u", tu_mesh_aqe_t8_record_byte_offset(&tri, 2, 3));
   /* wgid 1, record 2: 24 + 12 + 4. */
   CHECK(tu_mesh_aqe_t8_record_byte_offset(&lines, 1, 2) == 40,
         "lines record off = %u", tu_mesh_aqe_t8_record_byte_offset(&lines, 1, 2));

   /* The base form is the same expression minus C; the two must not diverge. */
   CHECK(tu_mesh_aqe_t8_record_byte_offset(&tri, 2, 3) ==
            tu_mesh_aqe_t8_record_base_byte_offset(&tri, 2, 3) + 6,
         "tri record = base + C");
   CHECK(tu_mesh_aqe_t8_record_base_byte_offset(&tri, 2, 3) == 152,
         "tri record base = %u",
         tu_mesh_aqe_t8_record_base_byte_offset(&tri, 2, 3));

   /* A workgroup's records tile its slab with no overlap, and the last
    * record's metadata word still fits inside it. */
   for (uint32_t i = 0; i < tri.max_prims; i++) {
      const uint32_t off = tu_mesh_aqe_t8_record_byte_offset(&tri, 0, i);
      CHECK(off == i * 8 + 6, "tri record %u at %u", i, off);
      CHECK(off + 2 <= tu_mesh_aqe_t8_slab_stride(&tri),
            "tri record %u word ends past the slab (%u)", i, off + 2);
   }
   /* Different workgroups never alias. */
   CHECK(tu_mesh_aqe_t8_record_byte_offset(&tri, 1, 0) ==
            tu_mesh_aqe_t8_record_byte_offset(&tri, 0, 0) + 64,
         "tri wgid stride != slab");

   /* ---- LAYER (bits 15:8) / VIEWPORT (bits 15:0), E1 ---- */
   CHECK(tu_mesh_aqe_tag_word(0x0000, 7, 8) == 0x0700,
         "layer 7 = 0x%04x", tu_mesh_aqe_tag_word(0x0000, 7, 8));
   /* No masking of the old word: a shading-rate nibble already in 7:4
    * survives a LAYER write. */
   CHECK(tu_mesh_aqe_tag_word(0x0005, 7, 8) == 0x0705,
         "layer over rate = 0x%04x", tu_mesh_aqe_tag_word(0x0005, 7, 8));
   /* VIEWPORT ORs at bits 15:0 with no shift, so it lands on the layer byte
    * and on the rate nibble at once -- the known overlap, asserted as-is. */
   CHECK(tu_mesh_aqe_tag_word(0x0705, 3, 0) == 0x0707,
         "viewport 3 = 0x%04x", tu_mesh_aqe_tag_word(0x0705, 3, 0));
   CHECK(tu_mesh_aqe_tag_word(0x0705, 0x1234, 0) == 0x1735,
         "viewport 0x1234 = 0x%04x", tu_mesh_aqe_tag_word(0x0705, 0x1234, 0));
   /* A LAYER above 8 bits loses its top bits to the u2u16, as in the vendor
    * (ishl 8 then u2u16). */
   CHECK(tu_mesh_aqe_tag_word(0x0000, 0x1ff, 8) == 0xff00,
         "layer 0x1ff = 0x%04x", tu_mesh_aqe_tag_word(0x0000, 0x1ff, 8));

   /* ---- PRIMITIVE_SHADING_RATE: bits 7:4 replaced, rest preserved (E2) ---- */
   CHECK(tu_mesh_aqe_shading_rate_word(0xffff, 3) == 0xff3f,
         "rate 3 in 0xffff = 0x%04x",
         tu_mesh_aqe_shading_rate_word(0xffff, 3));
   CHECK(tu_mesh_aqe_shading_rate_word(0x0705, 0xf) == 0x07f5,
         "rate 0xf in 0x0705 = 0x%04x",
         tu_mesh_aqe_shading_rate_word(0x0705, 0xf));
   /* The value is a nibble: only the low 4 bits reach the word. */
   CHECK(tu_mesh_aqe_shading_rate_word(0x0000, 0x21) == 0x0010,
         "rate 0x21 = 0x%04x",
         tu_mesh_aqe_shading_rate_word(0x0000, 0x21));
   /* Everything outside 7:4 is untouched, including the layer byte. */
   CHECK(tu_mesh_aqe_shading_rate_word(0xf0ff, 0xa) == 0xf0af,
         "rate over layer = 0x%04x",
         tu_mesh_aqe_shading_rate_word(0xf0ff, 0xa));

   /* staging: 4*idx + layout[0x28], 4 bytes per primitive. */
   CHECK(tu_mesh_aqe_shading_rate_staging_offset(&tri, 0) == 0x40,
         "rate staging 0 = 0x%x",
         tu_mesh_aqe_shading_rate_staging_offset(&tri, 0));
   CHECK(tu_mesh_aqe_shading_rate_staging_offset(&tri, 2) == 0x48,
         "rate staging 2 = 0x%x",
         tu_mesh_aqe_shading_rate_staging_offset(&tri, 2));
   CHECK(tu_mesh_aqe_shading_rate_staging_offset(&tri, 2) -
            tu_mesh_aqe_shading_rate_staging_offset(&tri, 1) == 4,
         "rate staging step");
   /* A layout straight out of tu_mesh_layout_fill() carries a zero base, so the
    * staging lands at 4*idx; this asserts the default the lowering relies on. */
   CHECK(tu_mesh_aqe_shading_rate_staging_offset(&lines, 3) == 12,
         "rate staging zero base = 0x%x",
         tu_mesh_aqe_shading_rate_staging_offset(&lines, 3));

   /* ---- PRIMITIVE_INDICES: lane/channel selection and the two addresses ---- */
   CHECK(tu_mesh_aqe_primitive_indices_lanes(&tri) == 4 &&
            tu_mesh_aqe_primitive_indices_channels(&tri) == 3,
         "tri lanes/channels %u/%u", tu_mesh_aqe_primitive_indices_lanes(&tri),
         tu_mesh_aqe_primitive_indices_channels(&tri));
   CHECK(tu_mesh_aqe_primitive_indices_lanes(&lines) == 3 &&
            tu_mesh_aqe_primitive_indices_channels(&lines) == 2,
         "lines lanes/channels %u/%u",
         tu_mesh_aqe_primitive_indices_lanes(&lines),
         tu_mesh_aqe_primitive_indices_channels(&lines));

   struct tu_mesh_shader_layout points = tri;
   points.fmt_class = 1;
   CHECK(tu_mesh_aqe_primitive_indices_lanes(&points) == 4 &&
            tu_mesh_aqe_primitive_indices_channels(&points) == 1,
         "fmt 1 lanes/channels %u/%u",
         tu_mesh_aqe_primitive_indices_lanes(&points),
         tu_mesh_aqe_primitive_indices_channels(&points));
   points.fmt_class = 0;
   CHECK(tu_mesh_aqe_primitive_indices_lanes(&points) == 4 &&
            tu_mesh_aqe_primitive_indices_channels(&points) == 1,
         "fmt 0 lanes/channels %u/%u",
         tu_mesh_aqe_primitive_indices_lanes(&points),
         tu_mesh_aqe_primitive_indices_channels(&points));

   /* write_mask = (1 << lanes) - 1, which is what the store carries. */
   CHECK(((1u << tu_mesh_aqe_primitive_indices_lanes(&tri)) - 1) == 0xf,
         "tri write mask");
   CHECK(((1u << tu_mesh_aqe_primitive_indices_lanes(&lines)) - 1) == 0x7,
         "lines write mask");

   /* The store is at the record base (no C) and the preserved 16-bit word is
    * read one C further on (E3c). For triangles: 2*64 + 3*8 = 152 / 158. */
   CHECK(tu_mesh_aqe_primitive_indices_byte_offset(&tri, 2, 3) == 152,
         "tri indices store = %u",
         tu_mesh_aqe_primitive_indices_byte_offset(&tri, 2, 3));
   CHECK(tu_mesh_aqe_primitive_indices_byte_offset(&tri, 2, 3) +
            tu_mesh_layout_record_c(&tri) ==
            tu_mesh_aqe_t8_record_byte_offset(&tri, 2, 3),
         "tri indices read != record word");
   CHECK(tu_mesh_aqe_primitive_indices_byte_offset(&lines, 1, 2) == 36,
         "lines indices store = %u",
         tu_mesh_aqe_primitive_indices_byte_offset(&lines, 1, 2));
   CHECK(tu_mesh_aqe_primitive_indices_byte_offset(&lines, 1, 2) +
            tu_mesh_layout_record_c(&lines) ==
            tu_mesh_aqe_t8_record_byte_offset(&lines, 1, 2),
         "lines indices read != record word");

   /* The stored vec4/vec3 exactly covers the record: base + lanes*2 == stride
    * for the live rows (lanes 4/stride 8 and lanes 3/stride 6), and the
    * preserved word sits at its last lane. */
   CHECK(tu_mesh_aqe_primitive_indices_lanes(&tri) * 2 == tri.record_stride,
         "tri vec4 does not cover the record");
   CHECK(tu_mesh_aqe_primitive_indices_lanes(&lines) * 2 ==
            lines.record_stride,
         "lines vec3 does not cover the record");
   CHECK(tu_mesh_layout_record_c(&tri) ==
            (tu_mesh_aqe_primitive_indices_lanes(&tri) - 1) * 2,
         "tri preserved lane is not the last one");
   CHECK(tu_mesh_layout_record_c(&lines) ==
            (tu_mesh_aqe_primitive_indices_lanes(&lines) - 1) * 2,
         "lines preserved lane is not the last one");

   /* staging: idx*stride + layout[0x4], and no wgid term (it is per workgroup). */
   CHECK(tu_mesh_aqe_primitive_indices_staging_offset(&tri, 3) == 0x100 + 24,
         "tri indices staging = 0x%x",
         tu_mesh_aqe_primitive_indices_staging_offset(&tri, 3));
   CHECK(tu_mesh_aqe_primitive_indices_staging_offset(&lines, 2) == 0x80 + 12,
         "lines indices staging = 0x%x",
         tu_mesh_aqe_primitive_indices_staging_offset(&lines, 2));
   CHECK(tu_mesh_aqe_primitive_indices_staging_offset(&tri, 3) !=
            tu_mesh_aqe_primitive_indices_byte_offset(&tri, 2, 3),
         "indices staging carries a wgid term");
   /* One 16-byte slot per record: the staged copies of two records do not
    * alias as long as stride >= lanes*2, which holds on both live rows. */
   CHECK(tu_mesh_aqe_primitive_indices_staging_offset(&tri, 4) -
            tu_mesh_aqe_primitive_indices_staging_offset(&tri, 3) ==
            tri.record_stride,
         "tri staging step");

   /* ---- the indices store's layout-derived access qualifier ---- */
   CHECK(tu_mesh_aqe_primitive_indices_store_access(&tri) == 0,
         "access with no flags = %u",
         tu_mesh_aqe_primitive_indices_store_access(&tri));

   struct tu_mesh_shader_layout flagged = tri;
   flagged.flag_4d = 1;
   CHECK(tu_mesh_aqe_primitive_indices_store_access(&flagged) == 4,
         "access flag_4d");
   flagged = tri;
   flagged.flag_4e = 1;
   CHECK(tu_mesh_aqe_primitive_indices_store_access(&flagged) == 4,
         "access flag_4e");
   flagged = tri;
   flagged.flag_4f = 1;
   CHECK(tu_mesh_aqe_primitive_indices_store_access(&flagged) == 4,
         "access flag_4f");
   flagged = tri;
   flagged.flag_51 = 1;
   CHECK(tu_mesh_aqe_primitive_indices_store_access(&flagged) == 4,
         "access flag_51");
   /* Only bit 0 of the three bytes is tested. */
   flagged = tri;
   flagged.flag_4d = 2;
   CHECK(tu_mesh_aqe_primitive_indices_store_access(&flagged) == 0,
         "access flag_4d bit 1");
}

/*
 * The staging-base chain, 0x9adbd0-0x9adc70: layout[0x10..0x30] as a
 * cumulative region allocator.
 *
 * Numbers are synthetic but chosen so no term is absorbed by an alignment:
 * max_vertices 32, max_prims 8, per-vertex stride 48, per-primitive stride 64,
 * output_base 0x1000. Then
 *
 *   layout[0x14] = (48*32 + (0x1000|0x3f)) & ~0x3f = 0x1600
 *   layout[0x1c] = (64*8 + 0x1600 + 3) & ~3       = 0x1800
 *
 * and each written per-view output moves the next base by 4*max_prims = 0x20.
 */
static void
check_staging_chain(void)
{
   struct tu_mesh_shader_layout l;

   /* ---- no per-view outputs: all four regions are empty ---- */
   tu_mesh_layout_init(&l);
   l.max_vertices = 32;
   l.max_prims = 8;
   l.output_base = 0x1000;

   tu_mesh_layout_fill_regions(&l, 48, 64, 0, 0);

   CHECK(l.per_vertex_stride == 48, "0x10 = %u", l.per_vertex_stride);
   CHECK(l.primitive_region_base == 0x1600, "0x14 = 0x%x",
         l.primitive_region_base);
   CHECK(l.per_primitive_stride == 64, "0x18 = %u", l.per_primitive_stride);
   CHECK(l.layer_staging_base == 0x1800, "0x1c = 0x%x", l.layer_staging_base);
   CHECK(l.viewport_staging_base == 0x1800, "0x20 = 0x%x",
         l.viewport_staging_base);
   CHECK(l.cull_staging_base == 0x1800, "0x24 = 0x%x", l.cull_staging_base);
   CHECK(l.shading_rate_staging_base == 0x1800, "0x28 = 0x%x",
         l.shading_rate_staging_base);
   /* +4 for the empty rate region, absorbed by the align8. */
   CHECK(l.staging_end == 0x1800, "0x2c = 0x%x", l.staging_end);
   CHECK(l.staging_limit == 0x1840, "0x30 = 0x%x", l.staging_limit);

   /* ---- all four per-view outputs: four disjoint 0x20-byte regions ---- */
   const uint64_t all = (UINT64_C(1) << VARYING_SLOT_LAYER) |
                        (UINT64_C(1) << VARYING_SLOT_VIEWPORT) |
                        (UINT64_C(1) << VARYING_SLOT_CULL_PRIMITIVE) |
                        (UINT64_C(1) << VARYING_SLOT_PRIMITIVE_SHADING_RATE);
   tu_mesh_layout_init(&l);
   l.max_vertices = 32;
   l.max_prims = 8;
   l.output_base = 0x1000;
   tu_mesh_layout_fill_regions(&l, 48, 64, all, 0);

   CHECK(l.layer_staging_base == 0x1800, "all: 0x1c = 0x%x",
         l.layer_staging_base);
   CHECK(l.viewport_staging_base == 0x1820, "all: 0x20 = 0x%x",
         l.viewport_staging_base);
   CHECK(l.cull_staging_base == 0x1840, "all: 0x24 = 0x%x",
         l.cull_staging_base);
   CHECK(l.shading_rate_staging_base == 0x1860, "all: 0x28 = 0x%x",
         l.shading_rate_staging_base);
   /* The rate region is 4*max_prims + 7 = 0x27, align8 from 0x1860 = 0x1880. */
   CHECK(l.staging_end == 0x1880, "all: 0x2c = 0x%x", l.staging_end);
   CHECK(l.staging_limit == 0x18c0, "all: 0x30 = 0x%x", l.staging_limit);

   /* No two staging regions overlap when the shader writes all four: this is
    * the aliasing the zero fill had. */
   CHECK(l.layer_staging_base + 4 * l.max_prims <= l.viewport_staging_base &&
            l.viewport_staging_base + 4 * l.max_prims <= l.cull_staging_base &&
            l.cull_staging_base + 4 * l.max_prims <=
               l.shading_rate_staging_base,
         "all: staging regions overlap");

   /* ---- one varying at a time: only the later bases move ---- */
   tu_mesh_layout_init(&l);
   l.max_vertices = 32;
   l.max_prims = 8;
   l.output_base = 0x1000;
   tu_mesh_layout_fill_regions(&l, 48, 64,
                               UINT64_C(1) << VARYING_SLOT_LAYER, 0);
   CHECK(l.layer_staging_base == 0x1800 && l.viewport_staging_base == 0x1820,
         "layer only: 0x1c/0x20 = 0x%x/0x%x", l.layer_staging_base,
         l.viewport_staging_base);
   CHECK(l.cull_staging_base == 0x1820 && l.shading_rate_staging_base == 0x1820,
         "layer only: 0x24/0x28 = 0x%x/0x%x", l.cull_staging_base,
         l.shading_rate_staging_base);

   /* ---- a nonzero view_mask reserves the LAYER region on its own ----
    * 0x9ad4a8 ldr w10,[x25,#0xd8] ; 0x9adb78 cset ; 0x9adb7c orr w10,w15,w10 ;
    * 0x9adbd4 tst w10,#1 -- before the LAYER mask bit is consulted. */
   tu_mesh_layout_init(&l);
   l.max_vertices = 32;
   l.max_prims = 8;
   l.output_base = 0x1000;
   tu_mesh_layout_fill_regions(&l, 48, 64, 0, 3 /* multiview */);
   CHECK(l.layer_staging_base == 0x1800 && l.viewport_staging_base == 0x1820,
         "view_mask: 0x1c/0x20 = 0x%x/0x%x", l.layer_staging_base,
         l.viewport_staging_base);
   CHECK(l.cull_staging_base == 0x1820,
         "view_mask: cull moved without CULL_PRIMITIVE = 0x%x",
         l.cull_staging_base);

   /* ---- monotone for every mask, and every region inside the limit ---- */
   for (unsigned mask = 0; mask < 16; mask++) {
      const uint64_t pv = ((mask & 1) ? (UINT64_C(1) << VARYING_SLOT_LAYER) : 0) |
                          ((mask & 2) ? (UINT64_C(1) << VARYING_SLOT_VIEWPORT) : 0) |
                          ((mask & 4) ? (UINT64_C(1) << VARYING_SLOT_CULL_PRIMITIVE) : 0) |
                          ((mask & 8) ? (UINT64_C(1) <<
                                         VARYING_SLOT_PRIMITIVE_SHADING_RATE) : 0);

      tu_mesh_layout_init(&l);
      l.max_vertices = 32;
      l.max_prims = 8;
      l.output_base = 0x1000;
      tu_mesh_layout_fill_regions(&l, 48, 64, pv, 0);

      const uint32_t seq[] = {
         l.primitive_region_base, l.layer_staging_base,
         l.viewport_staging_base, l.cull_staging_base,
         l.shading_rate_staging_base, l.staging_end, l.staging_limit,
      };
      for (unsigned i = 1; i < sizeof(seq) / sizeof(seq[0]); i++) {
         CHECK(seq[i] >= seq[i - 1], "mask %u: 0x%x < 0x%x at %u", mask,
               seq[i], seq[i - 1], i);
      }

      /* Alignments: 0x1c..0x28 are 4, 0x2c is 8, 0x30 is 64. */
      CHECK((l.layer_staging_base & 3) == 0 && (l.viewport_staging_base & 3) == 0 &&
               (l.cull_staging_base & 3) == 0 &&
               (l.shading_rate_staging_base & 3) == 0,
            "mask %u: unaligned base", mask);
      CHECK((l.staging_end & 7) == 0, "mask %u: 0x2c not align8", mask);
      CHECK((l.staging_limit & 63) == 0, "mask %u: 0x30 not align64", mask);

      /* The rate region's 4*max_prims payload fits below 0x2c when the shader
       * writes it. (Its +7 is packing slack, and the vendor's align8 can floor
       * that away -- 0x9adc4c and w9,w10,#0xfffffff8 -- so the payload, not the
       * slack, is the invariant; with no rate output only the 4-byte pad
       * remains, which align8 may also floor.) */
      if (pv & (UINT64_C(1) << VARYING_SLOT_PRIMITIVE_SHADING_RATE)) {
         CHECK(l.shading_rate_staging_base + 4 * l.max_prims <= l.staging_end,
               "mask %u: rate region past 0x2c", mask);
      } else {
         CHECK(l.shading_rate_staging_base == l.staging_end,
               "mask %u: empty rate region moved 0x2c", mask);
      }
      /* 0x30 is the align64 of 0x2c + 0x47, so it always covers 0x2c and stays
       * within one 64-byte block of it. */
      CHECK(l.staging_limit >= l.staging_end &&
               l.staging_limit - l.staging_end <= 0x7f,
            "mask %u: limit 0x%x vs end 0x%x", mask, l.staging_limit,
            l.staging_end);
   }

   /* The chain only ORs 0x3f into output_base (0x9adbcc orr w14,w14,#0x3f), so
    * its low six bits cannot reach layout[0x14]: the pre-mask value and the
    * masked one produce the same chain. */
   struct tu_mesh_shader_layout raw;
   tu_mesh_layout_init(&raw);
   raw.max_vertices = 32;
   raw.max_prims = 8;
   raw.output_base = 0x103f;   /* same 64-byte block, low bits set */
   tu_mesh_layout_fill_regions(&raw, 48, 64, all, 0);

   tu_mesh_layout_init(&l);
   l.max_vertices = 32;
   l.max_prims = 8;
   l.output_base = 0x1000;
   tu_mesh_layout_fill_regions(&l, 48, 64, all, 0);
   CHECK(raw.primitive_region_base == l.primitive_region_base &&
            raw.staging_limit == l.staging_limit,
         "output_base low bits leaked into the chain");
}

int
main(void)
{
   struct tu_mesh_shader_layout layout;
   struct tu_mesh_output_usage usage;

   tu_mesh_layout_init(&layout);

   /* Small mesh shader: Position (vec4), PointSize (float), VAR0 (vec4),
    * VAR1 (vec4), VAR2 (vec2, should get no mesh-table entry), and per-prim
    * POS + VAR0 + PSIZ. */
   memset(&usage, 0, sizeof(usage));
   usage.per_vertex_used[VARYING_SLOT_POS] = 1;
   usage.per_vertex_comps[VARYING_SLOT_POS] = 4;
   usage.per_vertex_used[VARYING_SLOT_PSIZ] = 1;
   usage.per_vertex_comps[VARYING_SLOT_PSIZ] = 1;
   usage.per_vertex_used[VARYING_SLOT_VAR0] = 1;
   usage.per_vertex_comps[VARYING_SLOT_VAR0] = 4;
   usage.per_vertex_used[VARYING_SLOT_VAR1] = 1;
   usage.per_vertex_comps[VARYING_SLOT_VAR1] = 4;
   usage.per_vertex_used[VARYING_SLOT_VAR2] = 1;
   usage.per_vertex_comps[VARYING_SLOT_VAR2] = 2;

   usage.per_primitive_used[VARYING_SLOT_POS] = 1;
   usage.per_primitive_comps[VARYING_SLOT_POS] = 4;
   usage.per_primitive_used[VARYING_SLOT_PSIZ] = 1;
   usage.per_primitive_comps[VARYING_SLOT_PSIZ] = 1;
   usage.per_primitive_used[VARYING_SLOT_VAR0] = 1;
   usage.per_primitive_comps[VARYING_SLOT_VAR0] = 4;

   /* Precondition: init() leaves both tables at 0xffff. */
   for (unsigned i = 0; i < 64; i++) {
      CHECK(layout.output_offset[i] == 0xffff,
            "mesh[%u] = 0x%x before fill", i, layout.output_offset[i]);
      CHECK(layout.task_output_offset[i] == 0xffff,
            "task[%u] = 0x%x before fill", i, layout.task_output_offset[i]);
   }

   const struct tu_mesh_table_size size =
      tu_mesh_layout_fill_output_offsets(&layout, &usage);
   dump("mesh", &layout, false);
   dump("task", &layout, true);

   /* The two totals the region chain consumes as record strides: four 16-byte
    * slots + PointSize's 4, and 16 + 16 + 4 for the task table. */
   CHECK(size.per_vertex == 52, "per-vertex stride = %u", size.per_vertex);
   CHECK(size.per_primitive == 36, "per-primitive stride = %u",
         size.per_primitive);

   /* Empty shader: both strides are zero, so the chain reserves nothing.
    * (Separate layout: the fill writes the tables.) */
   struct tu_mesh_output_usage empty;
   struct tu_mesh_shader_layout empty_layout;

   memset(&empty, 0, sizeof(empty));
   tu_mesh_layout_init(&empty_layout);
   const struct tu_mesh_table_size empty_size =
      tu_mesh_layout_fill_output_offsets(&empty_layout, &empty);
   CHECK(empty_size.per_vertex == 0 && empty_size.per_primitive == 0,
         "empty strides %u/%u", empty_size.per_vertex,
         empty_size.per_primitive);

   /* Mesh table: VAR0 then VAR1 (16-byte slots), then POS, then PSIZ (+4). */
   CHECK(layout.output_offset[VARYING_SLOT_VAR0] == 0, "mesh VAR0");
   CHECK(layout.output_offset[VARYING_SLOT_VAR1] == 16, "mesh VAR1");
   CHECK(layout.output_offset[VARYING_SLOT_POS] == 32, "mesh POS");
   CHECK(layout.output_offset[VARYING_SLOT_PSIZ] == 48, "mesh PSIZ");
   /* The vendor only gives sub-vec4 user varyings a mesh slot in the dedup arm
    * (0x9ada8c accepts comps 0 or 4), which needs cross-stage linkage. */
   CHECK(layout.output_offset[VARYING_SLOT_VAR2] == 0xffff, "mesh VAR2 unused");

   /* Task table: vec4 user varyings first, then everything else by
    * 4 * components. */
   CHECK(layout.task_output_offset[VARYING_SLOT_VAR0] == 0, "task VAR0");
   CHECK(layout.task_output_offset[VARYING_SLOT_POS] == 16, "task POS");
   CHECK(layout.task_output_offset[VARYING_SLOT_PSIZ] == 32, "task PSIZ");

   /* No entry is 0xffff for a location the shader uses, and every entry is a
    * real byte offset well inside the 16-bit range. */
   for (unsigned i = 0; i < 64; i++) {
      CHECK(layout.output_offset[i] == 0xffff ||
            layout.output_offset[i] < 0x1000,
            "mesh[%u] out of range (%u)", i, layout.output_offset[i]);
      CHECK(layout.task_output_offset[i] == 0xffff ||
            layout.task_output_offset[i] < 0x1000,
            "task[%u] out of range (%u)", i, layout.task_output_offset[i]);
   }

   /* Monotone, non-overlapping packing in the order the vendor emits. */
   const unsigned mesh_order[] = {VARYING_SLOT_VAR0, VARYING_SLOT_VAR1,
                                  VARYING_SLOT_POS, VARYING_SLOT_PSIZ};
   for (unsigned i = 1; i < sizeof(mesh_order) / sizeof(mesh_order[0]); i++) {
      CHECK(layout.output_offset[mesh_order[i]] >
               layout.output_offset[mesh_order[i - 1]],
            "mesh offsets not increasing at %u", mesh_order[i]);
   }

   const unsigned task_order[] = {VARYING_SLOT_VAR0, VARYING_SLOT_POS,
                                  VARYING_SLOT_PSIZ};
   for (unsigned i = 1; i < sizeof(task_order) / sizeof(task_order[0]); i++) {
      CHECK(layout.task_output_offset[task_order[i]] >=
               layout.task_output_offset[task_order[i - 1]],
            "task offsets not monotone at %u", task_order[i]);
   }

   /* A shader with no outputs at all must leave both tables alone. */
   memset(&usage, 0, sizeof(usage));
   tu_mesh_layout_init(&layout);
   tu_mesh_layout_fill_output_offsets(&layout, &usage);
   for (unsigned i = 0; i < 64; i++) {
      CHECK(layout.output_offset[i] == 0xffff, "empty mesh[%u]", i);
      CHECK(layout.task_output_offset[i] == 0xffff, "empty task[%u]", i);
   }

   /* The staging-base chain, layout[0x10..0x30]. */
   check_staging_chain();

   /* The four output arms' address arithmetic. */
   check_aqe_output_arms();

   printf(failures ? "RESULT: %d failure(s)\n" : "RESULT: OK\n", failures);
   return failures ? 1 : 0;
}
