#version 450
// Expand a multisampled colour target, one output column per sample.
//
// A multisampled image cannot be copied to a buffer and a resolve only returns
// the average of the samples, so neither can show what the per-sample
// interpolator produced.  This pass reads each sample with texelFetch and
// writes it to an ordinary single-sample image, which the C side copies out.
//
// Output pixel (x * S + s, y) receives sample s of input pixel (x, y).
layout(constant_id = 0) const int S = 4;
layout(set = 0, binding = 0) uniform sampler2DMS ms;
layout(location = 0) out vec4 o;

void main()
{
    ivec2 fc = ivec2(gl_FragCoord.xy);
    o = texelFetch(ms, ivec2(fc.x / S, fc.y), fc.x % S);
}
