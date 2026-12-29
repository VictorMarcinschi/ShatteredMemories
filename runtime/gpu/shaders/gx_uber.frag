#version 460
// GX pixel uber-shader: up to 16 TEV stages in integer arithmetic, konst colours, swap tables,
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
uint R_FOG() { return SP_ON ? (SP_FOG | (BP(0xF1u) & 0xFFFFFu)) : BP(0xF1u); }
uint R_AT() { return SP_ON ? (SP_AT | (BP(0xF3u) & 0xFFFFu)) : BP(0xF3u); }
uint R_ZT() { return SP_ON ? SP_ZT : BP(0xF5u); }
uint R_FMT() { return SP_ON ? SP_FMT & 7u : BP(0x43u) & 7u; }
uint R_SHADOW() { return SP_ON ? SP_FMT >> 8 : (pc.flags >> kShadowShift) & 0xFFu; }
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

ivec4 reg_pair(uint lo, uint hi) {  // lo: R (0-10) A (12-22), hi: B (0-10) G (12-22), signed 11 bit
  ivec4 v = ivec4(int(lo & 0x7FFu), int((hi >> 12) & 0x7FFu), int(hi & 0x7FFu), int((lo >> 12) & 0x7FFu));
  return (v << 21) >> 21;
}

int comp(ivec4 c, uint i) { return i == 0u ? c.r : i == 1u ? c.g : i == 2u ? c.b : c.a; }

ivec4 swap(ivec4 c, uint table) {  // swap table n: BP 0xF6 + 2n bits 0-3 (r, g), 0xF7 + 2n (b, a)
  uint a = R_KS(2u * table), b = R_KS(2u * table + 1u);
  return ivec4(comp(c, a & 3u), comp(c, (a >> 2) & 3u), comp(c, b & 3u), comp(c, (b >> 2) & 3u));
}

int konst_frac(uint sel) {  // 0-7: 1, 7/8, 3/4, 5/8, 1/2, 3/8, 1/4, 1/8
  return sel == 0u ? 255 : sel <= 3u ? 255 - 32 * int(sel) : 256 - 32 * int(sel);
}

ivec4 konst(uint i) { return reg_pair(KONST(2u * i), KONST(2u * i + 1u)) & 255; }
ivec3 konst_c(uint sel) {
  if (sel < 8u) return ivec3(konst_frac(sel));
  if (sel >= 0x0Cu && sel <= 0x0Fu) return konst(sel - 0x0Cu).rgb;
  if (sel >= 0x10u) return ivec3(comp(konst((sel - 0x10u) & 3u), (sel - 0x10u) >> 2));
  return ivec3(0);
}
int konst_a(uint sel) {
  if (sel < 8u) return konst_frac(sel);
  if (sel >= 0x10u) return comp(konst((sel - 0x10u) & 3u), (sel - 0x10u) >> 2);
  return 0;
}

int tev_op(int a, int b, int c, int d, uint bias, bool sub, uint scale) {
  a &= 255; b &= 255; c &= 255;
  c += c >> 7;  // 0-255 -> 0-256
  int lerp = a * (256 - c) + b * c;
  int v = (d << 8) + (sub ? -lerp : lerp);
  if (bias == 1u) v += 128 << 8;
  else if (bias == 2u) v -= 128 << 8;
  if (scale == 1u) v <<= 1;
  else if (scale == 2u) v <<= 2;
  else if (scale == 3u) v >>= 1;
  return (v + 128) >> 8;
}

