// Shared declarations of the GX uber-shaders (runtime/gpu/renderer.cpp fills them).
// GX register facts: YAGCD "GX" (XF memory map, transform, lighting, texgen, TEV, BP registers).
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_scalar_block_layout : require

// XF snapshot: 0x1058 words (memory 0x000-0x0FFF, registers 0x1000-0x1057).
layout(set = 0, binding = 0, std430) readonly buffer XfBlocks { uint xfw[]; };
// BP snapshot: 0x100 BP words, then 8 konst words.
layout(set = 0, binding = 1, std430) readonly buffer BpBlocks { uint bpw[]; };
layout(set = 0, binding = 2) uniform sampler2D textures[];

layout(push_constant, scalar) uniform Push {
  uint xf_base;      // word offset of this draw's XF snapshot
  uint bp_base;      // word offset of this draw's BP snapshot
  uint flags;        // vertex components present (renderer.cpp kHas*)
  uint efb_w, efb_h;
  uint tex[8];       // per texture map: descriptor index (bits 0-15, 0xFFFF: none), image scale
                     // against the guest size (bits 16-23 across, 24-31 down; 0 = as across, 1: EFB copies at the internal
                     // resolution, button pictures, HD textures)
  uint rt_light;     // ray-traced shadows: 1 + index of the draw's local light in the frame's list, 0 none
  uint rt_mat;       // ray-traced reflections: the draw's material (gpu/materials.h pack: reflectance | roughness << 8 | (class | 8 from the table) << 16 | position matrix slot << 24)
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

uint XF(uint a) { return xfw[pc.xf_base + a]; }
float XFf(uint a) { return uintBitsToFloat(XF(a)); }
uint BP(uint r) { return bpw[pc.bp_base + r] & 0xFFFFFFu; }
uint KONST(uint i) { return bpw[pc.bp_base + 0x100u + i]; }
