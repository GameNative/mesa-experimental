#version 450
// Fullscreen triangle for the MSAA expansion pass.  No vertex buffer: three
// vertices at (-1,-1), (3,-1), (-1,3) cover the viewport exactly once.
void main()
{
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
