// Contract between recompiled guest code (generated/*.cpp) and the runtime.
// Broadway CPU state, guest memory access, and the helpers generated code calls.
// Facts: IBM "PowerPC Microprocessor Family: The Programming Environments for 32-Bit
// Microprocessors" (PEM), IBM "PowerPC 750CL RISC Microprocessor User's Manual" (750CL UM).
#pragma once
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#define SHSM_FORCEINLINE __forceinline
#else
#define SHSM_FORCEINLINE inline __attribute__((always_inline))
#endif

#ifndef SHSM_DEV_CHECKS
#define SHSM_DEV_CHECKS 1
#endif

namespace shsm {

struct PS {
  double ps0;
  double ps1;
};

struct CPU {
  uint32_t r[32];
  PS f[32];
  uint8_t crf[8];  // CR fields, bit 3 = LT, 2 = GT, 1 = EQ, 0 = SO (PEM 2.1.1)
  uint32_t lr, ctr;
  uint8_t xer_so, xer_ov, xer_ca, xer_bc;  // XER split; xer_bc = byte count (lswx / stswx)
  uint32_t fpscr;
  uint32_t gqr[8];
  uint32_t msr;
  uint32_t srr0, srr1, dar, dsisr, sprg[4];
  uint32_t hid0, hid2, hid4, wpar, dmau, dmal, l2cr, mmcr0, mmcr1, pmc[4];
  uint32_t pc;              // guest address of the current function (or instruction in trace builds)
  uint32_t reserve_addr;    // lwarx / stwcx.
  bool reserve;
#if SHSM_DEV_CHECKS
  uint32_t ret_stack[4096];  // shadow return stack: every blr must return where bl pointed LR
  uint32_t ret_depth;
#endif
};

// The registers: the part an interrupt saves.
#if SHSM_DEV_CHECKS
constexpr size_t kCpuRegs = offsetof(CPU, ret_stack);
#else
constexpr size_t kCpuRegs = sizeof(CPU);
#endif

using GuestFn = void (*)(CPU&);

// The registers a generated function works on: local variables of it, which the compiler keeps in the processor's
// registers. The recompiler writes back what a call or a return may show to others and reads again what it needs after
// one (docs/RECOMPILER.md). Helpers below that take a state `S` work on these or on the CPU itself.
struct Regs {
  uint32_t r[32];
  PS f[32];
  uint8_t crf[8];
  uint32_t ctr;
  uint8_t xer_so, xer_ov, xer_ca, xer_bc;
};

// ---- Guest memory --------------------------------------------------------------------------
// One reservation of 4 GiB host address space; MEM1 is mapped at 0x80000000 and 0xC0000000,
// MEM2 at 0x90000000 and 0xD0000000 (same physical pages), locked cache at 0xE0000000.
// Hardware registers (0xCC000000 - 0xCFFFFFFF) are handled by the runtime.
extern uint8_t* g_membase;

SHSM_FORCEINLINE bool is_mmio(uint32_t ea) { return (ea >> 26) == (0xCC000000u >> 26); }

uint32_t mmio_read32(CPU& c, uint32_t ea);
uint16_t mmio_read16(CPU& c, uint32_t ea);
uint8_t mmio_read8(CPU& c, uint32_t ea);
void mmio_write32(CPU& c, uint32_t ea, uint32_t v);
void mmio_write16(CPU& c, uint32_t ea, uint16_t v);
void mmio_write8(CPU& c, uint32_t ea, uint8_t v);

SHSM_FORCEINLINE uint32_t bswap32(uint32_t v) { return _byteswap_ulong(v); }
SHSM_FORCEINLINE uint16_t bswap16(uint16_t v) { return _byteswap_ushort(v); }
SHSM_FORCEINLINE uint64_t bswap64(uint64_t v) { return _byteswap_uint64(v); }

SHSM_FORCEINLINE uint8_t* host(uint32_t ea) { return g_membase + ea; }

// `m` is g_membase, which a generated function reads once.
// kRam: an address on the stack or in the small data areas (r1, r2, r13), which the recompiler marks: never a register.
template <bool kRam = false>
SHSM_FORCEINLINE uint32_t rd32(CPU& c, uint8_t* m, uint32_t ea) {
  if (!kRam && is_mmio(ea)) return mmio_read32(c, ea);
  uint32_t v;
  std::memcpy(&v, m + ea, 4);
  return bswap32(v);
}
template <bool kRam = false>
SHSM_FORCEINLINE uint32_t rd32(CPU& c, uint32_t ea) {
  return rd32<kRam>(c, g_membase, ea);
}
template <bool kRam = false>
SHSM_FORCEINLINE uint16_t rd16(CPU& c, uint8_t* m, uint32_t ea) {
  if (!kRam && is_mmio(ea)) return mmio_read16(c, ea);
  uint16_t v;
  std::memcpy(&v, m + ea, 2);
  return bswap16(v);
}
template <bool kRam = false>
SHSM_FORCEINLINE uint16_t rd16(CPU& c, uint32_t ea) {
  return rd16<kRam>(c, g_membase, ea);
}
template <bool kRam = false>
SHSM_FORCEINLINE uint8_t rd8(CPU& c, uint8_t* m, uint32_t ea) {
  if (!kRam && is_mmio(ea)) return mmio_read8(c, ea);
  return m[ea];
}
template <bool kRam = false>
SHSM_FORCEINLINE uint8_t rd8(CPU& c, uint32_t ea) {
  return rd8<kRam>(c, g_membase, ea);
}
template <bool kRam = false>
SHSM_FORCEINLINE uint64_t rd64(CPU& c, uint8_t* m, uint32_t ea) {
  if (!kRam && is_mmio(ea)) return (uint64_t(mmio_read32(c, ea)) << 32) | mmio_read32(c, ea + 4);
  uint64_t v;
  std::memcpy(&v, m + ea, 8);
  return bswap64(v);
}
template <bool kRam = false>
SHSM_FORCEINLINE uint64_t rd64(CPU& c, uint32_t ea) {
  return rd64<kRam>(c, g_membase, ea);
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr32(CPU& c, uint8_t* m, uint32_t ea, uint32_t v) {
  if (!kRam && is_mmio(ea)) return mmio_write32(c, ea, v);
  v = bswap32(v);
  std::memcpy(m + ea, &v, 4);
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr32(CPU& c, uint32_t ea, uint32_t v) {
  return wr32<kRam>(c, g_membase, ea, v);
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr16(CPU& c, uint8_t* m, uint32_t ea, uint16_t v) {
  if (!kRam && is_mmio(ea)) return mmio_write16(c, ea, v);
  v = bswap16(v);
  std::memcpy(m + ea, &v, 2);
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr16(CPU& c, uint32_t ea, uint16_t v) {
  return wr16<kRam>(c, g_membase, ea, v);
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr8(CPU& c, uint8_t* m, uint32_t ea, uint8_t v) {
  if (!kRam && is_mmio(ea)) return mmio_write8(c, ea, v);
  m[ea] = v;
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr8(CPU& c, uint32_t ea, uint8_t v) {
  return wr8<kRam>(c, g_membase, ea, v);
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr64(CPU& c, uint8_t* m, uint32_t ea, uint64_t v) {
  if (!kRam && is_mmio(ea)) {
    mmio_write32(c, ea, uint32_t(v >> 32));
    mmio_write32(c, ea + 4, uint32_t(v));
    return;
  }
  v = bswap64(v);
  std::memcpy(m + ea, &v, 8);
}
template <bool kRam = false>
SHSM_FORCEINLINE void wr64(CPU& c, uint32_t ea, uint64_t v) {
  return wr64<kRam>(c, g_membase, ea, v);
}

// ---- Condition register --------------------------------------------------------------------
template <class S>
SHSM_FORCEINLINE bool crbit(const S& c, uint32_t bi) { return (c.crf[bi >> 2] >> (3 - (bi & 3))) & 1; }
template <class S>
SHSM_FORCEINLINE void set_crbit(S& c, uint32_t bi, bool v) {
  uint8_t m = uint8_t(1u << (3 - (bi & 3)));
  c.crf[bi >> 2] = uint8_t(v ? (c.crf[bi >> 2] | m) : (c.crf[bi >> 2] & ~m));
}
template <class S>
SHSM_FORCEINLINE void cmp_s(S& c, int f, int32_t a, int32_t b) {
  c.crf[f] = uint8_t((a < b ? 8 : a > b ? 4 : 2) | c.xer_so);
}
template <class S>
SHSM_FORCEINLINE void cmp_u(S& c, int f, uint32_t a, uint32_t b) {
  c.crf[f] = uint8_t((a < b ? 8 : a > b ? 4 : 2) | c.xer_so);
}
template <class S>
SHSM_FORCEINLINE void rc0(S& c, uint32_t v) { cmp_s(c, 0, int32_t(v), 0); }
SHSM_FORCEINLINE uint32_t get_cr(const CPU& c) {
  uint32_t v = 0;
  for (int i = 0; i < 8; ++i) v |= uint32_t(c.crf[i] & 15) << (28 - 4 * i);
  return v;
}
SHSM_FORCEINLINE void set_cr_masked(CPU& c, uint32_t v, uint32_t fxm) {
  for (int i = 0; i < 8; ++i)
    if (fxm & (0x80u >> i)) c.crf[i] = uint8_t((v >> (28 - 4 * i)) & 15);
}
SHSM_FORCEINLINE uint32_t get_xer(const CPU& c) {
  return (uint32_t(c.xer_so) << 31) | (uint32_t(c.xer_ov) << 30) | (uint32_t(c.xer_ca) << 29) | c.xer_bc;
}
SHSM_FORCEINLINE void set_xer(CPU& c, uint32_t v) {
  c.xer_so = (v >> 31) & 1;
  c.xer_ov = (v >> 30) & 1;
  c.xer_ca = (v >> 29) & 1;
  c.xer_bc = v & 0x7F;
}

// ---- Integer helpers ------------------------------------------------------------------------
SHSM_FORCEINLINE uint32_t rotl(uint32_t v, uint32_t n) { return _rotl(v, int(n & 31)); }
// MASK(mb, me) with wrap-around when mb > me (PEM 4.2.1.4).
SHSM_FORCEINLINE constexpr uint32_t mask(uint32_t mb, uint32_t me) {
  uint32_t a = 0xFFFFFFFFu >> mb, b = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
  return mb <= me ? (a & b) : (a | b);
}
SHSM_FORCEINLINE uint32_t cntlzw(uint32_t v) { return v ? uint32_t(__lzcnt(v)) : 32; }
template <class S>
SHSM_FORCEINLINE void set_ov(S& c, bool ov) {
  c.xer_ov = ov;
  c.xer_so |= uint8_t(ov);
}
// Add with carry in/out; sets XER[CA].
template <class S>
SHSM_FORCEINLINE uint32_t addc(S& c, uint32_t a, uint32_t b, uint32_t cin) {
  uint64_t s = uint64_t(a) + b + cin;
  c.xer_ca = uint8_t(s >> 32);
  return uint32_t(s);
}
SHSM_FORCEINLINE bool add_ov(uint32_t a, uint32_t b, uint32_t r) { return ((a ^ r) & (b ^ r)) >> 31; }
// divw / divwu by zero and 0x80000000 / -1: rD is undefined in PEM; Broadway returns
// 0xFFFFFFFF for a negative dividend and 0 otherwise (divw), 0 (divwu)
// (behaviour documented in Dolphin's interpreter notes; verified in differential tests).
template <class S>
SHSM_FORCEINLINE uint32_t divw(S& c, uint32_t a, uint32_t b, bool oe) {
  int32_t sa = int32_t(a), sb = int32_t(b);
  bool bad = sb == 0 || (a == 0x80000000u && sb == -1);
  if (oe) set_ov(c, bad);
  if (bad) return sa < 0 ? 0xFFFFFFFFu : 0u;
  return uint32_t(sa / sb);
}
template <class S>
SHSM_FORCEINLINE uint32_t divwu(S& c, uint32_t a, uint32_t b, bool oe) {
  if (oe) set_ov(c, b == 0);
  return b ? a / b : 0u;
}
template <class S>
SHSM_FORCEINLINE uint32_t sraw(S& c, uint32_t s, uint32_t sh) {
  int32_t v = int32_t(s);
  if (sh & 0x20) {
    c.xer_ca = uint8_t(v < 0);
    return v < 0 ? 0xFFFFFFFFu : 0u;
  }
  sh &= 31;
  c.xer_ca = uint8_t(v < 0 && sh && (s << (32 - sh)) != 0);
  return uint32_t(v >> sh);
}

// ---- Floating point -------------------------------------------------------------------------
SHSM_FORCEINLINE uint64_t dbits(double d) {
  uint64_t u;
  std::memcpy(&u, &d, 8);
  return u;
}
SHSM_FORCEINLINE double bitsd(uint64_t u) {
  double d;
  std::memcpy(&d, &u, 8);
  return d;
}
SHSM_FORCEINLINE uint32_t fbits(float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  return u;
}
SHSM_FORCEINLINE float bitsf(uint32_t u) {
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
// Single -> double register format as lfs does it, bit for bit (PEM 4.6.2 "Floating-Point
// Load Instructions"): no quieting of SNaN, denormals normalised exactly.
// The game calls these helpers and the ones below some hundred thousand times a picture: the usual case is inline,
// the rest (denormals, Inf, NaN) in cpu_helpers.cpp. Both give the same bits.
uint64_t single_to_double_bits_rare(uint32_t s);
SHSM_FORCEINLINE uint64_t single_to_double_bits(uint32_t s) {
  if (((s >> 23) & 0xFF) - 1u < 254u)  // normal
    return (uint64_t(s >> 31) << 63) | ((uint64_t(s & 0x7FFFFFFFu) << 29) + (uint64_t(1023 - 127) << 52));
  if (!(s & 0x7FFFFFFFu)) return uint64_t(s) << 32;  // zero
  return single_to_double_bits_rare(s);
}
// Double -> single as stfs does it (PEM 4.6.3, "Floating-Point Store Instructions"):
// exponent in single range: bits moved; denormal range: shifted; otherwise truncated bits.
uint32_t double_to_single_bits_rare(uint64_t d);
SHSM_FORCEINLINE uint32_t double_to_single_bits(uint64_t d) {
  if ((uint32_t(d >> 52) & 0x7FF) > 896 || (d & 0x7FFFFFFFFFFFFFFFull) == 0)
    return uint32_t((d >> 32) & 0xC0000000u) | uint32_t((d >> 29) & 0x3FFFFFFFu);
  return double_to_single_bits_rare(d);
}

SHSM_FORCEINLINE double lfs_value(uint32_t s) { return bitsd(single_to_double_bits(s)); }
SHSM_FORCEINLINE uint32_t stfs_value(double d) { return double_to_single_bits(dbits(d)); }

// Round a double result to single precision (single-precision arithmetic results).
SHSM_FORCEINLINE double round_single(double d) { return double(float(d)); }

// NaN results the PowerPC way (PEM 3.3.6.1 / Dolphin-checked): an input NaN wins in the order
// frA, frB, frC and is returned quieted; an invalid operation without NaN inputs (inf - inf,
// 0 * inf, 0 / 0, ...) gives the default QNaN 0x7FF8000000000000 (x86 would give 0xFFF8...).
double nan_result(double a, double b, double c);
SHSM_FORCEINLINE double fixnan(double r, double a, double b, double c) {
  if (r != r) [[unlikely]]
    return nan_result(a, b, c);
  return r;
}
// fnmadd / fnmsub: negate the result unless it is a NaN (PEM: "QNaNs propagate with no effect
// on their sign bit").
SHSM_FORCEINLINE double fneg_result(double r, double a, double b, double c) {
  if (r != r) [[unlikely]]
    return nan_result(a, b, c);
  return -r;
}

// Broadway single-precision multiply uses frC rounded to 25 bits of mantissa (750CL UM 12.x;
// behaviour also documented by Dolphin). Applied to the c operand of fmuls / fmadds family
// and the paired-single multiplies.
double force25_rare(double c);
SHSM_FORCEINLINE double force25(double c) {
  const uint64_t u = dbits(c);
  if ((uint32_t(u >> 52) & 0x7FF) - 1u < 0x7FEu)  // normal
    return bitsd((u & 0xFFFFFFFFF8000000ull) + (u & 0x0000000008000000ull));
  return force25_rare(c);
}
// a * c + b with one rounding to single precision (fmadds family, ps_madd family).
double fma_single_rare(double a, double c, double b);
SHSM_FORCEINLINE double fma_single(double a, double c, double b) {
  // Three operands that are singles, as nearly all are: the processor's own single fused multiply-add rounds once too.
  const __m128d va = _mm_set_sd(a), vc = _mm_set_sd(c), vb = _mm_set_sd(b);
  const __m128 z = _mm_setzero_ps();
  const __m128 fa = _mm_cvtsd_ss(z, va), fc = _mm_cvtsd_ss(z, vc), fb = _mm_cvtsd_ss(z, vb);
  const __m128d same = _mm_and_pd(_mm_and_pd(_mm_cmpeq_sd(_mm_cvtss_sd(va, fa), va), _mm_cmpeq_sd(_mm_cvtss_sd(vc, fc), vc)),
                                  _mm_cmpeq_sd(_mm_cvtss_sd(vb, fb), vb));
  if (_mm_movemask_pd(same) & 1) [[likely]]
    return _mm_cvtsd_f64(_mm_cvtss_sd(va, _mm_fmadd_ss(fa, fc, fb)));
  return fma_single_rare(a, c, b);
}

// Estimates with Broadway's precision.
double fres_estimate(double b);
double frsqrte_estimate(double b);

// Compare: returns CR field bits (FL=8, FG=4, FE=2, FU=1) and updates FPSCR[FPCC].
// PEM fcmpu / fcmpo; `ordered`: only the exception bits VXSNAN / VXVC differ, which are not tracked.
SHSM_FORCEINLINE uint8_t fcmp(CPU& c, double a, double b, bool ordered) {
  (void)ordered;
  const uint8_t r = a < b ? 8 : a > b ? 4 : a == b ? 2 : 1;
  c.fpscr = (c.fpscr & ~0x0000F000u) | (uint32_t(r) << 12);
  return r;
}
// fctiw / fctiwz: saturating conversion, result bits as stored in an FPR.
uint64_t fctiw(CPU& c, double b, bool truncate);
// FPSCR writes (rounding mode, NI): the runtime updates the host MXCSR.
void fpscr_changed(CPU& c);
SHSM_FORCEINLINE void fpscr_cr1(CPU& c) { c.crf[1] = uint8_t(c.fpscr >> 28); }

// Paired-single quantized load / store (750CL UM 12.4: GQR type and scale). Floats go two at a time. The quick way holds
// when the conversion is exact both ways (not for denormals or signalling NaNs); integers, hardware registers and those
// go the long way, one at a time by the rules above. Both give the same bits (tests/ppc).
__m128d psq_load_slow(CPU& c, uint32_t ea, uint32_t w, uint32_t gqr);
void psq_store_slow(CPU& c, __m128d v, uint32_t ea, uint32_t w, uint32_t gqr);
SHSM_FORCEINLINE __m128i ps_swap(__m128i v) {
  return _mm_shuffle_epi8(v, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, -1, -1, -1, -1, -1, -1, -1, -1));
}
template <bool kRam = false, class S>
SHSM_FORCEINLINE void psq_load(CPU& c, S& l, uint8_t* m, uint32_t frd, uint32_t ea, uint32_t w, uint32_t gqr) {
  if (!(c.gqr[gqr] & 0x40000u) && (kRam || !is_mmio(ea))) [[likely]] {
    // One value: the upper lane loads as zero, which converts exactly, and is then set to 1.
    const __m128i raw = ps_swap(w ? _mm_loadu_si32(m + ea) : _mm_loadl_epi64(reinterpret_cast<const __m128i*>(m + ea)));
    const __m128d v = _mm_cvtps_pd(_mm_castsi128_ps(raw));
    const __m128i off = _mm_xor_si128(_mm_castps_si128(_mm_cvtpd_ps(v)), raw);
    if (_mm_testz_si128(off, off)) [[likely]]
      return _mm_storeu_pd(&l.f[frd].ps0, w ? _mm_move_sd(_mm_set1_pd(1.0), v) : v);
  }
  _mm_storeu_pd(&l.f[frd].ps0, psq_load_slow(c, ea, w, gqr));
}
template <bool kRam = false, class S>
SHSM_FORCEINLINE void psq_store(CPU& c, S& l, uint8_t* m, uint32_t frs, uint32_t ea, uint32_t w, uint32_t gqr) {
  const __m128d v = _mm_loadu_pd(&l.f[frs].ps0);
  if (!(c.gqr[gqr] & 4u) && (kRam || !is_mmio(ea))) [[likely]] {
    const __m128 s = _mm_cvtpd_ps(v);
    if ((_mm_movemask_pd(_mm_cmpeq_pd(_mm_cvtps_pd(s), v)) | int(w << 1)) == 3) [[likely]] {
      const __m128i bits = _mm_castps_si128(s);  // denormals flushed to zero (Dolphin-checked)
      const __m128i tiny = _mm_cmpeq_epi32(_mm_and_si128(bits, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
      const __m128i out = ps_swap(_mm_andnot_si128(_mm_srli_epi32(tiny, 1), bits));
      if (w) _mm_storeu_si32(m + ea, out);
      else _mm_storel_epi64(reinterpret_cast<__m128i*>(m + ea), out);
      return;
    }
  }
  psq_store_slow(c, v, ea, w, gqr);
}

// ---- Paired-single arithmetic: both lanes at once, the lane-by-lane rules only where they matter ---------------
// kC: which lanes of frC multiply (0 = each its own, 1 = ps0 for both, 2 = ps1 for both).
template <int kC>
SHSM_FORCEINLINE __m128d ps_c(const PS& f) {
  if (kC == 1) return _mm_loaddup_pd(&f.ps0);
  if (kC == 2) return _mm_loaddup_pd(&f.ps1);
  return _mm_loadu_pd(&f.ps0);
}
SHSM_FORCEINLINE __m128d ps_round(__m128d v) { return _mm_cvtps_pd(_mm_cvtpd_ps(v)); }
// frA op frB; op: 0 add, 1 subtract, 2 divide
__m128d ps_arith_rare(__m128d a, __m128d b, int op);
template <int kOp, class S>
SHSM_FORCEINLINE void ps_arith(S& c, uint32_t d, uint32_t a, uint32_t b) {
  const __m128d va = _mm_loadu_pd(&c.f[a].ps0), vb = _mm_loadu_pd(&c.f[b].ps0);
  const __m128d r = kOp == 0 ? _mm_add_pd(va, vb) : kOp == 1 ? _mm_sub_pd(va, vb) : _mm_div_pd(va, vb);
  if (_mm_movemask_pd(_mm_cmpunord_pd(r, r)) == 0) [[likely]]
    return _mm_storeu_pd(&c.f[d].ps0, ps_round(r));
  _mm_storeu_pd(&c.f[d].ps0, ps_arith_rare(va, vb, kOp));
}
// frA * frC. A single has fewer than 25 bits, so force25 changes nothing in it.
__m128d ps_mul_rare(__m128d a, __m128d c);
template <int kC, class S>
SHSM_FORCEINLINE void ps_mul(S& c, uint32_t d, uint32_t a, uint32_t cc) {
  const __m128d va = _mm_loadu_pd(&c.f[a].ps0), vc = ps_c<kC>(c.f[cc]), r = _mm_mul_pd(va, vc);
  if (_mm_movemask_pd(_mm_and_pd(_mm_cmpeq_pd(ps_round(vc), vc), _mm_cmpord_pd(r, r))) == 3) [[likely]]
    return _mm_storeu_pd(&c.f[d].ps0, ps_round(r));
  _mm_storeu_pd(&c.f[d].ps0, ps_mul_rare(va, vc));
}
// (frA * frC) +/- frB, rounded once, negated for the ps_nm* forms (see fma_single).
__m128d ps_madd_rare(__m128d a, __m128d c, __m128d b, bool sub, bool neg);
template <int kC, bool kSub, bool kNeg, class S>
SHSM_FORCEINLINE void ps_madd(S& c, uint32_t d, uint32_t a, uint32_t cc, uint32_t b) {
  const __m128d va = _mm_loadu_pd(&c.f[a].ps0), vc = ps_c<kC>(c.f[cc]), vb = _mm_loadu_pd(&c.f[b].ps0);
  const __m128 fa = _mm_cvtpd_ps(va), fc = _mm_cvtpd_ps(vc), fb = _mm_cvtpd_ps(vb);
  const __m128d r = _mm_cvtps_pd(kSub ? _mm_fmsub_ps(fa, fc, fb) : _mm_fmadd_ps(fa, fc, fb));
  const __m128d same = _mm_and_pd(_mm_and_pd(_mm_cmpeq_pd(_mm_cvtps_pd(fa), va), _mm_cmpeq_pd(_mm_cvtps_pd(fc), vc)),
                                  _mm_and_pd(_mm_cmpeq_pd(_mm_cvtps_pd(fb), vb), _mm_cmpord_pd(r, r)));
  if (_mm_movemask_pd(same) == 3) [[likely]]
    return _mm_storeu_pd(&c.f[d].ps0, kNeg ? _mm_xor_pd(r, _mm_set1_pd(-0.0)) : r);
  _mm_storeu_pd(&c.f[d].ps0, ps_madd_rare(va, vc, vb, kSub, kNeg));
}

// ---- System ---------------------------------------------------------------------------------
void mtspr(CPU& c, uint32_t spr, uint32_t v);
uint32_t mfspr(CPU& c, uint32_t spr);
uint32_t mftb(CPU& c, uint32_t tbr);
void mtmsr(CPU& c, uint32_t v);  // MSR[EE] 0 -> 1 is a safe point for pending interrupts
void sc(CPU& c, uint32_t pc);
void rfi(CPU& c, uint32_t pc);
void trap(CPU& c, uint32_t pc);
void dcbz(CPU& c, uint32_t ea);
void dcbz_l(CPU& c, uint32_t ea);
void icbi(CPU& c, uint32_t ea);
void invalid_insn(CPU& c, uint32_t pc, uint32_t word);

// ---- Interrupt safe points -------------------------------------------------------------------
// Non-zero while an interrupt or decrementer event may be deliverable. Devices set it from host
// threads; generated code polls it at loop back-edges (docs/RUNTIME.md).
extern std::atomic<uint32_t> g_irq_pending;
void safe_point(CPU& c);
// Function-entry trace (dev tool): generated functions start with SHSM_FN_ENTRY; it is empty unless
// the guest code is built with SHSM_TRACE_ENTRY=1 (CMake option), then SHSM_TRACE_FUNCS=addr,...
// logs the first calls of those functions with their caller (runtime/cpu/dispatch.cpp).
#if SHSM_TRACE_ENTRY
extern const uint8_t* g_trace_bits;  // one bit per instruction word of 0x80000000-0x81800000 (in namespace shsm)
void trace_entry(CPU& c, uint32_t addr);
#define SHSM_FN_ENTRY(c, a) \
  do { \
    if (::shsm::g_trace_bits && ((::shsm::g_trace_bits[((a) - 0x80000000u) >> 5] >> (((a) >> 2) & 7)) & 1)) \
      ::shsm::trace_entry(c, a); \
  } while (0)
#else
#define SHSM_FN_ENTRY(c, a) ((void)0)
#endif

#define SHSM_POLL(c)                                                           do {                                                                          if (::shsm::g_irq_pending.load(std::memory_order_relaxed)) [[unlikely]]       ::shsm::safe_point(c);                                                   } while (0)

// What every generated function starts with: its registers and the base of the game's memory.
#define SHSM_LOCALS                       \
  ::shsm::Regs l;                         \
  uint8_t* const m = ::shsm::g_membase;   \
  (void)l, (void)m

// ---- Control flow ----------------------------------------------------------------------------
// Indirect call / jump through the dispatcher. Unknown targets fail loudly with the address.
void dispatch(CPU& c, uint32_t target);
GuestFn lookup(uint32_t target);

// ---- RSO modules (statically translated, loaded by the game anywhere in its heap) -----------
// Generated module code addresses its own data through the module's real section bases, which
// the runtime fills in when the game links the module (0 = not loaded). The dispatcher maps a real
// code address back to the nominal one the module was translated at (rso_table.cpp).
constexpr uint32_t kMaxRsoModules = 128;
extern uint32_t g_rso_sec[kMaxRsoModules][8];
struct RsoModuleInfo {
  const char* name;      // "RSO_AtomicAlpha"
  uint32_t nominal[8];   // nominal address of each module section (1 = code)
  uint32_t size[8];
};
extern const uint32_t g_rso_module_count;
extern const RsoModuleInfo g_rso_modules[];
// Called by the OS layer when the game has linked / unlinked a module: real section addresses.
int rso_module_linked(const char* name, const uint32_t sec_real[8]);
void rso_module_unlinked(const char* name);
[[noreturn]] void unresolved_switch(CPU& c, uint32_t pc, uint32_t target);
// A module's branch to an import selfile.sel does not export (tools/recomp/src/rso.h): stops loudly
// with the module, the nominal site and the import's name. Synthetic import addresses live in
// [kUnresolvedImportBase, kUnresolvedImportEnd), never mapped.
constexpr uint32_t kUnresolvedImportBase = 0x7EF00000u, kUnresolvedImportEnd = 0x7F000000u;
[[noreturn]] void rso_unresolved_import(CPU& c, const char* module, uint32_t site, const char* name);
#if SHSM_DEV_CHECKS
[[noreturn]] void bad_return(CPU& c, uint32_t pc);
SHSM_FORCEINLINE void push_ret(CPU& c, uint32_t ret) {
  if (c.ret_depth < 4096) c.ret_stack[c.ret_depth] = ret;
  ++c.ret_depth;
}
SHSM_FORCEINLINE void check_ret(CPU& c, uint32_t pc) {
  if (c.ret_depth == 0 || (c.ret_depth <= 4096 && c.ret_stack[c.ret_depth - 1] != c.lr)) bad_return(c, pc);
  --c.ret_depth;
}
#define SHSM_CALL(c, ret, fn) (::shsm::push_ret(c, ret), fn(c))
#define SHSM_RET(c, pc) do { ::shsm::check_ret(c, pc); return; } while (0)
#else
#define SHSM_CALL(c, ret, fn) (fn(c))
#define SHSM_RET(c, pc) return
#endif

}  // namespace shsm
