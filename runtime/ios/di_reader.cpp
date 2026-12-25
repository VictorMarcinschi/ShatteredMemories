#include "ios/di_reader.h"

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "core/log.h"
#include "ios/disc.h"
#include "ios/ios.h"
#include "os/interrupts.h"
#include "os/threads.h"
#include "os/title_symbols.h"

namespace shsm::ios {
namespace {
bool stack_addr(uint32_t a) {
  return ((a >= 0x80000000u && a < 0x81800000u) || (a >= 0x90000000u && a < 0x94000000u)) && !(a & 3);
}

struct Stats {
  uint64_t reads = 0, bytes = 0, guest_qpc = 0, io_qpc = 0, max_guest_qpc = 0;
  uint64_t cls_reads[size_t(DiCaller::kCount)] = {}, cls_bytes[size_t(DiCaller::kCount)] = {};
  uint64_t size_hist[5] = {};  // <= 2 KiB, <= 32 KiB, <= 256 KiB, <= 1 MiB, larger
};
std::mutex g_m;
Stats g_total, g_window;
LARGE_INTEGER g_qpf;

double ms(uint64_t qpc) { return double(qpc) * 1000.0 / double(g_qpf.QuadPart); }

// ---- Reader thread ----
struct Job {
  uint32_t phys = 0, dst = 0, len = 0;
  uint64_t off = 0;
  int32_t result = 1;
  bool is_read = false;
  DiCaller who = DiCaller::kOther;
  uint64_t guest_qpc = 0, io_qpc = 0, q_submit = 0;
  std::vector<uint8_t> data;
  std::atomic<bool> done{false};
};
std::deque<std::unique_ptr<Job>> g_order;  // guest thread: every queued DI request, in submit order
std::mutex g_todo_m;
std::condition_variable g_todo_cv;
std::deque<Job*> g_todo;  // reads for the reader thread, in submit order
uint64_t g_max_depth = 0, g_queued_results = 0;

void complete_tick(CPU& c);

void reader_main() {
  SetThreadDescription(GetCurrentThread(), L"shsm disc reader");
  // Mostly blocked in the file system; above normal so a finished read is handed over promptly.
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  for (;;) {
    Job* j;
    {
      std::unique_lock lk(g_todo_m);
      g_todo_cv.wait(lk, [] { return !g_todo.empty(); });
      j = g_todo.front();
      g_todo.pop_front();
    }
    uint64_t q0 = di_qpc_now();
    j->data.resize(j->len);
    disc().read(j->off, j->data.data(), j->len);  // range checked at submit
    di_media_delay(j->len);
    j->io_qpc = di_qpc_now() - q0;
    j->done.store(true, std::memory_order_release);
    os::tick_kick(&complete_tick);
  }
}

// Guest thread (safe point): answer finished requests in submit order.
void complete_tick(CPU& c) {
  while (!g_order.empty() && g_order.front()->done.load(std::memory_order_acquire)) {
    std::unique_ptr<Job> j = std::move(g_order.front());
    g_order.pop_front();
    if (j->is_read) {
      uint64_t q0 = di_qpc_now();
      di_copy_to_guest(c, j->dst, j->data.data(), j->len);
      uint64_t q1 = di_qpc_now();
      di_note_read(j->who, j->len, j->guest_qpc + (q1 - q0), j->io_qpc);
      if (di_trace())
        log_write(LogLevel::Info,
                  "DI read 0x%llX + 0x%X -> 0x%08X done: %s, %.1f us after submit (I/O %.1f), guest thread %.1f us",
                  (unsigned long long)j->off, j->len, j->dst, di_caller_name(j->who), di_us(q1 - j->q_submit),
                  di_us(j->io_qpc), di_us(j->guest_qpc + (q1 - q0)));
    }
    complete(c, j->phys, j->result);
  }
}
}  // namespace

void di_media_delay(uint32_t len) {
  static const double mbps = [] {
    const char* e = std::getenv("SHSM_DISC_SLOW");
    double v = e ? std::atof(e) : 0.0;
    if (v > 0) log_write(LogLevel::Info, "disc reads: test throttle to %.1f MB/s (SHSM_DISC_SLOW)", v);
    return v;
  }();
  if (mbps <= 0) return;
  thread_local HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  LARGE_INTEGER due;
  due.QuadPart = -int64_t(double(len) / (mbps * 1e6) * 1e7);  // 100 ns units, relative
  if (!due.QuadPart) return;
  SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
  WaitForSingleObject(timer, INFINITE);
}

bool di_thread_on() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_DISC_THREAD");
    bool v = e && *e == '1';
    log_write(LogLevel::Info, "disc reads: %s", v ? "reader thread (SHSM_DISC_THREAD=1)" : "on the guest thread (default)");
    return v;
  }();
  return on;
}

bool di_busy() { return !g_order.empty(); }

int32_t di_queue_read(CPU&, uint32_t req_phys, uint64_t off, uint32_t len, uint32_t dst, DiCaller who, uint64_t q_start) {
  static std::once_flag started;
  std::call_once(started, [] { std::thread(reader_main).detach(); });
  auto j = std::make_unique<Job>();
  j->phys = req_phys;
  j->dst = dst;
  j->len = len;
  j->off = off;
  j->is_read = true;
  j->who = who;
  j->q_submit = q_start;
  Job* raw = j.get();
  g_order.push_back(std::move(j));
  g_max_depth = std::max<uint64_t>(g_max_depth, g_order.size());
  {
    std::lock_guard lk(g_todo_m);
    g_todo.push_back(raw);
  }
  g_todo_cv.notify_one();
  raw->guest_qpc = di_qpc_now() - q_start;  // the reader does not touch guest_qpc
  return kPending;
}

