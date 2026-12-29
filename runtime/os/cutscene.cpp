// Cutscenes: the picture follows the sound that leaves this program (SHSM_LIP_SYNC=0 turns it off).
// SHSM_CUTSCENE_DEBUG=1: a cutscene's clock against the time base, once a second, and the parts as they end.
// SHSM_CUTSCENE_CAPTURE=a,b,...: graphics captures when the clock passes these seconds (ascending), to compare runs;
// a picture of every frame from half a second before the first to half a second after the last.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "audio/audio_out.h"
#include "core/log.h"
#include "cpu/guest.h"
#include "gx/capture.h"
#include "gx/present.h"
#include "hw/timebase.h"
#include "os/guest_call.h"
#include "os/title_symbols.h"

namespace shsm::hle {
namespace {
float f32(CPU& c, uint32_t a) {
  const uint32_t u = rd32(c, a);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
uint32_t g_sound_ms = 0, g_sound_last = 0;

// Where the running animations are, in the cutscene's seconds, asked the way fn_800AEB64 does it.
void animation_range(CPU& c, uint32_t d, float& lo, float& hi, int& count) {
  uint32_t r[32], lr = c.lr, ctr = c.ctr;
  PS f[32];
  uint8_t cr[8];
  std::memcpy(r, c.r, sizeof r), std::memcpy(f, c.f, sizeof f), std::memcpy(cr, c.crf, sizeof cr);
  auto call = [&](uint32_t obj, uint32_t slot) { return call_guest(c, rd32(c, rd32(c, obj) + slot), {obj}); };
  lo = 1e9f, hi = -1, count = 0;
  for (uint32_t i = 0; i < rd16(c, d + 0x18); ++i) {
    const uint32_t p = rd32(c, d + 0x1C) + 0x30 * i, obj = rd32(c, p + 0x20);
    if (!obj) continue;
    const uint32_t kind = call(obj, 0x2C);
    float at = -1;
    if (kind == 1) {
      call(obj, 0x70);
      at = float(c.f[1].ps0) * 0.001f;
      if (at < 0.001f || !call(obj, 0x38)) continue;
    } else if (kind == 0) {
      const int32_t ms = int32_t(call(obj, 0x40));
      if (ms <= 0) continue;
      at = float(ms) * 0.001f + f32(c, p + 0x14);
    } else {
      continue;
    }
    lo = std::min(lo, at), hi = std::max(hi, at), ++count;
  }
  std::memcpy(c.r, r, sizeof r), std::memcpy(c.f, f, sizeof f), std::memcpy(c.crf, cr, sizeof cr);
  c.lr = lr, c.ctr = ctr;
}
}  // namespace

// A cutscene's animations follow the position of its sound (fn_800AEB64), which is where the mixer is; this program's
// own buffers come after it. So the game gets the position of what leaves them, and slows the picture down by that much
// in the first moments. Never hold the clock of a cutscene (+0x704): characters that enter at its start then stay away.
bool lip_sync() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_LIP_SYNC");
    return !e || *e != '0';
  }();
  return on;
}
uint32_t g_lag_sound = 0, g_lag_ms = 0;  // fixed for a sound once it plays, so the position never jumps

// After fn_800B3FF4 (r3 the sound part of a cutscene; returns the position in ms FMOD gives).
void cutscene_sound_position(CPU& c, uint32_t s, uint32_t, uint32_t) {
  g_sound_ms = c.r[3];
  if (!lip_sync() || !g_sound_ms || g_sound_ms > 0x7FFFFFFF) return;
  if (g_lag_sound != s || g_sound_ms < g_sound_last) {
    g_lag_sound = s;
    g_lag_ms = std::min(uint32_t(audio::audio_out_heard_ms() + 0.5f), 1000u);
    log_write(LogLevel::Info, "cutscene: the picture follows its sound %u ms behind the mixer", g_lag_ms);
  }
  g_sound_last = g_sound_ms;
  c.r[3] = g_sound_ms > g_lag_ms ? g_sound_ms - g_lag_ms : 1;
}

