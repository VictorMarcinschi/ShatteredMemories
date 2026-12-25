// Texture decoding on worker threads and the decoded-texture cache (see texture_pool.h).
#include "gpu/texture_pool.h"

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "gpu/texture_decode.h"

namespace shsm::gpu::texpool {
namespace {

double qpc_s() {
  static const double inv = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return 1.0 / double(f.QuadPart);
  }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return double(c.QuadPart) * inv;
}

// Content hash of a texture's guest bytes: two lanes of 16 bytes per step, each folded by a full
// 64 x 64 -> 128-bit multiply (high ^ low), so every input bit reaches every output bit. It decides
// whether two textures are the same (a cache hit is never checked against the bytes), so it must
// mix much better than the renderer's FNV change check. Speed is measured in the 5-second line.
inline uint64_t fold(uint64_t a, uint64_t b) {
  uint64_t hi;
  uint64_t lo = _umul128(a, b, &hi);
  return lo ^ hi;
}
constexpr uint64_t kK0 = 0x9E3779B97F4A7C15ull, kK1 = 0xC2B2AE3D27D4EB4Full, kK2 = 0x165667B19E3779F9ull,
                   kK3 = 0xD6E8FEB86659FD93ull;
uint64_t content_hash(const uint8_t* p, size_t n, uint64_t seed) {
  uint64_t a = seed ^ kK0, b = (seed + n) ^ kK1;
  size_t i = 0;
  for (; i + 32 <= n; i += 32) {
    uint64_t w[4];
    std::memcpy(w, p + i, 32);
    a = fold(w[0] ^ a ^ kK0, w[1] ^ kK1) ^ w[1];
    b = fold(w[2] ^ b ^ kK2, w[3] ^ kK3) ^ w[3];
  }
  uint64_t t[4] = {};
  std::memcpy(t, p + i, n - i);
  a = fold(t[0] ^ a ^ kK0, t[1] ^ kK1) ^ t[1];
  b = fold(t[2] ^ b ^ kK2, t[3] ^ kK3) ^ t[3];
  return fold(a ^ kK2, b ^ kK3 ^ n) ^ fold(a ^ kK1 ^ n, b ^ kK0);
}

// A decoded texture: the texels of every level, back to back.
struct Entry {
  uint32_t fmt = 0, w = 0, h = 0, levels = 0, tlut_fmt = 0;
  uint64_t key = 0;
  size_t texels = 0;
  std::unique_ptr<uint32_t[]> px;
  std::list<Entry*>::iterator lru;
};

// One queued texture.
struct Tex {
  uint32_t fmt, w, h, levels, tlut_fmt, bytes;
  std::vector<uint8_t> src, tlut;  // snapshots of guest memory / TMEM at queue time
  uint8_t* dst;
  std::vector<uint8_t> own;        // check mode: the result, compared with expect
  const uint8_t* expect;
  size_t texels;
  std::shared_ptr<Entry> e;
  std::atomic<int> parts{0};
  double t_queue = 0;
};

// Work item: prepare (hash, cache lookup, split) or decode levels [l0, l1) / block rows [by0, by1)
// of level l0 (l1 == l0 + 1 when split by rows).
struct Job {
  Tex* t;
  bool prepare;
  uint32_t l0, l1, by0, by1;
};

struct Pool {
  std::mutex mu;
  std::condition_variable work_cv, done_cv;
  std::deque<Job> jobs;
  std::vector<Tex*> batch;  // queued since the last finish (CP thread only)
  std::atomic<uint32_t> pending{0};  // textures not finished yet

  // cache (under cache_mu)
  std::mutex cache_mu;
  std::unordered_map<uint64_t, std::shared_ptr<Entry>> map;
  std::list<Entry*> lru;  // front = most recent
  size_t cache_bytes = 0, cache_limit = 0;

