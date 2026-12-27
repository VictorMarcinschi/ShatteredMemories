// Write-gather pipe, PI / CP FIFO, PE registers and the native GX command processor.
//
// Facts (YAGCD "PI", "CP", "PE", "GX FIFO", "Display lists"; WiiBrew "Hardware/..."), plus what
// this game's GX library does (decompiled GXInitFifoBase / GXSetCPUFifo / GXSetGPFifo /
// GXDrawDone / __GXPEInit):
//   * The CPU writes commands to 0xCC008000; the gather pipe sends them to memory in 32-byte
//     bursts at the PI FIFO write pointer (PI 0x14: address & 0x1FFFFFE0, bit 29 = wrapped),
//     wrapping from PI end (0x10) to PI base (0x0C).
//   * The GP reads its own FIFO (CP 0x20 base, 0x24 end, 0x28 / 0x2C watermarks, 0x30 distance,
//     0x34 write, 0x38 read, 0x3C breakpoint; each a lo / hi 16-bit pair). CP control 0x02:
//     bit 0 GP read enable, 1 breakpoint enable, 2 / 3 overflow / underflow interrupt enable,
//     4 GP link enable (GP write pointer follows the CPU's), 5 breakpoint interrupt enable (bits 1
//     and 5 per Dolphin's public notes and the SDK handler's structure, see the breakpoint comment
//     below; YAGCD swaps their names). CP status 0x00:
//     bit 0 overflow, 1 underflow, 2 GP read idle, 3 GP command idle, 4 breakpoint reached (what
//     the SDK's CP interrupt handler at 0x803EA038 tests against the enable bits); CP clear 0x04
//     bits 0 / 1 acknowledge overflow / underflow.
//   * Commands: 0x00 NOP, 0x08 CP load (reg, value), 0x10 XF load (count-1, address, data),
//     0x20 / 0x28 / 0x30 / 0x38 indexed XF loads, 0x40 call display list (address, size),
//     0x44 metrics, 0x48 invalidate vertex cache, 0x61 BP load, 0x80-0xBF draw (primitive in
//     bits 3-6, VAT in bits 0-2, u16 vertex count, vertices sized by VCD / VAT).
//   * BP 0x45 (value 2) = draw done -> PE finish; BP 0x47 = PE token, BP 0x48 = PE token with
//     interrupt; BP 0xFE masks the next BP write; BP 0x52 = EFB copy (bit 14: to XFB).
//   * PE 0x0A: bit 0 token interrupt enable, 1 finish interrupt enable, 2 token status,
//     3 finish status (status bits write-1-to-clear); PE 0x0E = token.
// Command parsing lives in gx_core.cpp. The GP runs on its own thread (the "CP thread", like the
// real GPU's command processor next to the CPU): the CPU's bursts land in the FIFO in memory and
// move the GP write pointer; the CP thread reads up to it, draws and copies, and raises the PE
// token / finish interrupts. The game thread blocks only when the FIFO is nearly full (the real
// high-watermark stall). SHSM_CP_THREAD=0 runs the GP synchronously in each burst instead.
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "core/log.h"
#include "core/profiler.h"
#include "cpu/guest.h"
#include "gx/capture.h"
#include "gx/gx.h"
#include "hw/mmio.h"
#include "hw/timebase.h"
#include "os/interrupts.h"
#include "os/threads.h"

