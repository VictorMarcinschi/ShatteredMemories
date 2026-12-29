#include "os/interrupts.h"

#include <cstdlib>
#include <cstring>
#include <setjmp.h>

#include <algorithm>
#include <string>
#include <cstdio>
#include <atomic>
#include <vector>

#include "core/log.h"
#include "cpu/guest.h"
#include "hw/mmio.h"
#include "hw/vi.h"
#include "hw/timebase.h"
#include "os/guest_call.h"
#include "os/threads.h"
#include "os/title_symbols.h"

namespace shsm {
extern void (*g_safe_point_hook)(CPU& c);
}

namespace shsm::os {
namespace {
std::atomic<uint32_t> g_cause{0};
std::atomic<uint32_t> g_mask{0};
constexpr uint32_t kMsrEE = 0x8000;
constexpr uint32_t kExcExternal = 4, kExcDecrementer = 8;  // __OS_EXCEPTION_* numbers

uint32_t pi_read(CPU& c, uint32_t off, uint32_t size) {
  switch (off & ~3u) {
    case 0x00: return g_cause.load();
    case 0x04: return g_mask.load();
    default:
      log_once(0x91000000ull | off, LogLevel::Warn, "PI register 0x%03X read%u not handled (function 0x%08X)", off,
               size * 8, c.pc);
      return 0;
  }
}

void pi_write(CPU& c, uint32_t off, uint32_t size, uint32_t v) {
  switch (off & ~3u) {
    case 0x00:  // INTSR: only the reset-switch latch is cleared by software
      g_cause.fetch_and(~(v & kPiRsw));
      return;
    case 0x04:
      g_mask = v;
      if (g_cause.load() & v) g_irq_pending.store(1);
      return;
    default:
      log_once(0x92000000ull | off, LogLevel::Warn, "PI register 0x%03X write%u = 0x%X not handled (function 0x%08X)",
               off, size * 8, v, c.pc);
  }
}

// What the exception vector does: save into the current context (state bit 0x2), call the
// recompiled handler with EE off; its OSLoadContext(context) longjmps back here.
uint64_t g_delivered_ext = 0, g_delivered_dec = 0;  // heartbeat counters

void deliver(CPU& c, uint32_t exception, uint32_t handler) {
  GuestThread* t = current();
  if (t->irq_depth >= 4) fatal("interrupts nested more than 4 deep");
  (exception == kExcDecrementer ? g_delivered_dec : g_delivered_ext)++;
  uint32_t ctx = rd32(c, kCurrentContext);
  // Everything but the shadow return stack: the handler only adds to it, above the depth put back below.
  alignas(CPU) uint8_t saved[kCpuRegs];
  std::memcpy(saved, &c, kCpuRegs);
#if SHSM_DEV_CHECKS
  const uint32_t depth = c.ret_depth;
#endif
  for (uint32_t i = 0; i < 32; ++i) wr32(c, ctx + 4 * i, c.r[i]);
  wr32(c, ctx + kCtxCr, get_cr(c));
  wr32(c, ctx + kCtxLr, c.lr);
  wr32(c, ctx + kCtxCtr, c.ctr);
  wr32(c, ctx + kCtxXer, get_xer(c));
  wr32(c, ctx + kCtxSrr0, c.pc);  // function the interrupt arrived in (exact PC is not tracked)
  wr32(c, ctx + kCtxSrr1, c.msr);
  wr16(c, ctx + kCtxState, uint16_t(rd16(c, ctx + kCtxState) | 2));
  GuestThread::IrqFrame frame;
  frame.ctx = ctx;
  t->irq[t->irq_depth++] = &frame;
  c.msr &= ~kMsrEE;
  // The console's vectors take 8 bytes of the interrupted thread's stack (stwu r1, -8(r1)). More is not
  // harmless: 0x400 here overflowed the movie decoder thread's 4 KiB stack into its own OSThread.
  c.r[1] = (c.r[1] - 8u) & ~7u;
  if (const uint32_t th = rd32(c, kCurrentThread)) {  // OSCreateThread's mark at the end of the stack
    const uint32_t end = rd32(c, th + kThStackEnd);
    if ((end >> 28) != 0 && ((end - 0x80000000u) < 0x01800000u || (end - 0x90000000u) < 0x04000000u) &&
        rd32(c, end) != 0xDEADBABEu)
      log_once(0x57AC000000000000ull | th, LogLevel::Error, "thread 0x%08X overflowed its stack (end 0x%08X, r1 0x%08X, function 0x%08X)",
               th, end, c.r[1], c.pc);
  }
  if (setjmp(frame.jb) == 0) {
    // MSVC's longjmp unwinds the SEH chain (RtlUnwindEx + NtContinue) unless the frame field is 0;
    // nothing between here and the OSLoadContext that jumps back has destructors or handlers, so
    // the plain register restore is enough. The unwind was ~3 % of the game thread at 1.6 kHz.
    reinterpret_cast<_JUMP_BUFFER*>(&frame.jb)->Frame = 0;
    call_guest(c, handler, {exception, ctx});
    fatal("exception handler 0x%08X returned without OSLoadContext", handler);
  }
  GuestThread* me = current();  // same thread: the fiber that set the frame
  me->irq_depth--;
  std::memcpy(static_cast<void*>(&c), saved, kCpuRegs);
#if SHSM_DEV_CHECKS
  c.ret_depth = depth;
#endif
}

struct Tick {
  uint64_t period, next;
  void (*fn)(CPU& c);
  bool steady;
};
std::vector<Tick> g_ticks;
bool g_in_ticks = false;

void run_ticks(CPU& c) {
  if (g_ticks.empty() || g_in_ticks) return;
  g_in_ticks = true;
  uint64_t now = hw::tb_now(), soonest = UINT64_MAX;
  for (auto& t : g_ticks) {
    if (now >= t.next) {
      if (t.steady) {  // keeps the rate: from when it was due
        t.next += t.period;
        if (t.next <= now) t.next = now + t.period;  // a stall: no burst
      } else {
        t.next = t.period ? now + t.period : UINT64_MAX;  // period 0: runs only when asked (tick_at)
      }
      t.fn(c);
    }
    soonest = std::min(soonest, t.next);
  }
  hw::clock_arm(soonest);
  g_in_ticks = false;
}

// tick_kick: functions by slot and a bit per kicked slot (any thread sets, the guest thread takes).
std::atomic<void (*)(CPU&)> g_kick_fn[8];
std::atomic<uint32_t> g_kick_bits{0};
bool g_in_kicks = false;

void run_kicks(CPU& c) {
  if (g_in_kicks || !g_kick_bits.load(std::memory_order_relaxed)) return;
  g_in_kicks = true;
  uint32_t bits = g_kick_bits.exchange(0, std::memory_order_acq_rel);
  for (uint32_t i = 0; i < 8; ++i)
    if (bits >> i & 1) g_kick_fn[i].load(std::memory_order_acquire)(c);
  g_in_kicks = false;
}

void safe_point_impl(CPU& c) {
  // Clear the wake flag before looking at anything: a wake that arrives while the ticks run or
  // interrupts are checked must cause the next safe point, not be cleared here (lost-wakeup race
  // with the clock thread: device ticks stopped for good, boot hang).
  g_irq_pending.store(0, std::memory_order_seq_cst);
  run_ticks(c);
  run_kicks(c);
  for (;;) {
    bool ext = (g_cause.load() & g_mask.load()) != 0;
    bool dec = hw::dec_expired();
    if (!ext && !dec) return;
    if (!(c.msr & kMsrEE)) {
      g_irq_pending.store(1, std::memory_order_relaxed);  // deliver when EE comes back
      return;
    }
    if (ext) {
      deliver(c, kExcExternal, sym::__OSDispatchInterrupt);
    } else {
      hw::dec_ack();
      deliver(c, kExcDecrementer, sym::DecrementerExceptionCallback);
    }
  }
}
}  // namespace

std::string tick_debug_state() {
  char b[200];
  uint64_t now = hw::tb_now(), soon = UINT64_MAX;
  for (auto& t : g_ticks) soon = std::min(soon, t.next);
  std::snprintf(b, sizeof b, "ticks: in_ticks %d, irq_pending %u, soonest tick in %lld us, cause 0x%X mask 0x%X; delivered: external %llu decrementer %llu; VI retraces %llu (interrupts %llu)",
                g_in_ticks, g_irq_pending.load(), (long long)((int64_t(soon) - int64_t(now)) * 1000000 / int64_t(hw::kTimebaseHz)),
                g_cause.load(), g_mask.load(), (unsigned long long)g_delivered_ext, (unsigned long long)g_delivered_dec,
                (unsigned long long)hw::vi_frames(), (unsigned long long)hw::vi_interrupts());
  return b;
}

void register_tick(uint64_t period_tb, void (*fn)(CPU& c), bool steady) {
  g_ticks.push_back({period_tb, period_tb ? hw::tb_now() + period_tb : UINT64_MAX, fn, steady && period_tb != 0});
  if (period_tb) hw::clock_arm(g_ticks.back().next);
}

void run_device_ticks(CPU& c) { run_ticks(c); }

void tick_at(void (*fn)(CPU& c), uint64_t tb) {
  for (auto& t : g_ticks)
    if (t.fn == fn) {
      t.next = std::min(t.next, tb);
      hw::clock_arm(tb);
      return;
    }
}

void tick_kick(void (*fn)(CPU& c)) {
  uint32_t slot = 0;
  for (;; ++slot) {
    if (slot == 8) fatal("tick_kick: more than 8 functions");
    void (*cur)(CPU&) = g_kick_fn[slot].load(std::memory_order_acquire);
    if (cur == fn) break;
    if (!cur && g_kick_fn[slot].compare_exchange_strong(cur, fn, std::memory_order_acq_rel)) break;
    if (cur == fn) break;  // another thread claimed the slot for the same function
  }
  g_kick_bits.fetch_or(1u << slot, std::memory_order_acq_rel);
  hw::guest_wake();
}

void raise_irq(uint32_t bits) {
  g_cause.fetch_or(bits);
  hw::guest_wake();
}
void clear_irq(uint32_t bits) { g_cause.fetch_and(~bits); }
uint32_t pending_irqs() { return g_cause.load(); }

// This game marks its place in the command stream some 1,800 times a picture, each mark with an interrupt, and never
// sets the callback (GXSetDrawSyncCallback): the handler reads the token, finds no callback and acknowledges. That was
// up to 90,000 interrupts a second for nothing. The token itself is stored either way, for GXReadDrawSync.
bool token_irq_unheard() {
  constexpr uint32_t kIrqTable = 0x80003040, kIrqToken = 18;  // the SDK's table of handlers by interrupt number
  struct Word {
    uint32_t off, code;
  };
  static const Word kCode[] = {{0x18, 0x800D0000 | sym::sda(sym::GXTokenCallback)},   // lwz r0, callback(r13)
                                   {0x20, 0x2C000000},   // cmpwi r0, 0
                                   {0x28, 0x41820034},   // beq: to the acknowledgement
                                   {0x5C, 0x806D0000 | sym::sda(sym::GXPeRegs)},   // lwz r3, __peReg(r13)
                                   {0x60, 0xA003000A},   // lhz r0, 0xA(r3)
                                   {0x64, 0x60000004},   // ori r0, r0, 4
                                   {0x68, 0xB003000A}};  // sth r0, 0xA(r3)
  static const bool on = [] {
    if (const char* e = std::getenv("SHSM_SKIP_TOKENS"); e && *e == '0') return false;
    bool same = true;
    for (const Word& w : kCode) same &= bswap32(*reinterpret_cast<const uint32_t*>(host(sym::GXTokenInterruptHandler + w.off))) == w.code;
    log_write(same ? LogLevel::Info : LogLevel::Warn, same ? "GX: token interrupts without a callback are left out"
                                                           : "GX: the token interrupt handler is not the known one: every token interrupts");
    return same;
  }();
  if (!on) return false;
  const auto word = [](uint32_t a) { return *reinterpret_cast<const volatile uint32_t*>(host(a)); };
  return word(kIrqTable + 4 * kIrqToken) == bswap32(sym::GXTokenInterruptHandler) && !word(sym::GXTokenCallback);
}

void interrupts_init() {
  g_safe_point_hook = &safe_point_impl;
  hw::register_block({"PI", 0xCC003000, 0x100, &pi_read, &pi_write});
  hw::clock_start();
}

}  // namespace shsm::os
