#version 460
// One triangle over the whole viewport: the EFB clear with only colour or only alpha updated
// (SHSM_MASKED_CLEAR=1, renderer.cpp efb_clear); the scissor is the copy's source rectangle.
void main() {
  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