  // worker-side counters (atomic), read by frame_end
  std::atomic<uint64_t> hits{0}, misses{0}, hash_ns{0}, hash_bytes{0}, decode_ns{0}, copy_ns{0}, jobs_run{0};
};
Pool* g_pool = nullptr;
int g_threads = 0;
bool g_check = false, g_log = false;
constexpr size_t kPartTexels = 32 * 1024;  // a decode job's target size (about 0.1-0.3 ms)

// ---- statistics (CP thread) ----
struct Window {
  uint64_t frames = 0, textures = 0, texels = 0, bytes = 0;
  double cp_s = 0;          // CP-thread time: old path decode, or snapshot + queue + finish wait
  double worst_frame = 0;   // largest per-frame cp time
  double worst_tex = 0;
  uint32_t worst_fmt = 0, worst_w = 0, worst_h = 0, worst_levels = 0;
  uint64_t fmt_n[16] = {}, fmt_texels[16] = {};
  uint64_t checked = 0, differ = 0;
  uint64_t frames_with_decode = 0;
  double queue_s = 0, wait_s = 0;  // workers: the CP thread's part in queue() and in finish()
  uint64_t finishes = 0, waits = 0;
} g_win;
double g_frame_cp = 0, g_win_t0 = 0;
uint64_t g_total_checked = 0, g_total_differ = 0;
uint32_t g_frame_textures = 0, g_worst_frame_textures = 0;

const char* fmt_name(uint32_t f) {
  static const char* const n[16] = {"I4", "I8", "IA4", "IA8", "RGB565", "RGB5A3", "RGBA8", "?7",
                                    "C4", "C8", "C14X2", "?B", "?C", "?D", "CMPR", "?F"};
  return n[f & 15];
}

void count_texture(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels, uint32_t bytes, size_t texels, double s) {
  ++g_win.textures;
  g_win.texels += texels;
  g_win.bytes += bytes;
  ++g_win.fmt_n[fmt & 15];
  g_win.fmt_texels[fmt & 15] += texels;
  ++g_frame_textures;
  if (s > g_win.worst_tex) {
    g_win.worst_tex = s;
    g_win.worst_fmt = fmt, g_win.worst_w = w, g_win.worst_h = h, g_win.worst_levels = levels;
  }
}

size_t total_texels(uint32_t w, uint32_t h, uint32_t levels) {
  size_t n = 0;
  for (uint32_t l = 0; l < levels; ++l) n += size_t(std::max(1u, w >> l)) * std::max(1u, h >> l);
  return n;
}

// ---- work ----
void push_jobs(const Job* j, size_t n) {
  {
    std::lock_guard<std::mutex> lk(g_pool->mu);
    for (size_t i = 0; i < n; ++i) g_pool->jobs.push_back(j[i]);
  }
  if (n == 1) g_pool->work_cv.notify_one();
  else g_pool->work_cv.notify_all();
  g_pool->done_cv.notify_all();  // a CP thread waiting in finish() helps
}

uint8_t* out_of(Tex* t) { return t->dst ? t->dst : t->own.data(); }

void tex_done(Tex* t) {
  t->src = {};
  t->tlut = {};
  if (g_pool->pending.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    std::lock_guard<std::mutex> lk(g_pool->mu);  // pairs with finish()'s wait
    g_pool->done_cv.notify_all();
  }
}

void insert_cache(const std::shared_ptr<Entry>& e) {
  Pool& p = *g_pool;
  if (!p.cache_limit) return;
  const size_t sz = e->texels * 4;
  if (sz > p.cache_limit / 4) return;  // one texture never takes a quarter of the cache
  std::lock_guard<std::mutex> lk(p.cache_mu);
  if (p.map.count(e->key)) return;  // decoded twice at once: keep the first
  while (p.cache_bytes + sz > p.cache_limit && !p.lru.empty()) {
    Entry* old = p.lru.back();
    p.lru.pop_back();
    p.cache_bytes -= old->texels * 4;
    p.map.erase(old->key);  // may free it
  }
  p.lru.push_front(e.get());
  e->lru = p.lru.begin();
  p.cache_bytes += sz;
  p.map.emplace(e->key, e);
}

void run_part(const Job& j);

void run_prepare(Tex* t) {
  Pool& p = *g_pool;
  double t0 = qpc_s();
  uint64_t key = content_hash(t->src.data(), t->src.size(),
                              uint64_t(t->fmt) | uint64_t(t->tlut_fmt) << 4 | uint64_t(t->levels) << 8 |
                                  uint64_t(t->w) << 16 | uint64_t(t->h) << 32);
  if (!t->tlut.empty()) key = content_hash(t->tlut.data(), t->tlut.size(), key);
  double t1 = qpc_s();
  p.hash_ns += uint64_t((t1 - t0) * 1e9);
  p.hash_bytes += t->src.size() + t->tlut.size();
  std::shared_ptr<Entry> hit;
  if (p.cache_limit) {
    std::lock_guard<std::mutex> lk(p.cache_mu);
    auto it = p.map.find(key);
    if (it != p.map.end()) {
      Entry* e = it->second.get();
      if (e->fmt == t->fmt && e->w == t->w && e->h == t->h && e->levels == t->levels && e->tlut_fmt == t->tlut_fmt) {
        hit = it->second;
        p.lru.splice(p.lru.begin(), p.lru, e->lru);
      }
    }
  }
  if (hit) {
    ++p.hits;
    std::memcpy(out_of(t), hit->px.get(), t->texels * 4);
    p.copy_ns += uint64_t((qpc_s() - t1) * 1e9);
    tex_done(t);
    return;
  }
  ++p.misses;
  auto e = std::make_shared<Entry>();
  e->fmt = t->fmt, e->w = t->w, e->h = t->h, e->levels = t->levels, e->tlut_fmt = t->tlut_fmt, e->key = key;
  e->texels = t->texels;
  e->px.reset(new uint32_t[t->texels]);
  t->e = e;
  // Split: levels larger than two parts by block rows, smaller ones grouped.
  std::vector<Job> parts;
  const uint32_t bh = block_height(t->fmt);
  uint32_t group0 = 0;
  size_t group_texels = 0;
  for (uint32_t l = 0; l < t->levels; ++l) {
    uint32_t lw = std::max(1u, t->w >> l), lh = std::max(1u, t->h >> l);
    size_t n = size_t(lw) * lh;
    if (n >= 2 * kPartTexels) {
      if (group_texels) parts.push_back({t, false, group0, l, 0, ~0u});
      uint32_t rows = (lh + bh - 1) / bh;
      uint32_t k = uint32_t(std::min<size_t>(rows, (n + kPartTexels - 1) / kPartTexels));
      for (uint32_t i = 0; i < k; ++i) {
        uint32_t r0 = uint32_t(uint64_t(rows) * i / k), r1 = uint32_t(uint64_t(rows) * (i + 1) / k);
        parts.push_back({t, false, l, l + 1, r0, r1});
      }
      group0 = l + 1;
      group_texels = 0;
    } else {
      group_texels += n;
      if (group_texels >= kPartTexels) {
        parts.push_back({t, false, group0, l + 1, 0, ~0u});
        group0 = l + 1;
        group_texels = 0;
      }
    }
  }
  if (group_texels) parts.push_back({t, false, group0, t->levels, 0, ~0u});
  t->parts.store(int(parts.size()), std::memory_order_relaxed);
  // This worker takes the first part itself.
  if (parts.size() > 1) push_jobs(parts.data() + 1, parts.size() - 1);
  run_part(parts[0]);
}

void run_part(const Job& j) {
  Pool& p = *g_pool;
  Tex* t = j.t;
  double t0 = qpc_s();
  // offsets of level l0 in the guest bytes and in the texels
  size_t src_off = 0, px_off = 0;
  for (uint32_t l = 0; l < j.l0; ++l) {
    uint32_t lw = std::max(1u, t->w >> l), lh = std::max(1u, t->h >> l);
    src_off += level_bytes(t->fmt, lw, lh);
    px_off += size_t(lw) * lh;
  }
  uint32_t* px = t->e->px.get();
  uint8_t* out = out_of(t);
  const uint8_t* tlut = t->tlut.empty() ? nullptr : t->tlut.data();
  const uint32_t bh = block_height(t->fmt);
  for (uint32_t l = j.l0; l < j.l1; ++l) {
    uint32_t lw = std::max(1u, t->w >> l), lh = std::max(1u, t->h >> l);
    const bool whole = j.l1 != j.l0 + 1 || (j.by0 == 0 && j.by1 == ~0u);
    uint32_t by0 = whole ? 0 : j.by0, by1 = whole ? ~0u : j.by1;
    uint32_t y0 = std::min(lh, by0 * bh), y1 = by1 == ~0u ? lh : std::min(lh, by1 * bh);
    uint32_t* lp = px + px_off;
    if (!decode_texture_rows(t->fmt, lw, lh, t->src.data() + src_off, tlut, t->tlut_fmt, lp, by0, by1)) {
      std::fill(lp + size_t(y0) * lw, lp + size_t(y1) * lw, 0xFFFF00FFu);  // as the old path leaves it
      log_once(0x7E000000ull | t->fmt, LogLevel::Error, "renderer: texture format 0x%X not decoded", t->fmt);
    }
    std::memcpy(out + (px_off + size_t(y0) * lw) * 4, lp + size_t(y0) * lw, size_t(y1 - y0) * lw * 4);
    src_off += level_bytes(t->fmt, lw, lh);
    px_off += size_t(lw) * lh;
  }
  p.decode_ns += uint64_t((qpc_s() - t0) * 1e9);
  ++p.jobs_run;
  if (t->parts.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    insert_cache(t->e);
    if (!g_pool->cache_limit) t->e.reset();
    tex_done(t);
  }
}

void run_job(const Job& j) {
  if (j.prepare) run_prepare(j.t);
  else run_part(j);
}

void worker(int index) {
  wchar_t name[32];
  swprintf(name, 32, L"shsm texture %d", index);
  SetThreadDescription(GetCurrentThread(), name);
  Pool& p = *g_pool;
  for (;;) {
    Job j;
    {
      std::unique_lock<std::mutex> lk(p.mu);
      p.work_cv.wait(lk, [&] { return !p.jobs.empty(); });
      j = p.jobs.front();
      p.jobs.pop_front();
    }
    run_job(j);
  }
}
}  // namespace

