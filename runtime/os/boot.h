// Boot environment: what the Wii's apploader and IOS leave in memory before __start runs.
#pragma once
#include <cstdint>
#include <string>

#include "cpu/guest.h"
#include "os/title.h"

namespace shsm::os {

struct BootOptions {
  std::string disc_root;  // extracted partition root (contains sys/ and files/)
  // 0x800000CC: 0 NTSC, 1 PAL, 2 MPAL, 5 EURGB60. The SDK's VIInit combines it with the VI
  // format the IPL left in DCR: 5, or 1 with NTSC timing, gives EuRGB60, what a PAL console with
  // IPL.E60 runs. The American disc is for NTSC consoles only.
  uint32_t tv_format = title::american() ? 0 : 5;
};

// Writes the low-memory globals, copies the disc header, bi2 and FST into MEM1 (as the
// apploader does). Returns false with a message.
bool boot_environment(CPU& c, const BootOptions& o, std::string* err);

}  // namespace shsm::os
