// IPC mailbox (0xCD000000-0xCD00000F, PPC side) and the Hollywood PPC interrupt flag / mask
// (0xCD000030 / 0xCD000034). Requests execute on the guest host thread when the PPC sets X1;
// acknowledge and reply raise Hollywood IRQ 30, which reaches the PPC as PI cause 0x4000.
//
// PPCCTRL bits (from the game's IPCInterruptHandler): X1 0x01 execute, Y2 0x02 acknowledge,
// Y1 0x04 reply ready, X2 0x08 (set by the PPC after consuming a reply), IY1 0x10, IY2 0x20.
#include <windows.h>
#include <intrin.h>

#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>

#include "core/log.h"
#include "hw/mmio.h"
#include "hw/timebase.h"
#include "ios/ios.h"
#include "os/interrupts.h"
#include "os/threads.h"
#include "os/title_symbols.h"

namespace shsm::ios {
namespace {
constexpr uint32_t kX1 = 0x01, kY2 = 0x02, kY1 = 0x04, kX2 = 0x08, kIY1 = 0x10, kIY2 = 0x20;
constexpr uint32_t kIrqIpc = 1u << 30;

uint32_t g_ppcmsg = 0, g_armmsg = 0, g_ctrl = 0;
uint32_t g_irq_flag = 0, g_irq_mask = 0;
std::deque<uint32_t> g_replies;  // physical request addresses waiting for Y1
// Replies become visible after a latency, as from IOS on the Starlet: an immediate reply let a
// callback run inside the function that issued the request, before that function stored the
// state the callback depends on (the Bink player's DVD seek: state 4 overwritten by 3, so the
// movie never started). SHSM_IOS_LATENCY_US overrides the default.
//
// A reply to a request sent from a guest thread (not from an interrupt handler) also waits until
// that thread has blocked (waiting, suspended or gone). The game's FMOD file callback
// starts a disc read whose completion resumes the calling thread and only
// then suspends itself: on the console the disc takes milliseconds, so the suspend always comes
// first. Here the reply was due 200 us of wall time later, and a Windows preemption of the guest
// thread inside that window let the reply's callback resume the thread before it suspended: the
// resume was lost, the FMOD file thread slept for good, the music stream stopped refilling and its
// buffer looped (docs/RUNTIME.md "IPC replies wait for the sending thread to block"). The time that
// lost the race was interrupt work (audio) run while that thread was current, 170-250 us, not the
// thread's own code. A sender that goes on running (an asynchronous read from the main thread, a
// poll) gets its reply once its own code has run the latency in CPU time since the request: host
// preemption, other guest threads and interrupt handlers do not count.
struct Delayed {
  uint32_t phys, cmd;
  int32_t result;
  uint64_t due;
  uint32_t waiter = 0;    // OSThread that sent the request from thread context (0: none)
  uint64_t cycles0 = 0;   // guest host thread's CPU cycles at the last look
  uint64_t own = 0;       // cycles the sender's own code ran since (looked at every 20 us)
  uint64_t own_irq = 0;   // cycles in interrupt handlers while the sender was current (not counted)
  bool raced = false;     // counted: the wall-time latency alone would have delivered it already
};
struct Origin {
  uint32_t waiter;
  uint64_t cycles0;
};
std::unordered_map<uint32_t, Origin> g_origin;  // request (physical) -> who sent it
std::deque<Delayed> g_delayed;
uint64_t g_latency_tb = 0;
bool g_wait_block = true;  // SHSM_IOS_WAIT_BLOCK=0: the old wall-time latency only
uint64_t g_held = 0, g_capped = 0;

uint64_t thread_cycles() {
  ULONG64 c = 0;
  QueryThreadCycleTime(GetCurrentThread(), &c);
  return c;
}
// Cycles per microsecond of the counter QueryThreadCycleTime uses (the TSC), measured against QPC
// since start-up; 3 GHz until 50 ms have passed.
double cycles_per_us() {
  static LARGE_INTEGER q0{}, f{};
  static uint64_t t0 = 0;
  static double rate = 0;
  if (rate) return rate;
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  if (!t0) {
    QueryPerformanceFrequency(&f);
    q0 = q;
    t0 = __rdtsc();
    return 3000.0;
  }
  double us = double(q.QuadPart - q0.QuadPart) * 1e6 / double(f.QuadPart);
  if (us < 50000) return 3000.0;
  rate = double(__rdtsc() - t0) / us;
  return rate;
}
bool blocked(CPU& c, uint32_t th) {
  const uint16_t state = rd16(c, th + os::kThState);
  const int32_t suspend = int32_t(rd32(c, th + os::kThSuspend));
  return (state != 1 && state != 2) || suspend > 0;  // 1 ready, 2 running; 4 waiting, 8 moribund
}
std::map<int32_t, std::unique_ptr<Handle>> g_fds;
std::vector<Device> g_devices;
std::string g_disc_root, g_user_root;

// The IPC interrupt is level-like: while Y1 or Y2 is set with its enable, clearing the flag does
// not drop it (else a reply released by X2 inside the PPC's handler is lost when the same handler
// then acknowledges Y2 and clears the flag; seen in boot bt5).
void update_irq() {
  if (((g_ctrl & kY1) && (g_ctrl & kIY1)) || ((g_ctrl & kY2) && (g_ctrl & kIY2))) g_irq_flag |= kIrqIpc;
  if (g_irq_flag & g_irq_mask) os::raise_irq(os::kPiAcr);
  else os::clear_irq(os::kPiAcr);
}
void signal(uint32_t bit, uint32_t enable) {
  g_ctrl |= bit;
  if (g_ctrl & enable) {
    g_irq_flag |= kIrqIpc;
    update_irq();
  }
}
bool trace() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_IPC_TRACE");
    return e && *e == '1';
  }();
  return on;
}

