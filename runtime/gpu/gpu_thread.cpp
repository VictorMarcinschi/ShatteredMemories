// GPU thread (see gpu_thread.h, docs/PERFORMANCE.md "GPU thread").
//
// The command processor's thread (gx/command_processor.cpp) parses the FIFO as before, but the
// renderer's hooks no longer run there: each register store and each event the renderer needs is
// appended to a ring of packets, and this thread applies them in the same order to its own copy of
// the GX state and TMEM (gx::render_state(), which the renderer reads) and calls the renderer.
//
// Ordering rules (recomp-d3d12-backend "barriers at the guest's sync points"; they apply to any
// GPU back end):
//   * Everything the command stream itself carries is copied into the packets when it is parsed:
//     XF / BP / CP values, TMEM loads (TLUTs), and the vertex bytes of each draw (FIFO or display
//     list). The FIFO and display list memory can be reused by the game once the CP has read it.
//   * What draws read from guest memory through registers (indexed vertex arrays, textures) is read
//     by this thread when it records the draw. The real GP reads those asynchronously too; the
//     game learns that the GP is done with them only through a draw done, a token, the FIFO
//     breakpoint or the CP idle status, and each of those is reported only after this thread has
//     done the work before it: draw done and tokens are packets, answered by the renderer here as
//     before (PE interrupt after the copies are in guest memory); the breakpoint and the idle bits
//     wait in the command processor until the queue is empty (gx::Hooks backend_busy / wait).
//   * EFB copies, the XFB copy and their write-back to guest memory happen on this thread in
//     stream order, so the frame's XFB is in memory before its breakpoint interrupt (games flip
//     on it).
// Off (the default), nothing here runs and the renderer works on the CP thread as before.
#include "gpu/gpu_thread.h"

#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "core/log.h"
#include "gx/gx.h"

