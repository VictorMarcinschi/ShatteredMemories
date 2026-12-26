#include "gpu/hd_textures.h"

#include <windows.h>

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>

#include "core/log.h"

namespace shsm::gpu::hdtex {
namespace {
struct State {
  HANDLE file = INVALID_HANDLE_VALUE;
  std::vector<hd::Entry> index;  // sorted by key
  std::unordered_set<uint64_t> shapes;
  bool sync = false;
  uint64_t budget = 1536ull << 20;
  std::mutex mu;
  std::condition_variable cv;
  std::deque<int> wanted;
  std::deque<std::pair<int, std::vector<uint8_t>>> ready;
};
State* g = nullptr;  // never freed: the worker lives as long as the process

uint64_t shape(uint32_t fmt, uint32_t w, uint32_t h) { return uint64_t(fmt) << 32 | w << 16 | h; }

bool read_at(HANDLE f, uint64_t at, void* to, uint64_t n) {
  OVERLAPPED o{};
  o.Offset = DWORD(at), o.OffsetHigh = DWORD(at >> 32);
  DWORD got = 0;
  return ReadFile(f, to, DWORD(n), &got, &o) && got == n;
}

void worker() {
  SetThreadDescription(GetCurrentThread(), L"shsm hd textures");
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  for (;;) {
    int i;
    {
      std::unique_lock<std::mutex> lk(g->mu);
      g->cv.wait(lk, [] { return !g->wanted.empty(); });
      i = g->wanted.front();
      g->wanted.pop_front();
    }
    std::vector<uint8_t> d;
    if (!read(i, &d)) d.clear();
    std::lock_guard<std::mutex> lk(g->mu);
    g->ready.emplace_back(i, std::move(d));
  }
}
}  // namespace

bool init() {
  const char *on = std::getenv("SHSM_HD_TEXTURES"), *path = std::getenv("SHSM_HD_FILE");
  if (!on || *on != '1' || !path || !*path) return false;
  wchar_t wide[1024];
  if (!MultiByteToWideChar(CP_ACP, 0, path, -1, wide, 1024)) return false;
  HANDLE f = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return false;  // no pack was given: nothing to say
  LARGE_INTEGER size{};
  GetFileSizeEx(f, &size);
  hd::Header h{};
  std::vector<hd::Entry> index;
  bool ok = read_at(f, 0, &h, sizeof h) && h.magic == hd::kMagic && h.version == hd::kVersion && h.count && h.count < 100000;
  if (ok) {
    index.resize(h.count);
    ok = read_at(f, sizeof h, index.data(), h.count * sizeof(hd::Entry));
  }
  for (size_t i = 0; ok && i < index.size(); ++i) {
    const hd::Entry& e = index[i];
    uint64_t n = 0;
    ok = e.w && e.h && e.hd_w >= e.w && e.hd_h >= e.h && e.hd_w <= 4096 && e.hd_h <= 4096 && e.levels && e.levels <= 13 && (e.bc == 1 || e.bc == 3) &&
         (!i || index[i - 1].key <= e.key);
    for (uint32_t l = 0; ok && l < e.levels; ++l) n += hd::level_bytes(std::max(1, e.hd_w >> l), std::max(1, e.hd_h >> l), e.bc);
    ok = ok && n == e.bytes && e.offset + e.bytes <= uint64_t(size.QuadPart);
  }
  if (!ok) {
    log_write(LogLevel::Warn, "hd textures: %s is damaged or of another version: not used (set the pack up again)", path);
    CloseHandle(f);
    return false;
  }
  g = new State;
  g->file = f;
  g->index = std::move(index);
  for (const hd::Entry& e : g->index) g->shapes.insert(shape(e.fmt, e.w, e.h));
  if (const char* e = std::getenv("SHSM_HD_SYNC")) g->sync = *e == '1';
  if (const char* e = std::getenv("SHSM_HD_MB")) g->budget = std::strtoull(e, nullptr, 10) << 20;
  if (!g->sync) std::thread(worker).detach();
  log_write(LogLevel::Info, "hd textures: %zu replacements in %s, up to %llu MB of video memory%s", g->index.size(), path,
            (unsigned long long)(g->budget >> 20), g->sync ? ", read at first use (SHSM_HD_SYNC)" : "");
  return true;
}

bool sync() { return g->sync; }
uint64_t budget() { return g->budget; }
bool may_match(uint32_t fmt, uint32_t w, uint32_t h) { return g->shapes.count(shape(fmt, w, h)) != 0; }

int find(uint64_t key, uint32_t fmt, uint32_t w, uint32_t h) {
  auto it = std::lower_bound(g->index.begin(), g->index.end(), key, [](const hd::Entry& e, uint64_t k) { return e.key < k; });
  for (; it != g->index.end() && it->key == key; ++it)
    if (it->fmt == fmt && it->w == w && it->h == h) return int(it - g->index.begin());
  return -1;
}
const hd::Entry& entry(int i) { return g->index[size_t(i)]; }

bool read(int i, std::vector<uint8_t>* out) {
  const hd::Entry& e = entry(i);
  out->resize(e.bytes);
  return read_at(g->file, e.offset, out->data(), e.bytes);
}
void request(int i) {
  {
    std::lock_guard<std::mutex> lk(g->mu);
    g->wanted.push_back(i);
  }
  g->cv.notify_one();
}
bool take(int* i, std::vector<uint8_t>* out) {
  std::lock_guard<std::mutex> lk(g->mu);
  if (g->ready.empty()) return false;
  *i = g->ready.front().first;
  *out = std::move(g->ready.front().second);
  g->ready.pop_front();
  return true;
}

}  // namespace shsm::gpu::hdtex