void deliver_reply() {
  if (trace())
    log_write(LogLevel::Info, "IPC deliver: ctrl 0x%02X, %zu queued%s", g_ctrl, g_replies.size(),
              (g_ctrl & kY1) ? " (Y1 still set: waits)" : "");
  if ((g_ctrl & kY1) || g_replies.empty()) return;
  g_armmsg = g_replies.front();
  g_replies.pop_front();
  signal(kY1, kIY1);
}

uint32_t virt(uint32_t phys) { return phys ? (phys | 0x80000000u) : 0; }

std::string guest_str(CPU& c, uint32_t a) {
  std::string s;
  for (uint32_t i = 0; a && i < 256; ++i) {
    char ch = char(rd8(c, a + i));
    if (!ch) break;
    s += ch;
  }
  return s;
}

int32_t do_open(CPU& c, uint32_t req) {
  std::string path = guest_str(c, virt(rd32(c, req + 0x0C)));
  uint32_t mode = rd32(c, req + 0x10);
  for (auto& d : g_devices) {
    bool match = d.exact ? path == d.prefix : path.rfind(d.prefix, 0) == 0;
    if (!match) continue;
    int32_t err = kOk;
    auto h = d.open(c, path, mode, &err);
    if (!h) {
      log_write(LogLevel::Info, "IOS open \"%s\" mode %u -> %d", path.c_str(), mode, err);
      return err;
    }
    h->path = path;
    int32_t fd = 0;
    while (g_fds.count(fd)) ++fd;
    g_fds[fd] = std::move(h);
    log_write(LogLevel::Info, "IOS open \"%s\" mode %u -> fd %d", path.c_str(), mode, fd);
    return fd;
  }
  log_once(std::hash<std::string>()(path), LogLevel::Warn, "IOS open \"%s\" mode %u: no such device (-6)",
           path.c_str(), mode);
  return kENoEnt;
}