namespace shsm::gpu {
namespace {

enum Type : uint32_t { kWrap, kXf, kBp, kKonst, kCp, kTmem, kDraw, kEfbCopy, kDrawDone, kToken, kState, kCall };
struct Hdr {
  uint32_t type, size;  // size: the whole packet with this header, a multiple of 8
};
constexpr uint64_t kRing = 64ull << 20;

bool g_on = false;
void (*g_on_start)() = nullptr;  // called on the thread when it starts
uint8_t* g_ring = nullptr;
uint64_t g_w = 0;                          // producer (CP thread): next write position
uint32_t g_open = 0;                       // producer: size of the packet being written
uint64_t g_pub = 0;                        // producer: the position last published in g_wpos
// Published positions (monotonic; rpos after the packets' work is done). Each on its own cache
// line, and the wake flags on a third: the producer writes g_wpos and the consumer g_rpos, and
// sharing a line made every packet move it between the two cores.
alignas(64) std::atomic<uint64_t> g_wpos{0};
alignas(64) std::atomic<uint64_t> g_rpos{0};
alignas(64) std::atomic<uint32_t> g_sleeping{0};
alignas(64) std::atomic<uint32_t> g_want_space{0}, g_want_idle{0};
// Register stores (XF / BP / CP / konst, TMEM loads) are published lazily: they only change the
// state the next draw or copy reads, so they go out with the next packet that has work (draw, EFB
// copy, draw done, token) or once kLazy bytes are pending. The consumer publishes rpos once it has
// caught up with what it saw, or every kReadBatch bytes. Before, every packet did a seq_cst store
// on each side (opening cinematic: ~1 MB and tens of thousands of packets per frame).
constexpr uint64_t kLazy = 256u << 10, kReadBatch = 1u << 20;
gx::GxState g_state;                       // the state the renderer reads (this thread)
uint8_t g_tmem[gx::kTmemSize];
gx::Hooks g_down;                          // the renderer's hooks, called on this thread
HANDLE g_work_ev = nullptr, g_space_ev = nullptr, g_idle_ev = nullptr;

// Numbers for the 5-second line (producer counters on the CP thread, the rest on their own).
LARGE_INTEGER g_qpf;
std::atomic<uint64_t> g_space_waits{0}, g_space_ticks{0}, g_idle_waits{0}, g_idle_ticks{0}, g_gpu_idle_ticks{0};
std::atomic<uint64_t> g_max_fill{0}, g_packets{0}, g_publishes{0};
uint64_t g_last_w = 0;
uint64_t ticks() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return uint64_t(t.QuadPart);
}

// ---- producer (CP thread) ------------------------------------------------------------------
void publish_now() {
  g_pub = g_w;
  g_wpos.store(g_w, std::memory_order_seq_cst);
  const uint64_t fill = g_w - g_rpos.load(std::memory_order_relaxed);
  if (fill > g_max_fill.load(std::memory_order_relaxed)) g_max_fill.store(fill, std::memory_order_relaxed);
  if (g_sleeping.load(std::memory_order_seq_cst)) SetEvent(g_work_ev);
}

void wait_space(uint64_t n) {
  auto fits = [n] { return g_w + n - g_rpos.load(std::memory_order_acquire) <= kRing; };
  if (fits()) return;
  if (g_pub != g_w) publish_now();  // the consumer can only free what it was given
  const uint64_t t0 = ticks();
  for (int i = 0; i < 2000 && !fits(); ++i) YieldProcessor();
  while (!fits()) {
    g_want_space.store(1, std::memory_order_seq_cst);
    if (fits()) break;
    WaitForSingleObject(g_space_ev, 1);
  }
  g_want_space.store(0, std::memory_order_relaxed);
  g_space_waits.fetch_add(1, std::memory_order_relaxed);
  g_space_ticks.fetch_add(ticks() - t0, std::memory_order_relaxed);
}

// Room for a packet with `payload` bytes after its header; publish() hands it over.
uint8_t* begin(Type t, uint32_t payload) {
  const uint32_t size = (uint32_t(sizeof(Hdr)) + payload + 7) & ~7u;
  if (size > kRing / 4) fatal("GPU thread: a %u-byte packet does not fit the queue", size);
  const uint64_t off = g_w % kRing;
  const uint64_t pad = off + size > kRing ? kRing - off : 0;  // packets never straddle the end
  wait_space(pad + size);
  if (pad) {
    Hdr* h = reinterpret_cast<Hdr*>(g_ring + off);
    h->type = kWrap;
    h->size = uint32_t(pad);
    g_w += pad;
  }
  Hdr* h = reinterpret_cast<Hdr*>(g_ring + g_w % kRing);
  h->type = t;
  h->size = size;
  g_open = size;
  return reinterpret_cast<uint8_t*>(h + 1);
}

// work: the packet makes the renderer do something (publish now); otherwise it is a state change.
void publish(bool work) {
  g_w += g_open;
  if (work || g_w - g_pub >= kLazy) publish_now();
}

void put2(Type t, uint32_t a, uint32_t b, bool work) {
  uint32_t* p = reinterpret_cast<uint32_t*>(begin(t, 8));
  p[0] = a;
  p[1] = b;
  publish(work);
}

void on_xf_stored(uint32_t addr, uint32_t n) {
  uint32_t* p = reinterpret_cast<uint32_t*>(begin(kXf, 8 + 4 * n));
  p[0] = addr;
  p[1] = n;
  const gx::GxState& g = gx::state();
  for (uint32_t i = 0; i < n; ++i) p[2 + i] = addr + i < 0x1058 ? g.xf[addr + i] : 0;
  publish(false);
}
void on_bp_stored(uint32_t r, bool konst) {
  const gx::GxState& g = gx::state();
  if (konst) put2(kKonst, r - 0xE0, g.konst[r - 0xE0], false);
  else put2(kBp, r, g.bp[r], false);
}
void on_cp_stored(uint32_t r) { put2(kCp, r, gx::state().cp[r & 0xFF], false); }
void on_tmem_changed(uint32_t off, uint32_t n) {
  if (!n) return;
  uint32_t* p = reinterpret_cast<uint32_t*>(begin(kTmem, 8 + n));
  p[0] = off;
  p[1] = n;
  std::memcpy(p + 2, gx::tmem() + off, n);
  publish(false);
}
void on_draw(const gx::Draw& d) {
  const uint32_t bytes = uint32_t(d.count) * d.vertex_size;
  uint32_t* p = reinterpret_cast<uint32_t*>(begin(kDraw, 16 + bytes));
  p[0] = d.primitive | uint32_t(d.vat) << 8;
  p[1] = d.count;
  p[2] = d.vertex_size;
  p[3] = bytes;
  std::memcpy(p + 4, d.data, bytes);
  publish(true);
}
void on_efb_copy(uint32_t v) { put2(kEfbCopy, v, 0, true); }
void on_draw_done() { put2(kDrawDone, 0, 0, true); }
void on_token(uint16_t t, bool irq) { put2(kToken, t, irq, true); }

// ---- for the command processor (any thread) ------------------------------------------------
// Published work only: register stores not yet published change nothing the guest can see (they
// go out with the next draw or copy, which the breakpoint and idle bits then wait for).
bool busy() { return g_rpos.load(std::memory_order_seq_cst) != g_wpos.load(std::memory_order_seq_cst); }

void wait_idle() {
  if (!busy()) return;
  const uint64_t t0 = ticks();
  for (int i = 0; i < 2000 && busy(); ++i) YieldProcessor();
  while (busy()) {
    g_want_idle.store(1, std::memory_order_seq_cst);
    if (!busy()) break;
    WaitForSingleObject(g_idle_ev, 1);
  }
  g_want_idle.store(0, std::memory_order_relaxed);
  g_idle_waits.fetch_add(1, std::memory_order_relaxed);
  g_idle_ticks.fetch_add(ticks() - t0, std::memory_order_relaxed);
}

// ---- consumer (GPU thread) -----------------------------------------------------------------
void run(const Hdr* h) {
  const uint32_t* p = reinterpret_cast<const uint32_t*>(h + 1);
  switch (h->type) {
    case kXf: {
      const uint32_t addr = p[0], n = p[1];
      for (uint32_t i = 0; i < n; ++i)
        if (addr + i < 0x1058) g_state.xf[addr + i] = p[2 + i];
      if (g_down.xf_changed) g_down.xf_changed();
      break;
    }
    case kBp:
      g_state.bp[p[0] & 0xFF] = p[1];
      if (g_down.bp_stored) g_down.bp_stored(p[0] & 0xFF, false);
      break;
    case kKonst:
      g_state.konst[p[0] & 7] = p[1];
      if (g_down.bp_stored) g_down.bp_stored(0xE0 + (p[0] & 7), true);
      break;
    case kCp:
      g_state.cp[p[0] & 0xFF] = p[1];
      if (g_down.cp_stored) g_down.cp_stored(p[0] & 0xFF);
      break;
    case kState:  // gpu_thread_sync_state (replay tool)
      std::memcpy(&g_state, p, sizeof g_state);
      if (g_down.xf_changed) g_down.xf_changed();
      if (g_down.bp_stored) g_down.bp_stored(0, false);
      if (g_down.cp_stored) g_down.cp_stored(0);
      break;
    case kTmem:
      std::memcpy(g_tmem + p[0], p + 2, p[1]);
      if (g_down.tmem_changed) g_down.tmem_changed(p[0], p[1]);  // the renderer's palette hashes
      break;
    case kDraw:
      if (g_down.draw)
        g_down.draw({uint8_t(p[0]), uint8_t(p[0] >> 8), uint16_t(p[1]), p[2], reinterpret_cast<const uint8_t*>(p + 4)});
      break;
    case kEfbCopy:
      if (g_down.efb_copy) g_down.efb_copy(p[0]);
      break;
    case kDrawDone:
      if (g_down.draw_done) g_down.draw_done();
      break;
    case kToken:
      if (g_down.token) g_down.token(uint16_t(p[0]), p[1] != 0);
      break;
    case kCall: {  // gpu_thread_call (replay tool)
      void (*fn)();
      std::memcpy(&fn, p, sizeof fn);
      fn();
      break;
    }
    default: break;  // kWrap
  }
}

// rpos = r: the bytes before r are free and their work done; wakes a producer waiting for space
// or a command processor waiting for the queue to drain.
void publish_read(uint64_t r, uint64_t& packets) {
  g_rpos.store(r, std::memory_order_seq_cst);
  g_packets.fetch_add(packets, std::memory_order_relaxed);
  g_publishes.fetch_add(1, std::memory_order_relaxed);
  packets = 0;
  if (g_want_space.load(std::memory_order_seq_cst)) SetEvent(g_space_ev);
  if (g_want_idle.load(std::memory_order_seq_cst) && r == g_wpos.load(std::memory_order_seq_cst)) SetEvent(g_idle_ev);
}

void gpu_thread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  if (g_on_start) g_on_start();  // the launcher: SHSM_PROFILE_THREAD=gpu
  uint64_t r = 0, end = 0, rpub = 0, packets = 0;
  bool spun = false;  // this idle stretch has had its spin; after a timed-out wait, only wait again
  for (;;) {
    if (r == end) end = g_wpos.load(std::memory_order_acquire);
    if (r == end && rpub != r) {  // caught up: report it, then look again
      publish_read(r, packets);
      rpub = r;
      continue;
    }
    if (r == end) {
      const uint64_t t0 = ticks();
      bool more = false;
      // One spin per idle stretch (~0.1 ms of pauses). It used to restart after every 2-ms timed-out
      // wait, so the frame-end idle (7-11 ms in the cinematic) was about a third spinning.
      for (int i = 0; i < 4000 && !more && !spun; ++i) {
        YieldProcessor();
        more = r != g_wpos.load(std::memory_order_acquire);
      }
      spun = !more;
      if (!more) {
        g_sleeping.store(1, std::memory_order_seq_cst);
        if (r == g_wpos.load(std::memory_order_seq_cst)) WaitForSingleObject(g_work_ev, 2);
        g_sleeping.store(0, std::memory_order_seq_cst);
      }
      g_gpu_idle_ticks.fetch_add(ticks() - t0, std::memory_order_relaxed);
      continue;
    }
    spun = false;
    const Hdr* h = reinterpret_cast<const Hdr*>(g_ring + r % kRing);
    run(h);
    r += h->size;
    ++packets;
    if (r - rpub >= kReadBatch) {
      publish_read(r, packets);
      rpub = r;
    }
  }
}

}  // namespace

