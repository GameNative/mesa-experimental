/*
 * Copyright © 2026 GameNative
 * SPDX-License-Identifier: MIT
 */

/**
 * tu_nir_lower_cooperative_matrix(): scalar lowering of VK_KHR_cooperative_matrix.
 *
 * The vendor driver implements cooperative matrices with a NIR pass that
 * translates every cmat variable to a per-invocation value and then rewrites
 * each cmat intrinsic against a hardware lane layout.  ir3 has no matrix
 * hardware, so this pass takes the other route: each cooperative matrix becomes
 * a shared-memory array of rows * cols elements, and the element mapping is
 * defined here, once, and every other intrinsic is written against it.
 *
 * The mapping: element k of a rows x cols matrix is owned by invocation
 * (k % subgroup_size), at slot (k / subgroup_size).  k runs row-major, so
 * (row, col) = (k / cols, k % cols).  Nothing about this depends on lane
 * layouts, which is the point.
 *
 * The element count must be a multiple of the subgroup size, which the
 * advertised surface (M = 64) always satisfies for the subgroup sizes ir3 runs.
 *
 * Lowered so far: cmat_length, cmat_get_coordinate, cmat_load, cmat_store,
 * cmat_construct, cmat_extract, cmat_insert, cmat_copy, cmat_transpose,
 * cmat_muladd, cmat_convert, cmat_unary_op, cmat_binary_op, the cmat_call
 * reduces, per-element ops and tensor load/store.
 *
 * The extension is not advertised yet, pending testing of this whole set.
 */

#include "nir.h"
#include "nir_builder.h"
#include "tu_shader.h"
#include "util/hash_table.h"

static unsigned
cmat_element_count(struct glsl_cmat_description desc)
{
   return desc.rows * desc.cols;
}

/* Number of elements one invocation owns.  Uniform across the subgroup, as the
 * length of a cooperative matrix type is required to be. */
static unsigned
cmat_local_count(struct glsl_cmat_description desc, unsigned subgroup_size)
{
   assert(cmat_element_count(desc) % subgroup_size == 0);
   return cmat_element_count(desc) / subgroup_size;
}

static bool
type_contains_cmat(const struct glsl_type *type)
{
   if (glsl_type_is_cmat(type))
      return true;

   if (glsl_type_is_array(type))
      return type_contains_cmat(glsl_get_array_element(type));

   if (glsl_type_is_struct(type)) {
      unsigned num_fields = glsl_get_length(type);
      for (unsigned i = 0; i < num_fields; ++i) {
         if (type_contains_cmat(glsl_get_struct_field(type, i)))
            return true;
      }
   }

   return false;
}

/* A cooperative matrix lives in shared memory as a flat array of its element
 * type; every other type is left alone.  Arrays and structs containing
 * matrices are translated structurally so the deref types stay consistent.
 */
static const struct glsl_type *
translate_cmat_type(const struct glsl_type *type, struct hash_table *type_map)
{
   if (!type_contains_cmat(type))
      return type;

   struct hash_entry *entry = _mesa_hash_table_search(type_map, type);
   if (entry)
      return (const struct glsl_type *)entry->data;

   const struct glsl_type *ret;

   if (glsl_type_is_cmat(type)) {
      struct glsl_cmat_description desc = *glsl_get_cmat_description(type);
      ret = glsl_array_type(glsl_scalar_type((enum glsl_base_type)desc.element_type),
                            cmat_element_count(desc), 0);
   } else if (glsl_type_is_array(type)) {
      const struct glsl_type *elem = glsl_get_array_element(type);
      const struct glsl_type *new_elem = translate_cmat_type(elem, type_map);

      ret = new_elem == elem
               ? type
               : glsl_array_type(new_elem, glsl_get_length(type),
                                 glsl_get_explicit_stride(type));
   } else {
      assert(glsl_type_is_struct(type));

      unsigned num_fields = glsl_get_length(type);
      struct glsl_struct_field *fields =
         (struct glsl_struct_field *)calloc(num_fields, sizeof(struct glsl_struct_field));

      for (unsigned i = 0; i < num_fields; ++i) {
         fields[i] = *glsl_get_struct_field_data(type, i);
         fields[i].type = translate_cmat_type(fields[i].type, type_map);
      }

      ret = glsl_struct_type(fields, num_fields, glsl_get_type_name(type),
                             glsl_struct_type_is_packed(type));
      free(fields);
   }

   _mesa_hash_table_insert(type_map, type, (void *)ret);
   return ret;
}

static bool
lower_cmat_length(nir_builder *b, nir_intrinsic_instr *intr,
                  struct glsl_cmat_description desc, unsigned subgroup_size)
{
   /* nir_def_replace() removes the producing instruction itself.  Removing it
    * a second time doubly-unlinks its sources and corrupts the use list, which
    * later crashes inside nir_instr_remove_v() on an unrelated instruction.
    */
   nir_def_replace(&intr->def,
                   nir_imm_int(b, cmat_local_count(desc, subgroup_size)));
   return true;
}

static bool
lower_cmat_get_coordinate(nir_builder *b, nir_intrinsic_instr *intr,
                          struct glsl_cmat_description desc,
                          unsigned subgroup_size)
{
   nir_def *index = intr->src[0].ssa;

   /* `index` is the element index, the same convention cmat_extract uses: the
    * shaders stride their own loops by the subgroup size, so adding lane
    * ownership here again addresses an element a different lane owns.
    */
   (void) subgroup_size;

   /* desc.rows/cols are the logical dimensions of the matrix operand (M x K for
    * an A operand, K x N for B, M x N for C), so the coordinate comes straight
    * out of the flattened index and no transposition applies here.
    */
   nir_def *row = nir_udiv_imm(b, index, desc.cols);
   nir_def *col = nir_umod_imm(b, index, desc.cols);

   nir_def_replace(&intr->def, nir_vec2(b, row, col));
   return true;
}

/* The memory side is indexed in elements, with the row stride supplied by the
 * intrinsic (in elements, as vtn leaves it).  This assumes the memory deref can
 * be cast to a scalar element deref, which holds for the compute shaders that
 * use cooperative load/store today.
 */
static bool
lower_cmat_load_store(nir_builder *b, nir_intrinsic_instr *intr,
                      struct glsl_cmat_description desc,
                      unsigned subgroup_size)
{
   const bool is_load = intr->intrinsic == nir_intrinsic_cmat_load;

   nir_deref_instr *cmat_deref = nir_src_as_deref(intr->src[!is_load]);
   nir_deref_instr *mem_deref = nir_src_as_deref(intr->src[is_load]);
   nir_def *stride = intr->src[2].ssa;

   const enum glsl_matrix_layout layout = nir_intrinsic_matrix_layout(intr);
   const bool transposed = layout == GLSL_MATRIX_LAYOUT_COLUMN_MAJOR;

   const struct glsl_type *elem_type =
      glsl_scalar_type((enum glsl_base_type)desc.element_type);
   nir_deref_instr *elem_deref =
      nir_build_deref_cast(b, &mem_deref->def, mem_deref->modes, elem_type,
                           glsl_get_bit_size(elem_type) / 8);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = nir_iadd(b, lane, nir_imm_int(b, i * subgroup_size));

      nir_def *row = nir_udiv_imm(b, k, desc.cols);
      nir_def *col = nir_umod_imm(b, k, desc.cols);

      if (transposed) {
         nir_def *tmp = row;
         row = col;
         col = tmp;
      }

      nir_def *mem_idx = nir_iadd(b, nir_imul(b, row, stride), col);
      nir_deref_instr *mem_elem =
         nir_build_deref_ptr_as_array(b, elem_deref, mem_idx);
      nir_deref_instr *mat_elem = nir_build_deref_array(b, cmat_deref, k);

      nir_def *val = nir_load_deref(b, is_load ? mem_elem : mat_elem);
      nir_store_deref(b, is_load ? mat_elem : mem_elem, val, UINT32_MAX);
   }

   nir_instr_remove(&intr->instr);
   return true;
}

/* Element access on the shared array.  k is the flat element index, and an
 * invocation only ever touches the slots it owns, so none of these need a
 * barrier; the ops that read other invocations' elements (transpose, muladd)
 * add one themselves.
 */
static nir_def *
cmat_load_element(nir_builder *b, nir_deref_instr *array, nir_def *k)
{
   return nir_load_deref(b, nir_build_deref_array(b, array, k));
}

static void
cmat_store_element(nir_builder *b, nir_deref_instr *array, nir_def *k,
                   nir_def *value)
{
   nir_store_deref(b, nir_build_deref_array(b, array, k), value, UINT32_MAX);
}

