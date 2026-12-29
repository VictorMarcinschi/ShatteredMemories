#include "hw/display_sync.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>

#include "core/log.h"

namespace shsm::hw {

void RefreshGrid::observe(double t) {
  if (!n_) {
    phase_ = last_ = first_ = t;
    n_ = 1;
    return;
  }
  const double d = t - last_;
  last_ = t;
  if (n_ < 60) {  // the shortest typical step first: a median would need them all kept
    if (d <= 0 || d > 0.1) return reset();
    period_ = n_ == 1 ? d : period_ + (std::clamp(d, period_ * 0.8, period_ * 1.25) - period_) / std::min(n_, 20);
    phase_ = t;
    ++n_;
    return;
  }
  const double steps = std::round((t - phase_) / period_);
  if (steps < 1) return;  // two wake-ups for one refresh
  const double err = t - phase_ - steps * period_;
  // Far off the grid again and again: another mode or a variable refresh rate. Start over.
  if (std::fabs(err) > 0.2 * period_) {
    if (++odd_ > 30) return reset();
    phase_ += steps * period_;
    return;
  }
  odd_ = std::max(0, odd_ - 1);
  const double gain = n_ < 240 ? 0.1 : 0.03;
  phase_ += steps * period_ + gain * err;
  period_ += gain * gain / 2 * err / steps;
  n_ = std::min(n_ + 1, 1 << 20);
}

FieldStep follow_display(const RefreshGrid& g, double t, double nominal, double delay) {
  FieldStep s;
  s.period = nominal;
  if (!g.steady() || nominal <= 0) return s;
  const double refresh = g.period();
  const double per = std::round(nominal / refresh);  // refreshes per field, or
  const double target = per >= 1 ? per * refresh : refresh / std::round(refresh / nominal);  // fields per refresh
  if (std::fabs(target / nominal - 1) > 0.005) return s;
  const double grid = std::min(target, refresh);
  double e = std::fmod(t + delay - g.phase() - grid / 2, grid);
  if (e > grid / 2) e -= grid;
  if (e < -grid / 2) e += grid;
  s.locked = true;
  s.error = e;
  s.period = target - std::clamp(0.03 * e, -0.004 * nominal, 0.004 * nominal);
  return s;
}

namespace {
double host_seconds() {
  static const double f = [] {
    LARGE_INTEGER q;
    QueryPerformanceFrequency(&q);
    return double(q.QuadPart);
  }();
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return double(now.QuadPart) / f;
}

// Waiting for a refresh without a Direct3D device: gdi32's documented D3DKMT calls (Microsoft Learn, d3dkmthk.h).
struct OpenAdapter {
  WCHAR name[32];
  UINT adapter;
  LUID luid;
  UINT source;
};
struct WaitVBlank {
  UINT adapter, device, source;
};
struct CloseAdapter {
  UINT adapter;
};
using OpenFn = LONG(APIENTRY*)(OpenAdapter*);
using WaitFn = LONG(APIENTRY*)(const WaitVBlank*);
using CloseFn = LONG(APIENTRY*)(const CloseAdapter*);

bool g_on = false, g_test = false;
void* (*g_window)() = nullptr;
double (*g_delay)() = nullptr;
std::mutex g_m;
RefreshGrid g_grid;                                   // under g_m
double g_err_sum = 0, g_err_max = 0, g_period = 0;    // under g_m, since the last log line
unsigned g_locked = 0, g_free = 0;                    // under g_m

void watch() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  const HMODULE gdi = GetModuleHandleW(L"gdi32.dll");
  const auto open = gdi ? reinterpret_cast<OpenFn>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName")) : nullptr;
  const auto wait = gdi ? reinterpret_cast<WaitFn>(GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent")) : nullptr;
  const auto close = gdi ? reinterpret_cast<CloseFn>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
  if (!open || !wait || !close) {
    log_write(LogLevel::Warn, "display: Windows offers no wait for a refresh: the field clock runs by itself");
    return;
  }
  UINT adapter = 0, source = 0;
  WCHAR name[32] = {};
  double looked = -1e9, logged = host_seconds();
  auto drop = [&] {
    if (adapter) close(std::array<CloseAdapter, 1>{{{adapter}}}.data());
    adapter = 0;
    std::lock_guard<std::mutex> lk(g_m);
    g_grid.reset();
  };
  for (;;) {
    double now = host_seconds();
    if (!adapter || now - looked > 1.0) {  // the window may have moved to another monitor
      looked = now;
      const HWND hwnd = static_cast<HWND>(g_window ? g_window() : nullptr);
      MONITORINFOEXW mi{};
      mi.cbSize = sizeof mi;
      const bool any = (hwnd || g_test) &&
                       GetMonitorInfoW(hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST)
                                            : MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY),
                                       &mi);
      if (!any || std::wcsncmp(name, mi.szDevice, 32)) drop();
      if (any && !adapter) {
        OpenAdapter oa{};
        std::memcpy(oa.name, mi.szDevice, sizeof oa.name);
        if (open(&oa) == 0) {
          adapter = oa.adapter;
          source = oa.source;
          std::memcpy(name, mi.szDevice, sizeof name);
        }
      }
      if (!adapter) {
        Sleep(250);
        continue;
      }
    }
    const WaitVBlank wv{adapter, 0, source};
    const double before = host_seconds();
    const LONG r = wait(&wv);
    now = host_seconds();
    static int instant = 0;  // a monitor that sleeps returns at once
    instant = now - before < 0.0002 ? instant + 1 : 0;
    if (r != 0 || instant > 20) {
      instant = 0;
      drop();
      Sleep(250);
      continue;
    }
    std::lock_guard<std::mutex> lk(g_m);
    g_grid.observe(now);
    if (now - logged >= 5.0) {
      logged = now;
      if (g_locked)
        log_write(LogLevel::Info, "display: %.3f Hz, %u of %u fields in step at %.3f Hz, off by %.2f ms (at most %.2f), picture ready after %.1f ms",
                  g_grid.period() > 0 ? 1 / g_grid.period() : 0.0, g_locked, g_locked + g_free, 1 / g_period,
                  g_err_sum / g_locked * 1000, g_err_max * 1000, g_delay ? g_delay() * 1000 : 0.0);
      else
        log_write(LogLevel::Info, "display: %.3f Hz%s, the field clock runs by itself", g_grid.period() > 0 ? 1 / g_grid.period() : 0.0,
                  g_grid.steady() ? "" : " (not steady)");
      g_err_sum = g_err_max = 0;
      g_locked = g_free = 0;
    }
  }
}
}  // namespace

