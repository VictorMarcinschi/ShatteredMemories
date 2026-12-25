// What each action of the game is bound to. One table feeds the input layer (input.cpp), the F1 overlay
// (controls_overlay.cpp) and the button pictures (gpu/prompts.cpp), so all three always agree.
// SHSM_KEYS changes keyboard / mouse bindings, SHSM_PAD controller ones:
//   SHSM_KEYS="run=Shift,flashlight=F|Mouse4"   SHSM_PAD="run=RB,grab=RT"
// "|" separates two inputs of one action, "none" unbinds it. Names: key_name / pad_name.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace shsm::input {

enum Action {
  kActForward, kActBackward, kActLeft, kActRight,
  kActAction, kActZoom, kActGrab, kActRun, kActFlashlight, kActFlare, kActPhone, kActPause,
  kActGlance, kActDial, kActGps, kActCamera,
  kActShake, kActPullLeft, kActPullRight, kActSwingLeft, kActSwingRight, kActSwingPush, kActSwingPull, kActTwistLeft, kActTwistRight,
  kActButton2, kActions
};

struct ActionInfo {
  const char* id;     // for SHSM_KEYS / SHSM_PAD and the front end's config
  const char* label;  // what it does, as the overlay shows it
  const char* keys;   // default keyboard / mouse inputs
  const char* pad;    // default controller inputs ("" = on the sticks, or none)
};
const ActionInfo& action_info(int action);
// Pulling an obstacle down only counts while one is beside Harry, so its inputs may also be bound to something else.
inline bool may_share(int a, int b) {
  const auto pull = [](int x) { return x == kActPullLeft || x == kActPullRight; };
  return pull(a) != pull(b);
}

constexpr uint32_t kMouseBase = 0x100;  // input code of mouse button 0 (left), 1 right, 2 middle, 3 / 4 side
constexpr uint32_t kPadLT = 1u << 20, kPadRT = 1u << 21;  // the triggers as button bits beside PadButton's

struct Binding {
  uint32_t key[2] = {0, 0};  // virtual-key code or kMouseBase + button; 0 = none
  uint32_t pad[2] = {0, 0};  // PadButton bit or kPadLT / kPadRT; 0 = none
};
const Binding& binding(int action);

// Short names. pad style: 0 Xbox, 1 PlayStation.
std::string key_name(uint32_t code);
std::string pad_name(uint32_t bit, int style);
uint32_t key_code(const std::string& name);  // 0 = unknown
uint32_t pad_code(const std::string& name);  // either style's name

int selftest_bindings();

}  // namespace shsm::input