static nir_def *
owned_element_index(nir_builder *b, nir_def *lane, unsigned i,
                    unsigned subgroup_size)
{
   return nir_iadd(b, lane, nir_imm_int(b, i * subgroup_size));
}

static bool
lower_cmat_construct(nir_builder *b, nir_intrinsic_instr *intr,
                     struct glsl_cmat_description desc, unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_def *element = intr->src[1].ssa;
   nir_def *lane = nir_load_subgroup_invocation(b);

   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      cmat_store_element(b, dst, owned_element_index(b, lane, i, subgroup_size),
                         element);
   }

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
lower_cmat_extract(nir_builder *b, nir_intrinsic_instr *intr,
                   struct glsl_cmat_description desc, unsigned subgroup_size)
{
   nir_deref_instr *src = nir_src_as_deref(intr->src[0]);
   nir_def *index = intr->src[1].ssa;

   /* `index` is the element index the shader asked for, not a per-lane
    * iteration count.  Applying the ownership formula here a second time made
    * every lane read lane + 64*index instead of index -- an element a different
    * lane owns -- so a matrix read back through this path came out permuted,
    * each element shifted by 64 times its own low bits.
    */
   (void) subgroup_size;

   nir_def_replace(&intr->def, cmat_load_element(b, src, index));
   return true;
}

static bool
lower_cmat_insert(nir_builder *b, nir_intrinsic_instr *intr,
                  struct glsl_cmat_description desc, unsigned subgroup_size)
{
   /* The operand order is the one nir_cmat_insert() builds and both the radv
    * and lavapipe lowerings read: (dst, element, src matrix, index).  This
    * pass had src[1] as the index and src[2] as the value, so it dropped the
    * source matrix entirely and stored a *deref* as if it were a value -- after
    * explicit-IO lowering that deref is the shared address constant, and the
    * matrix was left holding address bits instead of elements.
    */
   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_def *value = intr->src[1].ssa;
   nir_deref_instr *src = nir_src_as_deref(intr->src[2]);
   nir_def *index = intr->src[3].ssa;

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);

      /* The result is the source matrix with one element replaced, so every
       * element is copied and the one whose linear index matches takes the new
       * value.  Exactly one (lane, i) pair owns each index, so the replace is
       * single-writer.
       */
      nir_def *v = nir_bcsel(b, nir_ieq(b, k, index), value,
                             cmat_load_element(b, src, k));
      cmat_store_element(b, dst, k, v);
   }

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
lower_cmat_copy(nir_builder *b, nir_intrinsic_instr *intr,
                struct glsl_cmat_description desc, unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_deref_instr *src = nir_src_as_deref(intr->src[1]);
   nir_def *lane = nir_load_subgroup_invocation(b);

   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      cmat_store_element(b, dst, k, cmat_load_element(b, src, k));
   }

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
cmat_desc_for(struct hash_table *desc_map, nir_def *deref_def,
              struct glsl_cmat_description *out)
{
   /* The map is keyed by the *deref instruction*, not by its result def: those
    * are different pointers, and searching with the def missed every entry, so
    * each intrinsic looked up this way was silently skipped and survived to
    * ir3, which has no case for it.
    */
   nir_instr *instr = nir_def_instr(deref_def);
   if (instr == NULL || instr->type != nir_instr_type_deref)
      return false;

   struct hash_entry *entry = _mesa_hash_table_search(desc_map, instr);
   if (entry == NULL)
      return false;

   *out = *(struct glsl_cmat_description *)entry->data;
   return true;
}

/* Widen an operand to the accumulator type of the destination.  The advertised
 * surface only has f16/f32 and 8-bit integer inputs, so this is the whole set.
 */
static nir_def *
widen_for_accumulate(nir_builder *b, nir_def *v, enum glsl_base_type from,
                     enum glsl_base_type to)
{
   if (from == to)
      return v;

   switch (from) {
   case GLSL_TYPE_FLOAT16:
      return nir_f2f32(b, v);
   case GLSL_TYPE_INT8:
      return nir_i2i32(b, v);
   case GLSL_TYPE_UINT8:
      return nir_u2u32(b, v);
   default:
      return v;
   }
}

static bool
lower_cmat_transpose(nir_builder *b, nir_intrinsic_instr *intr,
                     struct glsl_cmat_description dst_desc,
                     struct glsl_cmat_description src_desc,
                     unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_deref_instr *src = nir_src_as_deref(intr->src[1]);
   nir_def *lane = nir_load_subgroup_invocation(b);

   /* Every invocation writes its own elements but reads someone else's, so the
    * writes that came before have to be visible here, and ours visible after.
    */
   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   const unsigned length = cmat_local_count(dst_desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *row = nir_udiv_imm(b, k, dst_desc.cols);
      nir_def *col = nir_umod_imm(b, k, dst_desc.cols);

      /* dst[row][col] = src[col][row] */
      nir_def *src_k = nir_iadd(b, nir_imul_imm(b, col, src_desc.cols), row);
      cmat_store_element(b, dst, k, cmat_load_element(b, src, src_k));
   }

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
lower_cmat_muladd(nir_builder *b, nir_intrinsic_instr *intr,
                  struct glsl_cmat_description dst_desc,
                  struct glsl_cmat_description a_desc,
                  struct glsl_cmat_description b_desc,
                  unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_deref_instr *a = nir_src_as_deref(intr->src[1]);
   nir_deref_instr *bmat = nir_src_as_deref(intr->src[2]);
   nir_deref_instr *c = nir_src_as_deref(intr->src[3]);

   /* The accumulator type is the destination element type.  Saturating
    * accumulation is a separate behaviour and is not implemented yet.
    */
   assert(!nir_intrinsic_saturate(intr));

   const enum glsl_base_type acc_type =
      (enum glsl_base_type)dst_desc.element_type;
   const bool is_float = acc_type == GLSL_TYPE_FLOAT;
   const unsigned K = a_desc.cols;

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(dst_desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *row = nir_udiv_imm(b, k, dst_desc.cols);
      nir_def *col = nir_umod_imm(b, k, dst_desc.cols);

      nir_def *accum = cmat_load_element(b, c, k);

      for (unsigned kk = 0; kk < K; ++kk) {
         nir_def *a_k = nir_iadd(b, nir_imul_imm(b, row, K), nir_imm_int(b, kk));
         nir_def *b_k = nir_iadd(b, nir_imul_imm(b, col, 1),
                                 nir_imul_imm(b, nir_imm_int(b, kk), b_desc.cols));

         nir_def *a_v = widen_for_accumulate(b, cmat_load_element(b, a, a_k),
                                             (enum glsl_base_type)a_desc.element_type,
                                             acc_type);
         nir_def *b_v = widen_for_accumulate(b, cmat_load_element(b, bmat, b_k),
                                             (enum glsl_base_type)b_desc.element_type,
                                             acc_type);

         nir_def *prod = is_float ? nir_fmul(b, a_v, b_v) : nir_imul(b, a_v, b_v);
         accum = is_float ? nir_fadd(b, accum, prod) : nir_iadd(b, accum, prod);
      }

      cmat_store_element(b, dst, k, accum);
   }

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_instr_remove(&intr->instr);
   return true;
}

static nir_def *
convert_element(nir_builder *b, nir_def *v, enum glsl_base_type from,
                enum glsl_base_type to)
{
   if (from == to)
      return v;

   switch (to) {
   case GLSL_TYPE_FLOAT:
      return from == GLSL_TYPE_FLOAT16 ? nir_f2f32(b, v) : nir_i2f32(b, v);
   case GLSL_TYPE_FLOAT16:
      return nir_f2f16(b, v);
   case GLSL_TYPE_INT:
      if (from == GLSL_TYPE_FLOAT || from == GLSL_TYPE_FLOAT16)
         return nir_f2i32(b, v);
      return nir_i2i32(b, v);
   case GLSL_TYPE_UINT:
      if (from == GLSL_TYPE_FLOAT || from == GLSL_TYPE_FLOAT16)
         return nir_f2u32(b, v);
      return nir_u2u32(b, v);
   default:
      return v;
   }
}

static bool
lower_cmat_convert(nir_builder *b, nir_intrinsic_instr *intr,
                   struct glsl_cmat_description dst_desc,
                   struct glsl_cmat_description src_desc,
                   unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_deref_instr *src = nir_src_as_deref(intr->src[1]);
   nir_def *lane = nir_load_subgroup_invocation(b);

   const unsigned length = cmat_local_count(dst_desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *v = cmat_load_element(b, src, k);

      v = convert_element(b, v, (enum glsl_base_type)src_desc.element_type,
                          (enum glsl_base_type)dst_desc.element_type);

      cmat_store_element(b, dst, k, v);
   }

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
lower_cmat_alu(nir_builder *b, nir_intrinsic_instr *intr,
               struct glsl_cmat_description desc, unsigned subgroup_size)
{
   const nir_op op = nir_intrinsic_alu_op(intr);
   const unsigned num_operands = intr->intrinsic == nir_intrinsic_cmat_unary_op ? 1 : 2;

   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_deref_instr *src0 = nir_src_as_deref(intr->src[1]);
   nir_deref_instr *src1 = num_operands > 1 ? nir_src_as_deref(intr->src[2]) : NULL;
   nir_def *lane = nir_load_subgroup_invocation(b);

   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *a = cmat_load_element(b, src0, k);

      nir_def *r = num_operands > 1
                      ? nir_build_alu2(b, op, a, cmat_load_element(b, src1, k))
                      : nir_build_alu1(b, op, a);

      cmat_store_element(b, dst, k, r);
   }

   nir_instr_remove(&intr->instr);
   return true;
}

static bool
lower_cmat_scalar_op(nir_builder *b, nir_intrinsic_instr *intr,
                     struct glsl_cmat_description desc, unsigned subgroup_size)
{
   const nir_op op = nir_intrinsic_alu_op(intr);

   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_deref_instr *mat = nir_src_as_deref(intr->src[1]);
   nir_def *scalar = intr->src[2].ssa;
   nir_def *lane = nir_load_subgroup_invocation(b);

   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *v = cmat_load_element(b, mat, k);

      cmat_store_element(b, dst, k, nir_build_alu2(b, op, v, scalar));
   }

   nir_instr_remove(&intr->instr);
   return true;
}