namespace shsm::gx {
namespace {

uint8_t* mem(uint32_t phys) { return host(0x80000000u | (phys & 0x1FFFFFFF)); }
uint32_t wrap_end(uint32_t end) { return (end + 31) & ~31u; }

// ---- threading -------------------------------------------------------------------------------
bool g_async = true;          // SHSM_CP_THREAD
std::mutex g_cp_mu;           // CP registers (FIFO pointers)
std::mutex g_pe_mu;           // PE registers
HANDLE g_cp_event = nullptr;  // wakes the CP thread (auto-reset)
HANDLE g_cpu_event = nullptr; // wakes a game thread waiting for FIFO space (auto-reset)
std::atomic<uint32_t> g_cp_sleeping{0}, g_cpu_waiting{0};
std::atomic<bool> g_cp_busy{false};
uint32_t g_fifo_gen = 0;      // bumped when the CPU writes a FIFO pointer register (under g_cp_mu)
// Lock-free copies of the hot FIFO state: the write pointer moves on every 32-byte burst and the
// read pointer on every CP pass (taking g_cp_mu there cost ~7 % of the game thread, profile cpt2).
// Each on its own cache line: the two threads write one each, thousands of times a picture.
alignas(64) std::atomic<uint32_t> g_wp_a{0};
alignas(64) std::atomic<uint32_t> g_rp_a{0};
alignas(64) std::atomic<uint32_t> g_base_a{0};
std::atomic<uint32_t> g_end_a{0}, g_ctrl_a{0};
uint32_t g_room = 0;  // bytes the game thread can still write before it must look at the read pointer again (its own)
uint64_t g_fifo_stalls = 0;
std::atomic<uint64_t> g_fifo_written{0};  // bytes burst into the linked FIFO (wait probe)
std::atomic<uint64_t> g_cp_progress_ms{0};  // last time the CP consumed commands (steady clock)
// Write pointer a pass ended at with an incomplete command left before it (~0: none). The game
// writes the FIFO in 32-byte bursts, so the CP usually catches up mid-command; retrying before the
// next burst re-parsed the same tail under g_cp_mu in a hot loop (~25 % of the CP thread in the
// opening cinematic, profile cinefps-after-cp). The idle spin waits for the write pointer to move.
std::atomic<uint32_t> g_stuck_wp{~0u};
uint64_t now_ms() { return GetTickCount64(); }
// Who waits for whom (SHSM_WAIT_PROBE=1, the renderer's 5-second line): performance-counter ticks
// the CP thread had nothing to parse, and ticks a game thread waited for FIFO space. Off by
// default: the CP thread goes idle after almost every burst, and two clock reads each time were
// ~4 % of its samples (profile defer-base-phases).
bool g_time_waits = false;
std::atomic<uint64_t> g_cp_idle_ticks{0}, g_cpu_stall_ticks{0};
uint64_t ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return uint64_t(t.QuadPart);
}

void kick_cp() {
  if (g_cp_sleeping.load(std::memory_order_seq_cst)) SetEvent(g_cp_event);
}

// ---- PE -------------------------------------------------------------------------------------
uint16_t g_pe[0x80];
uint16_t& pe_ctrl() { return g_pe[0x0A / 2]; }

void pe_lines() {
  uint16_t c = pe_ctrl();
  if ((c & 4) && (c & 1)) os::raise_irq(os::kPiPeToken);
  else os::clear_irq(os::kPiPeToken);
  if ((c & 8) && (c & 2)) os::raise_irq(os::kPiPeFinish);
  else os::clear_irq(os::kPiPeFinish);
}

// The token / finish status bits of PE 0x0A are write-only (write 1 to acknowledge) and read as
// 0; the pending state shows in the PI interrupt cause. Reading them back as 1 lost draw-done
// interrupts: the game's token handler acknowledges with `ctrl |= 4` (FUN_8016B5D8), which also
// wrote back a pending finish bit and cleared it before the finish handler ran, so GXDrawDone
// slept forever (runs livesel, livesel2, hang1: picture froze, music looped). Fact from Dolphin's
// PixelEngine notes ("this flag is write only"); no code taken.
uint16_t pe_reg(uint32_t idx) { return idx == 0x0A / 2 ? uint16_t(g_pe[idx] & ~0x0Cu) : g_pe[idx]; }

uint32_t pe_read(CPU&, uint32_t off, uint32_t size) {
  std::lock_guard lk(g_pe_mu);
  if (size == 4) return (uint32_t(pe_reg((off & 0xFF) / 2)) << 16) | pe_reg(((off & 0xFF) + 2) / 2);
  return pe_reg((off & 0xFE) / 2);
}

void pe_write(CPU&, uint32_t off, uint32_t, uint32_t v) {
  std::lock_guard lk(g_pe_mu);
  off &= 0xFE;
  if (off == 0x0A) {
    uint16_t c = pe_ctrl();
    c = uint16_t((c & 0x0C & ~(v & 0x0C)) | (v & ~0x0Cu & 0xFFFF));
    pe_ctrl() = c;
    pe_lines();
    return;
  }
  g_pe[off / 2] = uint16_t(v);
}

// ---- core hooks (CP thread) ------------------------------------------------------------------
uint64_t g_draw_dones = 0, g_token_irqs = 0;  // heartbeat counters
std::atomic<uint64_t> g_tokens{0};

void on_draw_done() {
  std::lock_guard lk(g_pe_mu);
  ++g_draw_dones;
  pe_ctrl() |= 8;
  pe_lines();
}

void on_token(uint16_t token, bool irq) {
  g_tokens.fetch_add(1, std::memory_order_relaxed);
  if (!irq || os::token_irq_unheard()) {  // thousands a picture: without the lock
    std::atomic_ref<uint16_t>(g_pe[0x0E / 2]).store(token, std::memory_order_release);
    return;
  }
  std::lock_guard lk(g_pe_mu);
  g_pe[0x0E / 2] = token;
  ++g_token_irqs;
  if (pe_ctrl() & 4) return;  // the CPU has not answered the last one: the line is up already
  pe_ctrl() |= 4;
  pe_lines();
}

// Per-frame log (SHSM_FRAME_LOG=1, dev tool): one CSV row per EFB->XFB copy, written on the CP
// thread when it parses the copy, to <run folder>/frames.csv. Columns are cumulative (the reader
// takes differences): wall ms, CP thread ms without commands, ms a game thread waited for FIFO
// space, game thread ms in the OS idle loop, draws, EFB copies, FIFO bytes. tools/frame_times.py
// turns it into frame times (median, lowest 5 s window, p99.9) and per-frame thread budgets.
// With SHSM_GPU_THREAD=1 the renderer's copy hook (which calls this one first) runs on the GPU
// thread, so the row is written when that thread reaches the copy; the CP is then waiting at the
// frame's breakpoint, so the cumulative counters belong to the same frame.
FILE* g_frame_log = nullptr;
uint64_t g_frame_log_t0 = 0;

void frame_log_row() {
  const GxStats& st = stats();
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  if (!g_frame_log_t0) g_frame_log_t0 = uint64_t(t.QuadPart);
  const double ms = 1000.0 / double(f.QuadPart);
  std::fprintf(g_frame_log, "%llu,%.3f,%.3f,%.3f,%.3f,%llu,%llu,%llu\n", (unsigned long long)st.xfb_copies,
               double(uint64_t(t.QuadPart) - g_frame_log_t0) * ms, double(g_cp_idle_ticks.load()) * ms,
               double(g_cpu_stall_ticks.load()) * ms, double(os::idle_timebase_ticks()) * 1000.0 / double(hw::kTimebaseHz),
               (unsigned long long)st.draws, (unsigned long long)st.efb_copies, (unsigned long long)st.fifo_bytes);
  if (st.xfb_copies % 60 == 0) std::fflush(g_frame_log);
}

void on_efb_copy(uint32_t v) {
  if (!((v >> 14) & 1)) return;
  if (g_frame_log) frame_log_row();
  const GxStats& st = stats();
  uint64_t xfb = st.xfb_copies;
  if (xfb <= 3 || xfb % 300 == 0)
    log_write(LogLevel::Info, "GX: EFB->XFB copy %llu (dest 0x%06X): %llu draws, %llu vertices, %llu display lists so far",
              (unsigned long long)xfb, (render_state().bp[0x4B] & 0xFFFFFF) << 5, (unsigned long long)st.draws,
              (unsigned long long)st.vertices, (unsigned long long)st.display_lists);
}

// ---- CP FIFO -------------------------------------------------------------------------------
uint16_t g_cpr[0x40];  // CP registers by 16-bit index
uint32_t cp32(uint32_t off) { return (g_cpr[off / 2] | (uint32_t(g_cpr[off / 2 + 1]) << 16)) & 0x3FFFFFFF; }
void set_cp32(uint32_t off, uint32_t v) {
  g_cpr[off / 2] = uint16_t(v);
  g_cpr[off / 2 + 1] = uint16_t(v >> 16);
}
bool g_in_run = false;

// FIFO breakpoint (CP 0x3C / 0x3E): with control bit 1 set the GP stops reading when its read
// pointer reaches the address, status bit 4 reports it, and the CP interrupt is asserted while
// control bit 5 is set too. Bit names: Dolphin's public notes (bit 1 breakpoint enable, bit 5
// breakpoint interrupt enable); YAGCD names them the other way round. The SDK's handler settles it:
// its three branches each pair an interrupt-enable bit with a status bit (3/1 underflow, 2/0
// overflow, 5/4 breakpoint) and clear that enable bit before acting, so bit 5 is the interrupt
// enable, and the GP stays stopped until the game's callback calls GXDisableBreakPt (clears 1 and
// 5). Some games frame on it: every frame GXEnableBreakPt(write pointer) after GXFlush,
// the handler calls the game's callback (GXDisableBreakPt), the VI pre-retrace callback flips the XFB
// and the post-retrace one releases the next frame. The address is compared at command granularity; a command
// that straddles the breakpoint counts as reached (the real GP fetched up to it). The stop is
// re-evaluated when bit 1 clears or a FIFO pointer / the address is written.
std::atomic<bool> g_bp_hit{false};
uint64_t g_bp_hits = 0;
constexpr uint16_t kCpBpEnable = 0x02, kCpBpIrqEnable = 0x20;

// Under g_cp_mu: the PI CP line follows the breakpoint status and its interrupt enable.
void bp_lines() {
  if (g_bp_hit.load() && (g_cpr[0x02 / 2] & kCpBpIrqEnable)) os::raise_irq(os::kPiCp);
  else os::clear_irq(os::kPiCp);
}

// A back end still working on commands the CP has parsed (GPU thread, SHSM_GPU_THREAD=1): the
// guest must not see the GP reach the breakpoint or go idle before the work in front of it is
// done (some games flip the frame's XFB once its breakpoint interrupt arrives).
bool backend_busy() { return hooks().backend_busy && hooks().backend_busy(); }
void backend_drain() {
  if (backend_busy()) hooks().backend_wait();
}

// One pass over what the FIFO holds. Returns true when commands were consumed.
bool gp_step() {
  for (;;) {  // once more after waiting for the back end at a breakpoint already reached
    uint32_t base, end, rp, wp, gen;
    bool to_bp = false;  // this pass ends at the breakpoint
    uint32_t bp_used = 0;
    {
      std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
      if (g_async) lk.lock();
      if (g_in_run || !(g_cpr[0x02 / 2] & 1)) return false;  // GP read disabled
      base = cp32(0x20), end = wrap_end(cp32(0x24)), rp = cp32(0x38), wp = g_async ? g_wp_a.load() : cp32(0x34);
      gen = g_fifo_gen;
      if (!(end > base && rp >= base && rp < end && wp >= base && wp <= end)) {
        if (rp != wp)
          log_once(0x6F400000ull, LogLevel::Error, "GX: GP FIFO pointers out of range (base 0x%08X end 0x%08X read 0x%08X write 0x%08X)",
                   base, end, rp, wp);
        return false;
      }
      if (wp == end) wp = base;
      if (g_cpr[0x02 / 2] & kCpBpEnable) {  // breakpoint enabled
        if (g_bp_hit.load()) return false;  // stopped there until the game releases it
        uint32_t bp = cp32(0x3C);
        if (bp == end) bp = base;
        if (bp >= base && bp < end) {
          auto dist = [&](uint32_t a, uint32_t b) { return b >= a ? b - a : (end - a) + (b - base); };
          uint32_t d_bp = dist(rp, bp), d_wp = dist(rp, wp);
          if (d_bp <= d_wp) {
            to_bp = true;
            bp_used = cp32(0x3C);
            if (d_bp == 0) {  // already there
              if (backend_busy()) {  // its work first (the lock is not held while waiting)
                if (lk.owns_lock()) lk.unlock();
                backend_drain();
                continue;
              }
              g_bp_hit.store(true);
              if (++g_bp_hits <= 3) log_write(LogLevel::Info, "GX: CP breakpoint reached at 0x%08X (hit %llu)", bp, (unsigned long long)g_bp_hits);
              bp_lines();
              return false;
            }
            wp = bp;  // read up to it only
          }
        }
      }
      if (rp == wp) return false;
      g_in_run = true;
      g_cp_busy.store(true);
    }
    const uint32_t avail = wp >= rp ? wp - rp : (end - rp) + (wp - base);
    uint32_t used = wp >= rp ? run_commands(mem(rp), wp - rp, nullptr, 0, rp)
                             : run_commands(mem(rp), end - rp, mem(base), wp - base, rp);
    g_stuck_wp.store(used < avail ? wp : ~0u, std::memory_order_relaxed);
    if (to_bp) backend_drain();  // the stop is reported below, after the work before it
    {
      std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
      if (g_async) lk.lock();
      g_in_run = false;
      g_cp_busy.store(false);
      if (gen == g_fifo_gen) {  // the CPU did not move the FIFO meanwhile
        rp += used;
        if (rp >= end) rp = base + (rp - end);
        uint32_t wpn = g_async ? g_wp_a.load() : cp32(0x34);
        if (wpn == end) wpn = base;
        set_cp32(0x38, rp);
        g_rp_a.store(rp);
        set_cp32(0x30, wpn >= rp ? wpn - rp : (end - rp) + (wpn - base));  // read / write distance
        if (to_bp && (g_cpr[0x02 / 2] & kCpBpEnable) && cp32(0x3C) == bp_used) {  // the same breakpoint still armed
          g_bp_hit.store(true);
          if (++g_bp_hits <= 3)
            log_write(LogLevel::Info, "GX: CP breakpoint reached at 0x%08X (hit %llu, read pointer 0x%08X)", cp32(0x3C),
                      (unsigned long long)g_bp_hits, rp);
          bp_lines();
        }
      }
    }
    if (used) g_cp_progress_ms.store(now_ms());
    if (g_cpu_waiting.load(std::memory_order_seq_cst)) SetEvent(g_cpu_event);
    return used != 0;
  }
}

void gp_run() {
  if (g_async) kick_cp();
  else gp_step();
}

HANDLE g_cp_os_handle = nullptr;  // for per-thread CPU time (profilers)

void cp_thread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_cp_os_handle, THREAD_QUERY_INFORMATION,
                  FALSE, 0);
  profiler_start_thread("cp");  // SHSM_PROFILE_THREAD=cp
  for (;;) {
    if (gp_step() && g_stuck_wp.load(std::memory_order_relaxed) == ~0u) continue;
    // Nothing to do (or a command waits for more bytes): spin a moment, then sleep until kicked.
    const uint64_t idle0 = g_time_waits ? ticks() : 0;
    const auto look = [] {
      uint32_t wp = g_wp_a.load(std::memory_order_seq_cst);
      if (wp == g_end_a.load()) wp = g_base_a.load();
      return (g_ctrl_a.load() & 1) && g_rp_a.load() != wp && wp != g_stuck_wp.load(std::memory_order_relaxed) &&
             !g_bp_hit.load(std::memory_order_relaxed);
    };
    bool more = false;
    for (int i = 0; i < 4000 && !more; ++i) {  // ~20-50 us
      YieldProcessor();
      more = look();
    }
    if (!more) {
      g_cp_sleeping.store(1, std::memory_order_seq_cst);
      if (!look()) WaitForSingleObject(g_cp_event, 2);  // looked again: a write before the flag was up kicks nobody
      g_cp_sleeping.store(0, std::memory_order_seq_cst);
    }
    if (g_time_waits) g_cp_idle_ticks.fetch_add(ticks() - idle0, std::memory_order_relaxed);
  }
}