int32_t execute(CPU& c, uint32_t req) {
  uint32_t cmd = rd32(c, req + 0x00);
  if (cmd == 1) return do_open(c, req);
  int32_t fd = int32_t(rd32(c, req + 0x08));
  auto it = g_fds.find(fd);
  if (it == g_fds.end()) {
    log_write(LogLevel::Warn, "IOS command %u on unknown fd %d", cmd, fd);
    return kEInval;
  }
  Handle& h = *it->second;
  switch (cmd) {
    case 2: {
      int32_t r = h.close(c);
      g_fds.erase(it);
      return r;
    }
    case 3: return h.read(c, virt(rd32(c, req + 0x0C)), rd32(c, req + 0x10));
    case 4: return h.write(c, virt(rd32(c, req + 0x0C)), rd32(c, req + 0x10));
    case 5: return h.seek(c, int32_t(rd32(c, req + 0x0C)), int32_t(rd32(c, req + 0x10)));
    case 6:
      return h.ioctl(c, rd32(c, req + 0x0C), virt(rd32(c, req + 0x10)), rd32(c, req + 0x14), virt(rd32(c, req + 0x18)),
                     rd32(c, req + 0x1C));
    case 7: {
      uint32_t nin = rd32(c, req + 0x10), nio = rd32(c, req + 0x14), vec = virt(rd32(c, req + 0x18));
      std::vector<Vec> in, io;
      for (uint32_t i = 0; i < nin + nio; ++i) {
        Vec v{virt(rd32(c, vec + 8 * i)), rd32(c, vec + 8 * i + 4)};
        (i < nin ? in : io).push_back(v);
      }
      return h.ioctlv(c, rd32(c, req + 0x0C), in, io);
    }
    default:
      log_write(LogLevel::Warn, "IOS: unknown command %u (fd %d, %s)", cmd, fd, h.path.c_str());
      return kEInval;
  }
}

uint32_t g_current = 0;

void post_reply(CPU& c, const Delayed& d) {
  if (trace()) log_write(LogLevel::Info, "IPC reply posted: request 0x%08X result %d", d.phys, d.result);
  uint32_t req = virt(d.phys);
  wr32(c, req + 0x04, uint32_t(d.result));
  wr32(c, req + 0x08, d.cmd);  // the reply carries the original command at +8
  wr32(c, req + 0x00, 8);      // IOS_REPLY
  g_replies.push_back(d.phys);
  deliver_reply();
}

void reply_tick(CPU& c);
void finish(CPU& c, uint32_t phys, uint32_t cmd, int32_t result) {
  if (trace()) log_write(LogLevel::Info, "IPC reply queued: request 0x%08X cmd %u result %d", phys, cmd, result);
  Delayed d{phys, cmd, result, hw::tb_now() + g_latency_tb};
  if (auto it = g_origin.find(phys); it != g_origin.end()) {
    d.waiter = it->second.waiter;
    d.cycles0 = it->second.cycles0;
    g_origin.erase(it);
  }
  if (!g_latency_tb && !d.waiter) return post_reply(c, d);
  g_delayed.push_back(d);
  os::tick_at(&reply_tick, d.due);
}