bool gpu_thread_on() { return g_on; }

bool gpu_thread_init(void (*on_start)()) {
  const char* e = std::getenv("SHSM_GPU_THREAD");
  if (!e || *e != '1') return false;
  if (const char* c = std::getenv("SHSM_CP_THREAD"); c && *c == '0') {
    log_write(LogLevel::Warn, "GPU thread: SHSM_GPU_THREAD=1 needs the CP thread (SHSM_CP_THREAD=0 set): off");
    return false;
  }
  // GX captures (gx/capture.cpp) keep working: they record the command stream and the memory it
  // reads on the CP thread, as the parser sees them, and need nothing from the renderer.
  gx::Hooks& h = gx::hooks();
  QueryPerformanceFrequency(&g_qpf);
  g_on_start = on_start;
  g_ring = static_cast<uint8_t*>(VirtualAlloc(nullptr, kRing, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
  if (!g_ring) fatal("GPU thread: no memory for the %llu-MB queue", (unsigned long long)(kRing >> 20));
  g_state = gx::state();  // nothing parsed yet; copied anyway
  std::memcpy(g_tmem, gx::tmem(), sizeof g_tmem);
  g_down = h;
  h.draw = &on_draw;
  h.draw_done = &on_draw_done;
  h.token = &on_token;
  h.efb_copy = &on_efb_copy;
  h.xf_changed = nullptr;  // carried by the XF packets
  h.tmem_changed = &on_tmem_changed;  // the renderer's own runs on this thread, after the copy
  h.xf_stored = &on_xf_stored;
  h.bp_stored = &on_bp_stored;
  h.cp_stored = &on_cp_stored;
  gx::set_render_state(&g_state, g_tmem);
  g_work_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_space_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_idle_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::thread(gpu_thread).detach();
  h.backend_busy = &busy;  // last: the CP may ask from now on
  h.backend_wait = &wait_idle;
  g_on = true;
  log_write(LogLevel::Info, "GPU thread: renderer recording and submission on their own thread (SHSM_GPU_THREAD=1, %llu-MB queue)",
            (unsigned long long)(kRing >> 20));
  return true;
}

void gpu_thread_call(void (*fn)()) {
  if (!g_on) return fn();
  std::memcpy(begin(kCall, uint32_t(sizeof fn)), &fn, sizeof fn);
  publish(true);
}

void gpu_thread_sync_state() {
  if (!g_on) return;
  std::memcpy(begin(kState, uint32_t(sizeof(gx::GxState))), &gx::state(), sizeof(gx::GxState));
  publish(false);
  on_tmem_changed(0, gx::kTmemSize);
}

int gpu_thread_stats(char* buf, size_t n, uint64_t frames) {
  if (!g_on || !frames) return 0;
  const double f = double(frames), ms = 1000.0 / double(g_qpf.QuadPart);
  const uint64_t w = g_wpos.load(std::memory_order_relaxed);
  const int k = std::snprintf(
      buf, n,
      " | GPU thread per frame: %.0f KB queued in %.0f packets, %.0f read publishes (peak fill %.0f KB), idle %.2f ms; CP waited for it at breakpoint / idle %.2f x %.2f ms, for queue space %.2f x %.2f ms",
      double(w - g_last_w) / 1024.0 / f, double(g_packets.exchange(0)) / f, double(g_publishes.exchange(0)) / f,
      double(g_max_fill.exchange(0)) / 1024.0, double(g_gpu_idle_ticks.exchange(0)) * ms / f,
      double(g_idle_waits.exchange(0)) / f, double(g_idle_ticks.exchange(0)) * ms / f, double(g_space_waits.exchange(0)) / f,
      double(g_space_ticks.exchange(0)) * ms / f);
  g_last_w = w;
  return k < 0 ? 0 : (size_t(k) >= n ? int(n) - 1 : k);
}

}  // namespace shsm::gpu