uint32_t cp_read(CPU&, uint32_t off, uint32_t size) {
  off &= 0x7E;
  std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
  if (g_async) lk.lock();
  if (off == 0x00) {  // GP read idle + command idle once the CP has caught up (or stopped at the breakpoint)
    const uint32_t bp = g_bp_hit.load() ? 0x10 : 0;  // status bit 4: breakpoint interrupt
    if (!g_async) return 0x0C | bp;
    uint32_t wp = g_wp_a.load();
    if (wp == wrap_end(cp32(0x24))) wp = cp32(0x20);
    return ((bp || (!g_cp_busy.load() && cp32(0x38) == wp && !backend_busy())) ? 0x0C : 0x00) | bp;
  }
  if (g_async && (off == 0x34 || off == 0x36)) {
    uint32_t wp = g_wp_a.load();
    if (size == 4) return off == 0x34 ? ((wp & 0xFFFF) << 16 | wp >> 16) : 0;
    return off == 0x34 ? (wp & 0xFFFF) : (wp >> 16);
  }
  if (size == 4) return (uint32_t(g_cpr[off / 2]) << 16) | g_cpr[off / 2 + 1];
  return g_cpr[off / 2];
}

void cp_write(CPU&, uint32_t off, uint32_t size, uint32_t v) {
  off &= 0x7E;
  g_room = 0;
  {
    std::unique_lock<std::mutex> lk(g_cp_mu, std::defer_lock);
    if (g_async) lk.lock();
    if (size == 4) {
      g_cpr[off / 2] = uint16_t(v >> 16);
      g_cpr[off / 2 + 1] = uint16_t(v);
    } else {
      g_cpr[off / 2] = uint16_t(v);
    }
    if (off >= 0x20 && off < 0x3C && off != 0x34 && off != 0x36) {  // base / end / read moved (not the breakpoint: it moves every frame)
      ++g_fifo_gen;
      g_stuck_wp.store(~0u);
    }
    g_ctrl_a.store(g_cpr[0x02 / 2]);
    g_base_a.store(cp32(0x20));
    g_end_a.store(wrap_end(cp32(0x24)));
    if (off == 0x34 || off == 0x36) g_wp_a.store(cp32(0x34));
    if (off == 0x38 || off == 0x3A) g_rp_a.store(cp32(0x38));
    // The stop ends when the breakpoint is disabled; a write to its address or to a FIFO pointer
    // (a re-init or __GXCleanGPFifo moving the read pointer) re-evaluates it on the next pass.
    // GXEnableBreakPt writes the address with GP reads off, then control with bits 1 and 5, then
    // read enable.
    const bool bp_regs = off == 0x3C || off == 0x3E || (off >= 0x20 && off < 0x3C);
    if ((off == 0x02 && !(g_cpr[0x02 / 2] & kCpBpEnable)) || bp_regs) g_bp_hit.store(false);
    if (off == 0x02 || bp_regs) bp_lines();
  }
  if (off == 0x02 && (v & 0x04)) log_once(0x6F500000ull, LogLevel::Info, "GX: CP FIFO overflow interrupt enabled (0x%X): not raised (the game thread waits for space natively)", v);
  if (off == 0x02 || (off >= 0x20 && off < 0x40)) gp_run();
}

