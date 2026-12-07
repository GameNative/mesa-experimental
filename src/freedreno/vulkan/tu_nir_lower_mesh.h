/*
 * Copyright © 2026 Mesa contributors
 * SPDX-License-Identifier: MIT
 */

#ifndef TU_NIR_LOWER_MESH_H
#define TU_NIR_LOWER_MESH_H

#include <stdbool.h>
#include <stdint.h>

#include "tu_mesh_aqe.h"

struct nir_builder;
struct nir_def;
struct nir_intrinsic_instr;
struct nir_shader;

/*
 * NIR builders for the AQE (mesh emulation) metadata writes.
 *
 * Every function here mirrors one function of libvulkan_freedreno.so
 * (rutabaga v3), named in the comment above its definition; the offsets,
 * constants and opcodes are taken from docs/port-rutabaga-v27/P6-MESH-DECODE.md
 * and not invented. The vendor names and addresses:
 *
 *   tu_mesh_aqe_pointer                 mesh_aqe_pointer            0x9b1680
 *   tu_task_aqe_pointer                 task_aqe_pointer            0x9b0bf0
 *   tu_mesh_aqe_workgroup_offset        mesh_aqe_workgroup_offset   0x9b1748
 *   tu_mesh_output_address              mesh_output_address         0x9b1bbc
 *   tu_emit_mesh_aqe_metadata_init      emit_mesh_aqe_metadata_init 0x9b1220
 *   tu_mesh_lower_metadata_write        lower_mesh_intrinsic        0x9ae5b0
 *                                       (the three metadata-write arms)
 *   tu_nir_lower_mesh                   tu_nir_lower_mesh           0x9aca2c
 *
 * The three AQE tables are addressed through three 64-bit pointers that live
 * in the shader's constant file at fixed slots (P6 §0, §3, B2):
 *
 *   T8  ()primitive metadata, layout[0x8]-byte records)  c8  (t8 pointer)
 *   T10 (one u32 per workgroup)                          c10
 *   T12 (256-bit bitmap per workgroup, 0x20 stride)      c12
 *
 * Nothing in this .so writes those three slots -- P6 §B2 proves by exhaustion
 * that no instruction in the binary publishes the AQE BO's address to a
 * constant-file emitter. A port has to do that itself, which is why the
 * pointers are loads and not address arithmetic here.
 */
#define TU_MESH_AQE_CONST_SLOT_T8  8
#define TU_MESH_AQE_CONST_SLOT_T10 10
#define TU_MESH_AQE_CONST_SLOT_T12 12

/**
 * mesh_aqe_pointer(): `(u64)load_const_ir3(slot)`.
 *
 *   0x9b16a4 nir_load_const_instr_create(shader, 1, 32) -> u32 0 operand
 *   0x9b16d0 nir_intrinsic_instr_create(343 load_const_ir3)
 *   0x9b16f0 nir_def_init(&def, instr, 2, 32)    -> one u64
 *   0x9b1724 const_index[index_map[BASE]-1] = slot
 *   0x9b1744 tail-call nir_build_alu1(332 pack_64_2x32)
 */
nir_def *tu_mesh_aqe_pointer(nir_builder *b, unsigned slot);

/**
 * task_aqe_pointer(): byte-for-byte the same shape as tu_mesh_aqe_pointer()
 * (0x9b0c94 `str w20,[x8,#0x3c]` is the same BASE patch). Kept as its own
 * entry point because the vendor keeps two symbols and callers pass different
 * slots; a shared implementation would hide which table is being addressed.
 */
nir_def *tu_task_aqe_pointer(nir_builder *b, unsigned slot);

/**
 * mesh_aqe_workgroup_offset(): `wgid.x * stride`, a *scalar* u32.
 *
 *   0x9b175c nir_intrinsic_instr_create(752 load_workgroup_id)
 *   0x9b1784 nir_def_init(&def, instr, 3, 32)          -> uvec3
 *   0x9b1794 ldrb [x22,#0x34]  ; num_components == 1 ? keep : narrow
 *   0x9b17ec nir_alu_instr_create(318 mov), 1 component
 *   0x9b1804 src[0] = the uvec3                        -> component 0
 *   0x9b1848 tail-call nir_imul_imm(b, that, stride)
 *
 * The narrowing matters: every caller's `iadd` never mixes a vec3 with the
 * scalar this returns, so a scalar is the correct result width.
 */
