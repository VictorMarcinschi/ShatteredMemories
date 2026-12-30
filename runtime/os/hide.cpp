// Things the player can take off the picture: the black bars of cutscenes, the flashlight's circle, the eye.
//
// Bars (SHSM_HIDE_BARS=1): one object draws both (fn_800A8DE8). Its place, 0 away to 1 there, is at +0xC and moves by the
// speed at +8 each picture; at or below 0 the game sets the speed to 0 and takes the object off its list the next time.
// Here the place goes far below 0 before the game looks, so its own code puts the bars away. That cutscenes hide the
// pointer is another list and stays.
//
// Icons (SHSM_HIDE_CROSSHAIR=1, SHSM_HIDE_EYE=1): fn_800D2D30 draws the pointer's icon, the one that the first entry of the
// list at +0xC asks for (its number at +4), in the order of the names at 0x803EED90. It also works out where the pointer is
// on the picture (+0x28), so it still runs, with an opacity (+0x84) of 0. A lost remote has an icon of its own (+0x94): that stays.
#include <cstdint>
#include <cstdlib>

#include "core/log.h"
#include "cpu/guest.h"
#include "os/guest_call.h"
#include "os/title_symbols.h"

namespace shsm::hle {
namespace {
bool wanted(const char* env) {
  const char* e = std::getenv(env);
  return e && *e == '1';
}
bool expect(CPU& c, uint32_t at, uint32_t code, const char* what) {
  const bool same = rd32(c, at) == code;
  if (!same) log_write(LogLevel::Error, "%s: 0x%08X is not the code this option is for: left as it is", what, at);
  return same;
}
constexpr uint32_t kFarBelow = 0xC47A0000;  // -1000.0f
constexpr uint32_t kCrosshair = 0, kEye = 10;  // UI_IngameCursor, UI_LookIcon
}  // namespace

bool border_draw(CPU& c) {
  static const bool on = wanted("SHSM_HIDE_BARS") && expect(c, sym::BorderPlaceRead, 0xC023000C, "black bars");
  if (!on) return false;
  static bool said = false;
  if (!said) log_write(LogLevel::Info, "black bars: hidden (SHSM_HIDE_BARS)");
  said = true;
  wr32(c, c.r[3] + 0xC, kFarBelow);
  return false;
}

bool pointer_icon(CPU& c) {
  static const bool ready = expect(c, sym::IconListRead, 0x807C000C, "icons") && expect(c, sym::IconOpacityRead, 0xC03C0084, "icons");
  static const bool crosshair = ready && wanted("SHSM_HIDE_CROSSHAIR"), eye = ready && wanted("SHSM_HIDE_EYE");
  static bool inside = false;
  if (inside || !(crosshair || eye)) return false;
  const uint32_t o = c.r[3], camera = c.r[4], first = rd32(c, o + 0xC);
  if (!first || rd32(c, o + 0x94)) return false;
  const uint32_t icon = rd32(c, first + 4);
  if (!(crosshair && icon == kCrosshair) && !(eye && icon == kEye)) return false;
  static uint32_t said = 0;
  if (!(said >> icon & 1)) log_write(LogLevel::Info, "icons: %s hidden", icon == kEye ? "eye" : "crosshair");
  said |= 1u << icon;
  const uint32_t opacity = rd32(c, o + 0x84);
  wr32(c, o + 0x84, 0);
  inside = true;
  call_guest(c, sym::IconDraw, {o, camera});
  inside = false;
  wr32(c, o + 0x84, opacity);
  return true;
}
}  // namespace shsm::hle
