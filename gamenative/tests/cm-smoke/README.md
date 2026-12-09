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

`cm_smoke_n32` and `cm_smoke_n64` are the same shader at N=32 and N=64. All three shapes are
advertised: the lowering gives each matrix one shared array and folds the front end's element-wise
temporaries into it, so M=64 N=16 K=8 costs 6 656 B, N=32 11 264 B and N=64 20 480 B, all inside the
device's 32 768 B. The harness reports `RESULT: NO-MATCHING-SHAPE` when the property list does not
carry the shape it was compiled for, which is also what happens to a shape that would not fit --
that matters because over budget ir3 calls `exit(1)` rather than failing an API call.

The driver must be built with the extension enabled and be **unstripped**: like `mesh-smoke`, the
harness resolves `vk_icdGetInstanceProcAddr` through `.symtab`, because turnip exports nothing
usable through `.dynsym`. Strip with `llvm-strip --strip-debug`, never `--strip-all`.

Expected on success, once per binary and per `CM_LOADSTORE`:

```
RESULT: COOPMAT-OK  64x16x8 float32 muladd is correct (elementwise)
RESULT: COOPMAT-OK  64x16x8 float32 muladd is correct (coopMatLoad/Store)
RESULT: COOPMAT-OK  64x32x8 float32 muladd is correct (elementwise)
RESULT: COOPMAT-OK  64x32x8 float32 muladd is correct (coopMatLoad/Store)
RESULT: COOPMAT-OK  64x64x8 float32 muladd is correct (elementwise)
RESULT: COOPMAT-OK  64x64x8 float32 muladd is correct (coopMatLoad/Store)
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
