// Switches for tests.
//
// SHSM_START=<zone>,<filter>,<link>: start a new game somewhere else.
//
// fn_80030DE8 (r4 zone, r5 filter, r6 link) says where the game goes on; for a new game fn_80030EC8 asks for
// IT_CrashIntro. The function copies the names, so they only have to live as long as the call: below the stack.
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/log.h"
#include "cpu/guest.h"

namespace shsm::hle {
bool start_point(CPU& c) {
  static const char* const e = std::getenv("SHSM_START");
  if (!e || !*e || !c.r[4] || std::strcmp(reinterpret_cast<const char*>(host(c.r[4])), "IT_CrashIntro")) return false;
  std::string s = e;
  uint32_t at = c.r[1] - 0x2000;
  for (int i = 0; i < 3; ++i) {
    const size_t k = s.find(',');
    const std::string part = s.substr(0, k).substr(0, 63);
    std::memcpy(host(at), part.c_str(), part.size() + 1);
    c.r[4 + i] = at;
    at += 64;
    s = k == std::string::npos ? "" : s.substr(k + 1);
  }
  log_write(LogLevel::Info, "start: %s (SHSM_START)", e);
  return false;
}

// SHSM_MEMENTOS=1: the box in the pause menu shows every memento (fn_80168578: is number r3 collected?).
bool memento_collected(CPU& c) {
  static const bool all = std::getenv("SHSM_MEMENTOS") != nullptr;
  if (all) c.r[3] = 1;
  return all;
}
}  // namespace shsm::hle