/* A bitcast reinterprets the same bytes, so with matching element sizes it is
 * an element copy.  Repacking (2x f16 into 1x f32, say) changes the layout and
 * is asserted away rather than half-implemented.
 */
static bool
lower_cmat_bitcast(nir_builder *b, nir_intrinsic_instr *intr,
                   struct glsl_cmat_description desc, unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(intr->src[0]);
   nir_deref_instr *src = nir_src_as_deref(intr->src[1]);
   nir_def *lane = nir_load_subgroup_invocation(b);

   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      cmat_store_element(b, dst, k,
                         nir_bitcast_vector(b, cmat_load_element(b, src, k),
                                            glsl_get_bit_size(
                                               glsl_scalar_type(
                                                  (enum glsl_base_type)
                                                     desc.element_type))));
   }

   nir_instr_remove(&intr->instr);
   return true;
}

/* OpCooperativeMatrixPerElementOpEXT: the producer leaves params[1] and
 * params[2] as constant zero and the driver fills them with the element
 * coordinate, so the callee is called as (row, col, value, extra...).
 */
static bool
lower_cmat_per_element_op(nir_builder *b, nir_cmat_call_instr *call,
                          struct hash_table *desc_map, unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(call->params[0]);
   nir_deref_instr *src = nir_src_as_deref(call->params[3]);

   struct glsl_cmat_description desc;
   if (!cmat_desc_for(desc_map, call->params[0].ssa, &desc))
      return false;

   if (call->callee->num_params < 4)
      return false;   /* a callee without (row, col, value) is not this op */

   nir_variable *ret = nir_local_variable_create(
      b->impl, glsl_scalar_type((enum glsl_base_type)desc.element_type),
      "cmat_per_element_ret");
   nir_deref_instr *ret_deref = nir_build_deref_var(b, ret);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *row = nir_udiv_imm(b, k, desc.cols);
      nir_def *col = nir_umod_imm(b, k, desc.cols);

      /* The callee's first parameter is an out pointer to the result element,
       * then the coordinate, then the value - the same shape the vendor
       * lowering builds.
       */
      nir_call_instr *call_fn = nir_call_instr_create(b->shader, call->callee);
      call_fn->params[0] = nir_src_for_ssa(&ret_deref->def);
      call_fn->params[1] = nir_src_for_ssa(row);
      call_fn->params[2] = nir_src_for_ssa(col);
      call_fn->params[3] = nir_src_for_ssa(cmat_load_element(b, src, k));

      for (unsigned j = 4; j < call->callee->num_params; ++j) {
         unsigned extra = j - 4;
         if (4 + extra < call->num_params)
            call_fn->params[j] = call->params[4 + extra];
      }

      nir_builder_instr_insert(b, &call_fn->instr);

      cmat_store_element(b, dst, k, nir_load_deref(b, ret_deref));
   }

   nir_instr_remove(&call->instr);
   return true;
}

/* The reduce callees combine two elements into one: the first parameter is an
 * out pointer, then the two operands.  Our layout has no replication across
 * lanes, so this is a plain element-wise combine of the two source matrices.
 */
static bool
lower_cmat_reduce_finish(nir_builder *b, nir_cmat_call_instr *call,
                         struct hash_table *desc_map, unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(call->params[0]);
   nir_deref_instr *src0 = nir_src_as_deref(call->params[1]);
   nir_deref_instr *src1 = nir_src_as_deref(call->params[2]);

   struct glsl_cmat_description desc;
   if (!cmat_desc_for(desc_map, call->params[1].ssa, &desc))
      return false;

   if (call->callee->num_params < 3)
      return false;

   nir_variable *ret = nir_local_variable_create(
      b->impl, glsl_scalar_type((enum glsl_base_type)desc.element_type),
      "cmat_reduce_ret");
   nir_deref_instr *ret_deref = nir_build_deref_var(b, ret);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);

      nir_call_instr *call_fn = nir_call_instr_create(b->shader, call->callee);
      call_fn->params[0] = nir_src_for_ssa(&ret_deref->def);
      call_fn->params[1] = nir_src_for_ssa(cmat_load_element(b, src0, k));
      call_fn->params[2] = nir_src_for_ssa(cmat_load_element(b, src1, k));
      nir_builder_instr_insert(b, &call_fn->instr);

      cmat_store_element(b, dst, k, nir_load_deref(b, ret_deref));
   }

   nir_instr_remove(&call->instr);
   return true;
}

/* The reduce callee folds two elements into one: out pointer, accumulator, next.
 * A COLUMN reduction folds down each column (over rows), a ROW reduction folds
 * across each row.  Our array holds every element once, so the fold reads the
 * other operands straight from shared memory instead of shuffling them between
 * lanes.
 */
static bool
lower_cmat_reduce(nir_builder *b, nir_cmat_call_instr *call,
                  struct hash_table *desc_map, unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(call->params[0]);
   nir_deref_instr *src = nir_src_as_deref(call->params[1]);

   struct glsl_cmat_description desc;
   if (!cmat_desc_for(desc_map, call->params[1].ssa, &desc))
      return false;

   if (call->callee->num_params < 3)
      return false;

   const nir_cmat_reduce flags = nir_cmat_call_reduce_flags(call);

   nir_variable *acc = nir_local_variable_create(
      b->impl, glsl_scalar_type((enum glsl_base_type)desc.element_type),
      "cmat_reduce_acc");
   nir_deref_instr *acc_deref = nir_build_deref_var(b, acc);

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *row = nir_udiv_imm(b, k, desc.cols);
      nir_def *col = nir_umod_imm(b, k, desc.cols);

      nir_store_deref(b, acc_deref, cmat_load_element(b, src, k), 1);

      const unsigned folds = (flags & NIR_CMAT_REDUCE_COLUMN) ? desc.rows
                             : (flags & NIR_CMAT_REDUCE_ROW)  ? desc.cols
                                                             : 0;

      for (unsigned j = 0; j < folds; ++j) {
         nir_def *other = (flags & NIR_CMAT_REDUCE_COLUMN)
                             ? nir_iadd(b, nir_imul_imm(b, nir_imm_int(b, j), desc.cols), col)
                             : nir_iadd(b, nir_imul_imm(b, row, desc.cols), nir_imm_int(b, j));

         nir_call_instr *call_fn = nir_call_instr_create(b->shader, call->callee);
         call_fn->params[0] = nir_src_for_ssa(&acc_deref->def);
         call_fn->params[1] = nir_src_for_ssa(nir_load_deref(b, acc_deref));
         call_fn->params[2] = nir_src_for_ssa(cmat_load_element(b, src, other));
         nir_builder_instr_insert(b, &call_fn->instr);
      }

      cmat_store_element(b, dst, k, nir_load_deref(b, acc_deref));
   }

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_instr_remove(&call->instr);
   return true;
}