// ---- PI FIFO + gather pipe ---------------------------------------------------------------------
uint32_t g_pi_base = 0, g_pi_end = 0, g_pi_wp = 0;  // wp: address | bit 29 wrapped

// Linked mode: wait while the next burst would overwrite FIFO data the CP has not read yet. Leaves in g_room what fits
// after it: the read pointer only moves on, so until then nothing needs to be looked at.
uint64_t g_bp_full_irqs = 0;

void wait_for_space(CPU& c) {
  g_room = 0;
  for (;;) {
    if (!(g_ctrl_a.load() & 1)) return;  // GP not reading: nothing to protect
    uint32_t base = g_base_a.load(), end = g_end_a.load(), rp = g_rp_a.load(), wp = g_wp_a.load();
    if (!(end > base && rp >= base && rp < end && wp >= base && wp <= end)) return;
    if (wp == end) wp = base;
    uint32_t size = end - base, used = wp >= rp ? wp - rp : size - (rp - wp);
    if (used + 32 + 4096 < size) {  // keep a margin: the CP may be mid-command at rp
      g_room = size - (used + 32 + 4096) - 1;
      return;
    }
    if (g_bp_hit.load(std::memory_order_relaxed)) {
      // The GP stands at the breakpoint and only the game's own CP interrupt handler releases it.
      // On the console that interrupt is asynchronous; here it waits for a safe point, so take one
      // now (as mtmsr does when interrupts come back on). With interrupts off nothing can release
      // the GP: write on rather than hang (a game cannot do this on the console either).
      if (c.msr & 0x8000) {
        if (++g_bp_full_irqs <= 3)
          log_write(LogLevel::Info, "GX: FIFO full while the GP waits at the breakpoint: delivering the CP interrupt from the gather pipe (used 0x%X of 0x%X, function 0x%08X)",
                    used, size, c.pc);
        safe_point(c);
        continue;
      }
      log_once(0x6F700000ull, LogLevel::Warn, "GX: FIFO full while the GP waits at the breakpoint with interrupts off: writing on (used 0x%X of 0x%X, function 0x%08X)",
               used, size, c.pc);
      return;
    }
    if (!g_fifo_stalls++) log_write(LogLevel::Info, "GX: FIFO full, the game thread waits for the CP thread (counted)");
    const uint64_t stall0 = ticks();
    g_cpu_waiting.store(1, std::memory_order_seq_cst);
    kick_cp();
    os::run_device_ticks(c);  // the VI retrace keeps the wall clock while the game thread waits here
    WaitForSingleObject(g_cpu_event, 1);
    g_cpu_waiting.store(0, std::memory_order_seq_cst);
    g_cpu_stall_ticks.fetch_add(ticks() - stall0, std::memory_order_relaxed);
  }
}

