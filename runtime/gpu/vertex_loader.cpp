// GX vertex loader. Facts: YAGCD "Vertex descriptors / attribute formats" (component types u8 s8
// u16 s16 f32, fixed-point shift per attribute in the VAT, normals with 6 / 14 fraction bits,
// colour formats 565 888 888x 4444 6666 8888, order in a vertex: PNMTXIDX, TEX0-7MTXIDX, POS,
// NRM, CLR0, CLR1, TEX0-7; indexed attributes read from CP array base + index * stride).
//
// Two loaders with the same output. The plan loader (default) turns the vertex format (VCD + the
// draw's VAT) into a list of steps once, each with a decoder specialised for its component format
// and count that does one attribute of all the draw's vertices, and resolves the arrays' base pointers once per draw. The generic loader decodes every
// component through a switch and calls the guest-memory hook per indexed attribute; it was ~25 % of
// the CP thread in the opening cinematic (profile spin-new-cp). SHSM_VTX_PLAN=0 uses the generic
// loader, SHSM_VTX_PLAN=check runs both and logs the first draws whose bytes differ.
#include "gpu/vertex_loader.h"

#include <immintrin.h>

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "core/log.h"

namespace shsm::gpu {
namespace {
inline uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

constexpr uint32_t kCompSize[8] = {1, 1, 2, 2, 4, 0, 0, 0};
const uint32_t kColSize[8] = {2, 3, 4, 2, 3, 4, 0, 0};

inline float comp(const uint8_t* p, uint32_t fmt, float scale) {
  switch (fmt) {
    case 0: return p[0] * scale;
    case 1: return int8_t(p[0]) * scale;
    case 2: return be16(p) * scale;
    case 3: return int16_t(be16(p)) * scale;
    default: {
      uint32_t v = be32(p);
      float f;
      std::memcpy(&f, &v, 4);
      return f;
    }
  }
}

inline uint32_t color(const uint8_t* p, uint32_t fmt) {
  auto rgba = [](uint32_t r, uint32_t g, uint32_t b, uint32_t a) { return r | g << 8 | b << 16 | a << 24; };
  switch (fmt) {
    case 0: {
      uint16_t v = be16(p);
      uint32_t r = v >> 11, g = (v >> 5) & 63, b = v & 31;
      return rgba(r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2, 255);
    }
    case 1: case 2: return rgba(p[0], p[1], p[2], 255);
    case 3: {
      uint16_t v = be16(p);
      return rgba(((v >> 12) & 15) * 17, ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17);
    }
    case 4: {
      uint32_t v = uint32_t(p[0]) << 16 | p[1] << 8 | p[2];
      auto e = [](uint32_t x) { return (x << 2) | (x >> 4); };
      return rgba(e((v >> 18) & 63), e((v >> 12) & 63), e((v >> 6) & 63), e(v & 63));
    }
    default: return rgba(p[0], p[1], p[2], p[3]);
  }
}

struct Attr {
  uint32_t type = 0;  // 0 none, 1 direct, 2 index8, 3 index16
  uint32_t array = 0;
};

// The vertex format of one VAT, decoded from the CP registers.
struct Format {
  uint32_t lo, hi;
  Attr pos, nrm, col[2], tex[8];
  uint32_t tst[8], tfmt[8], tshift[8];
  uint32_t pcnt, pfmt, nfmt, cfmt[2];
  float pscale, nscale;
  bool nbt, idx3;
  uint32_t flags;
};

Format format(const gx::GxState& g, uint32_t vat) {
  Format f;
  const uint32_t lo = g.cp[0x50], hi = g.cp[0x60];
  const uint32_t A = g.cp[0x70 + vat], B = g.cp[0x80 + vat], C = g.cp[0x90 + vat];
  f.lo = lo;
  f.hi = hi;
  f.pos = {(lo >> 9) & 3, 0};
  f.nrm = {(lo >> 11) & 3, 1};
  f.col[0] = {(lo >> 13) & 3, 2};
  f.col[1] = {(lo >> 15) & 3, 3};
  for (uint32_t i = 0; i < 8; ++i) {
    f.tex[i] = {(hi >> (2 * i)) & 3, 4 + i};
    switch (i) {
      case 0: f.tst[i] = (A >> 21) & 1; f.tfmt[i] = (A >> 22) & 7; f.tshift[i] = (A >> 25) & 31; break;
      case 1: f.tst[i] = B & 1; f.tfmt[i] = (B >> 1) & 7; f.tshift[i] = (B >> 4) & 31; break;
      case 2: f.tst[i] = (B >> 9) & 1; f.tfmt[i] = (B >> 10) & 7; f.tshift[i] = (B >> 13) & 31; break;
      case 3: f.tst[i] = (B >> 18) & 1; f.tfmt[i] = (B >> 19) & 7; f.tshift[i] = (B >> 22) & 31; break;
      case 4: f.tst[i] = (B >> 27) & 1; f.tfmt[i] = (B >> 28) & 7; f.tshift[i] = C & 31; break;
      case 5: f.tst[i] = (C >> 5) & 1; f.tfmt[i] = (C >> 6) & 7; f.tshift[i] = (C >> 9) & 31; break;
      case 6: f.tst[i] = (C >> 14) & 1; f.tfmt[i] = (C >> 15) & 7; f.tshift[i] = (C >> 18) & 31; break;
      default: f.tst[i] = (C >> 23) & 1; f.tfmt[i] = (C >> 24) & 7; f.tshift[i] = (C >> 27) & 31; break;
    }
  }
  f.pcnt = (A & 1) ? 3 : 2;
  f.pfmt = (A >> 1) & 7;
  f.pscale = f.pfmt == 4 ? 1.0f : 1.0f / float(1u << ((A >> 4) & 31));
  f.nbt = (A >> 9) & 1;
  f.idx3 = (A >> 31) & 1;
  f.nfmt = (A >> 10) & 7;
  f.nscale = (f.nfmt == 1 || f.nfmt == 0) ? 1.0f / 64.0f : (f.nfmt == 3 || f.nfmt == 2) ? 1.0f / 16384.0f : 1.0f;
  f.cfmt[0] = (A >> 14) & 7;
  f.cfmt[1] = (A >> 18) & 7;
  f.flags = 0;
  if (f.nrm.type) f.flags |= kHasNormal | (f.nbt ? kHasNbt : 0);
  if (f.col[0].type) f.flags |= kHasCol0;
  if (f.col[1].type) f.flags |= kHasCol1;
  for (uint32_t i = 0; i < 8; ++i)
    if (f.tex[i].type) f.flags |= kHasTex0 << i;
  return f;
}

// ---- generic loader ------------------------------------------------------------------------------
const uint8_t* fetch(const gx::GxState& g, const uint8_t*& p, const Attr& a, uint32_t direct_size) {
  if (a.type == 1) {
    const uint8_t* r = p;
    p += direct_size;
    return r;
  }
  uint32_t idx = a.type == 2 ? p[0] : be16(p);
  p += a.type == 2 ? 1 : 2;
  uint32_t addr = g.cp[0xA0 + a.array] + idx * (g.cp[0xB0 + a.array] & 0xFF);
  return gx::hooks().mem(addr & 0x1FFFFFFF);
}

uint32_t load_generic(const gx::Draw& d, std::vector<HostVertex>& out) {
  const gx::GxState& g = gx::render_state();
  const Format f = format(g, d.vat);
  const uint32_t lo = f.lo;
  size_t base = out.size();
  out.resize(base + d.count);
  const uint8_t* p = d.data;
  for (uint32_t v = 0; v < d.count; ++v) {
    HostVertex& o = out[base + v];
    std::memset(&o, 0, sizeof o);
    o.col0 = o.col1 = 0xFFFFFFFFu;
    uint8_t mi[9];
    for (uint32_t i = 0; i < 9; ++i) mi[i] = ((lo >> i) & 1) ? *p++ : 0xFF;
    o.mtx[0] = mi[0] | mi[1] << 8 | mi[2] << 16 | uint32_t(mi[3]) << 24;
    o.mtx[1] = mi[4] | mi[5] << 8 | mi[6] << 16 | uint32_t(mi[7]) << 24;
    o.mtx[2] = mi[8];
    if (f.pos.type) {
      uint32_t cs = kCompSize[f.pfmt];
      const uint8_t* s = fetch(g, p, f.pos, f.pcnt * cs);
      for (uint32_t k = 0; k < f.pcnt; ++k) o.pos[k] = comp(s + k * cs, f.pfmt, f.pscale);
    }
    if (f.nrm.type) {
      uint32_t cs = kCompSize[f.nfmt], one = 3 * cs;
      float* dst[3] = {o.nrm, o.bin, o.tan};
      if (f.nbt && f.idx3 && f.nrm.type >= 2) {
        for (uint32_t n = 0; n < 3; ++n) {
          const uint8_t* s = fetch(g, p, f.nrm, one);
          for (uint32_t k = 0; k < 3; ++k) dst[n][k] = comp(s + k * cs, f.nfmt, f.nscale);
        }
      } else {
        const uint8_t* s = fetch(g, p, f.nrm, f.nbt ? 3 * one : one);
        for (uint32_t n = 0; n < (f.nbt ? 3u : 1u); ++n)
          for (uint32_t k = 0; k < 3; ++k) dst[n][k] = comp(s + n * one + k * cs, f.nfmt, f.nscale);
      }
    }
    for (uint32_t c = 0; c < 2; ++c) {
      if (!f.col[c].type) continue;
      const uint8_t* s = fetch(g, p, f.col[c], kColSize[f.cfmt[c]]);
      (c ? o.col1 : o.col0) = color(s, f.cfmt[c]);
    }
    for (uint32_t i = 0; i < 8; ++i) {
      if (!f.tex[i].type) continue;
      uint32_t cs = kCompSize[f.tfmt[i]], n = f.tst[i] ? 2 : 1;
      float scale = f.tfmt[i] == 4 ? 1.0f : 1.0f / float(1u << f.tshift[i]);
      const uint8_t* s = fetch(g, p, f.tex[i], n * cs);
      o.tc[2 * i] = comp(s, f.tfmt[i], scale);
      if (n == 2) o.tc[2 * i + 1] = comp(s + cs, f.tfmt[i], scale);
    }
  }
  return f.flags;
}

// ---- plan loader ---------------------------------------------------------------------------------
// One attribute of `n` vertices: `s` is its place in the first vertex, `size` the bytes of a vertex; indexed ones read
// arr + index * stride. The draws are small (8 vertices on average), so this is a call per attribute, not per vertex.
struct Source {
  const uint8_t* s;
  uint32_t size;
  const uint8_t* arr;
  uint32_t stride;
};
using Decoder = void (*)(const Source& src, float scale, uint8_t* dst, uint32_t n);

template <uint32_t FMT, uint32_t N>
struct Floats {
  static void one(const uint8_t* s, float scale, uint8_t* dst) {
    if constexpr (FMT == 4 && (N == 2 || N == 3)) {  // big-endian floats: turned in one go
      __m128i x = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(s));
      const __m128i turn = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
      _mm_storel_epi64(reinterpret_cast<__m128i*>(dst), _mm_shuffle_epi8(x, turn));
      if constexpr (N == 3) {
        const uint32_t z = be32(s + 8);
        std::memcpy(dst + 8, &z, 4);
      }
    } else {
      constexpr uint32_t cs = FMT < 8 ? kCompSize[FMT] : 0;
      float o[N];
      for (uint32_t k = 0; k < N; ++k) o[k] = comp(s + k * cs, FMT, scale);
      std::memcpy(dst, o, sizeof o);
    }
  }
};
template <uint32_t CF>
struct Colour {
  static void one(const uint8_t* s, float, uint8_t* dst) {
    const uint32_t c = color(s, CF);
    std::memcpy(dst, &c, 4);
  }
};

template <class D, uint32_t TYPE>  // 1 direct, 2 index8, 3 index16
void column(const Source& src, float scale, uint8_t* dst, uint32_t n) {
  const uint8_t* s = src.s;
  const uint8_t* const arr = src.arr;
  const uint32_t size = src.size, stride = src.stride;
  for (uint32_t v = 0; v < n; ++v, s += size, dst += sizeof(HostVertex)) {
    if constexpr (TYPE == 1) D::one(s, scale, dst);
    else D::one(arr + (TYPE == 2 ? uint32_t(s[0]) : uint32_t(be16(s))) * stride, scale, dst);
  }
}
template <class D>
Decoder by_type(uint32_t type) {
  return type == 1 ? &column<D, 1> : type == 2 ? &column<D, 2> : &column<D, 3>;
}
template <uint32_t N, uint32_t... F>
Decoder float_decoder(uint32_t fmt, uint32_t type, std::integer_sequence<uint32_t, F...>) {
  const Decoder t[] = {by_type<Floats<F, N>>(type)...};
  return t[fmt & 7];
}
template <uint32_t N>
Decoder float_decoder(uint32_t fmt, uint32_t type) {
  return float_decoder<N>(fmt, type, std::make_integer_sequence<uint32_t, 8>{});
}
template <uint32_t... F>
Decoder color_decoder(uint32_t fmt, uint32_t type, std::integer_sequence<uint32_t, F...>) {
  const Decoder t[] = {by_type<Colour<F>>(type)...};
  return t[fmt & 7];
}

struct Step {
  Decoder dec;
  float scale;
  uint16_t dst;     // byte offset in HostVertex
  uint16_t src;     // byte offset in the game's vertex
  uint8_t type;     // 1 direct, 2 index8, 3 index16
  uint8_t array;
};

struct Plan {
  uint32_t key[5] = {~0u, ~0u, ~0u, ~0u, ~0u};
  uint32_t flags = 0;
  uint32_t mi_mask = 0;  // matrix index bytes present (CP 0x50 bits 0-8)
  uint32_t arrays = 0;   // arrays read by index
  uint32_t n = 0;
  uint32_t size = 0;     // bytes of a vertex in the command stream
  Step steps[16];
  HostVertex tmpl;       // defaults: zeros, colours white, absent matrix indices 0xFF
};

Plan build_plan(const gx::GxState& g, uint32_t vat) {
  const Format f = format(g, vat);
  Plan pl;
  pl.flags = f.flags;
  pl.mi_mask = f.lo & 0x1FF;
  std::memset(&pl.tmpl, 0, sizeof pl.tmpl);
  pl.tmpl.col0 = pl.tmpl.col1 = 0xFFFFFFFFu;
  pl.tmpl.mtx[0] = pl.tmpl.mtx[1] = 0xFFFFFFFFu;
  pl.tmpl.mtx[2] = 0xFF;
  for (uint32_t m = pl.mi_mask; m; m &= m - 1) ++pl.size;
  auto add = [&](const Attr& a, Decoder dec, float scale, size_t dst, uint32_t direct) {
    Step& s = pl.steps[pl.n++];
    s = {dec, scale, uint16_t(dst), uint16_t(pl.size), uint8_t(a.type), uint8_t(a.array)};
    pl.size += a.type == 1 ? direct : a.type == 2 ? 1 : 2;
    if (a.type >= 2) pl.arrays |= 1u << a.array;
  };
  if (f.pos.type) {
    const uint32_t cs = kCompSize[f.pfmt];
    add(f.pos, f.pcnt == 3 ? float_decoder<3>(f.pfmt, f.pos.type) : float_decoder<2>(f.pfmt, f.pos.type), f.pscale, offsetof(HostVertex, pos),
        f.pcnt * cs);
  }
  if (f.nrm.type) {
    const uint32_t one = 3 * kCompSize[f.nfmt];
    if (f.nbt && f.idx3 && f.nrm.type >= 2) {
      add(f.nrm, float_decoder<3>(f.nfmt, f.nrm.type), f.nscale, offsetof(HostVertex, nrm), one);
      add(f.nrm, float_decoder<3>(f.nfmt, f.nrm.type), f.nscale, offsetof(HostVertex, bin), one);
      add(f.nrm, float_decoder<3>(f.nfmt, f.nrm.type), f.nscale, offsetof(HostVertex, tan), one);
    } else if (f.nbt) {  // nrm, bin, tan are contiguous in HostVertex
      add(f.nrm, float_decoder<9>(f.nfmt, f.nrm.type), f.nscale, offsetof(HostVertex, nrm), 3 * one);
    } else {
      add(f.nrm, float_decoder<3>(f.nfmt, f.nrm.type), f.nscale, offsetof(HostVertex, nrm), one);
    }
  }
  for (uint32_t c = 0; c < 2; ++c)
    if (f.col[c].type)
      add(f.col[c], color_decoder(f.cfmt[c], f.col[c].type, std::make_integer_sequence<uint32_t, 8>{}), 0.0f,
          c ? offsetof(HostVertex, col1) : offsetof(HostVertex, col0), kColSize[f.cfmt[c]]);
  for (uint32_t i = 0; i < 8; ++i) {
    if (!f.tex[i].type) continue;
    const uint32_t cs = kCompSize[f.tfmt[i]], n = f.tst[i] ? 2 : 1;
    const float scale = f.tfmt[i] == 4 ? 1.0f : 1.0f / float(1u << f.tshift[i]);
    add(f.tex[i], n == 2 ? float_decoder<2>(f.tfmt[i], f.tex[i].type) : float_decoder<1>(f.tfmt[i], f.tex[i].type), scale,
        offsetof(HostVertex, tc) + 8 * i, n * cs);
  }
  return pl;
}

Plan g_plans[64];  // the renderer's thread only (CP thread, or the GPU thread with SHSM_GPU_THREAD=1)

// The last draw's plan with its arrays (base pointer and stride), for the draws that follow with the same state.
struct Arrays {
  const Plan* plan = nullptr;
  const uint8_t* base[16] = {};
  uint32_t stride[16] = {};
} g_last;

// Vertices are put together here and then copied: `out` may be the graphics card's memory, which wants whole pieces in
// order. What a format does not have stays at the plan's defaults from one draw to the next.
constexpr uint32_t kBlock = 32;
alignas(64) HostVertex g_block[kBlock];
const Plan* g_block_plan = nullptr;
uint32_t g_block_n = 0;  // vertices that hold the defaults

void copy_out(uint8_t* to, const uint8_t* from, size_t n) {
  size_t i = 0;
  for (; i + 32 <= n; i += 32)
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(to + i), _mm256_load_si256(reinterpret_cast<const __m256i*>(from + i)));
  for (; i < n; i += 4) {
    uint32_t w;
    std::memcpy(&w, from + i, 4);
    std::memcpy(to + i, &w, 4);
  }
}