/* reduce_2x2 combines four matrix fragments with the same two-operand callee
 * the other reduce forms use; with every element present once, that is a fold
 * over the four sources per owned element.
 */
static bool
lower_cmat_reduce_2x2(nir_builder *b, nir_cmat_call_instr *call,
                      struct hash_table *desc_map, unsigned subgroup_size)
{
   nir_deref_instr *dst = nir_src_as_deref(call->params[0]);

   struct glsl_cmat_description desc;
   if (!cmat_desc_for(desc_map, call->params[1].ssa, &desc))
      return false;

   if (call->callee->num_params < 3 || call->num_params < 5)
      return false;

   nir_variable *acc = nir_local_variable_create(
      b->impl, glsl_scalar_type((enum glsl_base_type)desc.element_type),
      "cmat_reduce_2x2_acc");
   nir_deref_instr *acc_deref = nir_build_deref_var(b, acc);

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);

      nir_store_deref(b, acc_deref,
                      cmat_load_element(b, nir_src_as_deref(call->params[1]), k), 1);

      for (unsigned m = 2; m <= 4; ++m) {
         nir_call_instr *call_fn = nir_call_instr_create(b->shader, call->callee);
         call_fn->params[0] = nir_src_for_ssa(&acc_deref->def);
         call_fn->params[1] = nir_src_for_ssa(nir_load_deref(b, acc_deref));
         call_fn->params[2] = nir_src_for_ssa(
            cmat_load_element(b, nir_src_as_deref(call->params[m]), k));
         nir_builder_instr_insert(b, &call_fn->instr);
      }

      cmat_store_element(b, dst, k, nir_load_deref(b, acc_deref));
   }

   nir_barrier(b, SCOPE_WORKGROUP, SCOPE_WORKGROUP, NIR_MEMORY_ACQ_REL,
               nir_var_mem_shared);

   nir_instr_remove(&call->instr);
   return true;
}

/* Tensor addressing (SPV_NV_tensor_addressing / SPV_NV_cooperative_matrix2) is
 * described entirely by the layout and view operands, so the address
 * arithmetic is nir_calc_tensor_derefs(), the portable helper the other
 * drivers share.  Only its init cannot be used as-is: nir_calc_tensor_derefs_init()
 * reads the description off the cmat deref, and this pass has already retyped
 * that deref to an array.  The identical description is on the call itself -
 * the producer stored it with nir_cmat_call_set_cmat_desc() - so it is passed
 * in here and the rest of the init mirrors the shared one.
 *
 * use_vec_decode stays false: the vector decode form decodes several
 * consecutive columns per call, which does not line up with this pass's
 * strided element ownership.
 */
static void
cmat_tensor_info_init(nir_builder *b, struct nir_calc_tensor_info *info,
                      nir_cmat_call_instr *call,
                      struct glsl_cmat_description desc)
{
   struct nir_cmat_tensor_load tensor_load = nir_cmat_call_tensor_load_info(call);
   nir_deref_instr *layout = nir_src_as_deref(call->params[2]);
   nir_tensor_clamp_mode clamp_mode =
      (nir_tensor_clamp_mode)tensor_load.layout_clamp_mode;
   const bool is_store = call->op == nir_cmat_call_op_tensor_store;
   const bool add_clamp = clamp_mode != NIR_TENSOR_CLAMP_UNDEFINED;

   info->row_imm_offset = tensor_load.split_row_index * desc.rows;
   info->col_imm_offset = tensor_load.split_col_index * desc.cols;
   info->desc = desc;
   info->cols = desc.cols;
   info->view = NULL;

   if (tensor_load.tensor_view) {
      info->view = nir_src_as_deref(call->params[3]);
      for (unsigned p = 0; p < NIR_TENSOR_VIEW_MAX_PERMUTATIONS; ++p)
         info->view_permutations[p] = tensor_load.view_permutations[p];
      info->view_has_dims = tensor_load.view_has_dims;
   }

   info->decode_fnptr = call->callee;
   info->decode_vec_fnptr = call->decode_vec_fn;

   /* A store cannot honour any other clamp mode, so it becomes a constant
    * fill, same as the shared init does.
    */
   if (is_store && clamp_mode != NIR_TENSOR_CLAMP_UNDEFINED)
      clamp_mode = NIR_TENSOR_CLAMP_CONSTANT;

   info->clamp_mode = clamp_mode;
   if (clamp_mode == NIR_TENSOR_CLAMP_CONSTANT)
      info->clamp_value = nir_load_struct_field(b, layout, NIR_TENSOR_LAYOUT_CLAMP_VALUE);
   info->offsets = nir_load_struct_field(b, layout, NIR_TENSOR_LAYOUT_OFFSET);
   info->block_sizes = nir_load_struct_field(b, layout, NIR_TENSOR_LAYOUT_BLOCKSIZE);
   info->layout_dims = add_clamp
                          ? nir_load_struct_field(b, layout, NIR_TENSOR_LAYOUT_LAYOUT_DIM)
                          : NULL;
   info->spans = nir_load_struct_field(b, layout, NIR_TENSOR_LAYOUT_SPAN);
   info->strides = nir_load_struct_field(b, layout, NIR_TENSOR_LAYOUT_STRIDE);

   if (info->view) {
      info->clip_row_offset = nir_load_struct_field(b, info->view, NIR_TENSOR_VIEW_CLIP_ROW_OFFSET);
      info->clip_col_offset = nir_load_struct_field(b, info->view, NIR_TENSOR_VIEW_CLIP_COL_OFFSET);
      info->clip_col_span = nir_load_struct_field(b, info->view, NIR_TENSOR_VIEW_CLIP_COL_SPAN);
      info->clip_row_span = nir_load_struct_field(b, info->view, NIR_TENSOR_VIEW_CLIP_ROW_SPAN);

      if (info->view_has_dims) {
         info->view_dims = nir_load_struct_field(b, info->view, NIR_TENSOR_VIEW_DIM);
         info->view_strides = nir_load_struct_field(b, info->view, NIR_TENSOR_VIEW_STRIDE);
      } else {
         info->view_dims = info->spans;
         info->view_strides = NULL;
      }
   }
}

/* Tensor load/store.  params[0] is the matrix on a load and the tensor base on
 * a store, params[1] the other way round; params[4] on a load is the matrix
 * that supplies the elements the view clips away.  Each invocation touches only
 * the elements it owns, so this needs no barrier: the matrix slots involved are
 * its own, and the layout, view clipping, clamping and decode functions are all
 * handled inside nir_calc_tensor_derefs().
 */
static bool
lower_cmat_tensor_load_store(nir_builder *b, nir_cmat_call_instr *call,
                             struct glsl_cmat_description desc,
                             unsigned subgroup_size)
{
   const bool is_load = call->op == nir_cmat_call_op_tensor_load;

   /* A decode vector function with no scalar decode function cannot be served
    * by the per-element loop below.  Leaving the call in place is louder than
    * decoding the wrong elements.
    */
   if (call->decode_vec_fn != NULL && call->callee == NULL)
      return false;

   nir_deref_instr *cmat = nir_src_as_deref(call->params[is_load ? 0 : 1]);
   nir_deref_instr *tensor = nir_src_as_deref(call->params[is_load ? 1 : 0]);
   nir_deref_instr *clip = is_load ? nir_src_as_deref(call->params[4]) : NULL;

   struct nir_calc_tensor_info info = { 0 };
   cmat_tensor_info_init(b, &info, call, desc);

   const struct glsl_type *elem_type =
      glsl_scalar_type((enum glsl_base_type)desc.element_type);
   const unsigned bits = glsl_get_bit_size(elem_type);

   nir_def *lane = nir_load_subgroup_invocation(b);
   const unsigned length = cmat_local_count(desc, subgroup_size);

   for (unsigned i = 0; i < length; ++i) {
      nir_def *k = owned_element_index(b, lane, i, subgroup_size);
      nir_def *row = nir_udiv_imm(b, k, desc.cols);
      nir_def *col = nir_umod_imm(b, k, desc.cols);

      /* Every iteration starts from the tensor base again: the helper builds a
       * fresh element deref for the address it computes.
       */
      nir_deref_instr *mem_elem = tensor;
      nir_def *decoded = nir_calc_tensor_derefs(b, &info, row, col, &mem_elem);
      nir_def *value = NULL;

      if (is_load) {
         if (info.decode_fnptr != NULL) {
            /* With a decode function the helper hands back the decoded element
             * instead of a deref to load from.
             */
            value = decoded;
         } else {
            value = nir_load_deref(b, mem_elem);
            if (info.clamp_value != NULL) {
               value = nir_bcsel(b, info.do_clamp,
                                 nir_u2uN(b, info.clamp_value, bits), value);
            }
         }
      } else {
         nir_def *src = cmat_load_element(b, cmat, k);

         if (info.clamp_value != NULL) {
            nir_if *store_if = nir_push_if(b, nir_inot(b, info.do_clamp));
            nir_store_deref(b, mem_elem, src, 1);
            nir_pop_if(b, store_if);
         } else {
            nir_store_deref(b, mem_elem, src, 1);
         }
      }

      /* The helper leaves the builder inside "this element is in the view".
       * Outside the view a load takes the clip matrix's element and a store
       * writes nothing.
       */
      if (info.clipped_if != NULL) {
         nir_push_else(b, info.clipped_if);
         nir_pop_if(b, info.clipped_if);
         if (is_load)
            value = nir_if_phi(b, value, cmat_load_element(b, clip, k));
      }

      if (is_load)
         cmat_store_element(b, cmat, k, value);
   }

   nir_instr_remove(&call->instr);
   return true;
}

