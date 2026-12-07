> pin `Turnip-Rutabaga-v3 @ 781061c5` · status: living · verified 2026-12-06 · supersedes: —

# P5 — cooperative matrix: the IR contract, and what a turnip lowering has to do

Read through `src/compiler/spirv/vtn_cmat.c` (the producer), `src/compiler/nir/nir_lower_cooperative_matrix.c`
(upstream's flexible-dimension splitter) and `src/amd/vulkan/nir/radv_nir_lower_cooperative_matrix.c`
(the only in-tree consumer, 1 546 lines). This file records what the IR means, which parts of RADV's
implementation are hardware and therefore not portable, and the design a turnip lowering should take.
Nothing here is implemented yet; `LOG.md` has the status.

## 1. The IR contract

A cooperative matrix is **not** an SSA vector. Every `OpCooperativeMatrix*` operand and result in
NIR is a `nir_deref_instr` to a *local variable* whose type is a cmat type
(`vtn_create_cmat_temporary` → `nir_local_variable_create`, `vtn_cmat.c:75`). The type carries:

```c
struct glsl_cmat_description {   /* 8 bytes, fits two const_index slots */
   uint16_t rows, cols;
   uint16_t element_type;   /* enum glsl_base_type */
   uint8_t  scope;          /* mesa_scope */
   uint8_t  use;            /* GLSL_CMAT_USE_A | _B | _ACCUMULATOR */
};
```

and the shader sets `shader->info.cs.has_cooperative_matrix`, which is the pass's gate.

The operations (`nir_intrinsics.py:1554-1568`) are all deref-based except the two value-ish ones:

| intrinsic | operands | meaning |
|---|---|---|
| `cmat_construct` | dst deref, element | build a matrix from the element(s) this invocation supplies |
| `cmat_load` / `cmat_store` | deref ↔ memory deref, stride, layout, access | matrix ↔ memory, with row/column major |
| `cmat_length` | desc | number of components the type has for this invocation |
| `cmat_get_coordinate` | index, desc | `(row, col)` of the element at that index for this invocation |
| `cmat_extract` / `cmat_insert` | deref, index, value | element access within the invocation's slice |
| `cmat_convert` / `cmat_transpose` | derefs, signed mask, saturate | element type / layout change |
| `cmat_unary_op` / `binary_op` / `scalar_op` | derefs, ALU op | elementwise, with scalar broadcast for the third |
| `cmat_muladd` | dst, A, B, C, saturate, signed mask | D = A·B + C |
| `cmat_bitcast` / `cmat_copy` | derefs | reinterpretation / assignment |
| `nir_cmat_call_instr` | `reduce`, `reduce_finish`, `reduce_2x2`, `per_element_op`, `tensor_load`, `tensor_store` | the newer tensor/reduce surface |

## 2. What RADV does — and what is hardware in it

RADV's pass is a **type translation plus a per-intrinsic rewrite**:

1. **Translate every cmat variable to a per-invocation vector** (`radv_nir_translate_matrix_type`,
   `glsl_vector_type(element_type, length)`), including inside arrays and structs, memoised through a
   `type_map`. Types are translated *after* semantics are lowered, because the lowering still reads
   the cmat deref's type — the pass walks blocks in **reverse** for that reason (`:1302-1330`).
2. **`length`** is the per-invocation element count and is pure hardware arithmetic:
   `256 / wave_size` on GFX11.7+ (a fixed 16×16 layout), else 16 for A/B and
   `rows*cols/wave_size` (×2 for 16-bit) for C (`:55`). `length_mul` is a separate packing factor
   for fp16-in-VGPR on pre-GFX11.7 C matrices (`:68`), and `cmat_length` is lowered as
   `length / length_mul`.
3. **`get_coordinate`** computes `(row, col)` from `nir_load_subgroup_invocation()`:
   `col = lane & 15`, `row = base_row(lane) + index * row_increase`, with `base_row` a hardware lane
   map (÷16, scaled by 8 for wave32, a bit-reversed permutation for wave64) and the two components
   **swapped for `use == A`** (`:1279-1300`).
4. **`construct`** is `nir_replicate(element, length)` into the local vector; **`extract`/`insert`**
   are `nir_vector_extract`/`_insert` at `index * length_mul`.
5. **`load`/`store`** compute the same per-lane `row`/`col`, apply the stride, **transpose the layout
   for `use == A`**, and on GFX12 with a global/SSBO source use `nir_load_deref_transpose_amd` for a
   hardware transpose (`:285-445`).
6. **`muladd`** becomes one instruction, `nir_cmat_muladd_amd` (`:589-615`), taking the signed masks
   through `glsl_apply_signedness_to_base_type`.
7. **`convert`/`transpose`** go through `convert_use`/`convert_base_type` (`:617-897`);
   **unary/binary/scalar ops** are elementwise on the vector; **bitcast/copy** are vector ops.
8. **`cmat_call` ops** are subgroup reductions (`reduce`, `reduce_finish`, `reduce_2x2`), a
   per-element op, and tensor load/store (`:955-1278`).
9. Two optimisation passes fold source modifiers into the cmat ops (`opt_cmat_modifiers`, `opt_cmat`).

**The portable half** is the *semantics*: matrices are row/col indexed, `use == A` is stored
transposed relative to B/C, `length` counts this invocation's elements, and the arithmetic ops are
elementwise. **The AMD half** is everything that names a lane layout or an instruction:
`radv_nir_cmat_length`'s constants, `radv_get_base_row`, `get_load_tr_row_col`, `shuffle_xor_imm`
(DPP/`v_permlane`), `nir_cmat_muladd_amd`, `nir_load_deref_transpose_amd`,
`nir_masked_swizzle_amd`. None of that survives a move to ir3.

## 3. The turnip design

ir3 has no matrix hardware and no 16-lane matrix register file; it does have full subgroup
execution and shared memory. Generic `nir_shuffle` does lower on ir3
(`ir3_lower_subgroups.c:760`), so arbitrary-lane reads are possible — but each one becomes a
readlane-style sequence, and a K-loop would issue one per output element. That rules out copying
RADV's shuffle-based data placement (its `shuffle_xor_imm` maps to DPP/`v_permlane`, which ir3 does
not have) and makes **shared memory** the natural home:

