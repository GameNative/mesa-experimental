# Cooperative-matrix smoke test

Validates `VK_KHR_cooperative_matrix` numerically. One workgroup of one subgroup runs a single
`coopMatMulAdd` in the shape the driver advertises (`M=64 N=16 K=8`, float32 A/B/C, scope subgroup),
and every one of the 1024 output elements is compared against a CPU reference.

This is the gate P5 was missing: the lowering had never executed a matrix multiply, so it had never
been contradicted. It was wrong in six places (see `LOG.md`, 2026-12-09).

## Running it

```sh
./build.sh
adb push cm_smoke_n16 /data/local/tmp/
adb push <unstripped libvulkan_freedreno.so> /data/local/tmp/turnip/x.so
adb shell 'cd /data/local/tmp && TU_COOPMAT=1 ./cm_smoke_n16 /data/local/tmp/turnip/x.so'
```

`CM_LOADSTORE=1` runs the `coopMatLoad`/`coopMatStore` variant instead of the element-at-a-time one.
They are different lowerings and both have to pass.

`cm_smoke_n32` and `cm_smoke_n64` exist to prove the opposite: those shapes need more shared memory
than the device has (33 792 B and 57 344 B against 32 768 B), so the driver does not advertise them,
and the harness reports `RESULT: NO-MATCHING-SHAPE`. Advertising them would not fail an API call —
ir3 calls `exit(1)` — so this is a test of the property list, not just of the lowering.

The driver must be built with the extension enabled and be **unstripped**: like `mesh-smoke`, the
harness resolves `vk_icdGetInstanceProcAddr` through `.symtab`, because turnip exports nothing
usable through `.dynsym`. Strip with `llvm-strip --strip-debug`, never `--strip-all`.

Expected on success:

```
RESULT: COOPMAT-OK  64x16x8 float32 muladd is correct (elementwise)
RESULT: COOPMAT-OK  64x16x8 float32 muladd is correct (coopMatLoad/Store)
```

A failure prints the count, the first mismatch, the first two rows of both sides, and
`RESULT: COOPMAT-MISMATCH`. The output buffer is pre-filled with NaN, so an element the shader never
wrote reports as NaN rather than as a plausible zero.

## Inputs

`a[]` and `b[]` are small integers, so every product is exact in f32 and a correct result is
bit-exact: the comparison tolerance is not doing any work. `CM_DUMP=1` prints the whole matrix as
`DUMP <row> <col> <got> <want>` for offline analysis.

## What it does not cover

`coopMatTranspose`, `coopMatConvert*`, the unary/binary/scalar ops, `coopMatLength` and element-wise
bitcast are not exercised by this shader. Copies and single-element access are, because the loop
structure uses them; that is how the two most recent lowering bugs were found.