static void
lower_cmat_intrinsics(nir_function_impl *impl, struct hash_table *desc_map,
                      unsigned subgroup_size, bool *progress)
{
   nir_foreach_block_reverse(block, impl) {
      nir_foreach_instr_reverse_safe(instr, block) {
         if (instr->type == nir_instr_type_cmat_call) {
            nir_cmat_call_instr *call = nir_instr_as_cmat_call(instr);
            nir_builder cb = nir_builder_at(nir_before_instr(instr));

            switch (call->op) {
            case nir_cmat_call_op_per_element_op:
               *progress |= lower_cmat_per_element_op(&cb, call, desc_map,
                                                      subgroup_size);
               break;
            case nir_cmat_call_op_reduce:
               *progress |= lower_cmat_reduce(&cb, call, desc_map, subgroup_size);
               break;
            case nir_cmat_call_op_reduce_2x2:
               *progress |= lower_cmat_reduce_2x2(&cb, call, desc_map, subgroup_size);
               break;
            case nir_cmat_call_op_reduce_finish:
               *progress |= lower_cmat_reduce_finish(&cb, call, desc_map,
                                                     subgroup_size);
               break;
            case nir_cmat_call_op_tensor_load:
            case nir_cmat_call_op_tensor_store:
               /* The producer records the matrix description on the call, and
                * that is what nir_calc_tensor_derefs() works from, so no deref
                * lookup is needed here.
                */
               *progress |= lower_cmat_tensor_load_store(
                  &cb, call, nir_cmat_call_cmat_desc(call), subgroup_size);
               break;
            default:
               break;
            }
            continue;
         }

         if (instr->type != nir_instr_type_intrinsic)
            continue;

         nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
         nir_builder b = nir_builder_at(nir_before_instr(instr));

         switch (intr->intrinsic) {
         case nir_intrinsic_cmat_length:
            *progress |= lower_cmat_length(&b, intr, nir_intrinsic_cmat_desc(intr),
                                           subgroup_size);
            break;

         case nir_intrinsic_cmat_get_coordinate:
            *progress |= lower_cmat_get_coordinate(
               &b, intr, nir_intrinsic_cmat_desc(intr), subgroup_size);
            break;

         case nir_intrinsic_cmat_load:
         case nir_intrinsic_cmat_store:
         case nir_intrinsic_cmat_construct:
         case nir_intrinsic_cmat_extract:
         case nir_intrinsic_cmat_insert:
         case nir_intrinsic_cmat_copy: {
            const bool is_store = intr->intrinsic == nir_intrinsic_cmat_store;
            const bool is_load = intr->intrinsic == nir_intrinsic_cmat_load;

            /* The matrix is at src[0] everywhere except cmat_store, where the
             * memory deref takes that slot and the matrix is at src[1].  The
             * lookup used to key on is_load, which is right for the ops that
             * follow but backwards for both load and store: the memory deref is
             * never cmat-typed, so the search missed, the `continue` below left
             * the intrinsic in place, and ir3 aborted on it.  Same shape as the
             * description-map defect this pass already had once.
             */
            struct hash_entry *entry = _mesa_hash_table_search(
               desc_map, nir_src_as_deref(intr->src[is_store ? 1 : 0]));
            if (entry == NULL)
               continue;

            const struct glsl_cmat_description desc =
               *(struct glsl_cmat_description *)entry->data;

            switch (intr->intrinsic) {
            case nir_intrinsic_cmat_load:
            case nir_intrinsic_cmat_store:
               *progress |= lower_cmat_load_store(&b, intr, desc, subgroup_size);
               break;
            case nir_intrinsic_cmat_construct:
               *progress |= lower_cmat_construct(&b, intr, desc, subgroup_size);
               break;
            case nir_intrinsic_cmat_extract:
               *progress |= lower_cmat_extract(&b, intr, desc, subgroup_size);
               break;
            case nir_intrinsic_cmat_insert:
               *progress |= lower_cmat_insert(&b, intr, desc, subgroup_size);
               break;
            default:
               assert(!is_store);
               *progress |= lower_cmat_copy(&b, intr, desc, subgroup_size);
               break;
            }
            break;
         }

         case nir_intrinsic_cmat_transpose: {
            struct glsl_cmat_description dst_desc, src_desc;
            if (!cmat_desc_for(desc_map, intr->src[0].ssa, &dst_desc) ||
                !cmat_desc_for(desc_map, intr->src[1].ssa, &src_desc))
               continue;

            *progress |= lower_cmat_transpose(&b, intr, dst_desc, src_desc,
                                              subgroup_size);
            break;
         }

         case nir_intrinsic_cmat_muladd: {
            struct glsl_cmat_description dst_desc, a_desc, b_desc;
            if (!cmat_desc_for(desc_map, intr->src[0].ssa, &dst_desc) ||
                !cmat_desc_for(desc_map, intr->src[1].ssa, &a_desc) ||
                !cmat_desc_for(desc_map, intr->src[2].ssa, &b_desc))
               continue;

            *progress |= lower_cmat_muladd(&b, intr, dst_desc, a_desc, b_desc,
                                           subgroup_size);
            break;
         }

         case nir_intrinsic_cmat_convert: {
            struct glsl_cmat_description dst_desc, src_desc;
            if (!cmat_desc_for(desc_map, intr->src[0].ssa, &dst_desc) ||
                !cmat_desc_for(desc_map, intr->src[1].ssa, &src_desc))
               continue;

            *progress |= lower_cmat_convert(&b, intr, dst_desc, src_desc,
                                            subgroup_size);
            break;
         }

         case nir_intrinsic_cmat_unary_op:
         case nir_intrinsic_cmat_binary_op: {
            struct glsl_cmat_description desc;
            if (!cmat_desc_for(desc_map, intr->src[0].ssa, &desc))
               continue;

            *progress |= lower_cmat_alu(&b, intr, desc, subgroup_size);
            break;
         }

         case nir_intrinsic_cmat_scalar_op: {
            struct glsl_cmat_description desc;
            if (!cmat_desc_for(desc_map, intr->src[0].ssa, &desc))
               continue;

            *progress |= lower_cmat_scalar_op(&b, intr, desc, subgroup_size);
            break;
         }

         case nir_intrinsic_cmat_bitcast: {
            struct glsl_cmat_description desc;
            if (!cmat_desc_for(desc_map, intr->src[1].ssa, &desc))
               continue;

            *progress |= lower_cmat_bitcast(&b, intr, desc, subgroup_size);
            break;
         }

         default:
            break;
         }
      }
   }
}

/* A 64x64 float accumulator is 16 KiB of a 32 KiB budget, and the front end
 * hands the pass one variable per cooperative matrix temporary: a single
 * muladd through glslang arrives with ten of them (construct/insert/copy
 * chains), which summed to 34 KiB even for a 64x16 result and silently read as
 * zero because SP_CS_CNTL_1's SHARED_SIZE field is five bits -- every access
 * beyond the programmed 32 KiB is rewritten to offset 0 by the hardware.
 *
 * So the temporaries have to share storage.  Their element layouts are
 * identical (a plain float array of rows*cols), which makes sharing safe
 * whenever two lifetimes do not overlap: alias the second variable onto the
 * first and let the ordinary shared-memory allocator in tu_shader.cc place one
 * array per surviving lifetime.
 */
struct cmat_lifetime {
   nir_variable *var;
   unsigned first;
   unsigned last;
};