uint64_t g_reply_ticks = 0;
void reply_tick(CPU& c) {
  ++g_reply_ticks;
  uint64_t now = hw::tb_now();
  while (!g_delayed.empty() && g_delayed.front().due <= now) {
    Delayed& f = g_delayed.front();
    if (f.waiter && !blocked(c, f.waiter)) {
      f.raced = true;
      const uint64_t cyc = thread_cycles();
      if (rd32(c, os::kCurrentThread) == f.waiter) {  // the sender's own code; interrupt handlers do not count
        const os::GuestThread* gt = os::current();
        (gt && gt->irq_depth > 0 ? f.own_irq : f.own) += cyc - f.cycles0;
      }
      f.cycles0 = cyc;
      const double us = double(f.own) / cycles_per_us();
      if (us * double(hw::kTimebaseHz) < 1e6 * double(g_latency_tb)) {  // look again shortly (it blocks, or runs on)
        os::tick_at(&reply_tick, now + hw::kTimebaseHz / 50000);  // 20 us
        return;
      }
      ++g_capped;
      static int chain_logs = 0;
      if (chain_logs < 3 && rd32(c, os::kCurrentThread) == f.waiter) {  // where it runs on: its call chain now
        ++chain_logs;
        char ch[200];
        int n = 0;
        uint32_t sp = c.r[1];
        for (int i = 0; i < 10 && sp >= 0x80000000u && sp < 0x81800000u && n < 180; ++i) {
          const uint32_t back = rd32(c, sp);
          if (back <= sp || back >= 0x81800000u) break;
          n += std::snprintf(ch + n, sizeof ch - n, " %08X", rd32(c, back + 4));
          sp = back;
        }
        ch[n] = 0;
        log_write(LogLevel::Info, "IPC: reply to request 0x%08X released after %.0f us of its sender's CPU: OSThread "
                  "0x%08X runs on (lr 0x%08X, chain%s)", f.phys, us, f.waiter, uint32_t(c.lr), ch);
      }
    } else if (f.raced) {
      ++g_held;
    }
    {  // SHSM_IPC_HOLD_LOG=1 (dev): how long each sender ran on before its reply went out
      static const bool hold_log = [] {
        const char* e = std::getenv("SHSM_IPC_HOLD_LOG");
        return e && *e == '1';
      }();
      static int n = 0;
      if (hold_log && f.waiter && n < 20000) {
        ++n;
        log_write(LogLevel::Info, "IPC hold: request 0x%08X cmd %u sender 0x%08X %s, own %.0f us (and %.0f in interrupts), %.0f us after due",
                  f.phys, f.cmd, f.waiter, blocked(c, f.waiter) ? "blocked" : "runs on", double(f.own) / cycles_per_us(),
                  double(f.own_irq) / cycles_per_us(),
                  double(now - f.due) * 1e6 / double(hw::kTimebaseHz));
      }
    }
    Delayed d = f;
    g_delayed.pop_front();
    post_reply(c, d);
  }
  if (!g_delayed.empty()) os::tick_at(&reply_tick, g_delayed.front().due);
}

// The PPC set X1: take the request, acknowledge, execute, queue the reply.
void submit(CPU& c) {
  uint32_t phys = g_ppcmsg, req = virt(phys);
  g_ctrl &= ~kX1;
  signal(kY2, kIY2);
  uint32_t cmd = rd32(c, req);
  if (g_wait_block) {  // sent from thread context: its reply also waits for that thread to block
    const os::GuestThread* gt = os::current();
    const uint32_t th = rd32(c, os::kCurrentThread);
    if (gt && gt->irq_depth == 0 && th) g_origin[phys] = {th, thread_cycles()};
    else g_origin.erase(phys);
    if (trace()) log_write(LogLevel::Info, "IPC submit: request 0x%08X cmd %u from OSThread 0x%08X%s, lr 0x%08X", phys, cmd, th,
                           gt && gt->irq_depth ? " (interrupt)" : "", uint32_t(c.lr));
  }
  g_current = phys;
  int32_t result = execute(c, req);
  g_current = 0;
  if (result == kPending) return;  // the handle replies later through complete()
  finish(c, phys, cmd, result);
}

uint32_t ipc_read(CPU&, uint32_t off, uint32_t) {
  switch (off) {
    case 0x00: return g_ppcmsg;
    case 0x04: return g_ctrl;
    case 0x08: return g_armmsg;
    case 0x30: return g_irq_flag;
    case 0x34: return g_irq_mask;
    default: return 0;
  }
}

void ipc_write(CPU& c, uint32_t off, uint32_t size, uint32_t v) {
  switch (off) {
    case 0x00: g_ppcmsg = v; return;
    case 0x04: {
      if (trace()) log_write(LogLevel::Info, "IPC ctrl write 0x%02X (ctrl 0x%02X, flag 0x%X)", v, g_ctrl, g_irq_flag);
      g_ctrl = (g_ctrl & ~(kIY1 | kIY2)) | (v & (kIY1 | kIY2));
      if (v & kY2) g_ctrl &= ~kY2;  // write 1 to clear
      if (v & kY1) g_ctrl &= ~kY1;
      if (v & kX2) deliver_reply();  // the PPC consumed a reply: next one, if any
      update_irq();
      if (v & kX1) {
        g_ctrl |= kX1;
        submit(c);
      }
      return;
    }
    case 0x08: g_armmsg = v; return;
    case 0x30: g_irq_flag &= ~v; update_irq(); return;  // write 1 to clear
    case 0x34: g_irq_mask = v; update_irq(); return;
    default:
      log_once(0xCD000000ull | off, LogLevel::Warn, "Hollywood register 0xCD%06X write%u = 0x%X not handled",
               off, size * 8, v);
  }
}
}  // namespace

