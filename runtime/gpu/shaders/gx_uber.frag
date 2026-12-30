#version 460
// GX pixel uber-shader: up to 16 TEV stages in whole numbers, konst colours, swap tables,
// alpha test, EFB format quantisation (YAGCD "TEV"; BP 0x28-0x2F order, 0xC0-0xDF combiners,
// 0xE0-0xE7 registers / konst, 0xF3 alpha test, 0xF6-0xFD konst / swap selection).
// Indirect texturing (YAGCD "TEV" / "Indirect texture"; component order and fixed-point units as
// Dolphin's documentation describes them): GEN_MODE bits 16-18 stages, BP 0x27 IREF (map, coord
// per stage), 0x25 / 0x26 coordinate scales, 0x06-0x0E three 2x3 matrices (11-bit 1.10 entries,
// scale 2^(s - 17)), 0x10 + stage IND_CMD (bt, format, bias, bump alpha, matrix, wraps, add
// previous). Offsets are in 1/128 texel of the stage's texture.
// Not yet: bump alpha (logged by the renderer).
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "gx_common.glsl"

layout(location = 0) in vec4 in_col0;
layout(location = 1) in vec4 in_col1;
layout(location = 2) in vec3 in_tc[8];
layout(location = 0) out vec4 out_color;
#ifdef SHSM_DUAL
// Destination alpha: the TEV alpha for the blend factors (SRC1_ALPHA), while out_color.a is the
// constant the EFB stores.
layout(location = 0, index = 1) out vec4 out_src1;
#endif
#ifdef SHSM_GBUF  // second target: view-space normal * 0.5 + 0.5 (runtime/gpu/rt.cpp)
layout(location = 10) in vec3 in_vn;
layout(location = 11) in vec3 in_vp;
layout(location = 1) out vec4 out_normal;
// third target (bound for ray-traced shadows): RGB what is left of the pixel's colour when the
// draw's local lights are blocked (the TEV run a second time with colour channel 0 without them,
// over the result with them), A the light's number in the frame's list / 255 (0: no local light)
layout(location = 12) in vec3 in_rest;
layout(location = 2) out vec4 out_share;
#ifdef SHSM_MAT
// fourth target (ray-traced reflections; its own shader variant, so that runs without them do not
// pay for the target): the draw's material, R reflectance looking straight on, G roughness, B class (+ 8: from the table), A the draw's position matrix slot
layout(location = 3) out vec4 out_mat;
#endif
#endif

