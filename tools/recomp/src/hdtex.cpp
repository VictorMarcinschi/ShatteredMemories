// Converts the player's texture pack for Dolphin (tex1_<w>x<h>[_m]_<hash>[_<palette hash>]_<format>.dds, BC3 without mip
// levels) for the renderer: adds the mip levels, stores opaque pictures as BC1, half the size with the same colours, and
// writes one file (runtime/gpu/hd_format.h). The names say which texture each file replaces.
#include "hdtex.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "../../../runtime/gpu/hd_format.h"

namespace fs = std::filesystem;

namespace shsm {
namespace {
struct Px {
  uint8_t c[4];
};

void alpha_table(uint32_t a0, uint32_t a1, uint32_t t[8]) {
  t[0] = a0, t[1] = a1;
  if (a0 > a1) {
    for (uint32_t i = 1; i < 7; ++i) t[i + 1] = ((7 - i) * a0 + i * a1 + 3) / 7;
  } else {
    for (uint32_t i = 1; i < 5; ++i) t[i + 1] = ((5 - i) * a0 + i * a1 + 2) / 5;
    t[6] = 0, t[7] = 255;
  }
}

uint64_t alpha_bits(const uint8_t* b) {
  uint64_t v = 0;
  std::memcpy(&v, b + 2, 6);
  return v;
}

void encode_alpha(const uint8_t a[16], uint8_t* b) {
  uint32_t lo = 255, hi = 0;
  for (int i = 0; i < 16; ++i) lo = std::min<uint32_t>(lo, a[i]), hi = std::max<uint32_t>(hi, a[i]);
  b[0] = uint8_t(hi), b[1] = uint8_t(lo);
  uint64_t bits = 0;
  if (hi > lo) {
    uint32_t t[8];
    alpha_table(hi, lo, t);
    for (int i = 0; i < 16; ++i) {
      uint32_t best = 0, err = ~0u;
      for (uint32_t k = 0; k < 8; ++k)
        if (const uint32_t e = uint32_t(std::abs(int(t[k]) - int(a[i]))); e < err) err = e, best = k;
      bits |= uint64_t(best) << (3 * i);
    }
  }
  std::memcpy(b + 2, &bits, 6);
}

void color_table(uint32_t c0, uint32_t c1, int p[4][3]) {
  auto ex = [](uint32_t c, int* o) {
    const int r = c >> 11, g = (c >> 5) & 63, b = c & 31;
    o[0] = r << 3 | r >> 2, o[1] = g << 2 | g >> 4, o[2] = b << 3 | b >> 2;
  };
  ex(c0, p[0]), ex(c1, p[1]);
  for (int k = 0; k < 3; ++k) p[2][k] = (2 * p[0][k] + p[1][k] + 1) / 3, p[3][k] = (p[0][k] + 2 * p[1][k] + 1) / 3;
}

void decode(const uint8_t* src, uint32_t w, uint32_t h, std::vector<Px>& out) {
  out.resize(size_t(w) * h);
  for (uint32_t by = 0; by < (h + 3) / 4; ++by)
    for (uint32_t bx = 0; bx < (w + 3) / 4; ++bx, src += 16) {
      uint32_t t[8], ci;
      alpha_table(src[0], src[1], t);
      const uint64_t ab = alpha_bits(src);
      int p[4][3];
      color_table(src[8] | src[9] << 8, src[10] | src[11] << 8, p);
      std::memcpy(&ci, src + 12, 4);
      for (uint32_t i = 0; i < 16; ++i) {
        const uint32_t x = bx * 4 + (i & 3), y = by * 4 + i / 4;
        if (x >= w || y >= h) continue;
        const int* c = p[(ci >> (2 * i)) & 3];
        out[size_t(y) * w + x] = {{uint8_t(c[0]), uint8_t(c[1]), uint8_t(c[2]), uint8_t(t[(ab >> (3 * i)) & 7])}};
      }
    }
}

// The end points are the block's corners along its colour box's diagonal, chosen by the channels' covariance.
void encode_block(const Px px[16], uint8_t* b) {
  uint8_t a[16];
  int lo[3] = {255, 255, 255}, hi[3] = {}, sum[3] = {};
  for (int i = 0; i < 16; ++i) {
    a[i] = px[i].c[3];
    for (int k = 0; k < 3; ++k) lo[k] = std::min<int>(lo[k], px[i].c[k]), hi[k] = std::max<int>(hi[k], px[i].c[k]), sum[k] += px[i].c[k];
  }
  encode_alpha(a, b);
  int cov_r = 0, cov_b = 0;
  for (int i = 0; i < 16; ++i) {
    const int g = px[i].c[1] * 16 - sum[1];
    cov_r += (px[i].c[0] * 16 - sum[0]) * g / 256, cov_b += (px[i].c[2] * 16 - sum[2]) * g / 256;
  }
  for (int k = 0; k < 3; ++k) {
    const int in = (hi[k] - lo[k]) / 16;
    lo[k] += in, hi[k] -= in;
  }
  if (cov_r < 0) std::swap(lo[0], hi[0]);
  if (cov_b < 0) std::swap(lo[2], hi[2]);
  auto pack = [](const int* c) { return uint32_t((c[0] * 31 + 127) / 255 << 11 | (c[1] * 63 + 127) / 255 << 5 | (c[2] * 31 + 127) / 255); };
  const uint32_t c0 = pack(hi), c1 = pack(lo);
  int p[4][3];
  color_table(c0, c1, p);
  uint32_t bits = 0;
  if (c0 != c1)
    for (int i = 0; i < 16; ++i) {
      int best = 0, err = 1 << 30;
      for (int k = 0; k < 4; ++k) {
        int e = 0;
        for (int j = 0; j < 3; ++j) e += (p[k][j] - px[i].c[j]) * (p[k][j] - px[i].c[j]);
        if (e < err) err = e, best = k;
      }
      bits |= uint32_t(best) << (2 * i);
    }
  b[8] = uint8_t(c0), b[9] = uint8_t(c0 >> 8), b[10] = uint8_t(c1), b[11] = uint8_t(c1 >> 8);
  std::memcpy(b + 12, &bits, 4);
}

// A BC3 block's colours as an opaque BC1 block: BC1 needs the larger end point first to mean the same four colours.
void to_bc1(const uint8_t* b, uint8_t* o) {
  const uint32_t c0 = b[8] | b[9] << 8, c1 = b[10] | b[11] << 8;
  uint32_t bits;
  std::memcpy(&bits, b + 12, 4);
  if (c0 == c1) bits = 0;
  std::memmove(o, b + 8, 4);
  if (c0 < c1) {
    o[0] = uint8_t(c1), o[1] = uint8_t(c1 >> 8), o[2] = uint8_t(c0), o[3] = uint8_t(c0 >> 8);
    bits ^= 0x55555555u;  // 0 and 1, 2 and 3 change places
  }
  std::memcpy(o + 4, &bits, 4);
}

// Level 0 as in the pack, then the levels below it. Plain averages: alpha is a mask in places.
void convert(std::vector<uint8_t>& d, uint32_t w, uint32_t h, uint16_t* levels, uint16_t* bc) {
  std::vector<Px> cur, next;
  decode(d.data(), w, h, cur);
  *levels = 1;
  while (w > 1 || h > 1) {
    const uint32_t nw = std::max(1u, w / 2), nh = std::max(1u, h / 2);
    next.resize(size_t(nw) * nh);
    for (uint32_t y = 0; y < nh; ++y)
      for (uint32_t x = 0; x < nw; ++x)
        for (int k = 0; k < 4; ++k) {
          const uint32_t x0 = std::min(w - 1, 2 * x), x1 = std::min(w - 1, 2 * x + 1), y0 = std::min(h - 1, 2 * y), y1 = std::min(h - 1, 2 * y + 1);
          next[size_t(y) * nw + x].c[k] = uint8_t((cur[size_t(y0) * w + x0].c[k] + cur[size_t(y0) * w + x1].c[k] +
                                                   cur[size_t(y1) * w + x0].c[k] + cur[size_t(y1) * w + x1].c[k] + 2) / 4);
        }
    if (*levels == 1)  // a pack's own compression can leave 254 where the game's texture has no alpha at all
      *bc = std::all_of(cur.begin(), cur.end(), [](const Px& p) { return p.c[3] >= 250; }) ? 1 : 3;
    cur.swap(next);
    w = nw, h = nh, ++*levels;
    size_t o = d.size();
    d.resize(o + hd::level_bytes(w, h, 3));
    for (uint32_t by = 0; by < (h + 3) / 4; ++by)
      for (uint32_t bx = 0; bx < (w + 3) / 4; ++bx, o += 16) {
        Px px[16];
        for (uint32_t i = 0; i < 16; ++i) px[i] = cur[size_t(std::min(h - 1, by * 4 + i / 4)) * w + std::min(w - 1, bx * 4 + (i & 3))];
        encode_block(px, &d[o]);
      }
  }
  if (*bc == 1) {
    for (size_t i = 0; i < d.size() / 16; ++i) {
      uint8_t b[8];
      to_bc1(&d[16 * i], b);
      std::memcpy(&d[8 * i], b, 8);
    }
    d.resize(d.size() / 2);
  }
}

struct Source {
  fs::path path;
  hd::Entry e;
};

// tex1_256x128_m_0123456789abcdef_14: the size, with "m" when the game's texture has smaller levels, the hash, a second
// one when it has a palette, and the GX format.
bool parse_name(const std::string& s, hd::Entry* e) {
  unsigned w, h, fmt;
  int n = 0;
  if (std::sscanf(s.c_str(), "tex1_%4ux%4u_%n", &w, &h, &n) != 2 || !n || !w || !h || w > 1024 || h > 1024) return false;
  std::string rest = s.substr(size_t(n));
  if (rest.starts_with("m_")) rest.erase(0, 2);
  uint64_t hash[2] = {};
  int k = 0;
  for (; k < 2 && rest.size() > 17 && rest[16] == '_' && rest.find_first_not_of("0123456789abcdefABCDEF") == 16; ++k) {
    hash[k] = std::strtoull(rest.substr(0, 16).c_str(), nullptr, 16);
    rest.erase(0, 17);
  }
  if (!k || rest.empty() || rest.size() > 2 || rest.find_first_not_of("0123456789") != std::string::npos) return false;
  fmt = unsigned(std::atoi(rest.c_str()));
  // I4 to IA8: no picture on the disc is one of these, but the film grain and the fonts are. Enlarged grain is weaker
  // grain, over the whole screen.
  if (fmt < 4) return false;
  *e = {};
  e->key = hd::texture_key(hash[0], hash[1]), e->fmt = fmt, e->w = uint16_t(w), e->h = uint16_t(h);
  return true;
}

enum Bad { kFine, kFormat, kSize, kCut };
Bad load_dds(const fs::path& p, const hd::Entry& e, std::vector<uint8_t>* d, uint32_t* w, uint32_t* h) {
  std::ifstream f(p, std::ios::binary);
  uint8_t head[128];
  if (!f.read(reinterpret_cast<char*>(head), 128)) return kCut;
  if (std::memcmp(head, "DDS ", 4) || std::memcmp(head + 84, "DXT5", 4)) return kFormat;
  std::memcpy(h, head + 12, 4), std::memcpy(w, head + 16, 4);
  if (!*w || !*h || *w > 4096 || *h > 4096) return kSize;
  if (*w % e.w || *h % e.h || *w / e.w > 255 || *h / e.h > 255) return kSize;  // whole multiples only: the shader divides by them
  d->resize(hd::level_bytes(*w, *h, 3));
  return f.read(reinterpret_cast<char*>(d->data()), std::streamsize(d->size())) ? kFine : kCut;
}
}  // namespace

int cmd_textures(const char* pack_dir, const char* out_path) {
  std::vector<Source> found;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(fs::path(std::u8string(pack_dir, pack_dir + std::strlen(pack_dir))), ec), end; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec) || _wcsicmp(it->path().extension().c_str(), L".dds")) continue;
    std::string stem;
    for (wchar_t c : it->path().stem().wstring()) stem += c < 128 ? char(c) : '?';
    if (hd::Entry e; parse_name(stem, &e)) found.push_back({it->path(), e});
  }
  auto less = [](const hd::Entry& a, const hd::Entry& b) { return std::tie(a.key, a.fmt, a.w, a.h) < std::tie(b.key, b.fmt, b.w, b.h); };
  std::sort(found.begin(), found.end(), [&](const Source& a, const Source& b) { return less(a.e, b.e); });
  found.erase(std::unique(found.begin(), found.end(), [&](const Source& a, const Source& b) { return !less(a.e, b.e) && !less(b.e, a.e); }), found.end());
  if (found.empty()) {
    std::fprintf(stderr, "no .dds file in it is named the way Dolphin names a texture (tex1_...)\n");
    return 3;
  }

  const fs::path out(std::u8string(out_path, out_path + std::strlen(out_path)));
  std::ofstream f(out, std::ios::binary | std::ios::trunc);
  uint64_t at = (sizeof(hd::Header) + found.size() * sizeof(hd::Entry) + 63) / 64 * 64;
  f.seekp(std::streamoff(at));
  std::vector<hd::Entry> index;
  std::atomic<size_t> next{0}, bad[4] = {};
  std::mutex mu;
  auto work = [&] {
    std::vector<uint8_t> d;
    for (size_t i; (i = next++) < found.size();) {
      uint32_t w = 0, h = 0;
      hd::Entry e = found[i].e;
      if (const Bad b = load_dds(found[i].path, e, &d, &w, &h)) {
        ++bad[b];
        continue;
      }
      convert(d, w, h, &e.levels, &e.bc);
      std::lock_guard<std::mutex> lk(mu);
      e.hd_w = uint16_t(w), e.hd_h = uint16_t(h), e.offset = at, e.bytes = d.size();
      index.push_back(e);
      f.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
      at += d.size();
    }
  };
  std::vector<std::thread> pool;
  for (uint32_t i = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 12u); i; --i) pool.emplace_back(work);
  for (auto& t : pool) t.join();
  std::sort(index.begin(), index.end(), less);
  const hd::Header head{hd::kMagic, hd::kVersion, uint32_t(index.size()), 0};
  f.seekp(0);
  f.write(reinterpret_cast<const char*>(&head), sizeof head);
  f.write(reinterpret_cast<const char*>(index.data()), std::streamsize(index.size() * sizeof(hd::Entry)));
  f.close();
  char why[200] = "";
  if (const size_t n = bad[kFormat] + bad[kSize] + bad[kCut])
    std::snprintf(why, sizeof why, "%zu left out: %zu not DXT5 (BC3), %zu over 4096 or not a whole multiple of the original's size, %zu cut short",
                  n, bad[kFormat].load(), bad[kSize].load(), bad[kCut].load());
  if (!f || index.empty()) {
    fs::remove(out, ec);
    if (index.empty()) std::fprintf(stderr, "none of its files can be read. %s\n", why);
    else std::fprintf(stderr, "could not write %s: is the drive full?\n", out_path);
    return index.empty() ? 3 : 1;
  }
  std::printf("textures: %zu, %.0f MB%s%s\n", index.size(), double(at) / 1048576.0, *why ? "; " : "", why);
  return 0;
}
}  // namespace shsm
