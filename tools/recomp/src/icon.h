#pragma once
#include <cstdint>

namespace shsm {
// The program icon from the disc's channel banner (icon.cpp). 0, or 1 with the reason on stderr.
int cmd_icon(const char* bnr_path, const char* out_path);
}  // namespace shsm