// Specialised pipelines (renderer.cpp spec_words): the registers that choose what the stages do become constants,
// so the driver unrolls the stages, drops what a draw does not use and, without an alpha test, rejects hidden
// pixels before shading them. Two things it needs for that: the loop marked [[unroll]], and no array indexed by what
// a register chooses (switches instead). Arrays stayed in memory, and shading took five times as long. Writing the
// stages out 16 times shades a fifth faster still, but each pipeline then takes three times as long to compile.
// The switches are also needed for a right picture: up to 0.1.13 these constants were gathered into local arrays
// (uint a[32] = uint[32](SP_TEV0, ...); return a[i];), and AMD's LLPC compiler (RX 9070 XT, driver 26.12.1) then drew
// textures white and characters green. Other compilers, AMD's for integrated graphics among them, drew them right.
// With SP_ON false (the general pipeline) everything is read per draw.
layout(constant_id = 0) const bool SP_ON = false;
layout(constant_id = 1) const uint SP_GEN = 0u;
layout(constant_id = 2) const uint SP_ICMD0 = 0u;
layout(constant_id = 3) const uint SP_ICMD1 = 0u;
layout(constant_id = 4) const uint SP_ICMD2 = 0u;
layout(constant_id = 5) const uint SP_ICMD3 = 0u;
layout(constant_id = 6) const uint SP_ICMD4 = 0u;
layout(constant_id = 7) const uint SP_ICMD5 = 0u;
layout(constant_id = 8) const uint SP_ICMD6 = 0u;
layout(constant_id = 9) const uint SP_ICMD7 = 0u;
layout(constant_id = 10) const uint SP_ICMD8 = 0u;
layout(constant_id = 11) const uint SP_ICMD9 = 0u;
layout(constant_id = 12) const uint SP_ICMD10 = 0u;
layout(constant_id = 13) const uint SP_ICMD11 = 0u;
layout(constant_id = 14) const uint SP_ICMD12 = 0u;
layout(constant_id = 15) const uint SP_ICMD13 = 0u;
layout(constant_id = 16) const uint SP_ICMD14 = 0u;
layout(constant_id = 17) const uint SP_ICMD15 = 0u;
layout(constant_id = 18) const uint SP_IND0 = 0u;
layout(constant_id = 19) const uint SP_IND1 = 0u;
layout(constant_id = 20) const uint SP_IND2 = 0u;
layout(constant_id = 21) const uint SP_ORD0 = 0u;
layout(constant_id = 22) const uint SP_ORD1 = 0u;
layout(constant_id = 23) const uint SP_ORD2 = 0u;
layout(constant_id = 24) const uint SP_ORD3 = 0u;
layout(constant_id = 25) const uint SP_ORD4 = 0u;
layout(constant_id = 26) const uint SP_ORD5 = 0u;
layout(constant_id = 27) const uint SP_ORD6 = 0u;
layout(constant_id = 28) const uint SP_ORD7 = 0u;
layout(constant_id = 29) const uint SP_TEV0 = 0u;
layout(constant_id = 30) const uint SP_TEV1 = 0u;
layout(constant_id = 31) const uint SP_TEV2 = 0u;
layout(constant_id = 32) const uint SP_TEV3 = 0u;
layout(constant_id = 33) const uint SP_TEV4 = 0u;
layout(constant_id = 34) const uint SP_TEV5 = 0u;
layout(constant_id = 35) const uint SP_TEV6 = 0u;
layout(constant_id = 36) const uint SP_TEV7 = 0u;
layout(constant_id = 37) const uint SP_TEV8 = 0u;
layout(constant_id = 38) const uint SP_TEV9 = 0u;
layout(constant_id = 39) const uint SP_TEV10 = 0u;
layout(constant_id = 40) const uint SP_TEV11 = 0u;
layout(constant_id = 41) const uint SP_TEV12 = 0u;
layout(constant_id = 42) const uint SP_TEV13 = 0u;
layout(constant_id = 43) const uint SP_TEV14 = 0u;
layout(constant_id = 44) const uint SP_TEV15 = 0u;
layout(constant_id = 45) const uint SP_TEV16 = 0u;
layout(constant_id = 46) const uint SP_TEV17 = 0u;
layout(constant_id = 47) const uint SP_TEV18 = 0u;
layout(constant_id = 48) const uint SP_TEV19 = 0u;
layout(constant_id = 49) const uint SP_TEV20 = 0u;
layout(constant_id = 50) const uint SP_TEV21 = 0u;
layout(constant_id = 51) const uint SP_TEV22 = 0u;
layout(constant_id = 52) const uint SP_TEV23 = 0u;
layout(constant_id = 53) const uint SP_TEV24 = 0u;
layout(constant_id = 54) const uint SP_TEV25 = 0u;
layout(constant_id = 55) const uint SP_TEV26 = 0u;
layout(constant_id = 56) const uint SP_TEV27 = 0u;
layout(constant_id = 57) const uint SP_TEV28 = 0u;
layout(constant_id = 58) const uint SP_TEV29 = 0u;
layout(constant_id = 59) const uint SP_TEV30 = 0u;
layout(constant_id = 60) const uint SP_TEV31 = 0u;
layout(constant_id = 61) const uint SP_KS0 = 0u;
layout(constant_id = 62) const uint SP_KS1 = 0u;
layout(constant_id = 63) const uint SP_KS2 = 0u;
layout(constant_id = 64) const uint SP_KS3 = 0u;
layout(constant_id = 65) const uint SP_KS4 = 0u;
layout(constant_id = 66) const uint SP_KS5 = 0u;
layout(constant_id = 67) const uint SP_KS6 = 0u;
layout(constant_id = 68) const uint SP_KS7 = 0u;
layout(constant_id = 69) const uint SP_FOG = 0u;
layout(constant_id = 70) const uint SP_AT = 0u;
layout(constant_id = 71) const uint SP_ZT = 0u;
layout(constant_id = 72) const uint SP_FMT = 0u;
layout(constant_id = 73) const uint SP_TEX = 0u;
layout(constant_id = 74) const uint SP_SU = 0u;  // bit per stage, from bit 16 per indirect lookup: the coordinate's size is the texture's
// gx_uber.vert's constants: how the coordinates are made
layout(constant_id = 75) const uint VP_ON = 0u;
layout(constant_id = 80) const uint VP_GEN0 = 0u;
layout(constant_id = 81) const uint VP_GEN1 = 0u;
layout(constant_id = 82) const uint VP_GEN2 = 0u;
layout(constant_id = 83) const uint VP_GEN3 = 0u;
layout(constant_id = 84) const uint VP_GEN4 = 0u;
layout(constant_id = 85) const uint VP_GEN5 = 0u;
layout(constant_id = 86) const uint VP_GEN6 = 0u;
layout(constant_id = 87) const uint VP_GEN7 = 0u;
// The coordinate's third component is always 1: nothing to divide by.
bool affine(uint i) {
  if (!SP_ON || (VP_ON & 1u) == 0u) return false;
  uint g = i == 0u ? VP_GEN0 : i == 1u ? VP_GEN1 : i == 2u ? VP_GEN2 : i == 3u ? VP_GEN3
         : i == 4u ? VP_GEN4 : i == 5u ? VP_GEN5 : i == 6u ? VP_GEN6 : VP_GEN7;
  return (g & 0x20000u) != 0u;  // renderer.cpp spec_vertex_words
}
uint R_GEN() { return SP_ON ? SP_GEN : BP(0x00u); }
uint R_IND(uint i) {
  if (!SP_ON) return BP(0x25u + i);
  return i == 0u ? SP_IND0 : i == 1u ? SP_IND1 : SP_IND2;
}
uint R_KS(uint i) {
  if (!SP_ON) return BP(0xF6u + i);
  switch (i) {
    case 0u: return SP_KS0;
    case 1u: return SP_KS1;
    case 2u: return SP_KS2;
    case 3u: return SP_KS3;
    case 4u: return SP_KS4;
    case 5u: return SP_KS5;
    case 6u: return SP_KS6;
    default: return SP_KS7;
  }
}
uint R_ORD(uint i) {
  if (!SP_ON) return BP(0x28u + i);
  switch (i) {
    case 0u: return SP_ORD0;
    case 1u: return SP_ORD1;
    case 2u: return SP_ORD2;
    case 3u: return SP_ORD3;
    case 4u: return SP_ORD4;
    case 5u: return SP_ORD5;
    case 6u: return SP_ORD6;
    default: return SP_ORD7;
  }
}
uint R_TEV(uint i) {
  if (!SP_ON) return BP(0xC0u + i);
  switch (i) {
    case 0u: return SP_TEV0;
    case 1u: return SP_TEV1;
    case 2u: return SP_TEV2;
    case 3u: return SP_TEV3;
    case 4u: return SP_TEV4;
    case 5u: return SP_TEV5;
    case 6u: return SP_TEV6;
    case 7u: return SP_TEV7;
    case 8u: return SP_TEV8;
    case 9u: return SP_TEV9;
    case 10u: return SP_TEV10;
    case 11u: return SP_TEV11;
    case 12u: return SP_TEV12;
    case 13u: return SP_TEV13;
    case 14u: return SP_TEV14;
    case 15u: return SP_TEV15;
    case 16u: return SP_TEV16;
    case 17u: return SP_TEV17;
    case 18u: return SP_TEV18;
    case 19u: return SP_TEV19;
    case 20u: return SP_TEV20;
    case 21u: return SP_TEV21;
    case 22u: return SP_TEV22;
    case 23u: return SP_TEV23;
    case 24u: return SP_TEV24;
    case 25u: return SP_TEV25;
    case 26u: return SP_TEV26;
    case 27u: return SP_TEV27;
    case 28u: return SP_TEV28;
    case 29u: return SP_TEV29;
    case 30u: return SP_TEV30;
    default: return SP_TEV31;
  }
}
uint R_ICMD(uint i) {
  if (!SP_ON) return BP(0x10u + i);
  switch (i) {
    case 0u: return SP_ICMD0;
    case 1u: return SP_ICMD1;
    case 2u: return SP_ICMD2;
    case 3u: return SP_ICMD3;
    case 4u: return SP_ICMD4;
    case 5u: return SP_ICMD5;
    case 6u: return SP_ICMD6;
    case 7u: return SP_ICMD7;
    case 8u: return SP_ICMD8;
    case 9u: return SP_ICMD9;
    case 10u: return SP_ICMD10;
    case 11u: return SP_ICMD11;
    case 12u: return SP_ICMD12;
    case 13u: return SP_ICMD13;
    case 14u: return SP_ICMD14;
    default: return SP_ICMD15;
  }
}
// Only the parts that choose what is done: the values next to them in the register (fog C, the alpha test's
// references) are read on their own. Put together again, AMD's compiler no longer saw the constants: every shader kept
// all fog functions and a possible discard, which can keep a card from rejecting hidden pixels before shading them.
uint R_FOG() { return SP_ON ? SP_FOG : BP(0xF1u); }
uint R_AT() { return SP_ON ? SP_AT : BP(0xF3u); }
bool R_SOFT() { return SP_ON ? (SP_FMT & 0x10000u) != 0u : (pc.flags & kSoftFx) != 0u; }
bool NO_ALPHA() { return SP_ON && (SP_FMT & 0x40000u) != 0u; }  // nothing reads the alpha this draw makes
bool R_DST_ALPHA() { return SP_ON ? (SP_FMT & 0x20000u) != 0u : (pc.flags & kDstAlpha) != 0u; }
uint R_ZT() { return SP_ON ? SP_ZT : BP(0xF5u); }
uint R_FMT() { return SP_ON ? SP_FMT & 7u : BP(0x43u) & 7u; }
uint R_SHADOW() { return SP_ON ? (SP_FMT >> 8) & 0xFFu : (pc.flags >> kShadowShift) & 0xFFu; }
bool TEX_OK(uint m) { return SP_ON ? ((SP_TEX >> m) & 1u) != 0u : TEXI(m) != 0xFFFFu; }

