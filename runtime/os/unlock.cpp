// Frame rates above the console's 60 pictures per second (SHSM_FPS).
//
// The main loop (0x801909AC) runs once per picture; its clock (0x8020387C) takes the difference of two
// OSGetTime readings as the frame's length, clamps it to 1/60 .. 1/10 s, scales it and hands it to every
// system, in steps of at most 1/20 s. So the game's speed does not hang on the loop, except for the lower clamp:
// a picture shorter than 1/60 s would count as 1/60 s and the game would run fast. The clamp is one float
// in the constants (0x80530834), read by that function only. With it lowered, the rate is set by the video
// interface's field rate alone: the flip (0x802AE85C, pre-retrace) takes a finished picture every field.
#include "os/unlock.h"

#include <cstdlib>

#include "core/log.h"
#include "hw/vi.h"
#include "os/title_symbols.h"

namespace shsm::os {
namespace {
const uint32_t kMinStep = sym::ClockMinStep;
constexpr uint32_t kMinStepWas = 0x3C888889;  // 1/60 s
constexpr uint32_t kMinStepNow = 0x3A83126F;                         // 1/1000 s
}  // namespace

void unlock_init(CPU& c) {
  const char* e = std::getenv("SHSM_FPS");
  const int fps = e ? std::atoi(e) : 0;
  if (fps <= 60) return;
  if (fps > 360) {
    log_write(LogLevel::Warn, "frame rate: SHSM_FPS=%d is above 360, staying at 60", fps);
    return;
  }
  if (const uint32_t v = rd32(c, kMinStep); v != kMinStepWas) {
    log_write(LogLevel::Error, "frame rate: 0x%08X holds %08X, not the clock's lower limit: staying at 60", kMinStep, v);
    return;
  }
  wr32(c, kMinStep, kMinStepNow);
  hw::vi_set_field_rate(uint32_t(fps));
  log_write(LogLevel::Info, "frame rate: up to %d pictures per second (SHSM_FPS)", fps);
}

}  // namespace shsm::os

namespace shsm::hle {
// When the graphics unit still has both finished pictures, the game waits up to 60 retraces (0x802AFBDC) and then
// reports it as hung and goes on. That is one second on the console, but a quarter of one at 240 retraces: a slow
// moment (the first pictures at boot) was taken for a hang. This runs before the countdown in the retrace callback
// 0x802AF950 and gives back the retraces above 60 per second.
bool gpu_wait_tick(CPU& c) {
  constexpr uint32_t kSetWas = 0x3800003C;
  const uint32_t kSet = sym::GpuWaitSet, kLeft = sym::GpuWaitLeft;
  static const uint32_t hz = [&] {
    if (hw::vi_field_rate() <= 60) return 0u;
    if (rd32(c, kSet) == kSetWas) return hw::vi_field_rate();
    log_write(LogLevel::Error, "frame rate: 0x%08X is not the graphics wait: left as it is", kSet);
    return 0u;
  }();
  static uint32_t part = 0;
  if (!hz) return false;
  const uint32_t left = rd32(c, kLeft);
  if (int32_t(left) <= 0) return false;
  part += 60;
  if (part >= hz) part -= hz;
  else wr32(c, kLeft, left + 1);
  return false;
}
}  // namespace shsm::hle