nir_def *tu_mesh_aqe_workgroup_offset(nir_builder *b, uint32_t stride);

/**
 * mesh_output_address() -- the byte offset of one mesh/task output slot.
 *
 *   0x9b1bd4 x11 = layout + (is_task ? 0x1d8 : 0x158)      ; u16[64] table
 *   0x9b1bf8 w12 = is_task ? 20 : 12                        ; layout[0x14] / [0xc]
 *   0x9b1c20 w10 = *(u32 *)(layout + w12)
 *   0x9b1c0c w9  = const_index[LOCATION]                   ; per-intrinsic field
 *   0x9b1c10 w8  = const_index[COMPONENT]
 *   0x9b1c30 w9 &= 0x7f
 *   0x9b1c34 w9  = ldrh [x11 + 2*w9]                       ; host read
 *   0x9b1c44 w9  = w10 + w9 + 4*w8                         ; "the constant offset"
 *   0x9b1c50 imul_imm(a, layout[w12])
 *   0x9b1c64 imul_imm(b, 16)
 *   0x9b1c78 iadd, then iadd the constant offset
 *
 * @p location is the 7-bit output-location constant and @p component the
 * per-intrinsic COMPONENT index, both compile-time values in the vendor code
 * (const_index[] fields), which is why the table lookup is a host read of the
 * layout and not a shader load.
 *
 * The 0x7f mask is reproduced literally: locations 64..127 read past the
 * 64-entry table into its neighbour (0x158 + 128 == 0x1d8 is exactly the task
 * table), so the two arrays are indexed through one flat u16 pointer.
 *
 * layout[w12] appears twice in the vendor arithmetic -- once as an additive
 * base and once as the stride for @p index_a. That is what the listing says;
 * it is reproduced unchanged rather than "fixed".
 */
nir_def *tu_mesh_output_address(nir_builder *b,
                                const struct tu_mesh_shader_layout *layout,
                                uint32_t location, uint32_t component,
                                nir_def *index_a, nir_def *index_b,
                                bool is_task);

/**
 * The byte offset of a T8 metadata field for record @p index (P6 §4.1):
 *
 *   base8 + (wgid.x * layout[0x38] + index) * layout[0x8] + C
 *   C = tu_mesh_layout_record_c(layout) = (v == 1) ? 6 : 2*v
 *
 * Two independent instruction runs compute this identically
 * (0x9aec70-0x9aecb4 and 0x9b13f0-0x9b14f0), which is what makes it
 * trustworthy. The returned value is the *offset*, not an address; add it to
 * tu_mesh_aqe_pointer(TU_MESH_AQE_CONST_SLOT_T8).
 */
nir_def *tu_mesh_aqe_t8_record_offset(nir_builder *b,
                                      const struct tu_mesh_shader_layout *layout,
                                      nir_def *index);

/**
 * emit_mesh_aqe_metadata_init(): the T8 pre-clear loop.
 *
 *   0x9b12c8 nir_push_loop
 *   0x9b12dc deref of local "aqe_metadata_primitive" (glsl_uint)
 *   0x9b1300 n = load_deref(var)                          (op 366)
 *   0x9b13bc nir_build_alu2(396 uge, n, limit) ; break if true
 *   0x9b13f0 wgid.x * (layout[0x8] * layout[0x38])
 *   0x9b1414 n * layout[0x8] ; 0x9b14d8 + C ; 0x9b14f0 iadd
 *   0x9b1508 nir_load_const_instr_create(shader, 1, 16)   ; 16-bit zero
 *   0x9b1538 mesh_aqe_pointer(8)
 *   0x9b1544 nir_intrinsic_instr_create(874 store_global_offset)
 *   0x9b1594-0x9b15e4 base=0, access=4 (ACCESS_VOLATILE), align_mul=2,
 *                      align_offset=0, offset_shift=0
 *   0x9b1640 n = n + 1 ; 0x9b1654 store_var ; 0x9b167c nir_pop_loop
 *
 * Writes a u16 zero at every record's metadata word for i < @p limit. @p limit
 * is a NIR value because the two callers differ: the mesh prologue passes
 * layout[0x40] as a constant (0x9ae1f0) and the per-emit path passes the
 * lowered intrinsic's emitted count (0x9afab0).
 *
 * The vendor's store has `write_mask = ~0` derived from the *loop counter's*
 * bit size (0x9b15ec reads def+0x35), not from the stored value. That is not
 * reproducible: nir_validate rejects a write mask wider than the store's
 * component count (nir_validate.c:959). A 1-component mask is emitted instead,
 * which is the same store for a u16.
 */