void decode(const gx::Draw& d, HostVertex* out) {
  const Plan& pl = *g_last.plan;
  if (g_block_plan != &pl) g_block_plan = &pl, g_block_n = 0;
  const uint8_t* p = d.data;
  for (uint32_t left = d.count; left;) {
    const uint32_t n = left < kBlock ? left : kBlock;
    for (; g_block_n < n; ++g_block_n) std::memcpy(&g_block[g_block_n], &pl.tmpl, sizeof(HostVertex));
    uint8_t* const ob = reinterpret_cast<uint8_t*>(g_block);
    uint32_t off = 0;
    for (uint32_t i = 0, m = pl.mi_mask; m; ++i, m >>= 1)
      if (m & 1) {
        uint8_t* mb = ob + offsetof(HostVertex, mtx) + i;
        for (uint32_t v = 0; v < n; ++v) mb[v * sizeof(HostVertex)] = p[v * pl.size + off];
        ++off;
      }
    for (uint32_t k = 0; k < pl.n; ++k) {
      const Step& s = pl.steps[k];
      s.dec({p + s.src, pl.size, g_last.base[s.array], g_last.stride[s.array]}, s.scale, ob + s.dst, n);
    }
    copy_out(reinterpret_cast<uint8_t*>(out), ob, n * sizeof(HostVertex));
    p += size_t(n) * pl.size;
    out += n;
    left -= n;
  }
}