void init() {
  const char* e = std::getenv("SHSM_TEX_THREADS");
  int n = e ? std::atoi(e) : 0;
  if (const char* l = std::getenv("SHSM_TEX_LOG")) g_log = *l == '1';
  g_win_t0 = qpc_s();
  if (n <= 0) return;
  g_threads = std::min(n, 16);
  g_pool = new Pool;  // never freed: the workers live as long as the process
  size_t mb = 256;
  if (const char* c = std::getenv("SHSM_TEX_CACHE_MB")) mb = size_t(std::strtoull(c, nullptr, 10));
  g_pool->cache_limit = mb << 20;
  if (const char* c = std::getenv("SHSM_TEX_CHECK")) g_check = *c == '1';
  for (int i = 0; i < g_threads; ++i) std::thread(worker, i).detach();
  log_write(LogLevel::Info, "textures: decoded on %d worker threads (SHSM_TEX_THREADS), cache %zu MB%s", g_threads, mb,
            g_check ? ", check mode: every texture decoded both ways and compared (SHSM_TEX_CHECK)" : "");
}

bool on() { return g_pool != nullptr; }
bool check() { return g_check; }

uint32_t tlut_bytes(uint32_t fmt) {
  return fmt == kC4 ? 2 * 16 : fmt == kC8 ? 2 * 256 : fmt == kC14X2 ? 2 * 16384 : 0;
}

