#version 450
// Fragment shader for the barycentric harness.  Writes the barycentric weights
// as colour, so the C side can compare them against the ones it computes from
// the triangle it submitted.  One channel per vertex, in primitive vertex order.
// GLSL spells this GL_EXT_fragment_shader_barycentric; the SPIR-V capability it
// emits is FragmentBarycentricKHR and the decorations are BaryCoordKHR /
// BaryCoordNoPerspKHR, so the extension name is only the front end's spelling.
#extension GL_EXT_fragment_shader_barycentric : require

#ifndef BARY_PERSP
#define BARY_PERSP 1
#endif

layout(location = 0) out vec4 o;

void main()
{
#if BARY_PERSP
    vec3 bary = gl_BaryCoordEXT;
#else
    vec3 bary = gl_BaryCoordNoPerspEXT;
#endif
    o = vec4(bary, 1.0);
}
