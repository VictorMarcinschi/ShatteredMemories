// Runs every generated function on made-up states and writes a hash of what it leaves behind: registers, memory, the
// hardware accesses in order. Two builds of the same game code (another recompiler, other helpers) must give the same.
// Built and compared by lockstep.py. DUMP=1 with an address prints the registers and the memory it changed.
//   lockstep <main.dol> <shard> <shards> <trials> <out.txt> [only this address]
#include <windows.h>
#include <setjmp.h>
#include <malloc.h>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "core/log.h"
#include "cpu/guest.h"
#include "hw/mmio.h"
#include "hw/timebase.h"

namespace shsm {
struct DispatchEntry { uint32_t addr; GuestFn fn; };
extern const uint32_t g_dispatch_count;
extern const DispatchEntry g_dispatch[];
extern void (*g_safe_point_hook)(CPU& c);
namespace sym { extern const uint32_t r2, r13; }
uint8_t* g_membase = nullptr;
}
using namespace shsm;
static jmp_buf g_out;
static uint32_t g_polls, g_limit;
static uint64_t g_io, g_time;
static uint64_t mix(uint64_t h, uint64_t v) { h ^= v; h *= 0x9E3779B97F4A7C15ull; return h ^ (h >> 29); }
[[noreturn]] static void leave(int why) { reinterpret_cast<_JUMP_BUFFER*>(&g_out)->Frame = 0; longjmp(g_out, why); }
namespace shsm {
void log_write(LogLevel, const char*, ...) {}
bool log_once(uint64_t, LogLevel, const char*, ...) { return false; }
void fatal(const char*, ...) { leave(3); }
const char* run_dir() { return "."; }
namespace hw {
uint64_t tb_now() { return g_time += 1000; }
void tb_write(bool u, uint32_t v) { g_io = mix(g_io, v + u); }
void dec_write(uint32_t v) { g_io = mix(g_io, v ^ 0xDEC); }
uint32_t dec_read() { return 0x1000; }
}
}
static uint32_t io_read(CPU&, uint32_t off, uint32_t size) { g_io = mix(g_io, off * 8ull + size); if (++g_polls > g_limit) leave(2); return uint32_t(g_io >> 20) & (size == 4 ? ~0u : (1u << 8 * size) - 1); }
static void io_write(CPU&, uint32_t off, uint32_t size, uint32_t v) { g_io = mix(mix(g_io, off * 8ull + size + 4), v); }
static void poll(CPU&) { if (++g_polls > g_limit) leave(2); }
struct Area { uint32_t base, size; };
static const Area kAreas[] = {{0x80000000u, 24u << 20}, {0x90000000u, 1u << 20}, {0xE0000000u, 64u << 10}};
static uint64_t g_seed;
static uint64_t rnd() { g_seed += 0x9E3779B97F4A7C15ull; uint64_t z = g_seed; z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull; z = (z ^ (z >> 27)) * 0x94D049BB133111EBull; return z ^ (z >> 31); }
constexpr uint32_t kPool = 0x81000000u, kPoolSize = 0x100000u;
static uint32_t word() {
  const uint64_t r = rnd();
  switch (r & 15) {
    case 0: case 1: case 2: case 3: case 4: case 5: return kPool + (uint32_t(r >> 8) % kPoolSize & ~31u);
    case 6: case 7: case 8: return uint32_t(r >> 8) & 15;
    case 9: return uint32_t(r >> 8) & 1023;
    case 10: return uint32_t(r >> 8);
    case 11: return 0;
    default: return fbits(float(double(int64_t(r)) / 9e18 * double(1u << (r >> 8 & 15))));
  }
}
static double reg_float() {
  const uint64_t r = rnd();
  switch (r & 31) {
    case 0: return bitsd(rnd());
    case 1: return 0.0;
    case 2: return -0.0;
    case 3: return bitsd(0x7FF0000000000000ull | (r & 0x8000000000000000ull));
    case 4: return bitsd(0x7FF4000000000000ull | (r >> 20));
    case 5: return lfs_value(uint32_t(r >> 10) & 0x807FFFFFu);  // a denormal single
    case 6: return double(int64_t(r)) / 1e18;                    // more digits than a single
    default: return double(float(double(int64_t(r)) / 9e18 * double(1u << (r >> 8 & 15))));
  }
}
static CPU c;
// An address outside: a page of zeros appears there.
static std::vector<void*> g_extra;  // pages of this run, given back after it
static int filter(EXCEPTION_POINTERS* e) {
  const EXCEPTION_RECORD& r = *e->ExceptionRecord;
  if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_EXECUTE_HANDLER;
  const uint64_t a = r.ExceptionInformation[1] - uint64_t(g_membase);
  if (a >= 1ull << 32 || a - 0xCC000000ull < 0x04000000ull) return EXCEPTION_EXECUTE_HANDLER;
  if (g_extra.size() >= 24) return EXCEPTION_EXECUTE_HANDLER;
  g_extra.push_back(g_membase + (a & ~0xFFFull));
  return VirtualAlloc(g_extra.back(), 0x1000, MEM_COMMIT, PAGE_READWRITE) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_EXECUTE_HANDLER;
}
// A run that never comes back: after a second it is taken out of its loop.
static volatile LONG64 g_run = 0; static volatile bool g_on = false; static HANDLE g_main;
static void bail() { leave(6); }
static DWORD WINAPI watch(void*) {
  for (LONG64 last = 0;;) {
    Sleep(1000);
    const LONG64 now = g_run;
    if (g_on && now == last) {
      SuspendThread(g_main);
      CONTEXT x{}; x.ContextFlags = CONTEXT_CONTROL; GetThreadContext(g_main, &x);
      const uint64_t lo = uint64_t(GetModuleHandleW(nullptr));
      if (g_on && g_run == last && x.Rip > lo && x.Rip < lo + 0x8000000) { x.Rsp = (x.Rsp - 256 & ~15ull) - 8; x.Rip = DWORD64(&bail); SetThreadContext(g_main, &x); }
      ResumeThread(g_main);
    }
    last = now;
  }
}
static int run_one(GuestFn fn) {
  __try {
    const int why = setjmp(g_out);
    if (!why) { g_run = g_run + 1; g_on = true; fn(c); }
    g_on = false;
    return why;
  } __except (filter(GetExceptionInformation())) {
    g_on = false;
    const DWORD code = GetExceptionCode();
    if (code == EXCEPTION_STACK_OVERFLOW) _resetstkoflw();
    return code == EXCEPTION_STACK_OVERFLOW ? 5 : 4;
  }
}
int main(int argc, char** argv) {
  const uint32_t shard = atoi(argv[2]), shards = atoi(argv[3]), trials = atoi(argv[4]);
  const uint32_t only = argc > 6 ? strtoul(argv[6], nullptr, 16) : 0;
  SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
  uint8_t* base = static_cast<uint8_t*>(VirtualAlloc(nullptr, 1ull << 32, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE));
  g_membase = base;
  for (const Area& a : kAreas) VirtualAlloc(base + a.base, a.size, MEM_COMMIT, PAGE_READWRITE);
  // the program's sections (DOL header: 18 offsets, addresses, sizes)
  FILE* f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); std::vector<uint8_t> dol(ftell(f)); fseek(f, 0, SEEK_SET); fread(dol.data(), 1, dol.size(), f); fclose(f);
  const auto be = [&](uint32_t o) { return bswap32(*reinterpret_cast<uint32_t*>(&dol[o])); };
  for (int i = 0; i < 18; ++i) if (be(0x90 + 4 * i)) memcpy(base + be(0x48 + 4 * i), &dol[be(4 * i)], be(0x90 + 4 * i));
  g_seed = 12345;
  for (uint32_t i = 0; i < kPoolSize; i += 4) { const uint32_t v = bswap32(word()); memcpy(base + kPool + i, &v, 4); }
  std::vector<uint8_t> image(base + kAreas[0].base, base + kAreas[0].base + kAreas[0].size);
  ResetWriteWatch(base, 1ull << 32);
  hw::register_block({"all", 0xCC000000u, 0x04000000u, &io_read, &io_write});
  g_safe_point_hook = &poll;
  g_irq_pending = 1;
  DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main, 0, FALSE, DUPLICATE_SAME_ACCESS);
  CreateThread(nullptr, 0, watch, nullptr, 0, nullptr);
  FILE* out = fopen(argv[5], "w");
  std::vector<void*> dirty(65536);
  for (uint32_t i = 0; i < g_dispatch_count; ++i) {
    const uint32_t addr = g_dispatch[i].addr;
    if (only ? addr != only : i % shards != shard) continue;
    uint64_t best = ~0ull;
    for (uint32_t t = 0; t < trials; ++t) {
      g_seed = addr * 1000003ull + t;
      memset(&c, 0, offsetof(CPU, ret_stack)); c.ret_depth = 0;
      for (int r = 0; r < 32; ++r) c.r[r] = word();
      for (PS& p : c.f) { p.ps0 = reg_float(); p.ps1 = rnd() & 1 ? p.ps0 : reg_float(); }
      c.r[1] = 0x81200000u; c.r[2] = sym::r2; c.r[13] = sym::r13;
      set_cr_masked(c, uint32_t(rnd()), 0xFF); c.xer_ca = rnd() & 1; c.ctr = uint32_t(rnd()) & 63;
      c.gqr[2] = 0x00040004; c.gqr[3] = 0x00050005; c.gqr[4] = 0x00060006; c.gqr[5] = 0x00070007; c.gqr[6] = 0x0A070A07; c.gqr[7] = 0x05040504;
      c.fpscr = t & 1 ? 4 : 0; c.msr = 0x8000; fpscr_changed(c);
      c.lr = 0xDEAD0000u; push_ret(c, c.lr);
      g_polls = 0; g_limit = 3000; g_io = 1; g_time = 0;
      const uint64_t t0 = __rdtsc();
      const int why = run_one(g_dispatch[i].fn);
      const uint64_t dt = __rdtsc() - t0;
      if (why == 0) best = dt < best ? dt : best;
      _mm_setcsr(0x1F80);
      uint64_t h = 1, hr = 1;
      ULONG_PTR n = dirty.size(); DWORD gran;
      GetWriteWatch(WRITE_WATCH_FLAG_RESET, base, 1ull << 32, dirty.data(), &n, &gran);
      for (ULONG_PTR k = 0; k < n; ++k) {
        uint8_t* p = static_cast<uint8_t*>(dirty[k]);
        const uint32_t a = uint32_t(p - base);
        const uint8_t* was = a - 0x80000000u < image.size() ? &image[a - 0x80000000u] : nullptr;
        for (uint32_t o = 0; o < 4096; o += 8) {
          uint64_t v, w = 0; memcpy(&v, p + o, 8); if (was) memcpy(&w, was + o, 8);
          if (v != w) { h = mix(mix(h, a + o), v); if (only && getenv("DUMP")) printf("t%u m%08X %016llx\n", t, a + o, _byteswap_uint64(v)); }
        }
        if (was) memcpy(p, was, 4096); else memset(p, 0, 4096);
      }
      for (void* p : g_extra) VirtualFree(p, 0x1000, MEM_DECOMMIT);
      g_extra.clear();
      ResetWriteWatch(base, 1ull << 32);
      if (why == 0) {
        for (int r = 0; r < 32; ++r) hr = mix(hr, c.r[r]);
        for (PS& p : c.f) hr = mix(mix(hr, dbits(p.ps0)), dbits(p.ps1));
        hr = mix(mix(mix(mix(hr, get_cr(c)), get_xer(c)), c.ctr), c.fpscr);
        hr = mix(hr, c.lr);
        if (only && getenv("DUMP")) { for (int r = 0; r < 32; ++r) printf("t%u r%d %08X f %016llx %016llx\n", t, r, c.r[r], dbits(c.f[r].ps0), dbits(c.f[r].ps1)); printf("t%u cr %08X xer %08X ctr %08X fpscr %08X\n", t, get_cr(c), get_xer(c), c.ctr, c.fpscr); }
      }
      fprintf(out, "%08X %u end %d mem %016llx io %016llx reg %016llx\n", addr, t, why, why < 3 ? h : 0, why < 3 ? g_io : 0, hr);
    }
    fprintf(out, "T %08X %llu\n", addr, best == ~0ull ? 0 : best);
  }
  fclose(out);
  return 0;
}
