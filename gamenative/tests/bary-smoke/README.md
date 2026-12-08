# Barycentric smoke test

Validates `VK_KHR_fragment_shader_barycentric` numerically. One triangle is drawn whose three vertices
the C side also knows, the fragment shader writes the weights as colour, and the image is read back
and compared against the analytic value at every covered pixel.

This is the check P4 needed: there is no hardware barycentric generator on Adreno, so the weights are
derived from the interpolator's own coordinate space, and an error there produces plausible colours
rather than a crash.

## Running it

```sh
./build.sh
adb push bary_smoke /data/local/tmp/
adb push <unstripped libvulkan_freedreno.so> /data/local/tmp/turnip/x.so
adb shell 'cd /data/local/tmp && TU_BARYCENTRIC=1 ./bary_smoke /data/local/tmp/turnip/x.so'
```

| variable | shader | expected |
|---|---|---|
| *(unset)* | `gl_BaryCoordEXT` | `RESULT: BARY-OK  perspective weights match` |
| `BARY_PERSP=0` | `gl_BaryCoordNoPerspEXT` | `RESULT: BARY-OK  affine weights match` |
| `BARY_CONST=1` | fixed colour, no interpolation | `RESULT: BARY-CONTROL-OK` |
| `BARY_PERVERTEX=1` | `pervertexEXT in vec4 v[]` | `RESULT: PIPELINE-FAILED -8` — refused, by design |

The control exists because a mismatch is ambiguous: it could be the lowering, or it could be the
harness. The control renders the same triangle with no interpolation at all, so if it fails the
harness is at fault and nothing else needs reading.

The driver must be built with the extension enabled and be **unstripped**: like the other harnesses,
this one resolves `vk_icdGetInstanceProcAddr` through `.symtab` because turnip exports nothing usable
through `.dynsym`. Strip with `llvm-strip --strip-debug`, never `--strip-all`.

## What it does not cover

`PerVertexKHR` inputs are refused rather than implemented, so there are no numbers for them. Samples
and centroid locations are lowered (they become the corresponding mode) but not exercised here.

## Notes from building it

Three things cost more time than the lowering did, and each looked like a driver bug:

- **Clipping.** A GPU clips to the viewport and does not rasterise outside it; a CPU predicate over
  NDC does. Comparing only pixels well inside the triangle is what makes the two agree.
- **A linear colour target.** Rendering into a `VK_IMAGE_TILING_LINEAR` image and reading the map
  directly is legal and gave edge pixels that disagreed with the rasteriser. The target is now
  optimal-tiled with a `vkCmdCopyImageToBuffer` read-back.
- **Row order.** Vulkan's framebuffer row 0 is NDC y = -1, not +1. Getting this backwards mirrors the
  predicted triangle, which reads exactly like a broken driver.