1. **Retype each cmat variable to a shared array** of `rows * cols` elements
   (`nir_var_mem_shared`), keeping the original cmat type on the side until the rewrite has used it.
   Unlike RADV this keeps the *whole* matrix addressable, which is what a scalar `muladd` needs.
2. **Pick the mapping once and document it in the code**: element `k` of the matrix belongs to
   invocation `k mod subgroup_size` at slot `k / subgroup_size`, with
   `(row, col) = (k / cols, k % cols)`. `cmat_get_coordinate` then returns exactly that pair, and
   every other intrinsic is defined in terms of it. Any consistent mapping works; this one needs no
   hardware knowledge, which is the point.
3. **`muladd` is the only op that needs cross-invocation reads**: for each output element this
   invocation owns, walk `k = 0..K-1`, reading `A[row][k]` and `B[k][col]` from shared memory, and
   accumulate. `C` is added from shared memory too. `nir_barrier` before and after, because the
   operands may have been written by other invocations in the same workgroup-level program.
4. **Everything else follows mechanically** from the mapping: `construct` writes the invocation's
   slots, `extract`/`insert` index the shared array, `load`/`store` walk row/col with the stride and
   the A-transpose convention, `length` is a constant, `convert`/`transpose`/`unary`/`binary`/
   `scalar`/`bitcast`/`copy` are elementwise loops, and the reduces become subgroup reductions over
   the shared array (ir3's `shuffle_xor` suffices for the row/column patterns the spec defines).
5. **Scope**: everything is `SUBGROUP` in the surface rutabaga advertises (§3 of `RE-NOTES.md`), so
   the shared array can be per-subgroup and sized `rows*cols*element_size` — 64×16 halves is 2 KB,
   the largest of the twelve entries.

## 4. Pitfalls, in the order they bite

- **Reverse block iteration** and translating types only after lowering — RADV's ordering exists for
  a reason; a forward pass reads a cmat type that has already become an array.
- **`length` vs `length_mul`**: two different numbers. Ours collapse into one because there is no
  register packing, but the intrinsic still has to return the per-invocation element count.
- **`use == A` is transposed** relative to B and C, in `load`/`store` and in `get_coordinate`.
  Getting this wrong transposes every matmul and still produces plausible numbers.
- **Barriers**: every shared write that another invocation reads needs one, and the reduces need one
  before the first lane reads a neighbour's slot.
- **All invocations must be active** for the ops — the spec requires it, and a lowering that guards
  shared writes with per-lane `if`s will deadlock against a barrier.
- **Saturating and signed masks** are part of `muladd`/`convert` semantics, not decoration.
- The advertised surface is bounded (`M = 64`, `N ∈ {64,32,16}`, F16/F32/S8/U8, subgroup scope), so
  the loops can be compile-time bounded and the general case can assert.

## 5. Commit series

| # | commit | contents | gate |
|---|---|---|---|
| 1 | `tu: cmat scaffolding and the element mapping` | new `tu_nir_lower_cooperative_matrix.cc`: retype cmat vars to shared, mapping helpers, `length`, `get_coordinate`, `construct`, `copy`, `bitcast` | builds; no feature advertisement |
| 2 | `tu: cmat memory ops` | `load`/`store` with stride, layout, A-transpose | builds |
| 3 | `tu: cmat arithmetic` | `convert`, `transpose`, `unary`/`binary`/`scalar`, `muladd` | builds |
| 4 | `tu: cmat reduces and tensor ops` | the `cmat_call_instr` set | builds |
| 5 | `tu: advertise VK_KHR_cooperative_matrix` | features + properties, gated on all of the above | device numbers match a host reference |

Commit 1 is the one worth doing first and alone: the mapping is the contract every later commit is
written against, and it is the only part where a wrong decision is invisible until the arithmetic
lands.

## 6. The `cmat_call` family: what the producer packs

Read from `vtn_cmat.c` (the authoritative side — it decides the callee signature):

| op | params | const_index |
|---|---|---|
| `reduce` (`:268-283`) | `[0]` dst deref, `[1]` src deref; `callee` = the SPIR-V function | `[0]` = the reduce flag (`w[4]`) |
| `per_element_op` (`:285-318`) | `[0]` dst, `[1]` 0, `[2]` 0, `[3]` src, `[4+i]` extra call arguments | — |
| `tensor_load` (`:379-390`) | `[0]` dst, `[1]` pointer, `[2]` layout, `[3]` view, `[4]` clip | `set_tensor_load_info`, `set_cmat_desc` |
| `tensor_store` (`:435-442`) | `[0]` pointer, `[1]` src, `[2]` layout, `[3]` view | `set_tensor_load_info` |

`params[1]`/`params[2]` on `per_element_op` are **constant zero** at emission — they are slots the
driver fills with the element coordinate, which is what makes RADV's `base_row`/`inner_idx`
construction work. A turnip lowering fills them with `(row, col)` from the mapping.

The callee is a real `nir_function`; the call therefore needs a `return_deref` for its result and the
arguments in the order the callee declares. Two things still have to be answered before it can be
written honestly: the callee's declared parameter order for the reduce form on this surface, and
whether `reduce`'s result is per-element or a subgroup-wide accumulation for the flag values
rutabaga's twelve properties can actually produce. Both are answerable from the same file; neither
was guessed here.
