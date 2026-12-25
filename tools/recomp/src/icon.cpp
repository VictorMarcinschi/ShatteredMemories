// shsm_recomp icon <opening.bnr> <out.ico>: the program icon, made on the player's PC from their own disc.
//
// The disc's channel banner holds the title logo (376 x 112, RGB5A3) and its glow. The logo is far too wide for an
// icon, so its two large initials are set side by side on a dark, rounded square. Nothing of it is in the project.
//
// Formats (public documentation, WiiBrew): opening.bnr = header, then a U8 archive with meta/banner.bin; that is a
// 32-byte IMD5 header and an LZ77 (type 0x10) U8 archive with arc/timg/*.tpl.
#include "icon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace shsm {
namespace {
using Bytes = std::vector<uint8_t>;
struct Bad { const char* why; };

uint32_t be(const Bytes& b, size_t o, int n) {
  if (o + n > b.size()) throw Bad{"the banner ends early"};
  uint32_t v = 0;
  for (int i = 0; i < n; ++i) v = v << 8 | b[o + i];
  return v;
}

// One file of a U8 archive, by its name alone (the names needed here are unique in theirs).
Bytes u8_file(const Bytes& b, size_t at, const std::string& name) {
  if (be(b, at, 4) != 0x55AA382D) throw Bad{"no archive where the banner should have one"};
  const size_t root = at + be(b, at + 4, 4), count = be(b, root + 8, 4), names = root + 12 * count;
  if (count > 4096) throw Bad{"the banner's archive is damaged"};
  for (size_t i = 1; i < count; ++i) {
    const uint32_t head = be(b, root + 12 * i, 4), off = be(b, root + 12 * i + 4, 4), size = be(b, root + 12 * i + 8, 4);
    if (head >> 24) continue;  // a folder
    const size_t n = names + (head & 0xFFFFFF);
    if (n + name.size() >= b.size() || std::memcmp(&b[n], name.c_str(), name.size() + 1) != 0) continue;
    if (at + off > b.size() || size > b.size() - at - off) throw Bad{"the banner ends early"};
    return Bytes(b.begin() + at + off, b.begin() + at + off + size);
  }
  throw Bad{"the banner has no such picture"};
}

Bytes lz77(const Bytes& b, size_t at) {
  if (be(b, at, 4) == 0x4C5A3737) at += 4;  // "LZ77"
  if (be(b, at, 1) != 0x10) throw Bad{"the banner is packed in an unknown way"};
  const size_t size = b[at + 1] | b[at + 2] << 8 | b[at + 3] << 16;
  size_t p = at + 4;
  Bytes o;
  o.reserve(size);
  while (o.size() < size) {
    const uint32_t flags = be(b, p++, 1);
    for (int k = 7; k >= 0 && o.size() < size; --k) {
      if (!(flags >> k & 1)) { o.push_back(uint8_t(be(b, p++, 1))); continue; }
      const uint32_t v = be(b, p, 2), back = (v & 0xFFF) + 1;
      p += 2;
      if (back > o.size()) throw Bad{"the banner is damaged"};
      for (uint32_t n = (v >> 12) + 3; n && o.size() < size; --n) o.push_back(o[o.size() - back]);
    }
  }
  return o;
}

struct Image {
  int w = 0, h = 0;
  std::vector<std::array<float, 4>> px;  // 0..1, not premultiplied
};

Image rgb5a3(const Bytes& t) {
  const size_t im = be(t, be(t, 8, 4), 4);
  Image i;
  i.h = int(be(t, im, 2)), i.w = int(be(t, im + 2, 2));
  if (be(t, im + 4, 4) != 5 || i.w < 1 || i.h < 1 || i.w > 1024 || i.h > 1024) throw Bad{"the logo has an unexpected format"};
  size_t p = be(t, im + 8, 4);
  i.px.resize(size_t(i.w) * i.h);
  for (int y = 0; y < i.h; y += 4)
    for (int x = 0; x < i.w; x += 4)
      for (int k = 0; k < 16; ++k, p += 2) {
        const uint32_t v = be(t, p, 2);
        const int u = x + k % 4, q = y + k / 4;
        if (u >= i.w || q >= i.h) continue;
        auto& c = i.px[size_t(q) * i.w + u];
        if (v & 0x8000) c = {(v >> 10 & 31) / 31.f, (v >> 5 & 31) / 31.f, (v & 31) / 31.f, 1.f};
        else c = {(v >> 8 & 15) / 15.f, (v >> 4 & 15) / 15.f, (v & 15) / 15.f, (v >> 12 & 7) / 7.f};
      }
  return i;
}

struct Box { float x0, y0, x1, y1; };

float cubic(float x) {
  x = std::fabs(x);
  return x < 1 ? 1.5f * x * x * x - 2.5f * x * x + 1 : x < 2 ? -.5f * x * x * x + 2.5f * x * x - 4 * x + 2 : 0;
}

// Bicubic, premultiplied; what lies outside the letter's box counts as empty.
std::array<float, 4> sample(const Image& i, const Box& b, float x, float y) {
  const int X = int(std::floor(x)), Y = int(std::floor(y));
  std::array<float, 4> r{};
  for (int v = Y - 1; v <= Y + 2; ++v)
    for (int u = X - 1; u <= X + 2; ++u) {
      if (u < b.x0 || u >= b.x1 || v < b.y0 || v >= b.y1 || u >= i.w || v >= i.h) continue;
      const auto& c = i.px[size_t(v) * i.w + u];
      const float fade = std::min({1.f, (u + 1 - b.x0) / 4, (b.x1 - u) / 4});  // glow that runs on to the next letter
      const float k = cubic(x - u) * cubic(y - v) * c[3] * fade;
      for (int q = 0; q < 3; ++q) r[q] += c[q] * k;
      r[3] += k;
    }
  return r;
}

constexpr int kSize = 256;

Image draw(const Image& logo, const Image& glow) {
  struct Letter { Box from, to; };
  const Letter letters[] = {{{26, 2, 71, 80}, {0, 31, 116, 225}}, {{232, 10, 279, 72}, {112, 47, 240, 211}}};
  Image o{kSize, kSize, {}};
  o.px.resize(size_t(kSize) * kSize);
  for (int y = 0; y < kSize; ++y)
    for (int x = 0; x < kSize; ++x) {
      const float t = std::hypot(x - 128.f, y - 120.f) / 180.f;
      std::array<float, 3> c = {(22 - 16 * t) / 255, (38 - 26 * t) / 255, (54 - 34 * t) / 255};
      for (const Image* layer : {&glow, &logo})
        for (const auto& l : letters) {
          const float s = (l.to.y1 - l.to.y0) / (l.from.y1 - l.from.y0);
          const float u = (x + .5f - (l.to.x0 + l.to.x1) / 2) / s + (l.from.x0 + l.from.x1) / 2 - .5f;
          const float v = (y + .5f - l.to.y0) / s + l.from.y0 - .5f;
          const auto p = sample(*layer, l.from, u, v);
          const float a = std::clamp(p[3], 0.f, 1.f);
          for (int q = 0; q < 3; ++q) c[q] = std::clamp(c[q] * (1 - a) + std::max(p[q], 0.f), 0.f, 1.f);
        }
      const float r = 44, e = kSize / 2.f - r;
      const float rx = std::max(0.f, std::fabs(x + .5f - 128) - e), ry = std::max(0.f, std::fabs(y + .5f - 128) - e);
      o.px[size_t(y) * kSize + x] = {c[0], c[1], c[2], std::clamp(r + .5f - std::hypot(rx, ry), 0.f, 1.f)};
    }
  return o;
}

// Area average, so that the small sizes stay clean.
Image shrink(const Image& i, int n) {
  if (n == i.w) return i;
  Image o{n, n, {}};
  o.px.resize(size_t(n) * n);
  const float s = float(i.w) / n;
  for (int y = 0; y < n; ++y)
    for (int x = 0; x < n; ++x) {
      std::array<float, 4> sum{};
      float area = 0;
      for (int v = int(y * s); v < std::min(i.h, int(std::ceil((y + 1) * s))); ++v)
        for (int u = int(x * s); u < std::min(i.w, int(std::ceil((x + 1) * s))); ++u) {
          const float k = (std::min((x + 1) * s, u + 1.f) - std::max(x * s, float(u))) * (std::min((y + 1) * s, v + 1.f) - std::max(y * s, float(v)));
          const auto& c = i.px[size_t(v) * i.w + u];
          for (int q = 0; q < 3; ++q) sum[q] += c[q] * c[3] * k;
          sum[3] += c[3] * k, area += k;
        }
      auto& d = o.px[size_t(y) * n + x];
      for (int q = 0; q < 3; ++q) d[q] = sum[3] > 0 ? sum[q] / sum[3] : 0;
      d[3] = sum[3] / area;
    }
  return o;
}

void le(Bytes& b, uint32_t v, int n) {
  for (int i = 0; i < n; ++i) b.push_back(uint8_t(v >> (8 * i)));
}

Bytes ico(const Image& big) {
  const int sizes[] = {256, 64, 48, 32, 24, 16};
  Bytes head, body;
  le(head, 0, 2), le(head, 1, 2), le(head, std::size(sizes), 2);
  const size_t start = 6 + 16 * std::size(sizes);
  for (int n : sizes) {
    const Image i = shrink(big, n);
    const size_t at = body.size(), mask = size_t((n + 31) / 32 * 4) * n;
    le(body, 40, 4), le(body, n, 4), le(body, 2 * n, 4), le(body, 1, 2), le(body, 32, 2);  // BITMAPINFOHEADER
    for (int k = 0; k < 6; ++k) le(body, 0, 4);
    for (int y = n - 1; y >= 0; --y)
      for (int x = 0; x < n; ++x)
        for (int q : {2, 1, 0, 3}) body.push_back(uint8_t(std::lround(i.px[size_t(y) * n + x][q] * 255)));
    body.insert(body.end(), mask, 0);
    le(head, n & 0xFF, 1), le(head, n & 0xFF, 1), le(head, 0, 2), le(head, 1, 2), le(head, 32, 2);
    le(head, uint32_t(body.size() - at), 4), le(head, uint32_t(start + at), 4);
  }
  head.insert(head.end(), body.begin(), body.end());
  return head;
}
}  // namespace

