/*
 * Copyright © 2026 GameNative
 * SPDX-License-Identifier: MIT
 */

#include "tu_nir_lower_task.h"

#include "nir_builder.h"

bool
tu_nir_prepare_task(nir_shader *nir)
{
   /* 0x9ab344-0x9ab368: the .rodata options struct at 0xae260, the same one
    * tu_nir_prepare_mesh uses (bit 6 = lower_workgroup_id_to_index), handed to
    * nir_lower_compute_system_values.
    */
   const nir_lower_compute_system_values_options opts = {
      .lower_workgroup_id_to_index = true,
   };

   return nir_lower_compute_system_values(nir, &opts);
}

/* Does this launch actually launch anything?
 *
 * The presence of launch_mesh_workgroups after nir_lower_task_shader() means
 * nothing on its own: the pass appends one with a zero dispatch to every task
 * shader that did not already have one (nir_lower_task_shader.c, "if the
 * shader didn't execute a launch_mesh_workgroups, let's add one at the end").
 * Testing for the opcode alone therefore refuses every task shader, including
 * one that launches nothing - which is how P8 shipped unusable.
 *
 * What cannot be dispatched is a launch with non-zero counts, so that is what
 * is tested. A constant zero vec3 is fine: nothing will be launched. A dynamic
 * dispatch is not: it may be non-zero at run time, and we cannot emit it.
 */
static bool
launch_is_nonzero(nir_intrinsic_instr *intrin)
{
   const nir_const_value *v = nir_src_as_const_value(intrin->src[0]);

   if (!v)
      return true;

   return v[0].u32 != 0 || v[1].u32 != 0 || v[2].u32 != 0;
}

static bool
has_emit_mesh_tasks(nir_builder *b, nir_instr *instr, void *data)
{
   bool *found = (bool *) data;

   if (instr->type != nir_instr_type_intrinsic)
      return false;

   /* This tree predates the emit_mesh_tasks rename: the two intrinsics that
    * launch mesh workgroups from a task shader are launch_mesh_workgroups and
    * launch_mesh_workgroups_with_payload_deref (nir_intrinsics.py:718/723).
    * Either one is the dispatch we cannot emit - when it launches work.
    */
   nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
   const nir_intrinsic_op op = intrin->intrinsic;
   if ((op == nir_intrinsic_launch_mesh_workgroups ||
        op == nir_intrinsic_launch_mesh_workgroups_with_payload_deref) &&
       launch_is_nonzero(intrin)) {
      *found = true;
      return false;
   }

   return false;
}

/* Drop a launch that launches nothing.
 *
 * ir3 has no case for launch_mesh_workgroups at all (grep finds it nowhere in
 * src/freedreno/ir3), and emit_intrinsic's error path does not survive being
 * handed one: it reaches ir3_get_src_maybe_shared with a null source and the
 * process dies in the compiler. So a zero launch - which is the intrinsic
 * nir_lower_task_shader() appends to every task shader, and the only kind that
 * survives has_emit_mesh_tasks() - is replaced with a plain return. The program
 * then really does nothing, which is what a task shader that launches no mesh
 * workgroups is supposed to do.
 */
static bool
strip_zero_launch(nir_builder *b, nir_instr *instr, void *data)
{
   if (instr->type != nir_instr_type_intrinsic)
      return false;

   nir_intrinsic_instr *intrin = nir_instr_as_intrinsic(instr);
   const nir_intrinsic_op op = intrin->intrinsic;
   if ((op != nir_intrinsic_launch_mesh_workgroups &&
        op != nir_intrinsic_launch_mesh_workgroups_with_payload_deref) ||
       launch_is_nonzero(intrin))
      return false;

   b->cursor = nir_before_instr(instr);
   nir_jump(b, nir_jump_return);
   nir_instr_remove(instr);

   return true;
}

bool
tu_nir_lower_task(nir_shader *nir)
{
   /* Payload I/O into shared memory, which is what ir3 can address. The vendor
    * reaches the same place through lower_task_intrinsic (0x9ab7a0), but that
    * handler is not ported; see the header.
    *
    * The 4-byte alignment comes from 0x9ab758-0x9ab788, which rounds
    * info.task_payload_size up to a multiple of 4 and passes the result to the
    * intrinsics pass as its state. Upstream's pass does its own alignment, so
    * only the two "put it in shared" decisions are taken from the vendor here:
    * atomics and small types both go to shared.
    */
   const nir_lower_task_shader_options opts = {
      .payload_to_shared_for_atomics = true,
      .payload_to_shared_for_small_types = true,
      .payload_offset_in_bytes = 0,
   };

   nir_lower_task_shader(nir, opts);

   bool found = false;
   nir_shader_instructions_pass(nir, has_emit_mesh_tasks,
                               nir_metadata_none, &found);

   if (!found) {
      nir_shader_instructions_pass(nir, strip_zero_launch,
                                  nir_metadata_block_index |
                                  nir_metadata_dominance, NULL);
   }

   return found;
}
