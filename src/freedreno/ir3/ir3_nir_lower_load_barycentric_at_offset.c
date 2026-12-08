/*
 * Copyright © 2019 Google, Inc.
 * SPDX-License-Identifier: MIT
 */

#include "compiler/nir/nir_builder.h"
#include "ir3_nir.h"

/**
 * This pass lowers load_barycentric_at_offset to dsx.3d/dsy.3d and alu
 * instructions.
 */

static nir_def *
ir3_nir_lower_load_barycentric_at_offset_instr(nir_builder *b, nir_instr *instr,
                                               void *data)
{
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   enum glsl_interp_mode interp_mode = nir_intrinsic_interp_mode(intr);

#define chan(var, c) nir_channel(b, var, c)

   nir_def *off = intr->src[0].ssa;
   /* note: at_offset is defined to be relative to the center of the pixel */
   nir_def *ij = nir_load_barycentric_pixel(b, 32, .interp_mode = interp_mode);

   /* Need helper invocations for our ddx/ddys to work. */
   if (b->shader->info.stage == MESA_SHADER_FRAGMENT)
      b->shader->info.fs.needs_coarse_quad_helper_invocations = true;

   if (interp_mode != INTERP_MODE_SMOOTH) {
      /* Offset our pixel center ij by the offset argument (units of pixels)
       * times the derivatives of ij in screen space.
       */
      nir_def *new_ij = ij;
      new_ij = nir_fmad(b, chan(off, 0), nir_ddx(b, ij), new_ij);
      new_ij = nir_fmad(b, chan(off, 1), nir_ddy(b, ij), new_ij);

      return new_ij;
   } else {
      nir_def *center_w = nir_frcp(b, nir_load_persp_center_rhw_ir3(b, 32));

      /* scaled ij -- ij comes in multiplied by by 1/center_w so multiply that
       * back out, plus add center_w as the 3rd component for taking the
       * derivatives.
       *
       * We actually suspect that we should be using rhw here instead of center_w,
       * but no tests seem to distinguish between the two.
       */
      nir_def *sij =
         nir_vec3(b, nir_fmul(b, chan(ij, 0), center_w), nir_fmul(b, chan(ij, 1), center_w), center_w);

      /* Get the offset value from pixel center for ij, and also for w. */
      nir_def *pos = sij;
      pos = nir_fmad(b, chan(off, 0), nir_ddx(b, sij), pos);
      pos = nir_fmad(b, chan(off, 1), nir_ddy(b, sij), pos);

      /* convert back into screen space, dividing by the offset 1/w */
      return nir_fmul(b, nir_trim_vector(b, pos, 2),
                      nir_frcp(b, chan(pos, 2)));
   }
}

static bool
ir3_nir_lower_load_barycentric_at_offset_filter(const nir_instr *instr,
                                                const void *data)
{
   return (instr->type == nir_instr_type_intrinsic &&
           nir_instr_as_intrinsic(instr)->intrinsic ==
              nir_intrinsic_load_barycentric_at_offset);
}

bool
ir3_nir_lower_load_barycentric_at_offset(nir_shader *shader)
{
   assert(shader->info.stage == MESA_SHADER_FRAGMENT);

   return nir_shader_lower_instructions(
      shader, ir3_nir_lower_load_barycentric_at_offset_filter,
      ir3_nir_lower_load_barycentric_at_offset_instr, NULL);
}

/**
 * load_barycentric_coord_at_offset is the coordinate triple (i, j, 1 - i - j)
 * at an offset from the pixel center, as opposed to the value interpolated
 * there.  The coordinates are already in the space interpolation happens in,
 * so the offset is the derivative walk alone - no perspective correction like
 * the value variant needs.
 */
static nir_def *
ir3_nir_lower_barycentric_coord_at_offset_instr(nir_builder *b, nir_instr *instr,
                                               void *data)
{
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   enum glsl_interp_mode interp_mode = nir_intrinsic_interp_mode(intr);

#define chan(var, c) nir_channel(b, var, c)

   nir_def *off = intr->src[0].ssa;
   nir_def *bary = nir_load_barycentric_coord_pixel(b, 32, .interp_mode = interp_mode);

   /* Need helper invocations for our ddx/ddys to work. */
   if (b->shader->info.stage == MESA_SHADER_FRAGMENT)
      b->shader->info.fs.needs_coarse_quad_helper_invocations = true;

   nir_def *new_bary = bary;
   new_bary = nir_fmad(b, chan(off, 0), nir_ddx(b, bary), new_bary);
   new_bary = nir_fmad(b, chan(off, 1), nir_ddy(b, bary), new_bary);

   return new_bary;
}

static bool
ir3_nir_lower_barycentric_coord_at_offset_filter(const nir_instr *instr,
                                                const void *data)
{
   return (instr->type == nir_instr_type_intrinsic &&
           nir_instr_as_intrinsic(instr)->intrinsic ==
              nir_intrinsic_load_barycentric_coord_at_offset);
}

bool
ir3_nir_lower_barycentric_coord_at_offset(nir_shader *shader)
{
   assert(shader->info.stage == MESA_SHADER_FRAGMENT);

   return nir_shader_lower_instructions(
      shader, ir3_nir_lower_barycentric_coord_at_offset_filter,
      ir3_nir_lower_barycentric_coord_at_offset_instr, NULL);
}

