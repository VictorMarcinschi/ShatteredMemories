// Self-test: drives the game's own recompiled OS (threads, scheduler, interrupts, alarms)
// through the native SelectThread / fibers / safe points and checks the order of events.
//   shsm_game --selftest threads
#include <windows.h>

#include <chrono>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "audio/audio_out.h"
#include "core/log.h"
#include "cpu/guest.h"
#include "gpu/present_slots.h"
#include "hw/timebase.h"
#include "os/guest_call.h"
#include "os/interrupts.h"
#include "os/title_symbols.h"

namespace shsm {
namespace {
std::vector<int> g_trace;
constexpr uint32_t kNative = 0x81F00000u;  // native "guest" functions live here (outside MEM1)
constexpr uint32_t kHeap = 0x81000000u;    // test objects (free MEM1 above the DOL)
constexpr uint32_t kT1 = kHeap + 0x0000, kT2 = kHeap + 0x0400, kT3 = kHeap + 0x0800;
constexpr uint32_t kQ1 = kHeap + 0x1000, kQ2 = kHeap + 0x1010, kQ3 = kHeap + 0x1020;
constexpr uint32_t kAlarm = kHeap + 0x1100, kJoinVal = kHeap + 0x1200, kFlag = kHeap + 0x1210;
constexpr uint32_t kStack1 = kHeap + 0x20000, kStack2 = kHeap + 0x40000, kStack3 = kHeap + 0x60000;
constexpr uint32_t kStackSize = 0x10000;
constexpr uint32_t kOsIrqVi = 24;  // __OS_INTERRUPT_PI_VI (OS bit 0x80 <- PI cause 0x100)

void trace(int v) {
  g_trace.push_back(v);
  log_write(LogLevel::Info, "selftest: event %d", v);
}

void t1_main(CPU& c) {  // prio 10
  trace(11);
  call_guest(c, sym::OSSleepThread, {kQ1});
  trace(12);
  c.r[3] = 0;
  native_return(c);
}
void t2_main(CPU& c) {  // prio 20
  trace(21);
  c.r[3] = 0x2222;
  native_return(c);
}
void t3_main(CPU& c) {  // prio 5, woken from the interrupt handler
  trace(31);
  call_guest(c, sym::OSSleepThread, {kQ2});
  trace(32);
  c.r[3] = 0;
  native_return(c);
}
void vi_handler(CPU& c) {  // (OSInterrupt, OSContext*)
  trace(40);
  os::clear_irq(os::kPiVi);
  wr32(c, kFlag, 1);
  call_guest(c, sym::OSWakeupThread, {kQ2});
  native_return(c);
}
void alarm_handler(CPU& c) {  // (OSAlarm*, OSContext*)
  trace(50);
  call_guest(c, sym::OSWakeupThread, {kQ3});
  native_return(c);
}

bool expect(const char* what, const std::vector<int>& want) {
  bool ok = g_trace == want;
  std::string got, exp;
  for (int v : g_trace) got += std::to_string(v) + " ";
  for (int v : want) exp += std::to_string(v) + " ";
  log_write(ok ? LogLevel::Info : LogLevel::Error, "selftest %s: %s (events: %s; expected: %s)", what,
            ok ? "PASS" : "FAIL", got.c_str(), exp.c_str());
  g_trace.clear();
  return ok;
}
}  // namespace

int selftest_threads(CPU& c) {
  register_native(kNative + 0x00, t1_main);
  register_native(kNative + 0x10, t2_main);
  register_native(kNative + 0x20, t3_main);
  register_native(kNative + 0x30, vi_handler);
  register_native(kNative + 0x40, alarm_handler);
  bool ok = true;

  // OS pieces the tests use (OSInit would do these).
  call_guest(c, sym::DBInit);  // OSInit order: DBInit, OSExceptionInit, ...
  call_guest(c, sym::OSExceptionInit);
  call_guest(c, sym::__OSThreadInit);
  call_guest(c, sym::__OSInterruptInit);
  call_guest(c, sym::__OSInitAlarm);
  for (uint32_t q : {kQ1, kQ2, kQ3}) call_guest(c, sym::OSInitThreadQueue, {q});
  c.msr |= 0x8000;  // interrupts on

  // 1. Threads: preemption on resume, sleep / wakeup, join. OSJoinThread is dead-stripped from
  // some images (symbol 0); then T2 and the join are skipped.
  const bool has_join = sym::OSJoinThread != 0;
  call_guest(c, sym::OSCreateThread, {kT1, kNative + 0x00, 0, kStack1 + kStackSize, kStackSize, 10, 0});
  if (has_join) {
    call_guest(c, sym::OSCreateThread, {kT2, kNative + 0x10, 0, kStack2 + kStackSize, kStackSize, 20, 0});
    call_guest(c, sym::OSResumeThread, {kT2});  // lower priority than main (16): does not run yet
  }
  trace(1);
  call_guest(c, sym::OSResumeThread, {kT1});  // higher: runs at once, sleeps
  trace(2);
  call_guest(c, sym::OSWakeupThread, {kQ1});  // T1 runs again and exits
  trace(3);
  if (has_join) {
    call_guest(c, sym::OSJoinThread, {kT2, kJoinVal});  // main waits, T2 runs and exits
    trace(4);
    ok &= expect("threads (preempt, sleep/wakeup, join)", {1, 11, 2, 12, 3, 21, 4});
    ok &= rd32(c, kJoinVal) == 0x2222;
    log_write(LogLevel::Info, "selftest join value 0x%X (expected 0x2222)", rd32(c, kJoinVal));
  } else {
    trace(4);
    ok &= expect("threads (preempt, sleep/wakeup; no OSJoinThread in this image)", {1, 11, 2, 12, 3, 4});
  }

  // 2. Interrupt from a host thread, delivered at a safe point, waking a higher-priority thread.
  call_guest(c, sym::__OSSetInterruptHandler, {kOsIrqVi, kNative + 0x30});
  call_guest(c, sym::__OSUnmaskInterrupts, {0x80000000u >> kOsIrqVi});
  call_guest(c, sym::OSCreateThread, {kT3, kNative + 0x20, 0, kStack3 + kStackSize, kStackSize, 5, 0});
  call_guest(c, sym::OSResumeThread, {kT3});  // runs (prio 5), sleeps on Q2
  wr32(c, kFlag, 0);
  std::thread dev([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    os::raise_irq(os::kPiVi);
  });
  auto t0 = std::chrono::steady_clock::now();
  while (!rd32(c, kFlag)) {
    SHSM_POLL(c);  // what a guest loop back-edge does
    if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) fatal("selftest: interrupt not delivered");
  }
  dev.join();
  trace(5);
  ok &= expect("interrupt (safe point, handler wakes higher priority)", {31, 40, 32, 5});

