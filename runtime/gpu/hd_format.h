// gamedata\hd_textures.bin: the player's own HD texture pack, converted by the set-up (shsm_recomp textures) and read
// by the renderer (gpu/hd_textures.h). Little-endian: Header, Entry[count] sorted by key, then the BC1 or BC3 levels of
// each texture, largest first, every level down to 1 x 1.
#pragma once
#include <cstdint>
#include <cstring>

namespace shsm::hd {
constexpr uint32_t kMagic = 0x44485353, kVersion = 2;  // "SSHD"
struct Header {
  uint32_t magic, version, count, reserved;
};
struct Entry {
  uint64_t key;         // texture_key() of the Wii's texture
  uint32_t fmt;         // its GX format
  uint16_t w, h;        // its size
  uint16_t hd_w, hd_h;  // the replacement's
  uint16_t levels, bc;  // bc: 1 (opaque) or 3
  uint64_t offset;      // of level 0 in the file
  uint64_t bytes;       // of all levels
};
static_assert(sizeof(Entry) == 40);
constexpr uint64_t level_bytes(uint32_t w, uint32_t h, uint32_t bc) { return uint64_t((w + 3) / 4) * ((h + 3) / 4) * (bc == 1 ? 8 : 16); }

// XXH64 with seed 0 (the published algorithm): Dolphin names the textures of its packs with it.
inline uint64_t xxh64(const uint8_t* p, size_t n) {
  constexpr uint64_t P1 = 0x9E3779B185EBCA87ull, P2 = 0xC2B2AE3D27D4EB4Full, P3 = 0x165667B19E3779F9ull, P4 = 0x85EBCA77C2B2AE63ull,
                     P5 = 0x27D4EB2F165667C5ull;
  auto rot = [](uint64_t x, int r) { return x << r | x >> (64 - r); };
  auto read8 = [](const uint8_t* q) { uint64_t v; std::memcpy(&v, q, 8); return v; };
  auto round = [&](uint64_t a, uint64_t v) { return rot(a + v * P2, 31) * P1; };
  const uint8_t* const end = p + n;
  uint64_t h = P5;
  if (n >= 32) {
    uint64_t a[4] = {P1 + P2, P2, 0, 0 - P1};
    for (; end - p >= 32; p += 32)
      for (int i = 0; i < 4; ++i) a[i] = round(a[i], read8(p + 8 * i));
    h = rot(a[0], 1) + rot(a[1], 7) + rot(a[2], 12) + rot(a[3], 18);
    for (uint64_t x : a) h = (h ^ round(0, x)) * P1 + P4;
  }
  h += n;
  for (; end - p >= 8; p += 8) h = rot(h ^ round(0, read8(p)), 27) * P1 + P4;
  if (end - p >= 4) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    h = rot(h ^ v * P1, 23) * P2 + P3;
    p += 4;
  }
  for (; p < end; ++p) h = rot(h ^ *p * P5, 11) * P1;
  h = (h ^ h >> 33) * P2;
  h = (h ^ h >> 29) * P3;
  return h ^ h >> 32;
}
// Both hashes of a pack's file name in one number; `pal` is 0 for a texture without a palette.
constexpr uint64_t texture_key(uint64_t tex, uint64_t pal) { return tex ^ pal * 0x9E3779B185EBCA87ull; }
// The key of a texture in memory: level 0, and the part of the palette its indices span, as Dolphin counts it.
inline uint64_t texture_key(const uint8_t* src, size_t bytes, uint32_t fmt, const uint8_t* tlut) {
  const uint64_t tex = xxh64(src, bytes);
  if (fmt != 8 && fmt != 9) return tex;  // C4 and C8; no texture of this game is C14X2
  uint32_t lo = 255, hi = 0;
  auto see = [&](uint32_t i) { lo = i < lo ? i : lo, hi = i > hi ? i : hi; };
  for (size_t i = 0; i < bytes; ++i) {
    if (fmt == 8) see(src[i] >> 4), see(src[i] & 15);
    else see(src[i]);
  }
  return texture_key(tex, xxh64(tlut + 2 * lo, 2 * (hi - lo + 1)));
}
}  // namespace shsm::hd
