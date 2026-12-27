// Indirect calls, native registrations, and the loud failure paths of generated code.
#include <algorithm>
#include <string>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdlib>
#include <unordered_map>

#include "core/log.h"
#include "cpu/guest.h"
#include "os/guest_call.h"

namespace shsm {

struct DispatchEntry {
  uint32_t addr;
  GuestFn fn;
};
// Defined in generated/dispatch.cpp (sorted by address).
extern const uint32_t g_dispatch_count;
extern const DispatchEntry g_dispatch[];

namespace {
std::unordered_map<uint32_t, GuestFn>& natives() {
  static std::unordered_map<uint32_t, GuestFn> m;
  return m;
}
constexpr uint32_t kNativeReturnLr = 0xFFFFFFF0u;  // LR seen by guest code called from native code
}  // namespace

// The last answers by address: the game calls through pointers tens of thousands of times a picture. (Guest thread only.)
struct Known {
  uint32_t target;
  GuestFn fn;
};
Known g_known[4096];
void forget_known() { std::memset(g_known, 0, sizeof g_known); }

void register_native(uint32_t addr, GuestFn fn) {
  natives()[addr] = fn;
  forget_known();
}

void native_return(CPU& c) {
#if SHSM_DEV_CHECKS
  check_ret(c, 0xFFFFFFFFu);
#else
  (void)c;
#endif
}

// Defined in generated/rso_table.cpp (sorted by nominal address; empty when no modules were generated).
extern const uint32_t g_rso_dispatch_count;
extern const DispatchEntry g_rso_dispatch[];
uint32_t g_rso_sec[kMaxRsoModules][8];

namespace {
GuestFn find_sorted(const DispatchEntry* tab, uint32_t n, uint32_t target) {
  const DispatchEntry* end = tab + n;
  const DispatchEntry* it = std::lower_bound(tab, end, target, [](const DispatchEntry& e, uint32_t a) { return e.addr < a; });
  return (it != end && it->addr == target) ? it->fn : nullptr;
}
// Loaded modules' code ranges (real), few at a time.
struct LoadedModule {
  uint32_t id, code_start, code_end;
};
std::vector<LoadedModule>& loaded() {
  static std::vector<LoadedModule> v;
  return v;
}
}  // namespace

GuestFn generated_function(uint32_t target) {
  if (GuestFn fn = find_sorted(g_dispatch, g_dispatch_count, target)) return fn;
  for (const LoadedModule& m : loaded())
    if (target >= m.code_start && target < m.code_end)
      return find_sorted(g_rso_dispatch, g_rso_dispatch_count, target - m.code_start + g_rso_modules[m.id].nominal[1]);
  return nullptr;
}

static GuestFn lookup_slow(uint32_t target) {
  if (!natives().empty()) {
    auto it = natives().find(target);
    if (it != natives().end()) return it->second;
  }
  return generated_function(target);
}

GuestFn lookup(uint32_t target) {
  Known& k = g_known[(target >> 2) & 4095];
  if (k.target == target && k.fn) return k.fn;
  GuestFn fn = lookup_slow(target);
  if (fn) k = {target, fn};
  return fn;
}

int rso_module_linked(const char* name, const uint32_t sec_real[8]) {
  for (uint32_t i = 0; i < g_rso_module_count && i < kMaxRsoModules; ++i) {
    if (std::strcmp(g_rso_modules[i].name, name) != 0) continue;
    for (int s = 0; s < 8; ++s) g_rso_sec[i][s] = sec_real[s];
    rso_module_unlinked(name);  // a second load of the same module replaces the first
    forget_known();
    loaded().push_back({i, sec_real[1], sec_real[1] + g_rso_modules[i].size[1]});
    log_write(LogLevel::Info, "rso: %s linked, code 0x%08X-0x%08X (nominal 0x%08X), data 0x%08X 0x%08X 0x%08X 0x%08X bss 0x%08X",
              name, sec_real[1], sec_real[1] + g_rso_modules[i].size[1], g_rso_modules[i].nominal[1], sec_real[2],
              sec_real[3], sec_real[4], sec_real[5], sec_real[6]);
    return int(i);
  }
  log_write(LogLevel::Error, "rso: module %s was not translated (generate-rso); its code cannot run", name);
  return -1;
}

void rso_module_unlinked(const char* name) {
  auto& v = loaded();
  for (size_t i = 0; i < v.size(); ++i)
    if (std::strcmp(g_rso_modules[v[i].id].name, name) == 0) {
      v.erase(v.begin() + ptrdiff_t(i));
      forget_known();
      return;
    }
}

void dispatch(CPU& c, uint32_t target) {
  GuestFn fn = lookup(target);
  if (!fn && target >= kUnresolvedImportBase && target < kUnresolvedImportEnd)
    fatal("indirect branch to 0x%08X from function 0x%08X: an RSO import selfile.sel does not export "
          "(module %u, import %u; generate-rso lists them)",
          target, c.pc, (target - kUnresolvedImportBase) >> 12, (target & 0xFFF) >> 2);
  if (!fn)
    fatal("indirect branch to 0x%08X from function 0x%08X: no recompiled function starts there "
          "(teach the analysis or add a config entry)",
          target, c.pc);
  fn(c);
}

uint32_t call_guest(CPU& c, uint32_t addr, std::initializer_list<uint32_t> args) {
  GuestFn fn = lookup(addr);
  if (!fn) fatal("native call to guest 0x%08X: no function there", addr);
  uint32_t lr = c.lr, pc = c.pc, i = 3;
  for (uint32_t a : args) c.r[i++] = a;
  c.lr = kNativeReturnLr;
#if SHSM_DEV_CHECKS
  push_ret(c, c.lr);
#endif
  fn(c);
  c.lr = lr;
  c.pc = pc;
  return c.r[3];
}

void unresolved_switch(CPU& c, uint32_t pc, uint32_t target) {
  fatal("switch at 0x%08X (function 0x%08X) jumped to 0x%08X, which is not in its jump table", pc, c.pc, target);
}

void invalid_insn(CPU& c, uint32_t pc, uint32_t word) {
  fatal("invalid / untranslated instruction 0x%08X at 0x%08X (function 0x%08X)", word, pc, c.pc);
}

void rso_unresolved_import(CPU& c, const char* module, uint32_t site, const char* name) {
  fatal("%s: call at nominal 0x%08X (function 0x%08X) to import %s, which selfile.sel does not export "
        "(on a console the game refuses to link this module)",
        module, site, c.pc, name);
}

void invalid_target(CPU& c) { fatal("bl to an address that is not a function start (function 0x%08X)", c.pc); }

#if SHSM_DEV_CHECKS
void bad_return(CPU& c, uint32_t pc) {
  fatal("blr at 0x%08X returns to LR=0x%08X but the caller expected 0x%08X (depth %u): guest code "
        "changed LR (setjmp / longjmp / context switch?)",
        pc, c.lr, c.ret_depth && c.ret_depth <= 4096 ? c.ret_stack[c.ret_depth - 1] : 0u, c.ret_depth);
}
#endif

}  // namespace shsm

