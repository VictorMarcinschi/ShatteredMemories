// Frame rates above the console's 60 (unlock.cpp).
#pragma once
#include "cpu/guest.h"

namespace shsm::os {
// After the executable is loaded and before vi_init: SHSM_FPS=<61..360> sets the rate; nothing else changes.
void unlock_init(CPU& c);
}  // namespace shsm::os