int32_t di_queue_result(uint32_t req_phys, int32_t result) {
  auto j = std::make_unique<Job>();
  j->phys = req_phys;
  j->result = result;
  j->done.store(true, std::memory_order_relaxed);
  g_order.push_back(std::move(j));
  g_max_depth = std::max<uint64_t>(g_max_depth, g_order.size());
  ++g_queued_results;
  return kPending;
}

void di_copy_to_guest(CPU& c, uint32_t dst, const uint8_t* src, uint32_t n) {
  if (!n) return;
  uint32_t last = dst + n - 1;
  if (last >= dst && !is_mmio(dst) && !is_mmio(last) && (dst >> 28) == (last >> 28)) {
    std::memcpy(host(dst), src, n);
    return;
  }
  for (uint32_t i = 0; i < n; ++i) wr8(c, dst + i, src[i]);
}

uint64_t di_qpc_now() {
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  return uint64_t(q.QuadPart);
}

double di_us(uint64_t qpc) {
  static const double f = [] {
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    return double(q.QuadPart);
  }();
  return double(qpc) * 1e6 / f;
}

const char* di_caller_name(DiCaller who) {
  static const char* const k[] = {"interrupt", "thread"};
  return k[size_t(who)];
}

bool di_trace() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_DI_TRACE");
    return e && *e == '1';
  }();
  return on;
}

// The SDK's DVD queue issues each DI command from the previous command's IPC reply callback (every
// read of the baseline runs came from interrupt context), so the caller is read from the thread the
// interrupt arrived in: its saved srr0 (function) and r1 in the OSContext the exception saved.
// kCallback: from an interrupt; kOther: from thread code.
DiCaller di_classify(CPU& c, uint32_t* first_lr) {
  *first_lr = 0;
  uint32_t sp = c.r[1];
  bool irq = false;
  if (os::GuestThread* t = os::current(); t && t->irq_depth > 0) {
    uint32_t ctx = t->irq[0]->ctx;  // outermost: the interrupted guest code
    sp = rd32(c, ctx + 4);
    *first_lr = rd32(c, ctx + os::kCtxSrr0);
    irq = true;
  }
  for (int i = 0; i < 32 && stack_addr(sp); ++i) {
    uint32_t back = rd32(c, sp);
    if (!stack_addr(back) || back <= sp) break;
    uint32_t lr = rd32(c, back + 4);  // LR save word of the caller's frame (PowerPC EABI)
    if (!irq && i == 6) *first_lr = lr;  // above the DVD / IPC library frames: who called DVDRead*
    sp = back;
  }
  return irq ? DiCaller::kCallback : DiCaller::kOther;
}

void di_note_read(DiCaller who, uint32_t len, uint64_t guest_qpc, uint64_t io_qpc) {
  std::lock_guard lk(g_m);
  if (!g_qpf.QuadPart) QueryPerformanceFrequency(&g_qpf);
  int b = len <= 2048 ? 0 : len <= 32768 ? 1 : len <= 262144 ? 2 : len <= 1048576 ? 3 : 4;
  for (Stats* s : {&g_total, &g_window}) {
    ++s->reads;
    s->bytes += len;
    s->guest_qpc += guest_qpc;
    s->io_qpc += io_qpc;
    if (guest_qpc > s->max_guest_qpc) s->max_guest_qpc = guest_qpc;
    ++s->cls_reads[size_t(who)];
    s->cls_bytes[size_t(who)] += len;
    ++s->size_hist[b];
  }
}

std::string di_debug_state() {
  std::lock_guard lk(g_m);
  if (!g_qpf.QuadPart) QueryPerformanceFrequency(&g_qpf);
  auto line = [](const char* what, const Stats& s) {
    char b[400];
    std::snprintf(b, sizeof b,
                  "%s %llu reads %.2f MB, guest thread %.2f ms (max %.2f), host I/O %.2f ms; "
                  "sync-file %llu/%.2f MB, async-file %llu/%.2f MB, callback %llu/%.2f MB, other %llu/%.2f MB; "
                  "sizes <=2K %llu <=32K %llu <=256K %llu <=1M %llu more %llu",
                  what, (unsigned long long)s.reads, s.bytes / 1048576.0, ms(s.guest_qpc), ms(s.max_guest_qpc), ms(s.io_qpc),
                  (unsigned long long)s.cls_reads[0], s.cls_bytes[0] / 1048576.0, (unsigned long long)s.cls_reads[1],
                  s.cls_bytes[1] / 1048576.0, (unsigned long long)s.cls_reads[2], s.cls_bytes[2] / 1048576.0,
                  (unsigned long long)s.cls_reads[3], s.cls_bytes[3] / 1048576.0, (unsigned long long)s.size_hist[0],
                  (unsigned long long)s.size_hist[1], (unsigned long long)s.size_hist[2], (unsigned long long)s.size_hist[3],
                  (unsigned long long)s.size_hist[4]);
    return std::string(b);
  };
  std::string r = "DI reads: " + line("last 5 s", g_window) + " | " + line("total", g_total);
  if (di_thread_on()) {
    char b[120];
    std::snprintf(b, sizeof b, " | reader thread: queue depth max %llu, %llu replies held behind reads",
                  (unsigned long long)g_max_depth, (unsigned long long)g_queued_results);
    r += b;
  }
  g_window = Stats{};
  return r;
}

}  // namespace shsm::ios