  // 3. Alarm through the decrementer while every thread sleeps (idle wait).
  call_guest(c, sym::OSCreateAlarm, {kAlarm});
  uint64_t ticks = hw::kTimebaseHz / 100;  // 10 ms
  uint64_t tb0 = hw::tb_now();
  call_guest(c, sym::OSSetAlarm, {kAlarm, 0, uint32_t(ticks >> 32), uint32_t(ticks), kNative + 0x40});
  call_guest(c, sym::OSSleepThread, {kQ3});  // nothing runnable: idle until the alarm
  double ms = double(hw::tb_now() - tb0) * 1000.0 / double(hw::kTimebaseHz);
  trace(6);
  ok &= expect("alarm (decrementer, idle wait)", {50, 6});
  log_write(LogLevel::Info, "selftest alarm fired after %.2f ms (asked 10 ms)", ms);
  ok &= ms >= 9.5 && ms < 50.0;

  log_write(ok ? LogLevel::Info : LogLevel::Error, "selftest threads: %s", ok ? "ALL PASS" : "FAILED");
  return ok ? 0 : 1;
}


// Audio output self-test: opens the default playback device, feeds it silence in real
// time and forces two reopens, the path a default-device change (headphones plugged in) or a lost
// device takes. Passes when every stream played frames. Plays only silence.
//   shsm_game --headless --selftest audio   (SHSM_MUTE unset)
int selftest_audio() {
  using namespace std::chrono;
  audio::audio_out_init(32029);
  std::vector<uint8_t> silence(4 * 320, 0);  // 10 ms of big-endian stereo frames
  const auto t0 = steady_clock::now();
  uint64_t before = 0;
  int streams_ok = 0, reopens = 0;
  for (int ms = 0; ms < 7000; ms += 10) {
    audio::audio_out_push(silence.data(), uint32_t(silence.size()), 32029);
    std::this_thread::sleep_until(t0 + milliseconds(ms + 10));
    if (ms == 2000 || ms == 4500 || ms == 6990) {
      const uint64_t now = audio::audio_out_played();
      log_write(LogLevel::Info, "selftest audio: %llu frames played on stream %d", (unsigned long long)(now - before),
                reopens + 1);
      if (now > before) ++streams_ok;
      before = now;
      if (ms != 6990) {
        audio::audio_out_selftest_reopen();
        ++reopens;
      }
    }
  }
  const bool ok = streams_ok == 3;
  log_write(ok ? LogLevel::Info : LogLevel::Error, "selftest audio: %s (%d of 3 streams played)", ok ? "PASS" : "FAILED",
            streams_ok);
  return ok ? 0 : 1;
}