/**
 * load_barycentric_coord_{pixel,centroid,sample} is the coordinate triple
 * (i, j, 1 - i - j) at the interpolation location the mode names, and it is the
 * same space the two-component load_barycentric_* form returns -- the one the
 * at_offset lowering above walks with plain derivatives.
 *
 * The order is not the pair followed by its complement.  The interpolator forms
 * a value as (1 - i - j) * v0 + i * v1 + j * v2, so the coordinates belong to
 * the vertices as (w0, w1, w2) = (1 - i - j, i, j) -- the *third* weight is the
 * derived one, and it is the one that goes first.  Measured on an Adreno 830
 * over 1222 pixels of a known triangle: with the pair emitted first, every
 * pixel's channel order was exactly (w1, w2, w0), max error 8.8e-05.
 *
 * This is the lowering that VK_KHR_fragment_shader_barycentric is built on:
 * gl_BaryCoordEXT becomes nir_load_barycentric_coord_pixel in
 * nir_lower_system_values, and without a case for it here the intrinsic reaches
 * ir3, which has none either.
 */
static nir_def *
ir3_nir_lower_barycentric_coord_instr(nir_builder *b, nir_instr *instr,
                                      void *data)
{
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   enum glsl_interp_mode interp_mode = nir_intrinsic_interp_mode(intr);

   nir_def *ij;
   switch (intr->intrinsic) {
   case nir_intrinsic_load_barycentric_coord_pixel:
      ij = nir_load_barycentric_pixel(b, 32, .interp_mode = interp_mode);
      break;
   case nir_intrinsic_load_barycentric_coord_centroid:
      ij = nir_load_barycentric_centroid(b, 32, .interp_mode = interp_mode);
      break;
   case nir_intrinsic_load_barycentric_coord_sample:
      ij = nir_load_barycentric_sample(b, 32, .interp_mode = interp_mode);
      break;
   default:
      UNREACHABLE("not a coordinate load");
   }

   nir_def *one = nir_imm_float(b, 1.0f);

   return nir_vec3(b, nir_fsub(b, one, nir_fadd(b, nir_channel(b, ij, 0),
                                                nir_channel(b, ij, 1))),
                   nir_channel(b, ij, 0), nir_channel(b, ij, 1));
}

static bool
ir3_nir_lower_barycentric_coord_filter(const nir_instr *instr, const void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   switch (nir_instr_as_intrinsic(instr)->intrinsic) {
   case nir_intrinsic_load_barycentric_coord_pixel:
   case nir_intrinsic_load_barycentric_coord_centroid:
   case nir_intrinsic_load_barycentric_coord_sample:
      return true;
   default:
      return false;
   }
}

bool
ir3_nir_lower_barycentric_coord(nir_shader *shader)
{
   assert(shader->info.stage == MESA_SHADER_FRAGMENT);

   return nir_shader_lower_instructions(
      shader, ir3_nir_lower_barycentric_coord_filter,
      ir3_nir_lower_barycentric_coord_instr, NULL);
}

/**
 * Interpolation at a sample index has no direct hardware form here: the
 * interpolator has one location per mode, not one per sample.  A sample
 * position is an offset from the pixel centre, though, which is exactly what
 * the at_offset lowerings take, so both variants become the at_offset one and
 * are handled from there.  ir3_nir_lower_load_sample_pos has already turned
 * the sample position into a screen-space offset by this point.
 */
static nir_def *
ir3_nir_lower_at_sample_common(nir_builder *b, nir_instr *instr,
                               nir_intrinsic_op at_offset_op)
{
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
   enum glsl_interp_mode interp_mode = nir_intrinsic_interp_mode(intr);

   nir_def *pos = nir_load_sample_pos_from_id(b, 32, intr->src[0].ssa);
   nir_def *off = nir_fsub(b, pos, nir_imm_vec2(b, 0.5f, 0.5f));

   nir_intrinsic_instr *new_intr =
      nir_intrinsic_instr_create(b->shader, at_offset_op);
   new_intr->num_components = 0;
   new_intr->src[0] = nir_src_for_ssa(off);
   nir_intrinsic_set_interp_mode(new_intr, interp_mode);
   nir_def_init(&new_intr->instr, &new_intr->def, 3, 32);
   nir_builder_instr_insert(b, &new_intr->instr);

   return &new_intr->def;
}

static nir_def *
ir3_nir_lower_barycentric_at_sample_instr(nir_builder *b, nir_instr *instr,
                                          void *data)
{
   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

   const nir_intrinsic_op at_offset_op =
      intr->intrinsic == nir_intrinsic_load_barycentric_at_sample
         ? nir_intrinsic_load_barycentric_at_offset
         : nir_intrinsic_load_barycentric_coord_at_offset;

   return ir3_nir_lower_at_sample_common(b, instr, at_offset_op);
}

static bool
ir3_nir_lower_barycentric_at_sample_filter(const nir_instr *instr,
                                           const void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   switch (nir_instr_as_intrinsic(instr)->intrinsic) {
   case nir_intrinsic_load_barycentric_at_sample:
   case nir_intrinsic_load_barycentric_coord_at_sample:
      return true;
   default:
      return false;
   }
}

bool
ir3_nir_lower_barycentric_at_sample(nir_shader *shader)
{
   assert(shader->info.stage == MESA_SHADER_FRAGMENT);

   return nir_shader_lower_instructions(
      shader, ir3_nir_lower_barycentric_at_sample_filter,
      ir3_nir_lower_barycentric_at_sample_instr, NULL);
}