static nir_variable *
deref_root_var(nir_deref_instr *deref)
{
   /* A deref chain need not end at a variable: a deref_cast can be rooted at a
    * pointer that has no parent at all, and the walk has to stop rather than
    * follow a null.  This runs before any IO lowering, which is when those
    * parentless casts are most numerous.
    */
   for (unsigned depth = 0; deref->deref_type != nir_deref_type_var; depth++) {
      if (depth > 64 || deref->parent.ssa == NULL)
         return NULL;

      nir_instr *parent = nir_def_instr(deref->parent.ssa);
      if (parent == NULL || parent->type != nir_instr_type_deref)
         return NULL;

      deref = nir_instr_as_deref(parent);
   }

   return deref->var;
}

static void
note_lifetime(struct cmat_lifetime *lifetimes, unsigned count, nir_def *def,
              unsigned pos)
{
   if (def == NULL)
      return;

   nir_instr *producer = nir_def_instr(def);
   if (producer == NULL || producer->type != nir_instr_type_deref)
      return;

   nir_variable *var = deref_root_var(nir_instr_as_deref(producer));
   if (var == NULL)
      return;

   for (unsigned i = 0; i < count; i++) {
      if (lifetimes[i].var != var)
         continue;

      lifetimes[i].first = MIN2(lifetimes[i].first, pos);
      lifetimes[i].last = MAX2(lifetimes[i].last, pos);
      return;
   }
}

static void
alias_derefs_of(nir_shader *shader, nir_variable *from, nir_variable *to)
{
   nir_foreach_function_impl(impl, shader) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_deref)
               continue;

            nir_deref_instr *deref = nir_instr_as_deref(instr);
            if (deref->deref_type == nir_deref_type_var && deref->var == from)
               deref->var = to;
         }
      }
   }

   /* The variable has to leave the list as well: the shared-memory allocator
    * gives an offset to every variable it finds there, so an alias whose
    * variable is still listed would still be given its own array.
    */
   exec_node_remove(&from->node);
}

/* A front-end temporary that only ever shadows another matrix does not need an
 * array of its own.  glslang turns `m[i] = v` into load-matrix, insert-element,
 * store-matrix, and nir_spirv gives each of those its own variable; a single
 * 64x64 muladd arrives with six 16 KiB temporaries.  The lifetime pass below
 * cannot merge them, because the accumulator is live across the whole shader
 * and every temporary's range sits inside it -- but they may run *in place* in
 * the matrix they shadow: element k of a cooperative matrix is touched only by
 * the invocation that owns it, so an element-grained operation that reads k
 * and then writes k disturbs no one else's view, and writing it into the same
 * array is exactly what the lowering already does when a shader names the
 * accumulator on both sides.
 *
 * T may alias D when all of the following hold:
 *
 *  - every instruction that names T is element-grained in T.  Transpose and
 *    the cmat_call forms (reduce, per-element, tensor) read elements other
 *    than the one they write, so a variable they name is ineligible outright.
 *  - T and D have the same type.
 *  - exactly one matrix D appears opposite T across element-grained pairs
 *    (cmat_copy, cmat_insert, ...; for cmat_muladd only the C operand counts,
 *    since A and B are read at other elements and are never written), and D
 *    relates to T the way a shadow relates to what it shadows: D's live range
 *    encloses T's, or T is a plain copy of D, or D is already dead when T is
 *    created.
 *  - inside T's live range, every instruction that names D names T as well.
 *    That is what makes the overlap safe: D's cells are T's cells caught
 *    mid-update, so nothing may read or write D while that update is in
 *    flight, and the only instructions allowed to are the ones that also
 *    move T, element by element.
 */
struct cmat_matrix_ops {
   nir_variable *dst;
   nir_variable *src[3];
   /* src[i] may be the same array as dst.  True for the operations that read
    * and write element k and nothing else.
    */
   bool pair[3];
   /* The instruction is not element-grained: no variable it names may alias.
    */
   bool opaque;
};

static nir_variable *
cmat_deref_var(nir_intrinsic_instr *intr, unsigned idx)
{
   nir_deref_instr *deref = nir_src_as_deref(intr->src[idx]);
   return deref == NULL ? NULL : deref_root_var(deref);
}

static void
cmat_matrix_ops(nir_instr *instr, struct cmat_matrix_ops *ops)
{
   memset(ops, 0, sizeof(*ops));

   if (instr->type != nir_instr_type_intrinsic)
      return;

   nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);

   switch (intr->intrinsic) {
   case nir_intrinsic_cmat_load:
      /* Element k of the matrix comes from the memory side, so only the
       * destination is a matrix operand.
       */
      ops->dst = cmat_deref_var(intr, 0);
      break;

   case nir_intrinsic_cmat_store:
      ops->src[0] = cmat_deref_var(intr, 1);
      break;

   case nir_intrinsic_cmat_construct:
      ops->dst = cmat_deref_var(intr, 0);
      break;

   case nir_intrinsic_cmat_extract:
      /* A single element, at an index the shader chose.  There is no matrix
       * write to race with, so this constrains nothing.
       */
      ops->src[0] = cmat_deref_var(intr, 0);
      break;

   case nir_intrinsic_cmat_insert:
      ops->dst = cmat_deref_var(intr, 0);
      ops->src[0] = cmat_deref_var(intr, 2);
      ops->pair[0] = true;
      break;

   case nir_intrinsic_cmat_copy:
      ops->dst = cmat_deref_var(intr, 0);
      ops->src[0] = cmat_deref_var(intr, 1);
      ops->pair[0] = true;
      break;

   case nir_intrinsic_cmat_transpose:
      /* dst[row][col] = src[col][row]: the destination is written while the
       * source is read at the transposed element, so the two are never the
       * same array.
       */
      ops->dst = cmat_deref_var(intr, 0);
      ops->src[0] = cmat_deref_var(intr, 1);
      ops->opaque = true;
      break;

   case nir_intrinsic_cmat_muladd:
      ops->dst = cmat_deref_var(intr, 0);
      ops->src[0] = cmat_deref_var(intr, 1);
      ops->src[1] = cmat_deref_var(intr, 2);
      ops->src[2] = cmat_deref_var(intr, 3);
      /* Only the accumulator shares the destination's element: A is read at
       * [row][kk] and B at [kk][col], so placing the result in either would
       * overwrite elements other invocations have not read yet.
       */
      ops->pair[2] = true;
      break;

   case nir_intrinsic_cmat_convert:
   case nir_intrinsic_cmat_scalar_op:
   case nir_intrinsic_cmat_bitcast:
      ops->dst = cmat_deref_var(intr, 0);
      ops->src[0] = cmat_deref_var(intr, 1);
      ops->pair[0] = true;
      break;

   case nir_intrinsic_cmat_unary_op:
      ops->dst = cmat_deref_var(intr, 0);
      ops->src[0] = cmat_deref_var(intr, 1);
      ops->pair[0] = true;
      break;

   case nir_intrinsic_cmat_binary_op:
      ops->dst = cmat_deref_var(intr, 0);
      ops->src[0] = cmat_deref_var(intr, 1);
      ops->src[1] = cmat_deref_var(intr, 2);
      ops->pair[0] = true;
      ops->pair[1] = true;
      break;

   default:
      break;
   }
}

static bool
cmat_ops_name(struct cmat_matrix_ops *ops, nir_variable *var)
{
   if (ops->dst == var)
      return true;

   for (unsigned s = 0; s < ARRAY_SIZE(ops->src); s++) {
      if (ops->src[s] == var)
         return true;
   }

   return false;
}

static bool
cmat_call_names(nir_cmat_call_instr *call, nir_variable *var)
{
   for (unsigned p = 0; p < call->num_params; p++) {
      nir_deref_instr *deref = nir_src_as_deref(call->params[p]);
      if (deref != NULL && deref_root_var(deref) == var)
         return true;
   }

   return false;
}

/* The live range of one of the variables under consideration, in instruction
 * indexes.  A front-end temporary is carved out of the matrix it shadows, so
 * the matrix's range encloses the temporary's, and that is what tells the two
 * apart when a chain of them names the same matrix from both ends.
 */
struct cmat_range {
   nir_variable *var;
   unsigned first;
   unsigned last;
   /* Named by an instruction that is not element-grained. */
   bool opaque;
};

static bool
cmat_range_contains(const struct cmat_range *outer,
                    const struct cmat_range *inner)
{
   return outer->first <= inner->first && inner->last <= outer->last;
}

static struct cmat_range *
cmat_range_for(struct cmat_range *ranges, unsigned count, nir_variable *var)
{
   for (unsigned i = 0; i < count; i++) {
      if (ranges[i].var == var)
         return &ranges[i];
   }

   return NULL;
}

