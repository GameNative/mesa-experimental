#version 450
// Vertex shader for the barycentric harness: three clip-space positions come in
// through a push constant so the C side can place the triangle exactly where it
// will compute the reference from.
//
//   BARY_PERSP=0  affine (NoPersp) weights, w is ignored
//   BARY_PERSP=1  perspective weights -- with w == 1 the two must agree
//
// Location 0 carries the clip position, which the PerVertexKHR control reads as
// a raw corner attribute.  Locations 1 and 2 carry the barycentric basis
// vectors (1,0,0), (0,1,0), (0,0,1): interpolated anywhere they are the
// weights of the three corners, so a centroid- or sample-qualified input of
// this attribute is directly comparable with gl_BaryCoordEXT.  Two locations
// carry the same value because one input is qualified and the other is left
// plain for interpolateAtCentroid/interpolateAtSample to name.
layout(push_constant) uniform Push {
    vec4 v[3];
} pc;

layout(location = 0) out vec4 vtx_pos;
layout(location = 1) out vec4 vtx_bary;
layout(location = 2) out vec4 vtx_bary_plain;

void main()
{
    gl_Position = pc.v[gl_VertexIndex];
    vtx_pos = pc.v[gl_VertexIndex];
    vec4 b = vec4(gl_VertexIndex == 0, gl_VertexIndex == 1,
                  gl_VertexIndex == 2, 1.0);
    vtx_bary = b;
    vtx_bary_plain = b;
}
