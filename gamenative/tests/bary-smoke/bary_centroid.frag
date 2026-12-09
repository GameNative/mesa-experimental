#version 450
// Centroid interpolation, both routes at once.
//
// rgb is the centroid-qualified input: the fragment input load carries the
// Centroid decoration, so nir_lower_io asks for load_barycentric_centroid.
// a  is interpolateAtCentroid() of the same basis attribute without a
// qualifier, an explicit interp_deref_at_centroid that nir_lower_io also turns
// into load_barycentric_centroid, but through the intrinsic path rather than
// the input-load path.
//
// The vertex shader puts the barycentric basis vectors in the attribute, so a
// correct centroid lands on weights that sum to one and are all non-negative:
// the centroid is required to be inside both the pixel and the primitive.
layout(location = 1) centroid in vec4 bary_centroid;
layout(location = 2) in vec4 bary_plain;
layout(location = 0) out vec4 o;

void main()
{
    o = vec4(bary_centroid.xyz, interpolateAtCentroid(bary_plain).x);
}