// After fn_800B3340 (the stream's read; r3 the part, r4 the buffer, r5 the size): what FMOD gets, into the run's folder.
void cutscene_sound_read(CPU& c, uint32_t s, uint32_t buf, uint32_t size) {
  static const bool on = std::getenv("SHSM_CUTSCENE_DEBUG") != nullptr;
  static FILE* f = nullptr;
  static uint32_t cur = 0;
  if (!on || !buf || size > 0x100000) return;
  if (s != cur) {
    cur = s;
    if (f) std::fclose(f);
    static int n = 0;
    f = std::fopen((std::string(run_dir()) + "/stream" + std::to_string(n++) + ".fsb").c_str(), "wb");
    log_write(LogLevel::Info, "cutscene: sound stream of part 0x%08X", s);
  }
  if (f) std::fwrite(host(buf), 1, size, f), std::fflush(f);
  (void)c;
}

// After fn_800ADD90 (the cutscene's update; r3 the cutscene).
void cutscene_update(CPU& c, uint32_t s, uint32_t, uint32_t) {
  static const bool on = std::getenv("SHSM_CUTSCENE_DEBUG") != nullptr;
  if (!on || !s) return;
  static uint32_t cur = 0, had[256];
  static uint64_t t0 = 0, last = 0;
  static float prev = 0, slow = 0, fast = 0;
  static double anim = 0;
  const uint32_t d = rd32(c, s);
  if (!d || d < 0x80000000) return;
  const float clock = f32(c, s + sym::CutsceneClock), rate = f32(c, s + 0x6DC), dt = f32(c, sym::FrameTime);
  const uint64_t now = hw::tb_now();
  if (s != cur || clock < prev) {
    cur = s;
    t0 = last = now;
    slow = fast = 0;
    anim = 0;
    std::memset(had, 0, sizeof had);
    log_write(LogLevel::Info, "cutscene: 0x%08X starts, length %.3f", s, f32(c, d + 8));
  }
  static const char* next = std::getenv("SHSM_CUTSCENE_CAPTURE");
  static const float first = next ? std::strtof(next, nullptr) : 1e9f;
  static const float final_ = next ? std::strtof(std::strrchr(next, ',') ? std::strrchr(next, ',') + 1 : next, nullptr) : -1.0f;
  if (clock > first - 0.5f && clock < final_ + 0.5f) {
    char name[32];
    std::snprintf(name, sizeof name, "k%07.3f", clock);
    gx::shot_request(name);
  }
  if (next && *next && clock >= std::strtof(next, nullptr)) {
    log_write(LogLevel::Info, "cutscene: capture at clock %.3f", clock);
    gx::capture_request_next(1);
    next = std::strchr(next, ',');
    if (next) ++next;
  }
  prev = clock;
  anim += double(rate) * dt;
  if (rate < 0.999f) slow += dt;
  if (rate > 1.001f) fast += dt;
  const uint32_t n = rd16(c, d + 0x14), list = rd32(c, d + 0x10), parts = rd32(c, d + 0x1C);
  for (uint32_t i = 0; i < n && i < 256; ++i) {
    const uint32_t e = list + 16 * i, p = parts + 0x30 * rd16(c, e), obj = rd32(c, p + 0x20);
    if (had[i] && !obj)
      log_write(LogLevel::Info, "cutscene: part %u (kind 0x%04X, %.3f to %.3f) ended at clock %.3f, animations at %.3f", i,
                rd16(c, p), f32(c, e + 4), f32(c, e + 8), clock, anim);
    had[i] = obj;
  }
  if (now - last < hw::kTimebaseHz) return;
  last = now;
  float lo, hi;
  int count;
  animation_range(c, d, lo, hi, count);
  if (count) log_write(LogLevel::Info, "cutscene: sound %.3f, %d animations at %.3f to %.3f, out %.0f ms later (device %.0f), heard %.0f", g_sound_ms / 1000.0,
                       count, lo, hi, audio::audio_out_delay_ms(), audio::audio_out_device_ms(), audio::audio_out_heard_ms());
  log_write(LogLevel::Info, "cutscene: clock %.3f, time %.3f, animations %.3f, rate %.3f, dt %.4f, slowed %.2f, sped up %.2f, sound held %u, sound at %.3f, frames out %llu, delay %.0f ms",
            clock, double(now - t0) / hw::kTimebaseHz, anim, rate, dt, slow, fast, rd8(c, s + sym::CutsceneSoundHeld), g_sound_ms / 1000.0,
            (unsigned long long)audio::audio_out_pushed(), audio::audio_out_delay_ms());
}

}  // namespace shsm::hle