// The order pictures are shown in (gpu/present_slots.h): ticks as recorded in play, where the next picture is in the
// XFB just shown 0.06 to 0.08 ms after the tick, and a present thread that wakes late now and then.
int selftest_presenter() {
  std::mt19937 rng(5);
  auto within = [&](double a, double b) { return std::uniform_real_distribution<double>(a, b)(rng); };
  gpu::PresentSlots s;
  uint64_t shown = 0, looked_up = 0;
  unsigned back = 0, back_by_lookup = 0, wrong = 0, none_free = 0, overwritten = 0, late = 0;
  constexpr int kTicks = 20000;
  for (int tick = 0; tick < kTicks; ++tick) {
    const uint32_t top = tick & 1 ? 0xA586C0 : 0x9C26C0;  // two XFBs in turn
    s.retrace(0x80000000u | top);
    const double wake = within(0, 1) < 0.05 ? within(0.1, 2.0) : within(0.01, 0.05);  // ms after the tick
    const double done = wake + within(1.0, 14.0);
    const double next = within(0, 1) < 0.7 ? within(0.06, 0.08) : within(1.0, 14.0);
    late += wake > next;
    uint64_t reading = 0;
    auto take = [&] {
      if (s.chosen >= 0) {
        s.busy = s.chosen;
        reading = s.e[s.busy].serial;
        back += reading < shown;
        // the picture finished in the tick before last: the game's own order
        wrong += tick > 4 && reading + 2 != uint64_t(tick) + 1;
        shown = reading;
      }
      uint64_t best = 0;  // as it was up to 0.1.19: looked up on waking
      for (const auto& e : s.e)
        if (e.addr == top && e.serial > best) best = e.serial;
      back_by_lookup += best < looked_up;
      looked_up = best;
    };
    auto draw = [&] {
      const int i = s.acquire();
      if (i < 0) return void(++none_free);
      s.publish(i, 0x80000000u | top);
    };
    auto release = [&] {
      if (s.busy >= 0) overwritten += s.e[s.busy].serial != reading;
      s.busy = -1;
    };
    if (next < wake) draw(), take(), release();
    else if (next < done) take(), draw(), release();
    else take(), release(), draw();
  }
  const bool ok = !back && !wrong && !none_free && !overwritten && back_by_lookup && late;
  log_write(ok ? LogLevel::Info : LogLevel::Error,
            "selftest presenter: %s (%d ticks, %u late wake-ups; out of order %u, looked up on waking %u; wrong picture %u, no free slot %u, overwritten %u)",
            ok ? "PASS" : "FAILED", kTicks, late, back, back_by_lookup, wrong, none_free, overwritten);
  return ok ? 0 : 1;
}

}  // namespace shsm
