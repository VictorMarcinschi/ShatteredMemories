#include "core/log.h"

#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

namespace shsm {
namespace {
std::mutex g_mutex;
FILE* g_file = nullptr;
std::unordered_set<uint64_t> g_once;
LARGE_INTEGER g_start, g_freq;

const char* tag(LogLevel l) {
  switch (l) {
    case LogLevel::Trace: return "TRC";
    case LogLevel::Info: return "INF";
    case LogLevel::Warn: return "WRN";
    default: return "ERR";
  }
}

void vwrite(LogLevel lvl, const char* fmt, va_list ap) {
  char buf[2048];
  vsnprintf(buf, sizeof buf, fmt, ap);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  double t = g_freq.QuadPart ? double(now.QuadPart - g_start.QuadPart) / double(g_freq.QuadPart) : 0.0;
  std::lock_guard lk(g_mutex);
  fprintf(stderr, "[%9.3f] %s %s\n", t, tag(lvl), buf);
  if (g_file) {
    fprintf(g_file, "[%9.3f] %s %s\n", t, tag(lvl), buf);
    fflush(g_file);
  }
}
}  // namespace

char g_run_dir[1024] = ".";

void log_init(const char* path) {
  if (path) {
    std::snprintf(g_run_dir, sizeof g_run_dir, "%s", path);
    char* slash = std::strrchr(g_run_dir, '\\');
    char* slash2 = std::strrchr(g_run_dir, '/');
    if (slash2 > slash) slash = slash2;
    if (slash) *slash = 0;
    else std::snprintf(g_run_dir, sizeof g_run_dir, ".");
  }
  QueryPerformanceFrequency(&g_freq);
  QueryPerformanceCounter(&g_start);
  if (path) g_file = fopen(path, "w");
}

const char* run_dir() { return g_run_dir; }

void log_write(LogLevel lvl, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vwrite(lvl, fmt, ap);
  va_end(ap);
}

namespace {
// Keys already logged, checked without the lock: callers on hot paths (the renderer's per-draw
// "fog in use") took the mutex on every draw, ~3 % of the CP thread in the first in-engine scene
// (profile cinefps-base-cp). A slot holds key + 1; a key that collides with another just takes
// the locked path.
std::atomic<uint64_t> g_once_seen[1024];
std::atomic<uint64_t>& once_slot(uint64_t key) { return g_once_seen[(key * 0x9E3779B97F4A7C15ull) >> 54]; }
}  // namespace

bool log_once(uint64_t key, LogLevel lvl, const char* fmt, ...) {
  if (once_slot(key).load(std::memory_order_relaxed) == key + 1 && key + 1) return false;
  {
    std::lock_guard lk(g_mutex);
    if (!g_once.insert(key).second) {
      once_slot(key).store(key + 1, std::memory_order_relaxed);
      return false;
    }
  }
  once_slot(key).store(key + 1, std::memory_order_relaxed);
  va_list ap;
  va_start(ap, fmt);
  vwrite(lvl, fmt, ap);
  va_end(ap);
  return true;
}

namespace {
void (*g_fatal_hook)() = nullptr;
bool g_in_fatal = false;
}  // namespace

void set_fatal_hook(void (*hook)()) { g_fatal_hook = hook; }
void run_fatal_hook() {
  if (g_fatal_hook && !g_in_fatal) {
    g_in_fatal = true;
    g_fatal_hook();
  }
}

void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vwrite(LogLevel::Error, fmt, ap);
  va_end(ap);
  run_fatal_hook();
  if (g_file) fflush(g_file);
  std::_Exit(3);
}

}  // namespace shsm
