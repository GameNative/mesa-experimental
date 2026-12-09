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

One mode per run:

| variable | shader | expected |
|---|---|---|
| *(unset)* | `gl_BaryCoordEXT` | `RESULT: BARY-OK  perspective weights match` |
| `BARY_PERSP=0` | `gl_BaryCoordNoPerspEXT` | `RESULT: BARY-OK  affine weights match` |
| `BARY_CONST=1` | fixed colour, no interpolation | `RESULT: BARY-CONTROL-OK` |
| `BARY_PERVERTEX=1` | `pervertexEXT in vec4 v[]` | `RESULT: PIPELINE-FAILED -8` — refused, by design |
| `BARY_CENTROID=1` | `centroid in` + `interpolateAtCentroid` | `RESULT: BARY-CENTROID-OK` |
| `BARY_SAMPLE=1` | `sample in` + `interpolateAtSample(gl_SampleID)` | `RESULT: BARY-SAMPLE-OK` |

The control exists because a mismatch is ambiguous: it could be the lowering, or it could be the
harness. The control renders the same triangle with no interpolation at all, so if it fails the
harness is at fault and nothing else needs reading.

The driver must be built with the extension enabled and be **unstripped**: like the other harnesses,
this one resolves `vk_icdGetInstanceProcAddr` through `.symtab` because turnip exports nothing usable
through `.dynsym`. Strip with `llvm-strip --strip-debug`, never `--strip-all`.

## The centroid and sample modes

Both render into a real multisampled colour target (`samples=4`, or `samples=2` if 4x is unavailable
for RGBA32F) and read it back sample by sample:

- `BARY_CENTROID=1` renders with sample shading **off**: one invocation per covered pixel. The
  fragment shader writes a `centroid`-qualified input of the barycentric basis attribute in rgb and
  `interpolateAtCentroid()` of the same attribute in alpha, so the qualifier path and the intrinsic
  path are checked together. Every fully covered pixel must equal the CPU value at the pixel centre
  (the standard 2x and 4x patterns are symmetric about the centre, so their centroid is the centre).
  A partially covered pixel whose centre is inside must also equal the centre value; one whose
  centre is outside only has the weaker spec promise that the centroid lands inside both the pixel
  and the triangle, which is checked by requiring all weights non-negative and the point they
  describe to lie within the pixel.
- `BARY_SAMPLE=1` renders with `sampleShadingEnable` and `minSampleShading = 1.0`: one invocation per
  covered sample, with `gl_SampleID` selecting it. rgb is `interpolateAtSample()` of the basis
  attribute at `gl_SampleID`, alpha is a `sample`-qualified input of the same attribute. The CPU
  reference is evaluated at each sample's **standard** Vulkan location (the `Standard Sample
  Locations` table); `standardSampleLocations` is checked before the run, because the reference is
  only meaningful if the rasteriser uses those positions. Uncovered samples must still hold the
  clear value.

A multisampled image is not a legal `vkCmdCopyImageToBuffer` source (`srcImage` must have a sample
count of one) and a resolve would only return the average of the samples — the quantity this test
must not lose. So a second pass expands the MSAA image with `texelFetch(sampler2DMS)`, writing
output column `x * S + s` for sample `s` of pixel `x`, and that single-sample image is copied out.
`vkGetPhysicalDeviceMultisamplePropertiesEXT` is called for the grid-size line in the log; it does
not report the positions themselves.

## What it does not cover

`PerVertexKHR` inputs are refused rather than implemented, so there are no numbers for them.

Still not exercised here: `interpolateAtOffset` (the at-offset lowering predates this harness and has
its own note in the port log), custom sample locations, and `interpolateAtSample` with a sample index
other than `gl_SampleID`. glslang rejects `interpolateAt*()` on `gl_BaryCoordEXT` itself ("no
matching overloaded function"), so the harness names a regular input carrying the barycentric basis
instead; the SPIR-V is then an ordinary `InterpolateAtCentroid`/`InterpolateAtSample` on an input.
The `load_barycentric_coord_{centroid,sample}` form that an `interpolateAt*()` on the built-in would
produce therefore has no GLSL spelling here and would need hand-written SPIR-V to reach.

## Notes from building it

Three things cost more time than the lowering did, and each looked like a driver bug:

- **Clipping.** A GPU clips to the viewport and does not rasterise outside it; a CPU predicate over
  NDC does. Comparing only pixels well inside the triangle is what makes the two agree.
- **A linear colour target.** Rendering into a `VK_IMAGE_TILING_LINEAR` image and reading the map
  directly is legal and gave edge pixels that disagreed with the rasteriser. The target is now
  optimal-tiled with a `vkCmdCopyImageToBuffer` read-back.
- **Row order.** Vulkan's framebuffer row 0 is NDC y = -1, not +1. Getting this backwards mirrors the
  predicted triangle, which reads exactly like a broken driver.

For the multisampled modes there is a fourth: **the MSAA image cannot be copied out**. Copying it is
invalid, and resolving it averages the per-sample values away. The expansion pass exists so each
sample is read at its own position; without it the sample mode would appear to pass while testing
only the average of the four samples.
