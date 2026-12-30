// Which of the finished pictures the window shows (gpu/swapchain.cpp). Not locked: the presenter holds its mutex.
//
// The choice is made at the VI retrace, on the game's thread, not when the present thread gets to it: right after a
// retrace the game goes on with work that is waiting, and 0.06 to 0.08 ms later the next picture can be in the same
// XFB. A present thread that woke later than that showed the newer picture a tick early and the older one after it.
#pragma once
#include <cstdint>

namespace shsm::gpu {

struct PresentSlots {
  // one being written, the newest, the one chosen at the retrace, the one the present thread reads
  static constexpr int kCount = 4;
  struct Entry {
    uint32_t addr = 0;
    uint64_t serial = 0;  // 0: empty or being written
  };
  Entry e[kCount];
  int newest = -1, chosen = -1, busy = -1;
  uint64_t serial = 0;

  // A slot to write the next picture to (-1: none free).
  int acquire() {
    for (int k = 1; k <= kCount; ++k) {
      const int i = (newest + k + kCount) % kCount;
      if (i == newest || i == chosen || i == busy) continue;
      e[i].serial = 0;
      return i;
    }
    return -1;
  }
  void publish(int i, uint32_t addr) {
    e[i] = {addr & 0x1FFFFFFFu, ++serial};
    newest = i;
  }
  // VI shows the XFB at `top` from now on: the newest picture in it, or -1 when none went there.
  void retrace(uint32_t top) {
    chosen = -1;
    for (int i = 0; i < kCount; ++i)
      if (e[i].serial && e[i].addr == (top & 0x1FFFFFFFu) && (chosen < 0 || e[i].serial > e[chosen].serial)) chosen = i;
  }
};

}  // namespace shsm::gpu