bool alpha_cmp(uint f, int a, int ref) {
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
ivec4 r0, r1, r2, r3;  // PREV, C0, C1, C2
ivec4 ras0, ras1;      // the two colour channels
ivec4 indtex0 = ivec4(0), indtex1 = ivec4(0), indtex2 = ivec4(0), indtex3 = ivec4(0);  // indirect lookups
ivec2 prev_tc = ivec2(0);  // the previous stage's texture coordinate (1/128 texel), for add previous
uint shadow;
float shadow_ref = 0.0, shadow_amount = 0.0;  // this pixel's own shadow depth, and how much of it is shadowed
ivec4 last_tex = ivec4(0);  // the last stage's texel: Z textures use it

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
ivec3 colour_in(uint i, ivec4 tex, ivec4 ras, ivec3 kc) {  // CPREV APREV C0 A0 C1 A1 C2 A2 TEXC TEXA RASC RASA ONE HALF KONST ZERO
  switch (i) {
    case 0u: return r0.rgb;
    case 1u: return ivec3(r0.a);
    case 2u: return r1.rgb;
    case 3u: return ivec3(r1.a);
    case 4u: return r2.rgb;
    case 5u: return ivec3(r2.a);
    case 6u: return r3.rgb;
    case 7u: return ivec3(r3.a);
    case 8u: return tex.rgb;
    case 9u: return ivec3(tex.a);
    case 10u: return ras.rgb;
    case 11u: return ivec3(ras.a);
    case 12u: return ivec3(255);
    case 13u: return ivec3(128);
    case 14u: return kc;
    default: return ivec3(0);
  }
}
int alpha_in(uint i, ivec4 tex, ivec4 ras, int ka) {  // APREV A0 A1 A2 TEXA RASA KONST ZERO
  switch (i) {
    case 0u: return r0.a;
    case 1u: return r1.a;
    case 2u: return r2.a;
    case 3u: return r3.a;
    case 4u: return tex.a;
    case 5u: return ras.a;
    case 6u: return ka;
    default: return 0;
  }
}

// Indirect lookup i.
ivec4 indirect(uint i) {
  uint iref = R_IND(2u) >> (6u * i);
  uint imap = iref & 7u, icoord = (iref >> 3) & 7u;
  uint ss = R_IND(i < 2u ? 0u : 1u) >> (8u * (i & 1u));
  vec3 t = coord_in(icoord);
  vec2 uv = (t.z != 0.0 ? t.xy / t.z : t.xy) / vec2(float(1u << (ss & 15u)), float(1u << ((ss >> 4) & 15u)));
  if (!TEX_OK(imap)) return ivec4(0);
  if (((SP_SU >> (16u + i)) & 1u) == 0u) {  // texels = coordinate x SU size, as for the regular lookups below
    ivec2 su = ivec2(int(BP(0x30u + 2u * icoord) & 0xFFFFu), int(BP(0x31u + 2u * icoord) & 0xFFFFu)) + 1;
    ivec2 isz = textureSize(textures[TEXI(imap)], 0) / TEXS(imap);
    if (su != isz) uv *= vec2(su) / vec2(isz);
  }
  return ivec4(round(texture(textures[TEXI(imap)], uv) * 255.0));
}

// TEV stage s: its part of BP 0x28 + s / 2 (map, coordinate, channel), BP 0xC0 + 2 s (colour), 0xC1 + 2 s (alpha),
// 0x10 + s (indirect), and the konst selection of its pair, 0xF6 + s / 2.
void stage(uint s, uint ord, uint cc, uint ac, uint icmd, uint ks) {
  uint map = ord & 7u, coord = (ord >> 3) & 7u, chan = (ord >> 7) & 7u;
  bool tex_on = (ord & 0x40u) != 0u;

  ivec4 tex = ivec4(255);
  // Every stage has a texture coordinate, in 1/128 texel, also with the lookup disabled
  // (GX_TEX_DISABLE: the tangent / binormal stages of GXSetTevIndBumpST only compute an offset for
  // the next stage). Without a texture the size is the coordinate's scale, BP 0x30 / 0x31 + 2 *
  // coord (SU_SSIZE / SU_TSIZE, size - 1), which the SDK takes from the stage's texture map.
  bool lookup = tex_on && TEX_OK(map);
  {
    vec3 t = coord_in(coord);
    vec2 st = t.z != 0.0 ? t.xy / t.z : t.xy;
    ivec2 tsize;  // guest texels
    // The rasteriser scales every coordinate by its SU size into texels, whatever texture is looked up.
    // The SDK keeps that size equal to the texture's; post effects that give texels directly set it to 1.
    ivec2 susize = ivec2(int(BP(0x30u + 2u * coord) & 0xFFFFu), int(BP(0x31u + 2u * coord) & 0xFFFFu)) + 1;
    tsize = susize;
    if (lookup && ((SP_SU >> s) & 1u) == 0u) {
      tsize = textureSize(textures[TEXI(map)], 0) / TEXS(map);
      if (susize != tsize) st *= vec2(susize) / vec2(tsize);
    }
    if (icmd == 0u) {
      if (lookup)
        tex = ivec4(round(((pc.flags & kSoftFx) != 0u ? soft_lookup(TEXI(map), st)
                                                       : texture(textures[TEXI(map)], st)) * 255.0));
      if (shadow != 0u && lookup) {
        if ((shadow & 2u) != 0u && map == ((shadow >> 5) & 7u)) {
          tex.b = tex.r;  // an IA8 texture's intensity: blue holds the low byte
          if ((shadow & 1u) == 0u) shadow_amount = shadow_lookup(TEXI(map), st, shadow_ref);
        } else if ((shadow & 3u) != 3u && map == ((shadow >> 2) & 7u)) {
          shadow_ref = shadow_value(st.x);
        }
      }
      prev_tc = ivec2(st * vec2(tsize) * 128.0);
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
      ivec2 fix = ivec2(st * vec2(tsize) * 128.0);  // coordinate in 1/128 texel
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
        vec2 st2 = vec2(tc) / (vec2(tsize) * 128.0);
        tex = ivec4(round(textureGrad(textures[TEXI(map)], st2, dFdx(st), dFdy(st)) * 255.0));
      }
    }
  }
  last_tex = tex;
  tex = swap(tex, (ac >> 2) & 3u);
  ivec4 ras = chan == 0u ? ras0 : chan == 1u ? ras1 : ivec4(0);
  ras = swap(ras, ac & 3u);

  uint kcsel = (s & 1u) != 0u ? (ks >> 14) & 31u : (ks >> 4) & 31u;
  uint kasel = (s & 1u) != 0u ? (ks >> 19) & 31u : (ks >> 9) & 31u;
  ivec3 kc = konst_c(kcsel);
  int ka = konst_a(kasel);

  ivec3 ca = colour_in((cc >> 12) & 15u, tex, ras, kc), cb = colour_in((cc >> 8) & 15u, tex, ras, kc);
  ivec3 ccc = colour_in((cc >> 4) & 15u, tex, ras, kc), cd = colour_in(cc & 15u, tex, ras, kc);
  int aa = alpha_in((ac >> 13) & 7u, tex, ras, ka), ab = alpha_in((ac >> 10) & 7u, tex, ras, ka);
  int acc = alpha_in((ac >> 7) & 7u, tex, ras, ka), ad = alpha_in((ac >> 4) & 7u, tex, ras, ka);

  ivec3 cres;
  uint cbias = (cc >> 16) & 3u, cscale = (cc >> 20) & 3u;
  bool csub = ((cc >> 18) & 1u) != 0u;
  if (cbias == 3u) {  // compare: op bit 18 (0 GT, 1 EQ), scale bits select R8 / GR16 / BGR24 / RGB8
    ivec3 a8 = ca & 255, b8 = cb & 255;
    if (cscale == 3u) {
      bvec3 m = csub ? equal(a8, b8) : greaterThan(a8, b8);
      cres = cd + ivec3(m.x ? ccc.x : 0, m.y ? ccc.y : 0, m.z ? ccc.z : 0);
    } else {
      int va = cscale == 0u ? a8.r : cscale == 1u ? (a8.g << 8 | a8.r) : (a8.b << 16 | a8.g << 8 | a8.r);
      int vb = cscale == 0u ? b8.r : cscale == 1u ? (b8.g << 8 | b8.r) : (b8.b << 16 | b8.g << 8 | b8.r);
      bool m = csub ? va == vb : va > vb;
      cres = cd + (m ? ccc : ivec3(0));
      if ((shadow & 3u) == 2u && map == ((shadow >> 5) & 7u)) cres = cd + ivec3(round(vec3(ccc) * shadow_amount));
    }
  } else {
    cres = ivec3(tev_op(ca.r, cb.r, ccc.r, cd.r, cbias, csub, cscale), tev_op(ca.g, cb.g, ccc.g, cd.g, cbias, csub, cscale),
                 tev_op(ca.b, cb.b, ccc.b, cd.b, cbias, csub, cscale));
  }
  if (((cc >> 19) & 1u) != 0u) cres = clamp(cres, 0, 255);
  else cres = clamp(cres, -1024, 1023);

  int ares;
  uint abias = (ac >> 16) & 3u, ascale = (ac >> 20) & 3u;
  bool asub = ((ac >> 18) & 1u) != 0u;
  if (abias == 3u) {
    int va, vb;
    if (ascale == 3u) { va = aa & 255; vb = ab & 255; }
    else {
      ivec3 a8 = ca & 255, b8 = cb & 255;
      va = ascale == 0u ? a8.r : ascale == 1u ? (a8.g << 8 | a8.r) : (a8.b << 16 | a8.g << 8 | a8.r);
      vb = ascale == 0u ? b8.r : ascale == 1u ? (b8.g << 8 | b8.r) : (b8.b << 16 | b8.g << 8 | b8.r);
    }
    bool m = asub ? va == vb : va > vb;
    ares = ad + (m ? acc : 0);
  } else {
    ares = tev_op(aa, ab, acc, ad, abias, asub, ascale);
  }
  if (((ac >> 19) & 1u) != 0u) ares = clamp(ares, 0, 255);
  else ares = clamp(ares, -1024, 1023);

  uint cdst = (cc >> 22) & 3u, adst = (ac >> 22) & 3u;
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

void main() {
  r0 = reg_pair(BP(0xE0u), BP(0xE1u));
  r1 = reg_pair(BP(0xE2u), BP(0xE3u));
  r2 = reg_pair(BP(0xE4u), BP(0xE5u));
  r3 = reg_pair(BP(0xE6u), BP(0xE7u));
  ras0 = ivec4(round(clamp(in_col0, 0.0, 1.0) * 255.0));
  ras1 = ivec4(round(clamp(in_col1, 0.0, 1.0) * 255.0));

  uint gen = R_GEN();
  uint stages = ((gen >> 10) & 15u) + 1u;
  uint nind = (gen >> 16) & 7u;
  if (nind > 0u) indtex0 = indirect(0u);
  if (nind > 1u) indtex1 = indirect(1u);
  if (nind > 2u) indtex2 = indirect(2u);
  if (nind > 3u) indtex3 = indirect(3u);
  shadow = R_SHADOW();
#ifdef SHSM_GBUF
  // Draws lit by a local light: the stages run twice, first with the channel colour that is left
  // without that light (its result is kept), then as the game set them up.
  ivec3 unlit = ivec3(0);
  if (pc.rt_light != 0u) {
    ivec4 s0 = r0, s1 = r1, s2 = r2, s3 = r3, lit = ras0;
    ras0.rgb = ivec3(round(clamp(in_rest, 0.0, 1.0) * 255.0));
    run_stages(stages);
    unlit = clamp(r0.rgb, 0, 255);
    r0 = s0;
    r1 = s1;
    r2 = s2;
    r3 = s3;
    ras0 = lit;
    prev_tc = ivec2(0);
  }
#endif
  run_stages(stages);

  ivec4 outc = clamp(r0, 0, 255);
  // Alpha test BP 0xF3: ref0 0-7, ref1 8-15, comp0 16-18, comp1 19-21, logic 22-23 (and or xor xnor).
  uint at = R_AT();
  bool t0 = alpha_cmp((at >> 16) & 7u, outc.a, int(at & 255u));
  bool t1 = alpha_cmp((at >> 19) & 7u, outc.a, int((at >> 8) & 255u));
  uint logic = (at >> 22) & 3u;
  bool pass = logic == 0u ? (t0 && t1) : logic == 1u ? (t0 || t1) : logic == 2u ? (t0 != t1) : (t0 == t1);
  if (!pass) discard;

  // Depth as the pixel engine sees it: 24-bit Z (the vertex shader writes z / 2^24).
  int z = clamp(int(round(gl_FragCoord.z * 16777216.0)), 0, 0xFFFFFF);
  // Z textures, BP 0xF4 bias / 0xF5 bits 0-1 format (Z8, Z16, Z24X8), 2-3 op (off, add,
  // replace): the last stage's texel as depth. Only fog reads it here (no depth write).
  uint zt2 = R_ZT();
  uint zop = (zt2 >> 2) & 3u;
  if (zop == 1u || zop == 2u) {
    uint zf = zt2 & 3u;
    int tz = zf == 0u ? last_tex.r : zf == 1u ? (last_tex.r << 8 | last_tex.g) : (last_tex.r << 16 | last_tex.g << 8 | last_tex.b);
    int zb = int(BP(0xF4u) & 0xFFFFFFu);
    z = clamp((zop == 2u ? 0 : z) + tz + zb, 0, 0xFFFFFF);
  }
  // Fog, BP 0xEE A, 0xEF B magnitude, 0xF0 B shift, 0xF1 C + projection (bit 20) + function
  // (bits 21-23: 2 linear, 4 exp, 5 exp2, 6 backward exp, 7 backward exp2), 0xF2 colour. A and C
  // are 20-bit floats (the top of an IEEE single). Formulas as the GX SDK documents GXSetFog and
  // Dolphin's notes describe the hardware (facts only).
  uint f3 = R_FOG();
  uint fsel = (f3 >> 21) & 7u;
  if (fsel >= 2u) {
    float fa = uintBitsToFloat(BP(0xEEu) << 12), fc = uintBitsToFloat((f3 & 0xFFFFFu) << 12);
    float ze;
    if (((f3 >> 20) & 1u) == 0u) {  // perspective
      // GXSetFog stores b = B_MAG * 2^(shift - 24) and A = a / 2^shift, so
      // ze = a / (b - z / 2^24) = A * 2^24 / (B_MAG - (z >> shift)).
      int bmag = int(BP(0xEFu) & 0xFFFFFFu), bsh = int(BP(0xF0u) & 31u);
      int den = bmag - (z >> bsh);
      ze = den != 0 ? fa * 16777216.0 / float(den) : 0.0;
    } else {
      ze = fa * float(z) / 16777215.0;
    }
    float f = clamp(ze - fc, 0.0, 1.0);
    if (fsel == 4u) f = 1.0 - exp2(-8.0 * f);
    else if (fsel == 5u) f = 1.0 - exp2(-8.0 * f * f);
    else if (fsel == 6u) f = exp2(-8.0 * (1.0 - f));
    else if (fsel == 7u) f = exp2(-8.0 * (1.0 - f) * (1.0 - f));
    int fi = int(round(f * 256.0));
    uint fcol = BP(0xF2u);
    ivec3 fogc = ivec3(int((fcol >> 16) & 255u), int((fcol >> 8) & 255u), int(fcol & 255u));
    outc.rgb = (outc.rgb * (256 - fi) + fogc * fi) >> 8;
#ifdef SHSM_GBUF
    unlit = (unlit * (256 - fi) + fogc * fi) >> 8;
#endif
  }

#ifdef SHSM_GBUF
  vec3 share = pc.rt_light != 0u ? clamp(vec3(unlit) / vec3(max(outc.rgb, ivec3(1))), 0.0, 1.0) : vec3(1.0);
#endif
  if ((shadow & 3u) == 1u) {  // the shadow map: high byte as the game writes it, low byte in blue
    int sv = int(shadow_ref);
    outc.rb = ivec2(sv >> 8, sv & 255);
  }
  // EFB pixel format (BP 0x43 bits 0-2): 0 RGB8_Z24, 1 RGBA6_Z24, 2 RGB565_Z16.
  uint fmt = R_FMT();
  if (fmt == 1u) outc = (outc >> 2) * 255 / 63;
  else if (fmt == 2u) outc = ivec4((outc.r >> 3) * 255 / 31, (outc.g >> 2) * 255 / 63, (outc.b >> 3) * 255 / 31, outc.a);
  // Formats without alpha keep the TEV alpha here: blending uses it as source alpha; the renderer
  // masks the alpha write and treats destination alpha as 1 for them.
  out_color = vec4(outc) / 255.0;
  // Destination alpha (GXSetDstAlpha, BP 0x42): the EFB stores the constant as the pixel's alpha;
  // blending still uses the TEV alpha (SDK documentation). Set only for RGBA6 EFBs with alpha
  // updates on; the constant is stored in the EFB's 6 bits like any alpha.
  if ((pc.flags & kDstAlpha) != 0u) {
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