int cmd_icon(const char* bnr_path, const char* out_path) {
  Bytes d;
  if (FILE* f = std::fopen(bnr_path, "rb")) {
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::rewind(f);
    if (n > 0 && n < 16 << 20) d.resize(size_t(n)), d.resize(std::fread(d.data(), 1, d.size(), f));
    std::fclose(f);
  }
  try {
    const uint8_t magic[] = {0x55, 0xAA, 0x38, 0x2D};
    const auto at = std::search(d.begin(), d.end(), std::begin(magic), std::end(magic));
    if (at == d.end()) throw Bad{"no channel banner in this file"};
    const Bytes art = lz77(u8_file(d, size_t(at - d.begin()), "banner.bin"), 32);
    const Image logo = rgb5a3(u8_file(art, 0, "Logo.tpl")), glow = rgb5a3(u8_file(art, 0, "LogoBloom.tpl"));
    if (logo.w != 376 || logo.h != 112 || glow.w != 376 || glow.h != 112) throw Bad{"the logo has an unexpected size"};
    const Bytes out = ico(draw(logo, glow));
    FILE* f = std::fopen(out_path, "wb");
    if (!f) throw Bad{"cannot write the icon"};
    const bool ok = std::fwrite(out.data(), 1, out.size(), f) == out.size();
    if (std::fclose(f) != 0 || !ok) throw Bad{"cannot write the icon"};
  } catch (const Bad& b) {
    std::fprintf(stderr, "shsm_recomp icon: %s\n", b.why);
    return 1;
  }
  std::printf("icon -> %s\n", out_path);
  return 0;
}
}  // namespace shsm