void burst(CPU& c) {
  uint8_t line[32];
  std::memcpy(line, hw::g_gather, 32);
  hw::g_gather_n -= 32;
  std::memcpy(hw::g_gather, hw::g_gather + 32, 8);  // what a write across the end left over
  bool linked = (g_cpr[0x02 / 2] & 0x10) != 0;
  if (g_async && linked) {
    if (g_room >= 32) g_room -= 32;
    else wait_for_space(c);
  }
  uint32_t a = g_pi_wp & 0x1FFFFFE0;
  std::memcpy(mem(a), line, 32);
  a += 32;
  uint32_t wrapped = g_pi_wp & 0x20000000;
  if (a >= wrap_end(g_pi_end) && g_pi_end > g_pi_base) {
    a = g_pi_base & 0x1FFFFFE0;
    wrapped = 0x20000000;
  }
  g_pi_wp = a | wrapped;
  if (linked) {  // GP linked to the CPU FIFO: its write pointer follows
    g_fifo_written.store(g_fifo_written.load(std::memory_order_relaxed) + 32, std::memory_order_relaxed);  // one writer
    if (g_async) {
      g_wp_a.store(a, std::memory_order_seq_cst);  // after the burst's bytes, before the look at g_cp_sleeping
    } else {
      set_cp32(0x34, a);
    }
    gp_run();
  }
}