void queue(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels, const uint8_t* src, uint32_t bytes,
           const uint8_t* tlut, uint32_t tlut_fmt, uint8_t* dst, const uint8_t* expect) {
  double t0 = qpc_s();
  Tex* t = new Tex;
  t->fmt = fmt, t->w = w, t->h = h, t->levels = levels, t->tlut_fmt = tlut_fmt, t->bytes = bytes;
  t->src.assign(src, src + bytes);
  if (uint32_t tb = tlut_bytes(fmt); tb && tlut) t->tlut.assign(tlut, tlut + tb);
  t->texels = total_texels(w, h, levels);
  t->dst = dst;
  t->expect = expect;
  if (!dst) t->own.resize(t->texels * 4);
  t->t_queue = t0;
  g_pool->batch.push_back(t);
  g_pool->pending.fetch_add(1, std::memory_order_relaxed);
  Job j{t, true, 0, 0, 0, 0};
  push_jobs(&j, 1);
  double s = qpc_s() - t0;
  if (!g_check) {  // in check mode the old path counts the texture
    count_texture(fmt, w, h, levels, bytes, t->texels, s);
    g_frame_cp += s;
    g_win.queue_s += s;
  }
}

void finish() {
  if (!g_pool || g_pool->batch.empty()) return;
  Pool& p = *g_pool;
  double t0 = qpc_s();
  ++g_win.finishes;
  if (p.pending.load(std::memory_order_acquire)) ++g_win.waits;
  // Help: run queued jobs on this thread until none are left, then wait for the running ones.
  while (p.pending.load(std::memory_order_acquire)) {
    Job j;
    bool got = false;
    {
      std::unique_lock<std::mutex> lk(p.mu);
      if (!p.jobs.empty()) {
        j = p.jobs.front();
        p.jobs.pop_front();
        got = true;
      } else {
        p.done_cv.wait(lk, [&] { return !p.jobs.empty() || !p.pending.load(std::memory_order_acquire); });
      }
    }
    if (got) run_job(j);
  }
  for (Tex* t : p.batch) {
    if (t->expect) {
      ++g_win.checked;
      ++g_total_checked;
      if (std::memcmp(out_of(t), t->expect, t->texels * 4) != 0) {
        ++g_win.differ;
        ++g_total_differ;
        log_once(0x7E900000ull | (uint64_t(t->fmt) << 8) | (g_total_differ & 0xFF), LogLevel::Error,
                 "textures: check: %s %ux%u, %u levels decoded differently on the workers", fmt_name(t->fmt), t->w, t->h,
                 t->levels);
      }
    }
    if (g_log)
      log_write(LogLevel::Info, "textures: queued %s %ux%u %u levels, %zu guest bytes, done %.0f us after queueing",
                fmt_name(t->fmt), t->w, t->h, t->levels, size_t(t->bytes), (qpc_s() - t->t_queue) * 1e6);
    delete t;
  }
  p.batch.clear();
  if (!g_check) {
    g_frame_cp += qpc_s() - t0;
    g_win.wait_s += qpc_s() - t0;
  }
}

