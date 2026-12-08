/*
 * Copyright © 2026 GameNative
 * SPDX-License-Identifier: MIT
 */

#ifndef TU_NIR_LOWER_TASK_H
#define TU_NIR_LOWER_TASK_H

#include "nir.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * VK_EXT_mesh_shader task (amplification) stage, emulated the way the reference
 * driver does it: the task program is compiled as a compute program, so its
 * system values are lowered exactly as a compute shader's.
 *
 * Vendor: tu_nir_prepare_task (0x9ab340, 0x64 B) is nir_lower_compute_system_values
 * with the same .rodata options struct as tu_nir_prepare_mesh (0xae260, bit 6 =
 * lower_workgroup_id_to_index), then an intrinsics pass over the task "prepare"
 * intrinsics (lower_task_prepare_intrinsic, 0x9ab520, 0x234 B).
 *
 * Only the first half is ported. The prepare-intrinsics pass is not: the
 * vendor's handler switches on nir_intrinsic opcode numbers from its own build,
 * and those do not map onto this tree's enum, so porting it would mean guessing
 * which intrinsic each arm belongs to. Until it is decoded, a task shader that
 * uses one of those intrinsics falls through unlowered and pipeline creation
 * refuses it (see tu_nir_lower_task()).
 */
bool tu_nir_prepare_task(nir_shader *nir);

/*
 * Lower the task stage's payload I/O and report whether anything remains that
 * this driver cannot dispatch.
 *
 * Vendor: tu_nir_lower_task (0x9ab754, 0x4c B) aligns
 * nir->info.task_payload_size to 4, then runs lower_task_intrinsic
 * (0x9ab7a0, 0x12c B) over the shader. That handler is the AQE half — the
 * task-side pointers and the EmitMeshTasks dispatch — and it is NOT ported:
 * the same opcode-mapping problem as above, and its output is an AQE packet
 * this tree has no emitter for.
 *
 * What is ported is the payload: upstream's nir_lower_task_shader() moves it
 * into shared memory, which is the layout ir3 can address.
 *
 * Returns true when the shader still contains nir_intrinsic_launch_mesh_workgroups
 * (or its _with_payload_deref form),
 * i.e. when it would launch mesh workgroups. That is the case this driver
 * cannot run, so the caller must refuse the pipeline rather than emit a program
 * that does nothing (or worse, reads a garbage workgroup table).
 */
bool tu_nir_lower_task(nir_shader *nir);

#ifdef __cplusplus
}
#endif

#endif /* TU_NIR_LOWER_TASK_H */