void gather_write(CPU& c, uint32_t, uint32_t size, uint32_t v) {
  // Writes arrive through hw::g_gather_burst; only an odd address in the block comes here.
  for (uint32_t i = 0; i < size; ++i) {
    hw::g_gather[hw::g_gather_n++] = uint8_t(v >> (8 * (size - 1 - i)));
    if (hw::g_gather_n == 32) burst(c);
  }
}

uint32_t gather_read(CPU& c, uint32_t, uint32_t) {
  log_once(0x6F600000ull, LogLevel::Warn, "GX: read from the write-gather pipe (function 0x%08X)", c.pc);
  return 0;
}

uint32_t pi_fifo_read(CPU&, uint32_t off, uint32_t) {
  switch (off & ~3u) {
    case 0x0: return g_pi_base;
    case 0x4: return g_pi_end;
    default: return g_pi_wp;
  }
}

void pi_fifo_write(CPU&, uint32_t off, uint32_t, uint32_t v) {
  g_room = 0;
  switch (off & ~3u) {
    case 0x0: g_pi_base = v & 0x3FFFFFFF; break;
    case 0x4: g_pi_end = v & 0x3FFFFFFF; break;
    default: g_pi_wp = v & 0x3FFFFFE0; hw::g_gather_n = 0; break;
  }
}

}  // namespace