int32_t Handle::read(CPU&, uint32_t, uint32_t len) {
  log_once(std::hash<std::string>()(path) ^ 3, LogLevel::Warn, "IOS read(%u) on %s: not implemented", len, path.c_str());
  return kEInval;
}
int32_t Handle::write(CPU&, uint32_t, uint32_t len) {
  log_once(std::hash<std::string>()(path) ^ 4, LogLevel::Warn, "IOS write(%u) on %s: not implemented", len, path.c_str());
  return kEInval;
}
int32_t Handle::seek(CPU&, int32_t off, int32_t whence) {
  log_once(std::hash<std::string>()(path) ^ 5, LogLevel::Warn, "IOS seek(%d, %d) on %s: not implemented", off, whence,
           path.c_str());
  return kEInval;
}
int32_t Handle::ioctl(CPU&, uint32_t cmd, uint32_t, uint32_t in_len, uint32_t, uint32_t out_len) {
  log_once(std::hash<std::string>()(path) ^ (uint64_t(cmd) << 8) ^ 6, LogLevel::Warn,
           "IOS ioctl 0x%X on %s (in %u bytes, out %u bytes): not implemented", cmd, path.c_str(), in_len, out_len);
  return kEInval;
}
int32_t Handle::ioctlv(CPU&, uint32_t cmd, const std::vector<Vec>& in, const std::vector<Vec>& io) {
  log_once(std::hash<std::string>()(path) ^ (uint64_t(cmd) << 8) ^ 7, LogLevel::Warn,
           "IOS ioctlv 0x%X on %s (%zu in, %zu out): not implemented", cmd, path.c_str(), in.size(), io.size());
  return kEInval;
}

void register_device(const Device& d) { g_devices.push_back(d); }
uint32_t current_request() { return g_current; }
void complete(CPU& c, uint32_t phys, int32_t result) { finish(c, phys, rd32(c, virt(phys)), result); }
const std::string& disc_root() { return g_disc_root; }
const std::string& user_root() { return g_user_root; }

void register_builtin_devices();  // ios/devices.cpp

void ios_init(const std::string& disc, const std::string& user) {
  g_disc_root = disc;
  g_user_root = user;
  hw::register_block({"Hollywood IPC", 0xCD000000, 0x40, &ipc_read, &ipc_write});
  uint64_t us = 200;
  if (const char* e = std::getenv("SHSM_IOS_LATENCY_US")) us = std::strtoull(e, nullptr, 10);
  g_latency_tb = us * hw::kTimebaseHz / 1000000;
  if (const char* e = std::getenv("SHSM_IOS_WAIT_BLOCK"); e && *e == '0') g_wait_block = false;
  log_write(LogLevel::Info, "IPC: replies after %llu us%s", (unsigned long long)us,
            g_wait_block ? " and once a thread that sent its request has blocked" : " (SHSM_IOS_WAIT_BLOCK=0)");
  cycles_per_us();  // starts the TSC rate measurement
  os::register_tick(0, &reply_tick);  // on demand: when the next delayed reply is due
  register_builtin_devices();
}

std::string ios_debug_state() {
  char b[320];
  long long due = g_delayed.empty() ? -1 : (long long)((int64_t(g_delayed.front().due) - int64_t(hw::tb_now())) * 1000000 / int64_t(hw::kTimebaseHz));
  std::snprintf(b, sizeof b,
                "IPC: %zu delayed (first due in %lld us), %zu replies queued, ctrl 0x%02X, %llu reply ticks; replies held "
                "for the sender to block %llu (released after the sender ran on %llu)",
                g_delayed.size(), due, g_replies.size(), g_ctrl, (unsigned long long)g_reply_ticks,
                (unsigned long long)g_held, (unsigned long long)g_capped);
  return b;
}

}  // namespace shsm::ios