/* Is this instruction the one that writes `var` from `from`?  A handoff (see
 * below) is only that when the temporary is created there, not merely read.
 */
static bool
cmat_ops_write_from(struct cmat_matrix_ops *ops, nir_variable *var,
                    nir_variable *from)
{
   if (ops->dst != var)
      return false;

   for (unsigned s = 0; s < ARRAY_SIZE(ops->src); s++) {
      if (ops->src[s] == from && ops->pair[s])
         return true;
   }

   return false;
}

/* A flat instruction order cannot see a loop's back edge: inside one, an
 * instruction that sits before a temporary's definition runs again after it.
 */
static bool
cmat_instr_in_loop(nir_instr *instr)
{
   for (nir_cf_node *node = instr->block->cf_node.parent; node != NULL;
        node = node->parent) {
      if (node->type == nir_cf_node_loop)
         return true;
   }

   return false;
}

/* Is `var` nothing but a copy of `from`?  Then one copy creates it, nothing
 * writes it afterwards, every use sits in the copy's block, and sharing
 * storage is a no-op: the copy would copy the matrix onto itself and every use
 * re-runs after a copy that changed nothing.  This is the shape a whole-matrix
 * load takes inside a loop (glslang re-loads the matrix for each element
 * access), where the flat instruction order cannot prove the same thing.
 */
static bool
cmat_is_plain_copy(nir_instr **instrs, unsigned num_instrs, nir_variable *var,
                   nir_variable *from)
{
   nir_block *block = NULL;
   unsigned writes = 0;

   for (unsigned p = 0; p < num_instrs; p++) {
      nir_instr *instr = instrs[p];
      struct cmat_matrix_ops ops;
      cmat_matrix_ops(instr, &ops);

      if (!cmat_ops_name(&ops, var))
         continue;

      if (ops.dst != var) {
         /* Named before it is written anywhere: not a copy of anything. */
         if (block == NULL)
            return false;
         continue;
      }

      if (writes++ != 0)
         return false;

      if (instr->type != nir_instr_type_intrinsic)
         return false;

      nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
      if (intr->intrinsic != nir_intrinsic_cmat_copy ||
          ops.src[0] != from || !ops.pair[0])
         return false;

      block = instr->block;
   }

   if (writes != 1)
      return false;

   for (unsigned p = 0; p < num_instrs; p++) {
      struct cmat_matrix_ops ops;
      cmat_matrix_ops(instrs[p], &ops);

      if (cmat_ops_name(&ops, var) && instrs[p]->block != block)
         return false;
   }

   return true;
}

/* Alias every front-end temporary onto the matrix it shadows and drop the
 * aliased variables from `vars`, returning the new count.  Runs before the
 * intrinsics are lowered, while every operation still names its matrix
 * operand as a deref of a known kind.
 */
static unsigned
cmat_alias_elementwise_temps(nir_shader *shader, nir_variable **vars,
                             unsigned count)
{
   if (count < 2)
      return count;

   /* Linear instruction order, which is what a live range is measured in. */
   nir_instr **instrs = NULL;
   unsigned num_instrs = 0, instrs_alloc = 0;

   nir_foreach_function_impl(impl, shader) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (num_instrs == instrs_alloc) {
               instrs_alloc = MAX2(instrs_alloc * 2, 64);
               instrs = (nir_instr **)realloc(instrs, instrs_alloc * sizeof(*instrs));
            }
            instrs[num_instrs++] = instr;
         }
      }
   }

   struct cmat_range *ranges =
      (struct cmat_range *)calloc(count, sizeof(*ranges));

   for (unsigned round = 0; round < count; round++) {
      bool changed = false;

      /* The ranges are recomputed every round: an alias rewrites derefs, so
       * the set of instructions that name a variable is not what it was.
       */
      for (unsigned i = 0; i < count; i++) {
         ranges[i].var = vars[i];
         ranges[i].first = UINT_MAX;
         ranges[i].last = 0;
         ranges[i].opaque = false;
      }

      for (unsigned p = 0; p < num_instrs; p++) {
         nir_instr *instr = instrs[p];

         if (instr->type == nir_instr_type_cmat_call) {
            nir_cmat_call_instr *call = nir_instr_as_cmat_call(instr);
            for (unsigned i = 0; i < count; i++) {
               if (vars[i] != NULL && cmat_call_names(call, vars[i]))
                  ranges[i].opaque = true;
            }
            continue;
         }

         struct cmat_matrix_ops ops;
         cmat_matrix_ops(instr, &ops);

         for (unsigned i = 0; i < count; i++) {
            if (vars[i] == NULL || !cmat_ops_name(&ops, vars[i]))
               continue;

            ranges[i].first = MIN2(ranges[i].first, p);
            ranges[i].last = MAX2(ranges[i].last, p);
            ranges[i].opaque |= ops.opaque;
         }
      }

      for (unsigned i = 0; i < count && !changed; i++) {
         if (vars[i] == NULL || ranges[i].opaque)
            continue;

         /* Every matrix this temporary appears opposite across an
          * element-grained pair.
          */
         nir_variable *partners[8];
         unsigned num_partners = 0;
         bool ambiguous = false;

         for (unsigned p = 0; p < num_instrs; p++) {
            struct cmat_matrix_ops ops;
            cmat_matrix_ops(instrs[p], &ops);

            if (!cmat_ops_name(&ops, vars[i]))
               continue;

            for (unsigned s = 0; s < 3; s++) {
               if (ops.src[s] == NULL || !ops.pair[s])
                  continue;

               nir_variable *other = ops.dst == vars[i] ? ops.src[s]
                                    : ops.src[s] == vars[i] ? ops.dst
                                                            : NULL;
               if (other == NULL || other == vars[i])
                  continue;

               bool seen = false;
               for (unsigned q = 0; q < num_partners; q++)
                  seen |= partners[q] == other;

               if (seen)
                  continue;

               /* Too many to reason about: treat it as ambiguous rather than
                * drop one and let a check that needed it pass.
                */
               if (num_partners == ARRAY_SIZE(partners)) {
                  ambiguous = true;
                  continue;
               }

               partners[num_partners++] = other;
            }
         }

         /* The anchor: among the partners, the one this temporary is a shadow
          * of.  Two of them would mean the temporary shadows two matrices at
          * once, which no chain does.
          */
         struct cmat_range *anchor = NULL;

         for (unsigned q = 0; q < num_partners; q++) {
            struct cmat_range *pr = cmat_range_for(ranges, count, partners[q]);
            if (pr == NULL || pr->var->type != vars[i]->type)
               continue;

            /* Three ways for a temporary to be the partner's shadow: its
             * whole life fits inside the partner's; it is a plain copy of the
             * partner and nothing else; or the partner is already dead when
             * the temporary is created and the temporary takes its array
             * over.  The last form needs the definition to be outside every
             * loop -- inside one, the flat order can put the partner's last
             * use before the definition and have that use run again after it.
             */
            if (!cmat_range_contains(pr, &ranges[i]) &&
                !cmat_is_plain_copy(instrs, num_instrs, vars[i], pr->var)) {
               if (pr->last > ranges[i].first ||
                   cmat_instr_in_loop(instrs[ranges[i].first]))
                  continue;

               struct cmat_matrix_ops first_ops;
               cmat_matrix_ops(instrs[ranges[i].first], &first_ops);
               if (!cmat_ops_write_from(&first_ops, vars[i], pr->var))
                  continue;
            }

            if (anchor != NULL && anchor->var != pr->var)
               ambiguous = true;

            anchor = pr;
         }

         if (anchor == NULL || ambiguous || anchor->var == vars[i])
            continue;

         /* Every other partner has to live inside the anchor as well, or it
          * would be a matrix whose cells stop matching this one's.
          */
         bool safe = true;
         for (unsigned q = 0; q < num_partners && safe; q++) {
            struct cmat_range *pr = cmat_range_for(ranges, count, partners[q]);
            if (pr == NULL || pr->var == anchor->var)
               continue;

            if (pr->var->type != anchor->var->type ||
                !cmat_range_contains(anchor, pr))
               safe = false;
         }

         /* Nothing may name the anchor inside the temporary's live range
          * without naming the temporary too, and an instruction that writes
          * one of the pair may only read the other at the element it writes.
          */
         for (unsigned p = ranges[i].first; p <= ranges[i].last && safe; p++) {
            struct cmat_matrix_ops ops;
            cmat_matrix_ops(instrs[p], &ops);

            if (cmat_ops_name(&ops, anchor->var) &&
                !cmat_ops_name(&ops, vars[i])) {
               safe = false;
               break;
            }

            if (ops.dst != vars[i] && ops.dst != anchor->var)
               continue;

            for (unsigned s = 0; s < 3; s++) {
               if (ops.src[s] != vars[i] && ops.src[s] != anchor->var)
                  continue;

               if (!ops.pair[s]) {
                  safe = false;
                  break;
               }
            }
         }

         if (!safe)
            continue;

         alias_derefs_of(shader, vars[i], anchor->var);
         vars[i] = NULL;
         changed = true;
      }

      if (!changed)
         break;
   }

   unsigned live = 0;
   for (unsigned i = 0; i < count; i++) {
      if (vars[i] != NULL)
         vars[live++] = vars[i];
   }

   free(ranges);
   free(instrs);
   return live;
}