void display_sync_init(void* (*window)(), double (*delay)()) {
  const char* e = std::getenv("SHSM_DISPLAY_SYNC");
  g_test = e && !std::strcmp(e, "test");
  if (g_on || !e || !(g_test || (*e == '1' && window))) return;
  g_window = window;
  g_delay = delay;
  g_on = true;
  std::thread(watch).detach();
}

double display_sync_correction(double late, double nominal) {
  if (!g_on) return 0;
  const double now = host_seconds(), delay = g_delay ? g_delay() : 0.0;
  std::lock_guard<std::mutex> lk(g_m);
  FieldStep s;
  if (now - g_grid.last() < 0.25) s = follow_display(g_grid, now - late, nominal, delay);
  if (!s.locked) {
    ++g_free;
    return 0;
  }
  ++g_locked;
  g_period = s.period;
  g_err_sum += std::fabs(s.error);
  g_err_max = std::max(g_err_max, std::fabs(s.error));
  return s.period - nominal;
}

// A monitor and a game that draws a picture per field, both with uneven wake-ups. Counts the refreshes that did not
// show the picture due (one shown too long or left out), after ten seconds to settle.
int selftest_display_sync() {
  struct Case {
    double refresh, fields, delay;
    bool lock;
  };
  static const Case cases[] = {
      {60.0, 60 / 1.001, 0.002, true},   {60.02, 60 / 1.001, 0.002, true}, {60 / 1.001, 60 / 1.001, 0.009, true},
      {59.95, 60 / 1.001, 0.016, true},  {120.0, 60 / 1.001, 0.003, true}, {143.98, 144, 0.001, true},
      {60 / 1.001, 120, 0.002, true},    {144.0, 60 / 1.001, 0.002, false}, {75.0, 60 / 1.001, 0.002, false},
  };
  int failed = 0;
  for (const Case& c : cases) {
    unsigned wrong[2] = {};
    bool locked = false;
    for (int on = 0; on < 2; ++on) {
      std::mt19937 rng(7);
      std::exponential_distribution<double> wake(1 / 0.00008);
      std::normal_distribution<double> uneven(0, 0.0003);
      RefreshGrid g;
      const double T = 1 / c.refresh, F = 1 / c.fields;
      const long per = std::max(1l, std::lround(F / T)), many = std::max(1l, std::lround(T / F));
      double field = 1000.0, ready = 0;
      long shown = -1, picture = 0, held = 0, waiting = -1;
      for (long k = 0; k < long(130 * c.refresh); ++k) {
        const double v = 1000.0 + k * T;
        for (;;) {  // fields up to this refresh
          if (waiting < 0) ready = field + c.delay + uneven(rng), waiting = picture++;
          if (ready > v) break;
          held = waiting;
          waiting = -1;
          const FieldStep s = follow_display(g, field, F, c.delay);
          locked = on && s.locked;
          field += on ? s.period : F;
        }
        if (k % per == 0) {
          if (shown >= 0 && k > long(10 * c.refresh) && held - shown != many) ++wrong[on];
          shown = held;
        }
        g.observe(v + wake(rng) + (k % 997 == 5 ? 0.003 : 0));
      }
    }
    const bool ok = locked == c.lock && (c.lock ? wrong[1] == 0 : wrong[1] == wrong[0]);
    failed += !ok;
    log_write(ok ? LogLevel::Info : LogLevel::Error, "display: monitor %.3f Hz, fields %.3f Hz: %s, uneven pictures in 120 s: %u by itself, %u in step%s",
              c.refresh, c.fields, locked ? "in step" : "left alone", wrong[0], wrong[1], ok ? "" : "  FAILED");
  }
  return failed;
}

}  // namespace shsm::hw