// SHSM_SOFT_FX (kSoftFx): an effect's texture lookup. Where the texture is squeezed on screen much harder one
// way than the other (footprint axes more than 4:1), the footprint is stretched by the internal resolution
// scale along its long axis: there the texels average as they did at 1x, while the short axis and textures
// seen face-on (icons, magnified sprites) keep the internal resolution's detail. The sampler filters
// anisotropically, so the long footprint is averaged along its length, not blurred into a lower level.
vec4 soft_lookup(uint ti, vec2 st) {
  vec2 sz = vec2(textureSize(textures[ti], 0));
  vec2 gx = dFdx(st) * sz, gy = dFdy(st) * sz;  // screen x / y steps in texels
  float e = dot(gx, gx), g = dot(gy, gy), f = dot(gx, gy);
  float root = sqrt(max(0.0, (e - g) * (e - g) + 4.0 * f * f));
  float lmax = 0.5 * (e + g + root), lmin = max(0.5 * (e + g - root), 1e-12);
  float scale = float((pc.flags >> 24) & 15u);
  if (lmax > 16.0 * lmin && scale > 1.0) {  // axes ratio > 4
    // long axis of the footprint in texel space: eigenvector of gx gx^T + gy gy^T for lmax
    float mxx = gx.x * gx.x + gy.x * gy.x, mxy = gx.x * gx.y + gy.x * gy.y, myy = gx.y * gx.y + gy.y * gy.y;
    vec2 a = abs(mxy) > 1e-12 ? vec2(lmax - myy, mxy) : (mxx >= myy ? vec2(1.0, 0.0) : vec2(0.0, 1.0));
    a = normalize(a);
    gx += (scale - 1.0) * dot(gx, a) * a;
    gy += (scale - 1.0) * dot(gy, a) * a;
  }
  return textureGrad(textures[ti], st, gx / sz, gy / sz);
}

// SHSM_SHADOW_DEPTH. The game's shadow maps hold depth as the red byte of a 256-texel ramp (255 at the light down
// to 0 far away) looked up with 1 - near / distance: 256 steps, a metre and more each at street-lamp distance.
// Low things cast nothing, and surfaces shadow themselves in dashes where two steps meet. Same value, 65536 steps:
float shadow_value(float s) { return clamp((1.0 - s) * 65536.0, 0.0, 65535.0); }

// How much of the pixel is in shadow (0-1): the four shadow map texels around st, each compared at 16 bits (red the
// high byte, blue the low one), weighted by distance. The pixel's own plane gives the depth at each texel's centre, so
// surfaces at a slant to the light do not shadow themselves.
float shadow_lookup(uint ti, vec2 st, float ref) {
  vec2 sz = vec2(textureSize(textures[ti], 0));
  vec2 p = st * sz - 0.5, f = fract(p);
  vec4 d = round(textureGather(textures[ti], (floor(p) + 1.0) / sz, 0) * 255.0) * 256.0 +
           round(textureGather(textures[ti], (floor(p) + 1.0) / sz, 2) * 255.0);
  vec2 gx = dFdx(p), gy = dFdy(p);
  float rx = dFdx(ref), ry = dFdy(ref), det = gx.x * gy.y - gx.y * gy.x;
  vec2 g = abs(det) > 1e-12 ? vec2(rx * gy.y - ry * gx.y, ry * gx.x - rx * gy.x) / det : vec2(0.0);
  vec4 off = g.x * (vec4(0.0, 1.0, 1.0, 0.0) - f.x) + g.y * (vec4(1.0, 1.0, 0.0, 0.0) - f.y);
  float lim = 2.0 + 0.02 * ref;
  vec4 m = vec4(greaterThan(d, ref + clamp(off, -lim, lim) + 2.0));
  return mix(mix(m.w, m.z, f.x), mix(m.x, m.y, f.x), f.y);
}

// The stages compute in floats. Everything they hold is a whole number well below 2^24, which a float holds exactly, so
// the results are those of the integer hardware; and graphics cards multiply floats at full speed, 32-bit integers at
// a quarter of it (AMD).
float comp(vec4 c, uint i) { return i == 0u ? c.r : i == 1u ? c.g : i == 2u ? c.b : c.a; }

vec4 swap(vec4 c, uint table) {  // swap table n: BP 0xF6 + 2n bits 0-3 (r, g), 0xF7 + 2n (b, a)
  uint a = R_KS(2u * table), b = R_KS(2u * table + 1u);
  return vec4(comp(c, a & 3u), comp(c, (a >> 2) & 3u), comp(c, b & 3u), comp(c, (b >> 2) & 3u));
}

