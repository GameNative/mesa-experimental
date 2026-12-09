#version 450
// Per-sample interpolation, both routes at once.
//
// rgb is interpolateAtSample() of the basis attribute named by gl_SampleID.
// glslang emits InterpolateAtSample with the SampleId builtin, and the driver
// folds that to the interpolator's per-sample mode.
// a  is the sample-qualified input, which nir_lower_io loads with
// load_barycentric_sample, the same mode by a different route.
//
// With sampleShadingEnable and minSampleShading = 1.0 the shader runs once per
// covered sample, gl_SampleID is that sample, and each invocation writes its
// own sample slot of the multisampled colour target.
layout(location = 1) sample in vec4 bary_sample;
layout(location = 2) in vec4 bary_plain;
layout(location = 0) out vec4 o;

void main()
{
    o = vec4(interpolateAtSample(bary_plain, gl_SampleID).xyz, bary_sample.x);
}
