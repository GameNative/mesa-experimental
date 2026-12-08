#version 450
// Per-vertex (PerVertexKHR) interpolant: v[] is the raw attribute of each
// triangle corner rather than an interpolated value, so reading v[0] gives the
// same colour at every fragment the primitive covers.  The vertex shader writes
// its own clip position to location 0, so a correct result is a flat fill of
// that triangle's first vertex.
#extension GL_EXT_fragment_shader_barycentric : require

layout(location = 0) pervertexEXT in vec4 v[];
layout(location = 0) out vec4 o;

void main()
{
    o = vec4(v[0].xyz, 1.0);
}