float konst_frac(uint sel) {  // 0-7: 1, 7/8, 3/4, 5/8, 1/2, 3/8, 1/4, 1/8
  return float(sel == 0u ? 255 : sel <= 3u ? 255 - 32 * int(sel) : 256 - 32 * int(sel));
}

vec4 konst(uint i) { return regf[12u + i]; }
vec3 konst_c(uint sel) {
  if (sel < 8u) return vec3(konst_frac(sel));
  if (sel >= 0x0Cu && sel <= 0x0Fu) return konst(sel - 0x0Cu).rgb;
  if (sel >= 0x10u) return vec3(comp(konst((sel - 0x10u) & 3u), (sel - 0x10u) >> 2));
  return vec3(0.0);
}
float konst_a(uint sel) {
  if (sel < 8u) return konst_frac(sel);
  if (sel >= 0x10u) return comp(konst((sel - 0x10u) & 3u), (sel - 0x10u) >> 2);
  return 0.0;
}

vec3 factor(vec3 c) { return floor(c * (129.0 / 128.0)); }  // 0-255 -> 0-256: c + (c >> 7)
// d + bias +- the mean of a and b by c, times 1, 2, 4 or 1/2, rounded as the hardware does. a and b are 0-255.
// c is a factor, 0-256 (factor()). az .. co: input a, b or c is known to be zero, or c one: constants, which leave most of
// the sum out.
vec3 tev_op(vec3 a, vec3 b, vec3 c, vec3 d, uint bias, bool sub, uint scale, bool az, bool bz, bool cz, bool co) {
  float k = scale == 0u ? 1.0 : scale == 1u ? 2.0 : scale == 2u ? 4.0 : 0.5;
  if (bias == 1u) d += 128.0;
  else if (bias == 2u) d -= 128.0;
  if (cz || co) {  // a or b alone
    if (cz ? !az : !bz) d = sub ? d - (cz ? a : b) : d + (cz ? a : b);
    return scale == 3u ? floor(d * 0.5 + 0.5) : d * k;
  }
  if (az && bz) return scale == 3u ? floor(d * 0.5 + 0.5) : d * k;
  vec3 l = az ? b * c : bz ? a * (256.0 - c) : (b - a) * c + a * 256.0;
  return floor((d * 256.0 + (sub ? -l : l)) * (k / 256.0) + 0.5);
}

bool alpha_cmp(uint f, float a, float ref) {
  switch (f) {
    case 0u: return false;
    case 1u: return a < ref;
    case 2u: return a == ref;
    case 3u: return a <= ref;
    case 4u: return a > ref;
    case 5u: return a != ref;
    case 6u: return a >= ref;
    default: return true;
  }
}

// What the stages work on.
vec4 r0, r1, r2, r3;  // PREV, C0, C1, C2
vec4 ras0, ras1;      // the two colour channels
// Which of them may be outside 0-255 (bits 0-3 colour, 4-7 alpha): inputs a, b and c take the low 8 bits. Known when
// the pipeline is made, as a stage's clamp bit is.
uint wide = 0xFFu;
vec3 low8(vec3 x, bool w) { return w ? x - 256.0 * floor(x * (1.0 / 256.0)) : x; }
bool wide_c(uint i) { return i < 8u && ((wide >> ((i >> 1) + ((i & 1u) << 2))) & 1u) != 0u; }
bool wide_a(uint i) { return i < 4u && ((wide >> (4u + i)) & 1u) != 0u; }
// Which of them no stage has written yet (the same bits): their forms are ready in regf.
uint fresh = 0xFFu;
bool fresh_c(uint i) { return SP_ON && i < 8u && ((fresh >> ((i >> 1) + ((i & 1u) << 2))) & 1u) != 0u; }
bool fresh_a(uint i) { return SP_ON && i < 4u && ((fresh >> (4u + i)) & 1u) != 0u; }
// A colour channel that is the same all over the draw.
bool one_colour(uint chan) { return SP_ON && chan < 2u && (VP_ON & (0x40000u << chan)) != 0u; }
uvec4 draw_colour(uint chan) { return (uvec4(pc.col[chan]) >> uvec4(0u, 8u, 16u, 24u)) & 255u; }
ivec4 indtex0 = ivec4(0), indtex1 = ivec4(0), indtex2 = ivec4(0), indtex3 = ivec4(0);  // indirect lookups
ivec2 prev_tc = ivec2(0);  // the previous stage's texture coordinate (1/128 texel), for add previous
uint shadow;
float shadow_ref = 0.0, shadow_amount = 0.0;  // this pixel's own shadow depth, and how much of it is shadowed
vec4 last_tex = vec4(0.0);  // the last stage's texel: Z textures use it

vec3 coord_in(uint i) {
  switch (i) {
    case 0u: return in_tc[0];
    case 1u: return in_tc[1];
    case 2u: return in_tc[2];
    case 3u: return in_tc[3];
    case 4u: return in_tc[4];
    case 5u: return in_tc[5];
    case 6u: return in_tc[6];
    default: return in_tc[7];
  }
}
vec3 colour_in(uint i, vec4 tex, vec4 ras, vec3 kc) {  // CPREV APREV C0 A0 C1 A1 C2 A2 TEXC TEXA RASC RASA ONE HALF KONST ZERO
  switch (i) {
    case 0u: return r0.rgb;
    case 1u: return vec3(r0.a);
    case 2u: return r1.rgb;
    case 3u: return vec3(r1.a);
    case 4u: return r2.rgb;
    case 5u: return vec3(r2.a);
    case 6u: return r3.rgb;
    case 7u: return vec3(r3.a);
    case 8u: return tex.rgb;
    case 9u: return vec3(tex.a);
    case 10u: return ras.rgb;
    case 11u: return vec3(ras.a);
    case 12u: return vec3(255.0);
    case 13u: return vec3(128.0);
    case 14u: return kc;
    default: return vec3(0.0);
  }
}
float alpha_in(uint i, vec4 tex, vec4 ras, float ka) {  // APREV A0 A1 A2 TEXA RASA KONST ZERO
  switch (i) {
    case 0u: return r0.a;
    case 1u: return r1.a;
    case 2u: return r2.a;
    case 3u: return r3.a;
    case 4u: return tex.a;
    case 5u: return ras.a;
    case 6u: return ka;
    default: return 0.0;
  }
}