void tu_emit_mesh_aqe_metadata_init(nir_builder *b,
                                    const struct tu_mesh_shader_layout *layout,
                                    nir_def *limit);

/**
 * lower_mesh_intrinsic(): one arm of the vendor's dispatch (0x9ae5b0).
 *
 * The vendor selects an arm in two levels, both decoded in P6 C1 and both
 * reproduced here:
 *
 *   0x9ae5e8 ldr  w27, [x1, #0x38]  ; intrinsic->intrinsic
 *   0x9ae6c0 cmp  w27, #0x33b       ; 827 set_vertex_and_primitive_count
 *   0x9ae6c8 cmp  w27, #0x373       ; 883 store_per_primitive_output
 *   0x9ae6d0 cmp  w27, #0x375       ; 885 store_per_vertex_output
 *   0x9ae70c ldrb w8,  [x8, #0x52]  ; index_map[47] -> const_index[5]
 *   0x9ae734 ldur x8,  [x8, #-0x4]  ; = io_semantics (location | num_slots<<7)
 *
 * and, for the two store forms, on io_semantics.location -- a gl_varying_slot,
 * not a fork-private code (P6 D2, E1-E3):
 *
 *   0x16 VARYING_SLOT_LAYER                  -> T8 bits 15:8  (0x9af4ec `ishl 8`)
 *   0x17 VARYING_SLOT_VIEWPORT               -> T8 bits 15:0  (no shift, no mask)
 *   0x18 VARYING_SLOT_PRIMITIVE_SHADING_RATE -> T8 bits 7:4 + a u32 staging
 *                                               store at 4*idx + layout[0x28]
 *                                               (0x9aebf8 group; 883 only)
 *   0x1b VARYING_SLOT_PRIMITIVE_INDICES      -> vec3/vec4 of u16 lanes at the
 *                                               record base, preserving the word
 *                                               read at base + C, plus a staging
 *                                               copy at idx*layout[0x8] +
 *                                               layout[0x4] (0x9af5a8-0x9afa70)
 *   0x1c VARYING_SLOT_CULL_PRIMITIVE         -> T12 bitmap atomic (0x9ae840)
 *   everything else                          -> mesh_output_address (0x9af6a4)
 *
 * Neither LAYER nor VIEWPORT masks the loaded word, and VIEWPORT's bits 15:0
 * overlap the shading-rate field at 7:4 -- the vendor's behaviour, reproduced
 * deliberately (E1 open question 1), not a bug to fix here.
 *
 * Operand order is the one nir_lower_io's emit_store writes (P6 D1):
 * src[0] = value, src[1] = vertex/primitive index, src[2] = byte offset. The
 * earlier decode's "src[0] is the index" reading is wrong (D5.1), and the third
 * source of the two-source load forms is a dead read (D-open 1).
 *
 * The function inserts its stores before @p intr and removes @p intr, so the
 * caller only has to supply a builder (a pass callback gets one with an unset
 * cursor). Returns true if the intrinsic was replaced.
 *
 * What is still not lowered, deliberately: store_per_view_output (886) and the
 * non-arrayed store_output (881), which the vendor's dispatch has no arm for
 * either (D4 rows 9/10); and the load forms (500/502), which define a value
 * rather than storing one. The same output written twice is not collapsed --
 * each store is a read-modify-write on the record word, exactly as emitted.
 */
