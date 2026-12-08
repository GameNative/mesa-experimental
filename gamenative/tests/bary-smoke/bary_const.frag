#version 450
// Control for the harness: writes a fixed colour with no interpolation and no
// barycentric intrinsic at all.  If this does not reach the image, the harness
// is broken and a barycentric mismatch means nothing.
layout(location = 0) out vec4 o;

void main()
{
    o = vec4(0.5, 0.25, 0.125, 1.0);
}