std::string cp_debug_state() {
  char b[400];
  uint32_t base, end, rp, wp, ctrl, dist, bpa;
  {
    std::lock_guard lk(g_cp_mu);
    base = cp32(0x20), end = wrap_end(cp32(0x24)), rp = cp32(0x38), ctrl = g_cpr[0x02 / 2], dist = cp32(0x30), bpa = cp32(0x3C);
    wp = g_async ? g_wp_a.load() : cp32(0x34);
  }
  uint16_t pc, tok;
  {
    std::lock_guard lk(g_pe_mu);
    pc = g_pe[0x0A / 2];
    tok = g_pe[0x0E / 2];
  }
  uint64_t last = g_cp_progress_ms.load();
  std::snprintf(b, sizeof b,
                "CP: %s, ctrl 0x%X, FIFO 0x%08X-0x%08X read 0x%08X write 0x%08X distance 0x%X, busy %d sleeping %d, "
                "last progress %lld ms ago, FIFO-full waits %llu, breakpoint 0x%08X hits %llu (stopped %d); PE ctrl 0x%X token 0x%04X (draw dones %llu, tokens %llu, %llu with irq); PI write 0x%08X",
                g_async ? "thread" : "synchronous", ctrl, base, end, rp, wp, dist, int(g_cp_busy.load()),
                int(g_cp_sleeping.load()), last ? (long long)(now_ms() - last) : -1LL,
                (unsigned long long)g_fifo_stalls, bpa, (unsigned long long)g_bp_hits, int(g_bp_hit.load()), pc, tok,
                (unsigned long long)g_draw_dones, (unsigned long long)g_tokens.load(), (unsigned long long)g_token_irqs, g_pi_wp);
  return b;
}