vec3 reg_c(uint form, uint i) { return (i & 1u) != 0u ? vec3(regf[form + (i >> 1)].a) : regf[form + (i >> 1)].rgb; }

// The size the game knows of texture map m: its image's, without the internal resolution. In floats, and exact: the
// fractions are multiples of 1 / 255 or more. Dividing whole numbers took AMD's compiler some 60 instructions a pixel.
vec2 guest_size(uint m) { return floor(vec2(textureSize(textures[TEXI(m)], 0)) / vec2(TEXS(m)) + 0.001); }

// Indirect lookup i.
ivec4 indirect(uint i) {
  uint iref = R_IND(2u) >> (6u * i);
  uint imap = iref & 7u, icoord = (iref >> 3) & 7u;
  uint ss = R_IND(i < 2u ? 0u : 1u) >> (8u * (i & 1u));
  vec3 t = coord_in(icoord);
  vec2 uv = (affine(icoord) || t.z == 0.0 ? t.xy : t.xy / t.z) / vec2(float(1u << (ss & 15u)), float(1u << ((ss >> 4) & 15u)));
  if (!TEX_OK(imap)) return ivec4(0);
  if (((SP_SU >> (16u + i)) & 1u) == 0u) {  // texels = coordinate x SU size, as for the regular lookups below
    vec2 su = vec2((BP(0x30u + 2u * icoord) & 0xFFFFu) + 1u, (BP(0x31u + 2u * icoord) & 0xFFFFu) + 1u);
    vec2 isz = guest_size(imap);
    if (su != isz) uv *= su / isz;
  }
  return ivec4(round(texture(textures[TEXI(imap)], uv) * 255.0));
}

