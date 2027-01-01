// The player's field of view (SHSM_FOV=95, degrees from left to right) and whether the player has the camera.
//
// fn_80117B50 (r3 the camera director) answers with the tangent of half the angle the picture shows from left to right;
// its one caller hands it to the main camera, before the scene is culled and drawn and before the pointer is turned into a
// direction. The director keeps its cameras at +0xC0, the number of the one in use at +8; another one may sit on top of them
// (+0x2A0). While it goes from one camera to the next (+0x20), +0x1C runs from 0 to 1. A camera's class is at +0x2C.
//
// The game has 80 degrees in the first street and 85 in places further on; those, and zooming in, are widened in proportion.
// Only the camera behind Harry is widened. Cutscenes, puzzles and looking closer keep the picture they were made for.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include "core/log.h"
#include "cpu/guest.h"
#include "input/input.h"
#include "os/title_symbols.h"

namespace shsm::hle {
namespace {
constexpr float kDegrees = 80.0f, kHalf = 3.14159265f / 360.0f;
float rdf(CPU& c, uint32_t a) { return std::bit_cast<float>(rd32(c, a)); }
}  // namespace

void camera_fov(CPU& c, uint32_t director, uint32_t, uint32_t) {
  static const bool ready = [&] {
    const bool same = rd32(c, sym::CameraFov) == 0x808302A0 && rd32(c, sym::CameraFov + 0xA0) == 0xC0240044;
    if (!same) log_write(LogLevel::Error, "camera: 0x%08X is not the code this option is for: left as it is", sym::CameraFov);
    return same;
  }();
  static const float wider = [] {
    const char* e = std::getenv("SHSM_FOV");
    const float d = e ? float(std::atof(e)) : kDegrees;
    if (d < 60.0f || d > 120.0f || d == kDegrees) return 1.0f;
    log_write(LogLevel::Info, "camera: %.0f degrees wide (SHSM_FOV)", d);
    return std::tan(d * kHalf) / std::tan(kDegrees * kHalf);
  }();
  static const bool debug = std::getenv("SHSM_CAMERA_DEBUG") != nullptr;
  if (!ready) return;
  const uint32_t top = rd32(c, director + 0x2A0), index = rd32(c, director + 8);
  const uint32_t camera = top ? rd32(c, top) : index < 64 ? rd32(c, director + 0xC0 + 4 * index) : 0;
  const uint32_t kind = camera ? rd32(c, camera + 0x2C) : 0;
  const bool player = kind == sym::PlayerCameraClass;
  input::player_view(player);

  static float share = 0, from = 0;  // how much of the widening is on
  static bool was_going = false;
  const bool going = !top && rd8(c, director + 0x20) != 0;
  if (going && !was_going) from = share;
  was_going = going;
  const float to = player ? 1.0f : 0.0f;
  share = going ? from + std::clamp(rdf(c, director + 0x1C), 0.0f, 1.0f) * (to - from) : to;
  if (debug) {
    static uint32_t was = 0;
    if (kind != was) log_write(LogLevel::Info, "camera: %08X class %08X%s, half angle's tangent %.4f", camera, kind, top ? " on top" : "", c.f[1].ps0);
    was = kind;
  }
  if (wider != 1.0f && share > 0) c.f[1].ps0 = c.f[1].ps1 = float(c.f[1].ps0) * (1.0f + (wider - 1.0f) * share);
}
}  // namespace shsm::hle