static void
cmat_share_shared_storage(nir_shader *shader, nir_variable **vars,
                          unsigned count)
{
   if (count < 2)
      return;

   struct cmat_lifetime *lifetimes =
      (struct cmat_lifetime *)calloc(count, sizeof(*lifetimes));
   for (unsigned i = 0; i < count; i++) {
      lifetimes[i].var = vars[i];
      lifetimes[i].first = UINT_MAX;
      lifetimes[i].last = 0;
   }

   /* Linear instruction order.  A variable that is only touched inside a loop
    * keeps both ends of its range inside that loop, which is what matters: two
    * variables whose ranges overlap are never merged, and a range that spans a
    * loop encloses the ranges of everything the loop touches.
    */
   unsigned pos = 0;
   nir_foreach_function_impl(impl, shader) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type == nir_instr_type_intrinsic) {
               nir_intrinsic_instr *intr = nir_instr_as_intrinsic(instr);
               const unsigned num_srcs = nir_intrinsic_infos[intr->intrinsic].num_srcs;
               for (unsigned i = 0; i < num_srcs; i++)
                  note_lifetime(lifetimes, count, intr->src[i].ssa, pos);
            } else if (instr->type == nir_instr_type_deref) {
               nir_deref_instr *deref = nir_instr_as_deref(instr);
               if (deref->deref_type != nir_deref_type_var)
                  note_lifetime(lifetimes, count, deref->parent.ssa, pos);
            }
            pos++;
         }
      }
   }

   /* Assign in order of first use, so a variable only ever takes storage whose
    * previous occupant last ran before this one starts.  Naive insertion sort:
    * count is a handful.
    */
   unsigned *order = (unsigned *)calloc(count, sizeof(*order));
   for (unsigned i = 0; i < count; i++)
      order[i] = i;

   for (unsigned i = 1; i < count; i++) {
      unsigned key = order[i];
      unsigned j = i;
      while (j > 0 && lifetimes[order[j - 1]].first > lifetimes[key].first) {
         order[j] = order[j - 1];
         j--;
      }
      order[j] = key;
   }


   unsigned *representative = (unsigned *)calloc(count, sizeof(*representative));
   unsigned *busy_until = (unsigned *)calloc(count, sizeof(*busy_until));
   unsigned live = 0;

   for (unsigned o = 0; o < count; o++) {
      const unsigned i = order[o];
      unsigned slot = UINT_MAX;

      for (unsigned r = 0; r < live; r++) {
         /* `>` and not `>=`: a copy is the last read of one variable and the
          * first write of the next in the same instruction, so their ranges
          * touch exactly.  Sharing there is what makes the copy a self-copy,
          * which is a no-op rather than a clobber -- every other instruction
          * that both reads and writes does so element by element, reading
          * first.
          */
         if (busy_until[r] > lifetimes[i].first)
            continue;
         if (representative[r] == UINT_MAX)
            continue;
         if (lifetimes[representative[r]].var->type != lifetimes[i].var->type)
            continue;

         slot = r;
         break;
      }

      if (slot == UINT_MAX) {
         slot = live++;
         representative[slot] = i;
         busy_until[slot] = lifetimes[i].last;
         continue;
      }

      alias_derefs_of(shader, lifetimes[i].var, lifetimes[representative[slot]].var);
      busy_until[slot] = lifetimes[i].last;
      vars[i] = lifetimes[representative[slot]].var;
   }

   free(representative);
   free(busy_until);
   free(order);
   free(lifetimes);
}

bool
tu_nir_lower_cooperative_matrix(nir_shader *shader, unsigned subgroup_size)
{
   assert(shader->info.stage == MESA_SHADER_COMPUTE);

   if (!shader->info.cs.has_cooperative_matrix)
      return false;

   bool progress = false;


   /* Every matrix becomes a shared array, so the pass needs each description
    * twice: once to retype, once to lower the intrinsics against.  Record it
    * per cmat-typed deref, retype, then lower.
    */
   struct hash_table *desc_map = _mesa_pointer_hash_table_create(NULL);
   struct hash_table *type_map = _mesa_pointer_hash_table_create(NULL);

   nir_foreach_function_impl(impl, shader) {
      nir_foreach_block(block, impl) {
         nir_foreach_instr(instr, block) {
            if (instr->type != nir_instr_type_deref)
               continue;

            nir_deref_instr *deref = nir_instr_as_deref(instr);
            if (!glsl_type_is_cmat(deref->type))
               continue;

            struct glsl_cmat_description *desc =
               ralloc(desc_map, struct glsl_cmat_description);
            *desc = *glsl_get_cmat_description(deref->type);
            _mesa_hash_table_insert(desc_map, deref, desc);
         }
      }
   }

   /* Retype the variables and move them into shared memory.  Only a variable
    * whose type is directly a cmat can change mode; a matrix nested in an array
    * or struct would need a larger rewrite and is asserted away.
    */
   struct nir_variable **cmat_vars = NULL;
   unsigned cmat_var_count = 0;

   nir_foreach_function_impl(impl, shader) {
      nir_foreach_function_temp_variable_safe (var, impl) {
         if (!type_contains_cmat(var->type))
            continue;

         assert(glsl_type_is_cmat(var->type));

         var->type = translate_cmat_type(var->type, type_map);
         var->data.mode = nir_var_mem_shared;
         exec_node_remove(&var->node);
         exec_list_push_tail(&shader->variables, &var->node);
         cmat_vars = (struct nir_variable **)realloc(cmat_vars, sizeof(*cmat_vars) * (cmat_var_count + 1));
         cmat_vars[cmat_var_count++] = var;
         progress = true;
      }
   }

   nir_foreach_variable_with_modes_safe (var, shader, nir_var_shader_temp) {
      if (!type_contains_cmat(var->type))
         continue;

      assert(glsl_type_is_cmat(var->type));

      var->type = translate_cmat_type(var->type, type_map);
      var->data.mode = nir_var_mem_shared;
      cmat_vars = (struct nir_variable **)realloc(cmat_vars, sizeof(*cmat_vars) * (cmat_var_count + 1));
      cmat_vars[cmat_var_count++] = var;
      progress = true;
   }

   /* Deref types and modes follow the variables.  The mode matters as much as
    * the type: retyping a function_temp variable to shared leaves every deref
    * that names it still marked function_temp, and NIR then lowers the store
    * against that deref as a *scratch* store whose address operand is a shared
    * deref.  ir3 rejects that combination outright (emit_intrinsic_store_scratch
    * -> ir3_get_src_shared -> ir3_context_error), which is how the first real
    * cooperative matrix shader failed after the double-remove was fixed.
    */
   progress |= nir_fixup_deref_types(shader);
   progress |= nir_fixup_deref_modes(shader);

   /* Before anything is lowered: fold the front end's element-grained
    * temporaries into the matrices they shadow, so a 64x64 accumulator costs
    * one 16 KiB array instead of six.
    */
   cmat_var_count = cmat_alias_elementwise_temps(shader, cmat_vars, cmat_var_count);

   nir_foreach_function_impl(impl, shader) {
      bool impl_progress = false;
      lower_cmat_intrinsics(impl, desc_map, subgroup_size, &impl_progress);
      progress |= nir_progress(impl_progress, impl, nir_metadata_none);
   }

   /* Now that every access is a plain shared load or store, the temporaries can
    * be given one array each only if their lifetimes allow it -- and they must
    * be, or the shader does not fit in 32 KiB.
    */
   cmat_share_shared_storage(shader, cmat_vars, cmat_var_count);
   free(cmat_vars);

   _mesa_hash_table_destroy(desc_map, NULL);
   _mesa_hash_table_destroy(type_map, NULL);


   return progress;
}