// TEV stage s: its part of BP 0x28 + s / 2 (map, coordinate, channel), BP 0xC0 + 2 s (colour), 0xC1 + 2 s (alpha),
// 0x10 + s (indirect), and the konst selection of its pair, 0xF6 + s / 2.
void stage(uint s, uint ord, uint cc, uint ac, uint icmd, uint ks) {
  uint map = ord & 7u, coord = (ord >> 3) & 7u, chan = (ord >> 7) & 7u;
  bool tex_on = (ord & 0x40u) != 0u;

  vec4 tex = vec4(255.0);
  // Every stage has a texture coordinate, in 1/128 texel, also with the lookup disabled
  // (GX_TEX_DISABLE: the tangent / binormal stages of GXSetTevIndBumpST only compute an offset for
  // the next stage). Without a texture the size is the coordinate's scale, BP 0x30 / 0x31 + 2 *
  // coord (SU_SSIZE / SU_TSIZE, size - 1), which the SDK takes from the stage's texture map.
  bool lookup = tex_on && TEX_OK(map);
  {
    vec3 t = coord_in(coord);
    vec2 st = affine(coord) || t.z == 0.0 ? t.xy : t.xy / t.z;
    vec2 tsize;  // guest texels
    // The rasteriser scales every coordinate by its SU size into texels, whatever texture is looked up.
    // The SDK keeps that size equal to the texture's; post effects that give texels directly set it to 1.
    vec2 susize = vec2((BP(0x30u + 2u * coord) & 0xFFFFu) + 1u, (BP(0x31u + 2u * coord) & 0xFFFFu) + 1u);
    tsize = susize;
    if (lookup && ((SP_SU >> s) & 1u) == 0u) {
      tsize = guest_size(map);
      if (SP_ON && (SP_SU >> 24) == s + 1u) st *= pc.su_scale;
      else if (susize != tsize) st *= susize / tsize;
    }
    if (icmd == 0u) {
      if (lookup)
        tex = round((R_SOFT() ? soft_lookup(TEXI(map), st)
                                                       : texture(textures[TEXI(map)], st)) * 255.0);
      if (shadow != 0u && lookup) {
        if ((shadow & 2u) != 0u && map == ((shadow >> 5) & 7u)) {
          tex.b = tex.r;  // an IA8 texture's intensity: blue holds the low byte
          if ((shadow & 1u) == 0u) shadow_amount = shadow_lookup(TEXI(map), st, shadow_ref);
        } else if ((shadow & 3u) != 3u && map == ((shadow >> 2) & 7u)) {
          shadow_ref = shadow_value(st.x);
        }
      }
      prev_tc = ivec2(st * tsize * 128.0);
    } else {
      uint bt = icmd & 3u, fmt = (icmd >> 2) & 3u, bias = (icmd >> 4) & 7u, mid = (icmd >> 9) & 15u;
      uint sw = (icmd >> 13) & 7u, tw = (icmd >> 16) & 7u;
      bool fb = ((icmd >> 20) & 1u) != 0u;
      ivec4 it = bt == 0u ? indtex0 : bt == 1u ? indtex1 : bt == 2u ? indtex2 : indtex3;
      ivec3 crd = ivec3(it.a, it.b, it.g);  // s, t, u
      int fmask = fmt == 0u ? 255 : fmt == 1u ? 31 : fmt == 2u ? 15 : 7;
      crd &= fmask;
      int bv = fmt == 0u ? -128 : 1;
      if ((bias & 1u) != 0u) crd.x += bv;
      if ((bias & 2u) != 0u) crd.y += bv;
      if ((bias & 4u) != 0u) crd.z += bv;
      ivec2 fix = ivec2(st * tsize * 128.0);  // coordinate in 1/128 texel
      ivec2 off = ivec2(0);
      if (mid >= 1u && mid <= 3u) {
        uint b = 0x06u + 3u * (mid - 1u);
        uint A = BP(b), B = BP(b + 1u), C = BP(b + 2u);
        ivec3 m0 = ivec3(int(A & 0x7FFu), int(B & 0x7FFu), int(C & 0x7FFu));
        ivec3 m1 = ivec3(int((A >> 11) & 0x7FFu), int((B >> 11) & 0x7FFu), int((C >> 11) & 0x7FFu));
        m0 = (m0 << 21) >> 21;
        m1 = (m1 << 21) >> 21;
        int sc = int(((A >> 22) & 3u) | (((B >> 22) & 3u) << 2) | (((C >> 22) & 1u) << 4)) - 17;
        off = ivec2(m0.x * crd.x + m0.y * crd.y + m0.z * crd.z, m1.x * crd.x + m1.y * crd.y + m1.z * crd.z) >> 3;
        off = sc >= 0 ? off << sc : off >> (-sc);
      } else if (mid >= 5u && mid <= 7u) {  // dynamic S
        uint A = BP(0x06u + 3u * (mid - 5u)), B = BP(0x07u + 3u * (mid - 5u)), C = BP(0x08u + 3u * (mid - 5u));
        int sc = int(((A >> 22) & 3u) | (((B >> 22) & 3u) << 2) | (((C >> 22) & 1u) << 4)) - 17;
        off = (fix * crd.xx) >> 8;
        off = sc >= 0 ? off << sc : off >> (-sc);
      } else if (mid >= 9u && mid <= 11u) {  // dynamic T
        uint A = BP(0x06u + 3u * (mid - 9u)), B = BP(0x07u + 3u * (mid - 9u)), C = BP(0x08u + 3u * (mid - 9u));
        int sc = int(((A >> 22) & 3u) | (((B >> 22) & 3u) << 2) | (((C >> 22) & 1u) << 4)) - 17;
        off = (fix * crd.yy) >> 8;
        off = sc >= 0 ? off << sc : off >> (-sc);
      }
      // wrap the regular coordinate: 0 off, 1-5 256 / 128 / 64 / 32 / 16 texels, 6 zero
      if (sw == 6u) fix.x = 0;
      else if (sw != 0u) fix.x = fix.x & ((256 >> (sw - 1u)) * 128 - 1);
      if (tw == 6u) fix.y = 0;
      else if (tw != 0u) fix.y = fix.y & ((256 >> (tw - 1u)) * 128 - 1);
      // Add previous (bit 20) adds the previous stage's whole coordinate, not only its offset:
      // GXSetTevIndRepeat (no matrix, both wraps zero, add previous) samples another map at the
      // coordinate the stage before computed.
      ivec2 tc = fix + off;
      if (fb) tc += prev_tc;
      prev_tc = tc;
      if (lookup) {
        vec2 st2 = vec2(tc) / (tsize * 128.0);
        tex = round(textureGrad(textures[TEXI(map)], st2, dFdx(st), dFdy(st)) * 255.0);
      }
    }
  }
  last_tex = tex;
  tex = swap(tex, (ac >> 2) & 3u);
  vec4 ras = chan == 0u ? ras0 : chan == 1u ? ras1 : vec4(0.0);
  ras = swap(ras, ac & 3u);
  const bool flat_ras = one_colour(chan);
  vec4 ras_f = vec4(0.0);  // as a factor
  if (flat_ras) {
    uvec4 q = draw_colour(chan);
    ras_f = swap(vec4(q + (q >> 7)), ac & 3u);
  }

  uint kcsel = (s & 1u) != 0u ? (ks >> 14) & 31u : (ks >> 4) & 31u;
  uint kasel = (s & 1u) != 0u ? (ks >> 19) & 31u : (ks >> 9) & 31u;
  vec3 kc = konst_c(kcsel);
  float ka = konst_a(kasel);

  uint sa = (cc >> 12) & 15u, sb = (cc >> 8) & 15u, sc = (cc >> 4) & 15u;
  uint ta = (ac >> 13) & 7u, tb = (ac >> 10) & 7u, tc = (ac >> 7) & 7u;
  vec3 ca = fresh_c(sa) ? reg_c(4u, sa) : low8(colour_in(sa, tex, ras, kc), wide_c(sa));
  vec3 cb = fresh_c(sb) ? reg_c(4u, sb) : low8(colour_in(sb, tex, ras, kc), wide_c(sb));
  vec3 ccc = colour_in(sc, tex, ras, kc), cd = colour_in(cc & 15u, tex, ras, kc);
  float aa = fresh_a(ta) ? regf[4u + ta].a : low8(vec3(alpha_in(ta, tex, ras, ka)), wide_a(ta)).x;
  float ab = fresh_a(tb) ? regf[4u + tb].a : low8(vec3(alpha_in(tb, tex, ras, ka)), wide_a(tb)).x;
  float acc = alpha_in(tc, tex, ras, ka), ad = alpha_in((ac >> 4) & 7u, tex, ras, ka);

  const bool caz = sa == 15u, cbz = sb == 15u, ccz = sc == 15u, cco = sc == 12u || (sc == 14u && kcsel == 0u);
  const bool aaz = ta == 7u, abz = tb == 7u, acz = tc == 7u, aco = tc == 6u && kasel == 0u;
  vec3 cres;
  uint cbias = (cc >> 16) & 3u, cscale = (cc >> 20) & 3u;
  bool csub = ((cc >> 18) & 1u) != 0u;
  if (cbias == 3u) {  // compare: op bit 18 (0 GT, 1 EQ), scale bits select R8 / GR16 / BGR24 / RGB8
    if (cscale == 3u) {
      bvec3 m = csub ? equal(ca, cb) : greaterThan(ca, cb);
      cres = cd + vec3(m.x ? ccc.x : 0.0, m.y ? ccc.y : 0.0, m.z ? ccc.z : 0.0);
    } else {
      vec3 w = vec3(1.0, cscale >= 1u ? 256.0 : 0.0, cscale == 2u ? 65536.0 : 0.0);
      float va = dot(ca, w), vb = dot(cb, w);
      bool m = csub ? va == vb : va > vb;
      cres = cd + (m ? ccc : vec3(0.0));
      if ((shadow & 3u) == 2u && map == ((shadow >> 5) & 7u)) cres = cd + round(ccc * shadow_amount);
    }
  } else {
    vec3 cf = fresh_c(sc) ? reg_c(8u, sc)
              : flat_ras && (sc == 10u || sc == 11u) ? (sc == 10u ? ras_f.rgb : vec3(ras_f.a))
              : SP_ON && sc == 14u && kcsel >= 0x0Cu ? (kcsel <= 0x0Fu ? regf[4u + kcsel].rgb : vec3(comp(regf[16u + ((kcsel - 0x10u) & 3u)], (kcsel - 0x10u) >> 2)))
              : factor(low8(ccc, wide_c(sc)));
    cres = tev_op(ca, cb, cf, cd, cbias, csub, cscale, caz, cbz, ccz, cco);
  }
  const bool cclamp = ((cc >> 19) & 1u) != 0u, aclamp = ((ac >> 19) & 1u) != 0u;
  // Cannot leave 0-255: a mean of two such values with nothing added (halved or not), one of them picked, or d alone.
  const uint sd = cc & 15u, td = (ac >> 4) & 7u;
  const bool cnone = (ccz && caz) || (cco && cbz) || (caz && cbz);
  const bool cin = SP_ON && (cbias == 3u ? sd == 15u && !wide_c(sc)
                             : cbias == 0u && (cscale == 0u || cscale == 3u) && (cnone ? !wide_c(sd) : sd == 15u && !csub));
  if (!cin) cres = cclamp ? clamp(cres, 0.0, 255.0) : clamp(cres, -1024.0, 1023.0);

  float ares;
  uint abias = (ac >> 16) & 3u, ascale = (ac >> 20) & 3u;
  bool asub = ((ac >> 18) & 1u) != 0u;
  if (abias == 3u) {
    vec3 w = vec3(1.0, ascale >= 1u ? 256.0 : 0.0, ascale == 2u ? 65536.0 : 0.0);
    float va = ascale == 3u ? aa : dot(ca, w), vb = ascale == 3u ? ab : dot(cb, w);
    bool m = asub ? va == vb : va > vb;
    ares = ad + (m ? acc : 0.0);
  } else {
    float af = fresh_a(tc) ? regf[8u + tc].a : flat_ras && tc == 5u ? ras_f.a
               : SP_ON && tc == 6u && kasel >= 0x10u ? comp(regf[16u + ((kasel - 0x10u) & 3u)], (kasel - 0x10u) >> 2)
               : factor(low8(vec3(acc), wide_a(tc))).x;
    ares = tev_op(vec3(aa), vec3(ab), vec3(af), vec3(ad), abias, asub, ascale, aaz, abz, acz, aco).x;
  }
  const bool anone = (acz && aaz) || (aco && abz) || (aaz && abz);
  const bool ain = SP_ON && (abias == 3u ? td == 7u && !wide_a(tc)
                             : abias == 0u && (ascale == 0u || ascale == 3u) && (anone ? !wide_a(td) : td == 7u && !asub));
  if (!ain) ares = aclamp ? clamp(ares, 0.0, 255.0) : clamp(ares, -1024.0, 1023.0);

  uint cdst = (cc >> 22) & 3u, adst = (ac >> 22) & 3u;
  if (SP_ON) {
    wide = cclamp || cin ? wide & ~(1u << cdst) : wide | (1u << cdst);
    wide = aclamp || ain ? wide & ~(16u << adst) : wide | (16u << adst);
    fresh &= ~((1u << cdst) | (16u << adst));
  }
  if (cdst == 0u) r0.rgb = cres;
  else if (cdst == 1u) r1.rgb = cres;
  else if (cdst == 2u) r2.rgb = cres;
  else r3.rgb = cres;
  if (adst == 0u) r0.a = ares;
  else if (adst == 1u) r1.a = ares;
  else if (adst == 2u) r2.a = ares;
  else r3.a = ares;
}