bool tu_mesh_lower_intrinsic(nir_builder *b,
                             const struct tu_mesh_shader_layout *layout,
                             nir_intrinsic_instr *intr);

/**
 * The T12 address and atomic operand (P6 C1/C2):
 *
 *   addr  = base12 + wgid.x * 0x20 + (x / 32) * 4       (u64, after u2u64)
 *   value = inot(1 << (x & 0x1f))
 *
 * The division is by 32, not 4: the helper at 0x9b1a3c is the compiler's
 * inline expansion of a divide by the operand's bit width (third-pass "decoder
 * trap 2"), and the imul_imm(4) that follows turns the bit index into a dword
 * index.
 */
void tu_mesh_aqe_t12_bitmap_operands(nir_builder *b, nir_def *index,
                                     nir_def **addr, nir_def **value);

/**
 * tu_nir_lower_mesh(): the single entry point.
 *
 * Runs the T8 pre-clear loop at the top of the entrypoint when the layout
 * carries a non-zero preclear bounding count, then rewrites every intrinsic
 * lower_mesh_intrinsic has an arm for, through nir_shader_intrinsics_pass --
 * the same wiring the vendor uses (0x9adbe0 adr x1,0x9ae5b0 ; 0x9adc74 bl
 * nir_shader_intrinsics_pass, P6 D3).
 *
 * Only mesh and task shaders are touched; anything else returns false without
 * modifying the shader. The caller is additionally responsible for the TU_MESH
 * environment gate -- see the call site in tu_compile_shaders(), which runs it
 * after tu_link_shaders() and before tu_shader_create(), i.e. the vendor's
 * 0xa0bca0 -> 0xa0c25c -> 0xa0cc90 order.
 *
 * Ordering matters and is the caller's: the intrinsics this pass consumes
 * (store_per_vertex_output / store_per_primitive_output) are created by
 * nir_lower_io() inside tu_lower_nir (P6 D3), and the cross-stage bulk link
 * that may still rewrite those varyings has to be done with them: run this
 * pass before either and it finds nothing to rewrite, or rewrites NIR that is
 * about to be replaced.
 *
 * @p layout must already be populated from the same shader by the caller:
 * tu_mesh_layout_init() (0x49 sentinel, both 0xffff tables) followed by
 * tu_mesh_layout_fill() (the vendor prologue at 0x9ad480-0x9ad6e0: region
 * sizes, shader+0x1b4/0x1b6 limits, topology stride, the 0x158/0x1d8 output
 * tables and the staging-base chain), which is what tu_compile_shaders() does.
 * The flag bytes with no decoded writer (0x4b/0x4c/0x4d..0x54/0x55/0x56) stay
 * zero, which is why the shading-rate and indices arms read zero constants;
 * with preclear_count zero (no writer for layout[0x40] is decoded) the
 * prologue pre-clear inserts nothing and that half of the call is free.
 */
bool tu_nir_lower_mesh(nir_shader *nir, struct tu_mesh_shader_layout *layout);

/**
 * tu_nir_prepare_mesh(): the vendor's 0x9ab30c (0x34 B), called from
 * tu_compile_shaders (0xa0b90c) once per mesh stage *before* tu_lower_nir.
 *
 *   0x9ab310 adrp/add x8 -> .rodata 0xae260
 *   0x9ab31c ldr q0,[x8] ; 0x9ab328 str q0,[sp]   ; 16-byte options struct
 *   0x9ab32c bl nir_lower_compute_system_values
 *
 * The 16 bytes at 0xae260 are `40 00 00 00` followed by zeroes: bit 6 of the
 * options bitfield, i.e. lower_workgroup_id_to_index (nir.h:6428). The vendor
 * lowers a mesh shader's system values exactly like a compute shader's and
 * asks for the flat workgroup index -- further evidence that the stage is
 * compiled as a workgroup program, not as a graphics stage.
 */
bool tu_nir_prepare_mesh(nir_shader *nir);

#endif /* TU_NIR_LOWER_MESH_H */
