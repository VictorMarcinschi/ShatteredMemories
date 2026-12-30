// "Match Display" (SHSM_RES_SCALE=auto) on a graphics card too slow for the monitor (docs/PERFORMANCE.md "Match Display
// on a slow card").
//
// The monitor alone chose the internal resolution. The game now measures the card while one plays, and keeps
// the highest scale it can hold in <user>/cache/auto_scale.txt for the next start. A fixed resolution is never changed.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace shsm::gpu {

// The rule, without files or Vulkan. Scales are multiples of the 640 x 528 EFB.
class AutoScale {
 public:
  AutoScale(uint32_t wanted, uint32_t current) : wanted_(wanted), current_(current) {}
  // About 5 s of play: pictures a second, the card's time for one, the game's draws in one.
  void add(double fps, double gpu_ms, double draws);
  // The scale for the next start: the current one until a minute of play was seen.
  uint32_t next() const;
  size_t windows() const { return ms_.size(); }
  double median_ms() const;

 private:
  uint32_t wanted_, current_;
  std::vector<double> ms_;  // the card's time per picture, one for each stretch of play
  size_t slow_ = 0;
};

// At start, with the monitor's scale: the scale to use. `card` identifies the graphics card; another one starts afresh.
uint32_t auto_scale_init(uint32_t wanted, uint64_t card, const char* dir);
// Every 5 s, from the renderer. Does nothing without auto_scale_init.
void auto_scale_note(double fps, double gpu_ms, double draws);

int selftest_auto_scale(const std::string& dir);
}  // namespace shsm::gpu