void gx_init() {
  core_reset();
  Hooks& h = hooks();
  h.mem = [](uint32_t phys) { return host(0x80000000u | phys); };
  h.draw_done = &on_draw_done;
  h.token = &on_token;
  h.efb_copy = &on_efb_copy;
  h.fifo_written = [] { return g_fifo_written.load(std::memory_order_relaxed); };
  g_time_waits = std::getenv("SHSM_WAIT_PROBE") != nullptr;
  if (const char* e = std::getenv("SHSM_FRAME_LOG"); e && *e != '0') {
    std::string path = std::string(run_dir()) + "/frames.csv";
    g_frame_log = std::fopen(path.c_str(), "w");
    if (g_frame_log) {
      std::fprintf(g_frame_log, "xfb,t_ms,cp_idle_ms,fifo_stall_ms,game_idle_ms,draws,efb_copies,fifo_bytes\n");
      g_time_waits = true;  // the CP idle / FIFO stall columns need the wait probe's clock reads
      log_write(LogLevel::Info, "GX: per-frame log %s (SHSM_FRAME_LOG)", path.c_str());
    }
  }
  if (g_time_waits) h.cp_times = [](double* idle_ms, double* stall_ms) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    *idle_ms = double(g_cp_idle_ticks.load(std::memory_order_relaxed)) * 1000.0 / double(f.QuadPart);
    *stall_ms = double(g_cpu_stall_ticks.load(std::memory_order_relaxed)) * 1000.0 / double(f.QuadPart);
  };
  capture_init();
  std::memset(g_cpr, 0, sizeof g_cpr);
  std::memset(g_pe, 0, sizeof g_pe);
  if (const char* e = std::getenv("SHSM_CP_THREAD")) g_async = *e != '0';
  if (g_async) {
    g_cp_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_cpu_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread(cp_thread).detach();
    log_write(LogLevel::Info, "GX: command processor on its own thread (SHSM_CP_THREAD=0: synchronous)");
  }
  hw::register_block({"CP", 0xCC000000, 0x80, &cp_read, &cp_write});
  hw::register_block({"PE", 0xCC001000, 0x100, &pe_read, &pe_write});
  hw::register_block({"PI FIFO", 0xCC00300C, 0x0C, &pi_fifo_read, &pi_fifo_write});
  hw::register_block({"GX gather pipe", 0xCC008000, 0x08, &gather_read, &gather_write});
  hw::g_gather_burst = &burst;
}

}  // namespace shsm::gx

namespace shsm {
void* cp_thread_os_handle() { return gx::g_cp_os_handle; }
}  // namespace shsm