// ---- function-entry trace (SHSM_TRACE_ENTRY builds) -----------------------------------------
namespace shsm {
const uint8_t* g_trace_bits = nullptr;
namespace {
std::vector<uint8_t> g_trace_store;
std::unordered_map<uint32_t, int> g_trace_hits;
struct TraceInit {
  TraceInit() {
    const char* e = std::getenv("SHSM_TRACE_FUNCS");
    if (!e) return;
    g_trace_store.assign(0x01800000 / 32, 0);
    for (const char* p = e; *p;) {
      char* end;
      unsigned long a = std::strtoul(p, &end, 16);
      if (end == p) break;
      if (a >= 0x80000000u && a < 0x81800000u) g_trace_store[(a - 0x80000000u) >> 5] |= uint8_t(1u << ((a >> 2) & 7));
      p = *end ? end + 1 : end;
    }
    g_trace_bits = g_trace_store.data();
  }
} g_trace_init;
}  // namespace
void trace_entry(CPU& c, uint32_t addr) {
  int& n = g_trace_hits[addr];
  ++n;
  if (n <= 20 || (n & (n - 1)) == 0)  // the first 20, then every power of two
  {
    // SHSM_TRACE_PEEK=addr,...: guest words printed with each traced call
    static std::vector<uint32_t> peek = [] {
      std::vector<uint32_t> v;
      if (const char* e = std::getenv("SHSM_TRACE_PEEK"))
        for (const char* p = e; *p;) {
          char* end;
          unsigned long a = std::strtoul(p, &end, 16);
          if (end == p) break;
          v.push_back(uint32_t(a));
          p = *end ? end + 1 : end;
        }
      return v;
    }();
    std::string extra;
    for (uint32_t a : peek) {
      char b[32];
      std::snprintf(b, sizeof b, " [%08X]=%08X", a, rd32(c, a));
      extra += b;
    }
    log_write(LogLevel::Info, "trace: 0x%08X called from LR 0x%08X (r3 0x%08X r4 0x%08X r5 0x%08X) #%d%s", addr, c.lr,
              c.r[3], c.r[4], c.r[5], n, extra.c_str());
  }
}
}  // namespace shsm
