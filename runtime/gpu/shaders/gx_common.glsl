// Shared declarations of the GX uber-shaders (runtime/gpu/renderer.cpp fills them).
// GX register facts: YAGCD "GX" (XF memory map, transform, lighting, texgen, TEV, BP registers).
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_scalar_block_layout : require

// XF snapshot (renderer.cpp kXfParts): only the parts the shaders read, one after the other: position / texture
// matrices 0x000-0x107, normal matrices 0x400-0x45F, post matrices 0x500-0x607, lights 0x600-0x67F, registers
// 0x1000-0x1057. XF(address) finds the word; the matrix and light loops say which part they are in.
layout(set = 0, binding = 0, std430) readonly buffer XfBlocks { uint xfw[]; };
// BP snapshot of the draw: 0x100 BP words, then 8 konst words. A uniform buffer, bound at the snapshot's place: the
// pixel shader reads it for every pixel, and from these the graphics card reads at almost no cost.
// Then what every pixel would otherwise work out from them again, as floats (renderer.cpp reg_floats): the TEV registers
// PREV, C0-C2 as they are (0-3), their low 8 bits (4-7) and those as a factor 0-256 (8-11); the konst colours (12-15)
// and as factors (16-19); 20 the fog's colour; 21 fog A x 2^24, C, B magnitude, 2^-B shift.
layout(set = 1, binding = 0, std140) uniform BpBlock { uvec4 bpw[66]; vec4 regf[22]; };
layout(set = 0, binding = 2) uniform sampler2D textures[];

layout(push_constant, scalar) uniform Push {
  uint xf_base;      // word offset of this draw's XF snapshot
  uint flags;        // vertex components present (renderer.cpp kHas*)
  uint efb_w, efb_h;
  uint tex[8];       // per texture map: descriptor index (bits 0-15, 0xFFFF: none), image scale
                     // against the guest size (bits 16-23 across, 24-31 down; 0 = as across, 1: EFB copies at the internal
                     // resolution, button pictures, HD textures)
  uint rt_light;     // ray-traced shadows: 1 + index of the draw's local light in the frame's list, 0 none
  uint rt_mat;       // ray-traced reflections: the draw's material (gpu/materials.h pack: reflectance | roughness << 8 | (class | 8 from the table) << 16 | position matrix slot << 24)
  uint col[2];       // the colour channels of a draw that has one colour (VP_ON bits 18, 19), red in the low byte
  vec2 su_scale;     // the coordinate's size / the texture's, for the stage SP_SU bits 24-28 name
} pc;

uint TEXI(uint m) { return pc.tex[m] & 0xFFFFu; }
ivec2 TEXS(uint m) {
  int x = max(1, int((pc.tex[m] >> 16) & 0xFFu)), y = int(pc.tex[m] >> 24);
  return ivec2(x, y == 0 ? x : y);
}

const uint kHasNormal = 1u, kHasNbt = 2u, kHasCol0 = 4u, kHasCol1 = 8u, kHasTex0 = 16u;  // tex: 8 bits
// Destination alpha (BP 0x42 bit 8, renderer.cpp SHSM_DST_ALPHA=1): the EFB alpha is BP 0x42 bits 0-7.
const uint kDstAlpha = 0x80000000u;
// Far-depth clamp (renderer.cpp SHSM_Z_CLAMP=1): a viewport with z range 0 and far 2^24 takes far 16777200,
// just under the 24-bit EFB's largest depth 0xFFFFFF (where GX clamps it and the far clear sits): at exactly
// 0xFFFFFF the GPU's per-pixel z / w came out one step above the clear in places and the sky flickered black.
const uint kZClamp = 0x40000000u;
// Soft effects (renderer.cpp SHSM_SOFT_FX=1): a world effect draw; bits 24-27 the internal resolution scale.
const uint kSoftFx = 0x20000000u;

// Shadow depth in 16 bits (renderer.cpp SHSM_SHADOW_DEPTH=1): flags bits 12-13 the draw's part (1 writes the
// shadow map, 2 compares against it, 3 samples it for something else), 14-16 the depth ramp's texture map, 17-19 the
// shadow map's. The low byte travels in blue, which the game's copy leaves out.
const uint kShadowShift = 12u;

const uint kXfNrm = 0x108u, kXfPost = 0x168u, kXfLight = 0x270u, kXfRegs = 0x2F0u;
uint xf_at(uint a) {
  return a >= 0x1000u ? a - 0x1000u + kXfRegs : a >= 0x600u ? a - 0x600u + kXfLight : a >= 0x500u ? a - 0x500u + kXfPost
         : a >= 0x400u ? a - 0x400u + kXfNrm : a;
}
uint XF(uint a) { return xfw[pc.xf_base + xf_at(a)]; }
float XFf(uint a) { return uintBitsToFloat(XF(a)); }
uint BP(uint r) { return bpw[r >> 2][r & 3u] & 0xFFFFFFu; }
uint KONST(uint i) { return bpw[64u + (i >> 2)][i & 3u]; }