uint32_t load_plan(const gx::Draw& d, HostVertex* out) {
  const gx::GxState& g = gx::render_state();
  const uint32_t key[5] = {g.cp[0x50], g.cp[0x60], g.cp[0x70 + d.vat], g.cp[0x80 + d.vat], g.cp[0x90 + d.vat]};
  uint32_t h = (key[0] * 0x9E3779B1u) ^ (key[1] * 0x85EBCA77u) ^ (key[2] * 0xC2B2AE3Du) ^ (key[3] * 0x27D4EB2Fu) ^
               (key[4] * 0x165667B1u);
  Plan& pl = g_plans[(h ^ (h >> 16)) & 63];
  if (std::memcmp(pl.key, key, sizeof key)) {
    pl = build_plan(g, d.vat);
    std::memcpy(pl.key, key, sizeof key);
    if (g_block_plan == &pl) g_block_plan = nullptr;
  }
  // the arrays this format reads by index: base pointer and stride
  g_last.plan = &pl;
  for (uint32_t a = 0, m = pl.arrays; m; ++a, m >>= 1)
    if (m & 1) {
      g_last.base[a] = gx::hooks().mem(g.cp[0xA0 + a] & 0x1FFFFFFF);
      g_last.stride[a] = g.cp[0xB0 + a] & 0xFF;
    }
  decode(d, out);
  return pl.flags;
}
uint32_t load_plan(const gx::Draw& d, std::vector<HostVertex>& out) {
  const size_t base = out.size();
  out.resize(base + d.count);
  return load_plan(d, out.data() + base);
}

