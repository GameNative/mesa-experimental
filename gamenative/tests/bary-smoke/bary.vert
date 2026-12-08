#version 450
// Vertex shader for the barycentric harness: three clip-space positions come in
// through a push constant so the C side can place the triangle exactly where it
// will compute the reference from.
//
//   VK_BARY_PERSP=0  affine (NoPersp) weights, w is ignored
//   VK_BARY_PERSP=1  perspective weights -- with w == 1 the two must agree
layout(push_constant) uniform Push {
    vec4 v[3];
} pc;

layout(location = 0) out vec4 vtx_pos;

void main()
{
    gl_Position = pc.v[gl_VertexIndex];
    vtx_pos = pc.v[gl_VertexIndex];
}