void run_stages(uint stages) {
  [[unroll]] for (uint s = 0u; s < stages; ++s)
    stage(s, R_ORD(s / 2u) >> ((s & 1u) != 0u ? 12u : 0u), R_TEV(2u * s), R_TEV(2u * s + 1u), R_ICMD(s), R_KS(s / 2u));
}

// The pixel is what the last stage made, whichever register it names (bits 22-23), colour and alpha each. Nearly
// every draw ends in PREV; some mirrors add their reflection in a last stage that names C0 (docs/DISCOVERY.md).
vec4 tev_register(uint i) { return i == 0u ? r0 : i == 1u ? r1 : i == 2u ? r2 : r3; }

void main() {
  r0 = regf[0];
  r1 = regf[1];
  r2 = regf[2];
  r3 = regf[3];
  ras0 = one_colour(0u) ? vec4(draw_colour(0u)) : round(in_col0 * 255.0);  // (0-1 at the vertices, so between them too)
  ras1 = one_colour(1u) ? vec4(draw_colour(1u)) : round(in_col1 * 255.0);

  uint gen = R_GEN();
  uint stages = ((gen >> 10) & 15u) + 1u;
  uint nind = (gen >> 16) & 7u;
  if (nind > 0u) indtex0 = indirect(0u);
  if (nind > 1u) indtex1 = indirect(1u);
  if (nind > 2u) indtex2 = indirect(2u);
  if (nind > 3u) indtex3 = indirect(3u);
  shadow = R_SHADOW();
  const uint out_c = (R_TEV(2u * stages - 2u) >> 22) & 3u, out_a = (R_TEV(2u * stages - 1u) >> 22) & 3u;
#ifdef SHSM_GBUF
  // Draws lit by a local light: the stages run twice, first with the channel colour that is left
  // without that light (its result is kept), then as the game set them up.
  vec3 unlit = vec3(0.0);
  if (pc.rt_light != 0u) {
    vec4 s0 = r0, s1 = r1, s2 = r2, s3 = r3, lit = ras0;
    ras0.rgb = round(clamp(in_rest, 0.0, 1.0) * 255.0);
    run_stages(stages);
    unlit = clamp(tev_register(out_c).rgb, 0.0, 255.0);
    r0 = s0;
    r1 = s1;
    r2 = s2;
    r3 = s3;
    ras0 = lit;
    prev_tc = ivec2(0);
    wide = fresh = 0xFFu;
  }
#endif
  run_stages(stages);

  vec4 outc = vec4(tev_register(out_c).rgb, tev_register(out_a).a);
  if (!SP_ON || (wide & (1u << out_c)) != 0u) outc.rgb = clamp(outc.rgb, 0.0, 255.0);
  if (!SP_ON || (wide & (16u << out_a)) != 0u) outc.a = clamp(outc.a, 0.0, 255.0);
  if (NO_ALPHA()) outc.a = 0.0;
  // Alpha test BP 0xF3: ref0 0-7, ref1 8-15, comp0 16-18, comp1 19-21, logic 22-23 (and or xor xnor).
  uint at = R_AT(), aref = BP(0xF3u);
  bool t0 = alpha_cmp((at >> 16) & 7u, outc.a, float(aref & 255u));
  bool t1 = alpha_cmp((at >> 19) & 7u, outc.a, float((aref >> 8) & 255u));
  uint logic = (at >> 22) & 3u;
  bool pass = logic == 0u ? (t0 && t1) : logic == 1u ? (t0 || t1) : logic == 2u ? (t0 != t1) : (t0 == t1);
  if (!pass) discard;

  // Depth as the pixel engine sees it: 24-bit Z (the vertex shader writes z / 2^24).
  float zp = clamp(round(gl_FragCoord.z * 16777216.0), 0.0, 16777215.0);  // (whole numbers up to 2^24: exact in floats)
  // Z textures, BP 0xF4 bias / 0xF5 bits 0-1 format (Z8, Z16, Z24X8), 2-3 op (off, add,
  // replace): the last stage's texel as depth. Only fog reads it here (no depth write).
  uint zt2 = R_ZT();
  uint zop = (zt2 >> 2) & 3u;
  if (zop == 1u || zop == 2u) {
    uint zf = zt2 & 3u;
    ivec4 lt = ivec4(last_tex);
    int tz = zf == 0u ? lt.r : zf == 1u ? (lt.r << 8 | lt.g) : (lt.r << 16 | lt.g << 8 | lt.b);
    int zb = int(BP(0xF4u) & 0xFFFFFFu);
    zp = float(clamp((zop == 2u ? 0 : int(zp)) + tz + zb, 0, 0xFFFFFF));
  }
  // Fog, BP 0xEE A, 0xEF B magnitude, 0xF0 B shift, 0xF1 C + projection (bit 20) + function
  // (bits 21-23: 2 linear, 4 exp, 5 exp2, 6 backward exp, 7 backward exp2), 0xF2 colour. A and C
  // are 20-bit floats (the top of an IEEE single). Formulas as the GX SDK documents GXSetFog and
  // Dolphin's notes describe the hardware (facts only).
  uint f3 = R_FOG();
  uint fsel = (f3 >> 21) & 7u;
  if (fsel >= 2u) {
    vec4 fp = regf[21];
    float ze;
    if (((f3 >> 20) & 1u) == 0u) {  // perspective
      // GXSetFog stores b = B_MAG * 2^(shift - 24) and A = a / 2^shift, so
      // ze = a / (b - z / 2^24) = A * 2^24 / (B_MAG - (z >> shift)).
      float den = fp.z - floor(zp * fp.w);
      ze = den != 0.0 ? fp.x / den : 0.0;
    } else {
      ze = uintBitsToFloat(BP(0xEEu) << 12) * zp / 16777215.0;
    }
    float f = clamp(ze - fp.y, 0.0, 1.0);
    if (fsel == 4u) f = 1.0 - exp2(-8.0 * f);
    else if (fsel == 5u) f = 1.0 - exp2(-8.0 * f * f);
    else if (fsel == 6u) f = exp2(-8.0 * (1.0 - f));
    else if (fsel == 7u) f = exp2(-8.0 * (1.0 - f) * (1.0 - f));
    float fi = round(f * 256.0);  // whole numbers below 2^24: exact in floats, whose multiplication is the fast one
    vec3 fogc = regf[20].rgb;
    outc.rgb = floor((outc.rgb * (256.0 - fi) + fogc * fi) * (1.0 / 256.0));
#ifdef SHSM_GBUF
    unlit = floor((unlit * (256.0 - fi) + fogc * fi) * (1.0 / 256.0));
#endif
  }

#ifdef SHSM_GBUF
  vec3 share = pc.rt_light != 0u ? clamp(unlit / max(outc.rgb, vec3(1.0)), 0.0, 1.0) : vec3(1.0);
#endif
  if ((shadow & 3u) == 1u) {  // the shadow map: high byte as the game writes it, low byte in blue
    int sv = int(shadow_ref);
    outc.rb = vec2(float(sv >> 8), float(sv & 255));
  }
  // EFB pixel format (BP 0x43 bits 0-2): 0 RGB8_Z24, 1 RGBA6_Z24, 2 RGB565_Z16.
  uint fmt = R_FMT();
  // (q * 255 / 63 and / 31 in whole numbers: the fractions are multiples of 1 / 21 and 1 / 31, so 0.01 is safely between)
  if (fmt == 1u) outc = floor(floor(outc * 0.25) * (255.0 / 63.0) + 0.01);
  else if (fmt == 2u) {
    outc.rb = floor(floor(outc.rb * 0.125) * (255.0 / 31.0) + 0.01);
    outc.g = floor(floor(outc.g * 0.25) * (255.0 / 63.0) + 0.01);
  }
  // Formats without alpha keep the TEV alpha here: blending uses it as source alpha; the renderer
  // masks the alpha write and treats destination alpha as 1 for them.
  out_color = outc / 255.0;
  // Destination alpha (GXSetDstAlpha, BP 0x42): the EFB stores the constant as the pixel's alpha;
  // blending still uses the TEV alpha (SDK documentation). Set only for RGBA6 EFBs with alpha
  // updates on; the constant is stored in the EFB's 6 bits like any alpha.
  if (R_DST_ALPHA()) {
#ifdef SHSM_DUAL
    out_src1 = vec4(out_color.a);
#endif
    uint k = BP(0x42u) & 255u;
    out_color.a = float((k >> 2) * 255u / 63u) / 255.0;
  }
#ifdef SHSM_GBUF
  // The vertex normal, turned to the side the triangle shows the viewer; the triangle's own
  // normal for draws without normals.
  vec3 ng = cross(dFdx(in_vp), dFdy(in_vp));
  ng = dot(ng, ng) > 0.0 ? normalize(ng) : vec3(0.0, 0.0, 1.0);
  if (dot(ng, in_vp) > 0.0) ng = -ng;
  vec3 n = (pc.flags & kHasNormal) != 0u && dot(in_vn, in_vn) > 1e-12 ? normalize(in_vn) : ng;
  if (dot(n, ng) < 0.0) n = -n;
  out_normal = vec4(n * 0.5 + 0.5, 1.0);
  out_share = vec4(share, float(pc.rt_light) / 255.0);
#ifdef SHSM_MAT
  out_mat = vec4(float(pc.rt_mat & 255u), float((pc.rt_mat >> 8) & 255u), float((pc.rt_mat >> 16) & 255u), float(pc.rt_mat >> 24)) / 255.0;
#endif
#endif
}