int g_mode = -1;  // 0 generic, 1 plan, 2 check
uint64_t g_check_bad = 0, g_check_draws = 0;
}  // namespace

bool load_more_vertices(const gx::Draw& d, HostVertex* out) {
  if (g_mode != 1 || !g_last.plan) return false;
  decode(d, out);
  return true;
}

uint32_t load_vertices(const gx::Draw& d, std::vector<HostVertex>& out) {
  if (g_mode < 0) {
    const char* e = std::getenv("SHSM_VTX_PLAN");
    g_mode = !e ? 1 : std::strcmp(e, "check") == 0 ? 2 : *e == '0' ? 0 : 1;
    if (g_mode == 2) log_write(LogLevel::Info, "vertex loader: SHSM_VTX_PLAN=check, every draw decoded twice and compared");
  }
  if (g_mode == 0) return load_generic(d, out);
  if (g_mode == 1) return load_plan(d, out);
  const size_t base = out.size();
  const uint32_t fp = load_plan(d, out);
  std::vector<HostVertex> ref;
  const uint32_t fg = load_generic(d, ref);
  ++g_check_draws;
  if (fp != fg || std::memcmp(out.data() + base, ref.data(), ref.size() * sizeof(HostVertex))) {
    if (++g_check_bad <= 20) {
      const gx::GxState& g = gx::render_state();
      log_write(LogLevel::Warn, "vertex loader check: draw %llu differs (vat %u, VCD %08X %08X, VAT %08X %08X %08X, %u vertices, flags %X / %X)",
                (unsigned long long)g_check_draws, d.vat, g.cp[0x50], g.cp[0x60], g.cp[0x70 + d.vat], g.cp[0x80 + d.vat],
                g.cp[0x90 + d.vat], d.count, fp, fg);
    }
  }
  if (g_check_draws % 1000000 == 0)
    log_write(LogLevel::Info, "vertex loader check: %llu draws compared, %llu differ", (unsigned long long)g_check_draws,
              (unsigned long long)g_check_bad);
  return fp;
}

}  // namespace shsm::gpu