void note_sync(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels, uint32_t bytes, double s) {
  count_texture(fmt, w, h, levels, bytes, total_texels(w, h, levels), s);
  g_frame_cp += s;
  if (g_log)
    log_write(LogLevel::Info, "textures: decoded %s %ux%u %u levels, %u guest bytes, %.0f us", fmt_name(fmt), w, h, levels,
              bytes, s * 1e6);
}

void frame_end() {
  ++g_win.frames;
  g_win.cp_s += g_frame_cp;
  if (g_frame_cp > 0) ++g_win.frames_with_decode;
  if (g_frame_cp > g_win.worst_frame) {
    g_win.worst_frame = g_frame_cp;
    g_worst_frame_textures = g_frame_textures;
  }
  g_frame_cp = 0;
  g_frame_textures = 0;
  double now = qpc_s();
  if (now - g_win_t0 < 5.0) return;
  const double fr = double(std::max<uint64_t>(1, g_win.frames));
  char buf[1600];
  int k = std::snprintf(buf, sizeof buf,
                        "textures: %s, %.2f decoded per frame (%.3f Mtexels, %.3f MB guest), CP thread %.3f ms per frame, "
                        "worst frame %.2f ms (%u textures), %llu of %llu frames decoding; worst texture %.2f ms (%s %ux%u, %u levels); formats",
                        g_pool ? "workers" : "CP thread", g_win.textures / fr, g_win.texels / 1e6 / fr,
                        g_win.bytes / 1048576.0 / fr, g_win.cp_s * 1000.0 / fr, g_win.worst_frame * 1000.0,
                        g_worst_frame_textures, (unsigned long long)g_win.frames_with_decode,
                        (unsigned long long)g_win.frames, g_win.worst_tex * 1000.0, fmt_name(g_win.worst_fmt), g_win.worst_w,
                        g_win.worst_h, g_win.worst_levels);
  for (int f = 0; f < 16; ++f)
    if (g_win.fmt_n[f])
      k += std::snprintf(buf + k, sizeof buf - k, " %s %llu (%.2f Mtexels)", fmt_name(f), (unsigned long long)g_win.fmt_n[f],
                         g_win.fmt_texels[f] / 1e6);
  if (g_pool) {
    Pool& p = *g_pool;
    uint64_t hb = p.hash_bytes.exchange(0), hn = p.hash_ns.exchange(0), dn = p.decode_ns.exchange(0),
             cn = p.copy_ns.exchange(0);
    size_t cb;
    {
      std::lock_guard<std::mutex> lk(p.cache_mu);
      cb = p.cache_bytes;
    }
    k += std::snprintf(buf + k, sizeof buf - k,
                       " | CP: queue %.3f ms, finish %.3f ms per frame (%.2f submits with textures per frame, %.2f still decoding)"
                       " | workers: decode %.2f ms per frame, hash %.3f ms per frame (%.1f GB/s), cache hits %llu misses %llu "
                       "(copies %.3f ms per frame), cache %.1f MB",
                       g_win.queue_s * 1000.0 / fr, g_win.wait_s * 1000.0 / fr, g_win.finishes / fr, g_win.waits / fr,
                       dn / 1e6 / fr, hn / 1e6 / fr, hn ? double(hb) / double(hn) : 0.0,
                       (unsigned long long)p.hits.exchange(0), (unsigned long long)p.misses.exchange(0), cn / 1e6 / fr,
                       cb / 1048576.0);
    if (g_check)
      k += std::snprintf(buf + k, sizeof buf - k, " | check: %llu compared, %llu differ (run: %llu / %llu)",
                         (unsigned long long)g_win.checked, (unsigned long long)g_win.differ,
                         (unsigned long long)g_total_checked, (unsigned long long)g_total_differ);
  }
  (void)k;
  log_write(LogLevel::Info, "%s", buf);
  g_win = Window{};
  g_worst_frame_textures = 0;
  g_win_t0 = now;
}

}  // namespace shsm::gpu::texpool
