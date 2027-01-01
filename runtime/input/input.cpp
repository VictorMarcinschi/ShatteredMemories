// Input layer (see input.h). Wii Remote core button bits (WiiBrew "Wiimote", core buttons):
// 0x0100 left, 0x0200 right, 0x0400 down, 0x0800 up, 0x1000 plus, 0x0001 two, 0x0002 one,
// 0x0004 B, 0x0008 A, 0x0010 minus, 0x0080 home.
//
// SHSM_PAD_SCRIPT: comma-separated items, times in seconds since input start:
//   "T:btn" press for 0.15 s, "T1-T2:btn" hold, "T1-T2:sx=-1" / "sy=1" nunchuk stick (-1..1),
//   "T1-T2:px=0.3" / "py=0.6" pointer (0..1 of the picture), "T1-T2:rpx=0.6" / "rpy=0.4" the remote's own
//   pointer value (0..1 of the IR camera; calibration), "T1-T2:mx=4" / "my=-2" mouse counts per 10 ms poll,
//   "T1-T2:rx=1" / "ry=-1" the controller's right stick, "T1-T2:wheel=40" mouse wheel per poll (120 a notch).
//   Buttons: a b 1 2 plus minus home up down left right c z; motions: shake (remote) ncshake (Nunchuk),
//   twl / twr twist, swl / swr / swf / swb swing both hands left / right / forwards / back;
//   "ax" "ay" "az" / "nax" "nay" "naz" = g: raw remote / Nunchuk acceleration on top of rest.
#include "input/input.h"
#include "os/title_symbols.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/profiler.h"
#include "cpu/guest.h"
#include "gx/capture.h"
#include "gx/present.h"
#include "input/bindings.h"
#include "input/controls_overlay.h"
#include "input/pads.h"
#include "os/threads.h"

namespace shsm::input {
namespace {
constexpr uint32_t kLeft = 0x0100, kRight = 0x0200, kDown = 0x0400, kUp = 0x0800, kPlus = 0x1000, kTwo = 0x0001,
                   kOne = 0x0002, kB = 0x0004, kA = 0x0008, kMinus = 0x0010, kHome = 0x0080;
enum Virtual : uint32_t {  // virtual inputs beyond the core buttons
  kVC = 1u << 16, kVZ = 1u << 17, kVShake = 1u << 18, kVNcShake = 1u << 19, kVTwistL = 1u << 20, kVTwistR = 1u << 21,
  kVSwingL = 1u << 22, kVSwingR = 1u << 23, kVSwingF = 1u << 24, kVSwingB = 1u << 25,
};
constexpr uint32_t kSwings = kVSwingL | kVSwingR | kVSwingF | kVSwingB;

// What each action presses on the Wii Remote / Nunchuk (the game's own layout: Pause > Controls).
uint32_t wii_bits(int action) {
  switch (action) {
    case kActAction: return kA;
    case kActZoom: return kB;
    case kActGrab: return kA | kB;
    case kActRun: return kVZ;
    case kActFlashlight: return kPlus;
    case kActFlare: return kVC;
    case kActPhone: return kMinus;
    case kActPause: return kOne;
    case kActGlance: return kDown;
    case kActDial: return kUp;
    case kActGps: return kLeft;
    case kActCamera: return kRight;
    case kActShake: return kVShake | kVNcShake;
    case kActSwingLeft: return kVSwingL;
    case kActSwingRight: return kVSwingR;
    case kActSwingPush: return kVSwingF;
    case kActSwingPull: return kVSwingB;
    case kActTwistLeft: return kVTwistL;
    case kActTwistRight: return kVTwistR;
    case kActButton2: return kTwo;
    default: return 0;
  }
}

enum Axis { kAxNone = -1, kSx, kSy, kPx, kPy, kMx, kMy, kRx, kRy, kRpx, kRpy, kAx, kAy, kAz, kNax, kNay, kNaz, kWheel, kAxes };
struct ScriptItem {
  double t0, t1;
  uint32_t buttons = 0;  // core | virtual bits
  int axis = kAxNone;
  float value = 0;
};

bool g_devices = false;
std::vector<ScriptItem> g_script;
std::chrono::steady_clock::time_point g_t0;
std::atomic<uint64_t> g_keys[4];  // 256 virtual-key states
bool g_test_keys = false;         // "key" in the command file: keys count without a window
PadState g_test_pad;              // "pad" in the command file: this controller, without a window
std::atomic<uint32_t> g_mouse_buttons{0};
std::atomic<bool> g_focused{false}, g_captured{false}, g_manual_release{false};
std::atomic<bool> g_quit_req{false};  // for the window thread: close the game
std::atomic<int> g_cap_req{0};  // for the window thread: 1 capture, -1 release
std::atomic<int> g_dx{0}, g_dy{0}, g_wheel{0};
std::mutex g_mouse_mutex;
float g_mouse_x = 0.5f, g_mouse_y = 0.5f;
bool g_mouse_moved = false, g_mouse_inside = false;  // under g_mouse_mutex
uint64_t g_ticks = 0, g_memento_tick = 0, g_throw_tick = 0;
std::atomic<uint32_t> g_throw_ways{0};  // see throw_wanted
uint64_t g_pull_tick = 0, g_pulled_tick[2] = {};  // an obstacle was offered; a side's input was pressed
int g_pull_side = 0;
std::atomic<int> g_pull_shown{0};
bool g_mouselook = false;
float g_mouse_sens = 1.0f, g_stick_sens = 1.0f;
bool g_invert_y = false;
float g_ptr_x = 0.5f, g_ptr_y = 0.5f;  // the pointer, 0..1 of the picture
bool g_stick_camera = false;           // SHSM_STICK_AIM=camera, see stick_looks
bool g_ptr_by_stick = false;           // the right stick moved the pointer last, not the mouse
uint64_t g_view_tick = 0, g_turn_tick = 0;
std::atomic<float> g_turn_yaw{0}, g_turn_tilt{0};

std::atomic<int> g_last_device{kDeviceKeyboard};
const char* const kDeviceName[kDevices] = {"keyboard / mouse", "Xbox controller", "PlayStation controller"};
void used(int device) {
  if (g_last_device.exchange(device) != device) log_write(LogLevel::Info, "input: last device now %s", kDeviceName[device]);
}

uint32_t button_bits(const std::string& n) {
  static const struct {
    const char* name;
    uint32_t bits;
  } t[] = {{"a", kA}, {"b", kB}, {"1", kOne}, {"2", kTwo}, {"plus", kPlus}, {"minus", kMinus}, {"home", kHome},
           {"up", kUp}, {"down", kDown}, {"left", kLeft}, {"right", kRight}, {"c", kVC}, {"z", kVZ},
           {"shake", kVShake}, {"ncshake", kVNcShake}, {"twl", kVTwistL}, {"twr", kVTwistR},
           {"swl", kVSwingL}, {"swr", kVSwingR}, {"swf", kVSwingF}, {"swb", kVSwingB}};
  for (auto& e : t)
    if (n == e.name) return e.bits;
  return 0;
}

void parse_script(const char* s, double at = 0.0) {
  static const char* const axes[kAxes] = {"sx", "sy", "px", "py", "mx", "my", "rx", "ry", "rpx", "rpy",
                                          "ax", "ay", "az", "nax", "nay", "naz", "wheel"};
  std::string all(s);
  size_t pos = 0;
  while (pos < all.size()) {
    size_t end = all.find(',', pos);
    std::string item = all.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    pos = end == std::string::npos ? all.size() : end + 1;
    size_t colon = item.find(':');
    if (colon == std::string::npos) continue;
    std::string tm = item.substr(0, colon), what = item.substr(colon + 1);
    ScriptItem it;
    size_t dash = tm.find('-');
    it.t0 = std::atof(tm.c_str());
    it.t1 = dash == std::string::npos ? it.t0 + 0.15 : std::atof(tm.c_str() + dash + 1);
    it.t0 += at;
    it.t1 += at;
    size_t eq = what.find('=');
    if (eq != std::string::npos) {
      for (int a = 0; a < kAxes; ++a)
        if (what.compare(0, eq, axes[a]) == 0) it.axis = a;
      it.value = float(std::atof(what.c_str() + eq + 1));
    } else {
      it.buttons = button_bits(what);
    }
    if (!it.buttons && it.axis < 0) {
      log_write(LogLevel::Warn, "input: pad script item '%s' not understood", item.c_str());
      continue;
    }
    g_script.push_back(it);
  }
}

// Dev ("motion <seconds>" live command): the game's own filtered motion samples, remote and Nunchuk, as
// <run folder>/motion.txt: device, x, y, z, length of each. The game keeps the current frame's samples in two
// queues (64 samples of 20 bytes per block) under the object at SDA 0x8052AF00, which its recognisers read.
int g_motion_ticks = 0;
void motion_trace() {
  static FILE* f = nullptr;
  static uint32_t last[2] = {};
  if (g_motion_ticks <= 0) return;
  if (!f) f = std::fopen((std::string(run_dir()) + "/motion.txt").c_str(), "w");
  auto u = [](uint32_t a) {
    const uint8_t* p = host(a);
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  auto ok = [](uint32_t a) { return (a >= 0x80000000u && a < 0x81800000u) || (a >= 0x90000000u && a < 0x94000000u); };
  const uint32_t obj = u(sym::MotionObject);
  if (!f || !ok(obj)) return;
  for (int d = 0; d < 2; ++d) {
    const uint32_t q = obj + 0xC + 0x34 * d, map = u(q + 8), pos = u(q + 0x10), n = u(q + 0x18);
    if (!ok(map) || !n || n > 64) continue;
    const uint32_t first = (pos - u(map)) / 0x14;
    const uint32_t head = u(map + (first >> 6) * 4) + (first & 63) * 0x14;
    if (!ok(head)) continue;
    const uint32_t mark = u(head) * 31 + u(head + 4) * 17 + u(head + 8) + pos + n;  // the same frame's again?
    if (mark == last[d]) continue;
    last[d] = mark;
    for (uint32_t i = first; i < first + n; ++i) {
      const uint32_t block = u(map + (i >> 6) * 4);
      if (!ok(block)) break;
      float v[5];
      for (int k = 0; k < 5; ++k) v[k] = std::bit_cast<float>(u(block + (i & 63) * 0x14 + 4 * k));
      std::fprintf(f, "%d %d %.3f %.3f %.3f %.3f %.4f\n", g_motion_ticks, d, v[0], v[1], v[2], v[3], v[4]);
    }
  }
  if (--g_motion_ticks == 0) std::fflush(f);
}

// Live commands (SHSM_CMD_FILE, dev): lines appended to the file are taken within 50 ms. "shot <name>"
// writes the next frame to <run folder>/shots/<name>.png, "capture [n]" captures n GX frames, "mem <name>"
// dumps MEM1 and MEM2 there, "profile [seconds]" samples the game and command processor threads, "peek <addr> [words]" / "poke <addr> <word>" read and write guest memory,
// "key <vk> <0|1>" lifts or presses a key, "mouse <dx> <dy>" moves the mouse, "pad <buttons> <lx> <ly> <rx> <ry> <lt> <rt>" sets a controller's state;
// anything else is a pad script with times from now.
void live_commands(CPU* c) {
  static const char* path = std::getenv("SHSM_CMD_FILE");
  static long pos = 0;
  if (!path || !c) return;
  FILE* f = std::fopen(path, "rb");
  if (!f) return;
  std::fseek(f, 0, SEEK_END);
  const long end = std::ftell(f);
  std::string text;
  if (end > pos) {
    text.resize(size_t(end - pos));
    std::fseek(f, pos, SEEK_SET);
    text.resize(std::fread(text.data(), 1, text.size(), f));
    const size_t nl = text.rfind('\n');
    text.resize(nl == std::string::npos ? 0 : nl + 1);
    pos += long(text.size());
  }
  std::fclose(f);
  const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
  std::erase_if(g_script, [&](const ScriptItem& i) { return i.t1 < now - 1.0; });
  for (size_t b = 0; b < text.size();) {
    size_t e = text.find('\n', b);
    std::string l = text.substr(b, e - b);
    b = e + 1;
    while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
    if (l.empty()) continue;
    char name[128] = {};
    unsigned a = 0, v = 0;
    log_write(LogLevel::Info, "live: %s", l.c_str());
    if (l.rfind("profile", 0) == 0) profiler_now(run_dir(), std::max(1.0, std::atof(l.c_str() + 7)));
    else if (std::sscanf(l.c_str(), "shot %127s", name) == 1) gx::shot_request(name);
    else if (l.rfind("capture", 0) == 0) gx::capture_request_next(std::max(1, std::atoi(l.c_str() + 7)));
    else if (std::sscanf(l.c_str(), "key %x %u", &a, &v) == 2 && a < 256) g_test_keys = true, input_key(a, v != 0);
    else if (PadState p; std::sscanf(l.c_str(), "pad %x %f %f %f %f %f %f", &p.buttons, &p.lx, &p.ly, &p.rx, &p.ry, &p.lt, &p.rt) == 7)
      p.connected = true, g_test_pad = p;
    else if (int mx = 0, my = 0; std::sscanf(l.c_str(), "mouse %d %d", &mx, &my) == 2) g_test_keys = true, input_mouse_delta(mx, my);
    else if (std::sscanf(l.c_str(), "motion %u", &a) == 1) g_motion_ticks = int(a * 100);
    else if (std::sscanf(l.c_str(), "mem %127s", name) == 1) {
      const std::string base = std::string(run_dir()) + "/" + name;
      for (int m = 0; m < 2; ++m)
        if (FILE* o = std::fopen((base + (m ? "_mem2.bin" : "_mem1.bin")).c_str(), "wb")) {
          std::fwrite(host(m ? 0x90000000u : 0x80000000u), 1, m ? 64u << 20 : 24u << 20, o);
          std::fclose(o);
        }
    } else if (std::sscanf(l.c_str(), "poke %x %x", &a, &v) == 2) wr32(*c, a, v);
    else if (std::sscanf(l.c_str(), "peek %x %u", &a, &v) >= 1) {
      std::string o;
      for (uint32_t i = 0; i < std::max(1u, v); ++i) {
        char h[16];
        std::snprintf(h, sizeof h, " %08X", rd32(*c, a + 4 * i));
        o += h;
      }
      log_write(LogLevel::Info, "live: %08X:%s", a, o.c_str());
    } else parse_script(l.c_str(), now);
  }
}

// Where the game puts its cursor for a remote pointing at p (0..1 of the IR camera), measured in the main
// menu in steps of 0.05: screen = 0.296 + (p - 0.5) * 2.74 across and 0.403 + (p - 0.5) * 2.22 down, as
// fractions of the picture. Inverted here, so a position from the mouse lands the cursor under it.
float to_remote_x(float screen) { return std::clamp(0.5f + (screen - 0.296f) / 2.74f, 0.1f, 0.9f); }
float to_remote_y(float screen) { return std::clamp(0.5f + (screen - 0.403f) / 2.22f, 0.0f, 1.0f); }

bool key(uint32_t vk) { return (g_keys[(vk >> 6) & 3].load() >> (vk & 63)) & 1; }
bool input_down(uint32_t code) {
  if (!code) return false;
  return code >= kMouseBase ? (g_mouse_buttons.load() >> (code - kMouseBase)) & 1 : key(code);
}

// -1..1 -> Nunchuk stick byte: centre 0x80, full deflection the calibration's min / max (0x20 / 0xE0,
// wiimote.cpp).
uint8_t stick_byte(float v) { return uint8_t(std::lround(128.0f + std::clamp(v, -1.0f, 1.0f) * 96.0f)); }

// A stick with a round dead zone; the rest of its travel scaled to 0..1.
void dead_zone(float& x, float& y, float dz) {
  const float m = std::hypot(x, y);
  if (m <= dz) {
    x = y = 0;
    return;
  }
  const float k = std::min(1.0f, (m - dz) / (1.0f - dz)) / m;
  x *= k;
  y *= k;
}

// One swing of both hands, as the accelerometers see it. The game takes a swing from the mean of each frame's
// samples with gravity removed: on the remote 1 g or more within 30 degrees of one direction for 0.07 s, on the
// Nunchuk 0.5 g within 35 degrees for 0.15 s. The library calls a signal that stops changing the new gravity
// (a held push fades to nothing and its end then counts as a swing the other way) and cuts the Nunchuk off
// near 2.1 g, so the push rises and falls in straight lines and ends where it began.
// Axes of both: X points left, Y to the back (WiiBrew, Motion analysis).
struct Swing {
  uint32_t was = 0;
  int t = -1;
  float x = 0, y = 0;             // left, back
  static constexpr int kHalf = 14;  // polls (10 ms) up, and down again
  void poll(uint32_t b, float g[2]) {  // g: -1 .. 1
    const uint32_t down = b & kSwings & ~was;
    was = b & kSwings;
    if (down && t < 0) {
      t = 0;
      x = down & kVSwingL ? 1.0f : down & kVSwingR ? -1.0f : 0.0f;
      y = down & kVSwingF ? -1.0f : down & kVSwingB ? 1.0f : 0.0f;
    }
    if (t < 0) return;
    const float a = 1.0f - std::fabs(float(t - kHalf)) / kHalf;
    g[0] = x * a;
    g[1] = y * a;
    if (++t > 2 * kHalf) t = -1;
  }
};

// While a pursuer holds Harry the plain controls throw it off: a stick, a walking key or the mouse, pushed the way it is
// to go. What was already held when it took hold is running, not a throw, until it is let go or goes another way.
// A direction that stays held swings again and again.
struct Throws {
  struct Way {
    uint32_t held = 0;
    int age = 0;
    uint32_t poll(uint32_t now, bool begins) {
      if (begins) return held = now, age = -1, 0;
      if (now != held) {
        held = now;
        age = 0;
        return now;
      }
      if (!now || age < 0) return 0;  // nothing, or still what it was at the start
      return ++age % 45 == 0 ? now : 0;
    }
  };
  Way left, right, keys;
  float mx = 0, my = 0;
  int rest = 0;
  bool on = false;

  static uint32_t way(float x, float y, float least) {  // y up; 0 near the middle and on the diagonals
    const float a = std::fabs(x), c = std::fabs(y);
    if (std::max(a, c) < least || std::max(a, c) < 1.2f * std::min(a, c)) return 0;
    return a > c ? (x < 0 ? kVSwingL : kVSwingR) : (y > 0 ? kVSwingF : kVSwingB);
  }
  // key_now: the walking keys and the swing controls as kVSwing bits; dx, dy: the mouse since the last poll, y down
  uint32_t poll(bool wanted, float lx, float ly, float rx, float ry, uint32_t key_now, float dx, float dy) {
    const bool begins = wanted && !on;
    if (wanted != on) log_write(LogLevel::Info, "input: throw %s", wanted ? "wanted" : "over");
    on = wanted;
    if (!on) return 0;
    if (key_now & (key_now - 1)) {  // two keys: the one that is new
      const uint32_t fresh = key_now & ~keys.held;
      if (fresh && !(fresh & (fresh - 1)) && !begins) key_now = fresh;
      else if (!begins) key_now = keys.held;
    }
    uint32_t b = left.poll(way(lx, ly, 0.6f), begins) | right.poll(way(rx, ry, 0.6f), begins) | keys.poll(key_now, begins);
    if (begins) mx = my = 0, rest = 10;
    mx = mx * 0.85f + dx;  // a flick: many counts within a tenth of a second
    my = my * 0.85f + dy;
    if (rest) --rest;
    else if (const uint32_t m = way(mx, -my, 130.0f)) b |= m, rest = 45, mx = my = 0;
    if (b & (b - 1)) b &= 0u - b;  // one way at a time
    if (b) log_write(LogLevel::Info, "input: throws %s", b & kVSwingL ? "left" : b & kVSwingR ? "right" : b & kVSwingF ? "forwards" : "backwards");
    return b;
  }
};

// A dial or knob is in the hand: the game sets this flag of its motion object (SDA 0x8052AF00) when one is
// grabbed (0x80177FFC) and clears it when it is let go (0x80178528). Nothing else sets it.
}  // namespace
static uint32_t word_at(uint32_t a) {
  const uint8_t* p = host(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
static bool is_object(uint32_t a) { return (a >= 0x80000000u && a < 0x817F0000u) || (a >= 0x90000000u && a < 0x93FF0000u); }
bool dial_grabbed() {
  const uint32_t obj = word_at(sym::MotionObject);
  return is_object(obj) && *host(obj + 0x5139) == 1;
}
static bool memento_in_view() { return g_memento_tick && g_ticks - g_memento_tick < 15; }
// The phone's mode, 0 while it is away: the interface (SDA 0x8052BAD0) keeps the last PhoneModeChanged (0x800EB0A8).
bool phone_out() {
  const uint32_t ui = word_at(sym::UiObject);
  return is_object(ui) && word_at(ui + sym::UiPhoneMode) != 0;
}
void memento_shown() { g_memento_tick = g_ticks; }
void player_view(bool on) { g_view_tick = on ? g_ticks : 0; }
// SHSM_STICK_AIM=camera: while the player steers Harry, the right stick turns him and tilts the view, and the pointer stays
// in the middle of the picture. Menus, puzzles and the phone keep the pointer that the stick moves.
static bool stick_looks() {
  return g_stick_camera && g_view_tick && g_ticks - g_view_tick < 15 && g_turn_tick && g_ticks - g_turn_tick < 15 && !phone_out();
}
bool player_turns(float* yaw, float* tilt) {
  g_turn_tick = g_ticks;
  *yaw = g_turn_yaw;
  *tilt = g_turn_tilt;
  return g_stick_camera && (*yaw != 0 || *tilt != 0);
}
uint32_t throw_wanted() {
  g_throw_tick = g_ticks;
  return g_throw_ways;
}
int pull_side() { return g_pull_shown.load(std::memory_order_relaxed); }
bool pull_wanted(int side) {
  g_pull_tick = g_ticks;
  g_pull_side = side;
  static uint64_t said = 0;
  const uint64_t t = g_pulled_tick[side == 2];
  g_pull_shown = side;
  if (!t || g_ticks - t > 40) return false;  // for 0.4 s: a bit early, or in a moment the game does not take it
  if (said != t) log_write(LogLevel::Info, "input: pulls down the obstacle on the %s", side == 2 ? "right" : "left");
  said = t;
  return true;
}
namespace {

// What the right stick (x, y: -1..1) makes of the game's two values for looking about: how fast Harry turns (1: about 135
// degrees a second to the left) and how far the view is tilted (1: 35 degrees up, -1: 25 down). The pointer's place gives at
// most 1, but the game takes more, which makes up for the pointer: further up the light cannot follow. The view
// goes to the tilt it is given by itself, in kLag seconds to within a third. Given ahead by what it lags, it moves as the
// stick says and stands still when that is let go.
void look(float x, float y, bool on, bool keep) {
  constexpr float kDt = 0.01f, kLag = 0.32f, kFollow = 0.25f, kTiltSpeed = 80.0f, kUp = 45.0f, kDown = -45.0f;
  static float sx = 0, sy = 0, tilt = 0;  // tilt: degrees
  sx += ((on ? x : 0.0f) - sx) * kFollow;
  sy += ((on ? y : 0.0f) - sy) * kFollow;
  if (std::fabs(sx) < 0.002f) sx = 0;
  if (std::fabs(sy) < 0.002f) sy = 0;
  const float was = tilt;
  if (on || keep) tilt = std::clamp(tilt + sy * kTiltSpeed * kDt, kDown, kUp);
  else tilt = std::fabs(tilt) < 0.5f ? 0.0f : tilt * 0.95f;
  const float ahead = std::clamp(tilt + (tilt - was) / kDt * kLag, kDown - 30.0f, kUp + 30.0f);
  g_turn_yaw = -sx;
  g_turn_tilt = ahead >= 0 ? ahead / 35.0f : ahead / 25.0f;
}

// Tipping the remote's nose up (+) or down while a memento is looked at; back to level afterwards.
float tip_pose(float by, bool hold) {
  static float a = 0;
  if (hold) return a = std::clamp(a + by, -1.5f, 1.5f);
  return a = std::fabs(a) <= 0.08f ? 0.0f : a - std::copysign(0.08f, a);
}

// Turning the remote about its long axis: the angle follows while the input is held (rate) or by a given amount
// (turn, radians: the mouse, the wheel), stays while A is held (a grabbed dial or an object in the hand keeps its
// place) and springs back otherwise. The game adds up a dial's angle, from the mean of the last 0.25 s, so there
// the remote may go round and round, but not too fast.
float twist_pose(float rate, float turn, bool hold, bool dial) {
  constexpr float kDt = 0.01f, kRate = 2.8f, kMax = 2.9f, kPi = 3.14159265f;  // 160 degrees per second, up to 166 degrees
  constexpr float kFastest = 0.08f, kAhead = 1.0f;  // radians per poll; how much turning may wait
  static float a = 0, waiting = 0;
  waiting = hold ? std::clamp(waiting + turn, -kAhead, kAhead) : 0.0f;
  const float now = std::clamp(waiting, -kFastest, kFastest);
  waiting -= now;
  if (dial) return a = std::remainder(a + rate * kRate * kDt + now, 2 * kPi);
  if (rate != 0 || now != 0) a = std::clamp(a + rate * kRate * kDt + now, -kMax, kMax);
  else if (!hold) a = std::fabs(a) <= 3 * kRate * kDt ? 0.0f : a - std::copysign(3 * kRate * kDt, a);
  return a;
}
}  // namespace

// While a controller holds something (the pinch, A + B), turns a dial or shows a memento, the left stick is the hand:
// one thumb is on the button. Someone who walks while pressing keeps walking until the stick was back in the middle,
// and does not walk off after letting go before it was there again. True: the stick is taken from walking.
bool left_stick_is_hand(bool holds, bool sure, bool pushed) {
  static bool hand = false;
  if (holds && (sure || !pushed)) hand = true;
  else if (!holds && !pushed) hand = false;
  return hand;
}

// What a player without a keyboard needs besides the game's own buttons: clicking the left stick shows the
// controls (unless something is bound to it), Start + Back held for two seconds closes the game.
void pad_system(uint32_t w) {
  static uint32_t prev = ~0u;
  static uint64_t both_since = 0;
  static const bool ls_free = [] {
    for (int a = 0; a < kActions; ++a)
      if ((binding(a).pad[0] | binding(a).pad[1]) & kPadLS) return false;
    return true;
  }();
  if (ls_free && (w & ~prev & kPadLS)) controls_toggle();
  prev = w;
  constexpr uint32_t kBoth = kPadStart | kPadBack;
  if ((w & kBoth) != kBoth) both_since = 0;
  else if (!both_since) both_since = GetTickCount64();
  else if (GetTickCount64() >= both_since + 2000) {
    both_since = ~0ull >> 1;  // once
    g_quit_req = true;
  }
}

void input_init(bool devices) {
  if (const char* p = std::getenv("RECOMPLAUNCHER_PAD"))  // the controller that is plugged in: its pictures from the start
    g_last_device = !std::strcmp(p, "playstation") ? kDevicePlayStation : !std::strcmp(p, "xbox") ? kDeviceXbox : kDeviceKeyboard;
  g_devices = devices;
  g_t0 = std::chrono::steady_clock::now();
  if (const char* s = std::getenv("SHSM_PAD_SCRIPT")) parse_script(s);
  g_mouselook = devices;
  if (const char* m = std::getenv("SHSM_MOUSELOOK")) g_mouselook = devices && *m != '0';
  auto num = [](const char* n, float& v) {
    if (const char* e = std::getenv(n)) v = std::clamp(float(std::atof(e)), 0.1f, 10.0f);
  };
  num("SHSM_MOUSE_SENS", g_mouse_sens);
  num("SHSM_STICK_SENS", g_stick_sens);
  if (const char* e = std::getenv("SHSM_STICK_AIM")) g_stick_camera = !std::strcmp(e, "camera");
  if (const char* e = std::getenv("SHSM_INVERT_Y")) g_invert_y = *e == '1';
  binding(0);  // reads the overrides, logs them
  controls_set_device_probe(&last_device);
  if (devices) pads_init();
  log_write(LogLevel::Info, "input: %s; mouse sensitivity %.2f, stick %.2f%s; pad script with %zu items",
            devices ? "keyboard, mouse, Xbox and PlayStation controllers" : "scripts only (headless)", g_mouse_sens,
            g_stick_sens, g_invert_y ? ", inverted" : "", g_script.size());
}

void input_key(uint32_t vk, bool down) {
  vk &= 255;
  if (down && g_focused) used(kDeviceKeyboard);
  const uint64_t bit = 1ull << (vk & 63);
  if (down) g_keys[vk >> 6].fetch_or(bit);
  else g_keys[vk >> 6].fetch_and(~bit);
}
void input_mouse_button(int b, bool down) {
  if (down && g_focused) used(kDeviceKeyboard);
  if (down) g_mouse_buttons.fetch_or(1u << b);
  else g_mouse_buttons.fetch_and(~(1u << b));
}
void input_mouse_pos(float x, float y, bool inside) {
  std::lock_guard<std::mutex> lk(g_mouse_mutex);
  g_mouse_inside = inside;
  if (g_captured.load()) return;  // the hidden, confined cursor's position is no pointer (raw motion is)
  if (x != g_mouse_x || y != g_mouse_y) {
    g_mouse_moved = true;
    if (inside && g_focused) used(kDeviceKeyboard);
  }
  g_mouse_x = x;
  g_mouse_y = y;
}
void input_focus(bool f) {
  if (f != g_focused.load()) log_write(LogLevel::Info, "input: game window %s focus", f ? "has" : "lost");
  g_focused = f;
  if (f) {
    if (g_mouselook && !g_manual_release) g_cap_req = 1;
    return;
  }
  for (auto& k : g_keys) k = 0;
  g_mouse_buttons = 0;
}

int last_device() { return g_last_device.load(); }

bool input_mouselook_enabled() { return g_mouselook; }
void request_quit() { g_quit_req = true; }
bool input_take_quit_request() { return g_quit_req.exchange(false); }
int input_take_capture_request() { return g_cap_req.exchange(0); }
void input_set_captured(bool c, bool manual) {
  if (c != g_captured.load()) log_write(LogLevel::Info, "input: mouse %s", c ? "captured" : "released");
  g_captured = c;
  if (manual) g_manual_release = !c;  // F2: stays released until F2 again
  g_dx = 0;
  g_dy = 0;
}
void input_mouse_delta(int dx, int dy) {
  if ((dx || dy) && g_focused) used(kDeviceKeyboard);
  g_dx.fetch_add(dx);
  g_dy.fetch_add(dy);
}

void input_mouse_wheel(int delta) {
  if (g_focused) used(kDeviceKeyboard);
  g_wheel.fetch_add(delta);
}

void input_poll(RemoteState& st) {
  ++g_ticks;
  if (g_ticks % 5 == 0) live_commands(os::current_cpu());
  if (CPU* c = os::current_cpu(); c && g_ticks % 10 == 0) hint_texts(*c);
  if (CPU* c = os::current_cpu()) main_menu(*c);
  motion_trace();
  uint32_t b = 0;
  float ax[kAxes] = {};
  bool set[kAxes] = {};
  const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_t0).count();
  for (const auto& it : g_script) {
    if (t < it.t0 || t >= it.t1) continue;
    b |= it.buttons;
    if (it.axis >= 0) ax[it.axis] = it.value, set[it.axis] = true;
  }
  float sx = ax[kSx], sy = ax[kSy], rx = ax[kRx], ry = ax[kRy];
  float twist = float(((b & kVTwistR) ? 1 : 0) - ((b & kVTwistL) ? 1 : 0));
  if (set[kMx] || set[kMy]) g_dx.fetch_add(int(ax[kMx])), g_dy.fetch_add(int(ax[kMy]));

  if (set[kWheel]) g_wheel.fetch_add(int(ax[kWheel]));

  const bool throw_now = g_throw_tick && g_ticks - g_throw_tick < 15;
  float lsx = 0, lsy = 0, rsx = 0, rsy = 0;  // the controller's sticks, for a throw
  uint32_t walk = 0;                         // the walking keys, as the ways to throw
  if (g_pull_tick && g_ticks - g_pull_tick > 60) g_pull_shown = 0;

  if ((g_devices && g_focused) || g_test_keys || g_test_pad.connected) {
    // The phone's own menus go by the D-pad: with the phone out the arrow keys and the controller's D-pad are that,
    // and not what they are bound to.
    const bool phone = phone_out();
    // While an obstacle beside Harry can be pulled down, the input for its side does that and not what else it is bound
    // to, until it is let go; "action" stays, for a door or fence that is in reach as well.
    const int side = g_pull_tick && g_ticks - g_pull_tick < 15 ? g_pull_side : 0;
    const Binding& pull = binding(side == 2 ? kActPullRight : kActPullLeft);
    static uint32_t taken_key = 0, taken_pad = 0;
    if (taken_key && !input_down(taken_key)) taken_key = 0;
    bool pulls[2] = {};
    for (int i = 0; i < 2; ++i) {
      for (uint32_t k : binding(kActPullLeft + i).key) pulls[i] |= !phone && input_down(k);
      if (side && input_down(pull.key[i]) && !phone) taken_key = pull.key[i];
    }
    auto pressed = [&](uint32_t code) { return input_down(code) && !(phone && code >= VK_LEFT && code <= VK_DOWN); };
    for (int a = 0; a < kActions; ++a) {
      const Binding& bd = binding(a);
      const auto key_on = [&](uint32_t k) { return pressed(k) && (k != taken_key || a == kActAction); };
      if (!key_on(bd.key[0]) && !key_on(bd.key[1])) continue;
      b |= wii_bits(a);
      if (a == kActForward) sy += 1, walk |= kVSwingF;
      if (a == kActBackward) sy -= 1, walk |= kVSwingB;
      if (a == kActLeft) sx -= 1, walk |= kVSwingL;
      if (a == kActRight) sx += 1, walk |= kVSwingR;
      if (a == kActTwistLeft) twist -= 1;
      if (a == kActTwistRight) twist += 1;
    }
    if (key(VK_RETURN)) b |= kA;
    if (phone) b |= (key(VK_LEFT) ? kLeft : 0) | (key(VK_RIGHT) ? kRight : 0) | (key(VK_UP) ? kUp : 0) | (key(VK_DOWN) ? kDown : 0);
    PadState p = g_test_pad.connected ? g_test_pad : pads_read();
    if (p.connected) {
      uint32_t w = p.buttons;
      if (p.lt > 0.3f) w |= kPadLT;
      if (p.rt > 0.3f) w |= kPadRT;
      dead_zone(p.lx, p.ly, 0.22f);
      dead_zone(p.rx, p.ry, 0.20f);
      if (w || p.lx || p.ly || p.rx || p.ry) used(p.style == kStylePlayStation ? kDevicePlayStation : kDeviceXbox);
      pad_system(w);
      for (int i = 0; i < 2; ++i) {
        const Binding& bd = binding(kActPullLeft + i);
        pulls[i] |= (w & (bd.pad[0] | bd.pad[1])) != 0;
      }
      taken_pad &= w;
      if (side) taken_pad |= w & (pull.pad[0] | pull.pad[1]);
      w &= ~taken_pad | binding(kActAction).pad[0];
      uint32_t held = 0;  // without the right trigger, which then turns what is held instead of what it is bound to
      for (int a = 0; a < kActions; ++a)
        if (w & (binding(a).pad[0] | binding(a).pad[1]) & ~uint32_t(kPadRT)) held |= wii_bits(a);
      const bool pinch = (held & (kA | kB)) == (kA | kB);
      const bool hand = left_stick_is_hand(pinch || dial_grabbed() || memento_in_view(), !pinch || dial_grabbed(), p.lx || p.ly);
      const bool turn_it = pinch && hand && (w & kPadRT);
      if (turn_it) w &= ~uint32_t(kPadRT);
      for (int a = 0; a < kActions; ++a) {
        const Binding& bd = binding(a);
        if (w & (bd.pad[0] | bd.pad[1]) & ~(phone ? kPadLeft | kPadRight | kPadUp | kPadDown : 0u)) {
          b |= wii_bits(a);
          if (a == kActTwistLeft) twist -= 1;
          if (a == kActTwistRight) twist += 1;
        }
      }
      if (phone)
        b |= (w & kPadLeft ? kLeft : 0) | (w & kPadRight ? kRight : 0) | (w & kPadUp ? kUp : 0) | (w & kPadDown ? kDown : 0);
      if (w & kPadLB) {  // the motion button: the right stick swings both hands, the left one turns the remote
        if (std::fabs(p.rx) > 0.6f || std::fabs(p.ry) > 0.6f)
          b |= std::fabs(p.rx) > std::fabs(p.ry) ? (p.rx < 0 ? kVSwingL : kVSwingR) : (p.ry > 0 ? kVSwingF : kVSwingB);
        twist += p.lx;
      } else {
        lsx = p.lx, lsy = p.ly, rsx = p.rx, rsy = p.ry;
        rx = p.rx;
        ry = p.ry;
        if (!hand) {
          if (p.lx || p.ly) sx = p.lx, sy = p.ly;
        } else if (dial_grabbed() || turn_it) {
          twist += p.lx * (0.35f + 0.65f * std::fabs(p.lx));  // gentle near the middle, to set a dial exactly
        } else if (pinch || memento_in_view()) {
          rx = std::clamp(rx + p.lx, -1.0f, 1.0f);
          ry = std::clamp(ry + p.ly, -1.0f, 1.0f);
        }
      }
    }
    // A press counts once. The shake button and a swing to a side pull as well, whatever side it is on.
    static bool was_pull[2] = {}, was_shake = false;
    const bool shake = (b & (kVShake | kVSwingL | kVSwingR)) != 0;
    for (int i = 0; i < 2; ++i) {
      if ((pulls[i] && !was_pull[i]) || (shake && !was_shake)) g_pulled_tick[i] = g_ticks;
      was_pull[i] = pulls[i];
    }
    was_shake = shake;
  }

  {
    static Throws throws;
    float dx = 0, dy = 0;
    if (throw_now) dx = float(g_dx.exchange(0)) * g_mouse_sens, dy = float(g_dy.exchange(0)) * g_mouse_sens, rx = ry = 0;
    // A throw stays given for a moment: the game takes it only once the pursuer's leap is over.
    static uint32_t given = 0;
    static int left = 0;
    if (const uint32_t t = throws.poll(throw_now, lsx, lsy, rsx, rsy, walk | (b & kSwings), dx, dy)) given = t, left = 150;  // 1.5 s
    static bool was_shake = false;
    const bool shake = (b & kVShake) != 0;
    if (throw_now && shake && !was_shake) given |= kVShake, left = 150;
    was_shake = shake;
    if (!throw_now || !left) given = 0;
    else --left;
    g_throw_ways = (given & kVSwingB ? 1u : 0u) | (given & kVSwingF ? 2u : 0u) | (given & kVSwingL ? 4u : 0u) |
                   (given & kVSwingR ? 8u : 0u) | (given & kVShake ? 16u : 0u);
  }

  // With a dial in the hand the mouse and either stick turn it, and the pointer rests: the game lets go of the
  // dial as soon as the pointer leaves it. The wheel turns whatever is held, a dial or an object.
  const bool dial = dial_grabbed();
  static bool was_dial = false;
  if (dial != was_dial) log_write(LogLevel::Info, "input: dial %s", dial ? "grabbed" : "let go");
  was_dial = dial;
  float turn = float(g_wheel.exchange(0)) / 120.0f * 0.2618f;  // 15 degrees a notch
  if (dial) {
    turn += float(g_dx.exchange(0)) * 0.0045f * g_mouse_sens;  // a quarter turn in 350 counts
    g_dy = 0;
    twist += rx;
    rx = ry = 0;
    std::lock_guard<std::mutex> lk(g_mouse_mutex);
    g_mouse_moved = false;
  }

  // A memento turns and tips with the mouse or either stick, as if it were in the hand; the pointer rests.
  const bool memento = memento_in_view();
  static bool was_memento = false;
  if (memento != was_memento) log_write(LogLevel::Info, "input: memento %s", memento ? "in view" : "put away");
  was_memento = memento;
  float tip = 0;
  if (memento) {
    static float mx = 0.5f, my = 0.5f;
    float dx = float(g_dx.exchange(0)), dy = float(g_dy.exchange(0));
    if (!g_captured.load() && g_devices) {  // the cursor's own way across the picture
      std::lock_guard<std::mutex> lk(g_mouse_mutex);
      if (g_mouse_moved && g_mouse_inside) dx += (g_mouse_x - mx) * 1600.0f, dy += (g_mouse_y - my) * 900.0f, mx = g_mouse_x, my = g_mouse_y;
      g_mouse_moved = false;
    } else {
      mx = my = 0.5f;
    }
    turn += dx * 0.0045f * g_mouse_sens;
    tip = -dy * 0.0025f * g_mouse_sens + ry * 0.014f;
    twist += rx;
    rx = ry = 0;
  }

  const bool pointer_held = (b & (kA | kB)) == (kA | kB);  // the pinch: what is held follows the pointer
  // The pointer: the mouse moves it (raw motion while captured, the cursor's position otherwise), so does the
  // controller's right stick, and the left one while something is held. It stays where it was left, as a hand holding the remote would.
  {
    const float dx = float(g_dx.exchange(0)), dy = float(g_dy.exchange(0));
    constexpr float kPerCount = 1.0f / 1600.0f;  // picture widths per mouse count
    const float inv = g_invert_y ? -1.0f : 1.0f;
    if (!g_captured.load() && g_devices) {
      std::lock_guard<std::mutex> lk(g_mouse_mutex);
      if (g_mouse_moved && g_mouse_inside) g_ptr_x = g_mouse_x, g_ptr_y = g_mouse_y;
      g_mouse_moved = false;
    }
    g_ptr_x += dx * kPerCount * g_mouse_sens;
    g_ptr_y += dy * kPerCount * g_mouse_sens * (16.0f / 9.0f) * inv;
    auto curve = [](float v) { return v * (0.35f + 0.65f * std::fabs(v)); };
    if (rx || ry) g_ptr_by_stick = true;
    else if (dx || dy) g_ptr_by_stick = false;
    const bool looks = g_ptr_by_stick && stick_looks(), aims = looks && !pointer_held;
    auto push = [&](float v) { return std::clamp(curve(v) * g_stick_sens, -2.0f, 2.0f); };
    look(push(rx), push(ry) * inv, aims, looks);
    if (aims) {
      g_ptr_x += (0.5f - g_ptr_x) * 0.16f;  // from where it was, in about a tenth of a second
      g_ptr_y += (0.5f - g_ptr_y) * 0.16f;
    } else {
      g_ptr_x += curve(rx) * 0.011f * g_stick_sens;
      g_ptr_y -= curve(ry) * 0.016f * g_stick_sens * inv;
    }
    g_ptr_x = std::clamp(g_ptr_x, 0.0f, 1.0f);
    g_ptr_y = std::clamp(g_ptr_y, 0.0f, 1.0f);
  }
  float px = set[kPx] ? ax[kPx] : g_ptr_x, py = set[kPy] ? ax[kPy] : g_ptr_y;
  if (set[kPx]) g_ptr_x = std::clamp(px, 0.0f, 1.0f);
  if (set[kPy]) g_ptr_y = std::clamp(py, 0.0f, 1.0f);
  st.pointer_x = set[kRpx] ? ax[kRpx] : to_remote_x(px);
  st.pointer_y = set[kRpy] ? ax[kRpy] : to_remote_y(py);
  st.pointer_valid = true;

  static uint32_t last_b = 0;
  if (b != last_b) {
    static int n = 0;
    if (++n <= 200)  // the first 200 changes: enough to see what a live run sends
      log_write(LogLevel::Info, "input: buttons %04X%s%s motion %X", b & 0xFFFF, (b & kVC) ? " C" : "", (b & kVZ) ? " Z" : "", b >> 18);
    last_b = b;
  }
  st.buttons = uint16_t(b & 0xFFFF);
  st.c = b & kVC;
  st.z = b & kVZ;
  st.stick_x = stick_byte(sx);
  st.stick_y = stick_byte(sy);

  // Accelerometers. Rest is +1 g on Z; the twist turns gravity (and the IR dots, wiimote.cpp) about the
  // remote's long axis; swings and shakes add to it. The calibration's scales: 104 counts per g on the
  // remote, 204 on the Nunchuk.
  st.twist = twist_pose(std::clamp(-twist, -1.0f, 1.0f), -turn, (b & kA) || memento, dial);  // turned right, the left side is up: X reads +
  const float up = tip_pose(tip, memento), level = std::cos(up);
  st.push = 0;
  float hand[2] = {0, 0};
  constexpr float kSwingR = 3.2f, kSwingN = 2.0f;  // g at the peak
  static Swing swing;
  swing.poll(b, hand);
  const float wave = std::sin(float(g_ticks) * 0.314159f) * 2.4f;  // 5 Hz
  float r[3] = {-std::sin(st.twist) * level + kSwingR * hand[0] + ax[kAx], std::sin(up) + kSwingR * hand[1] + ax[kAy],
                std::cos(st.twist) * level + ax[kAz]};
  float n[3] = {kSwingN * hand[0] + ax[kNax], kSwingN * hand[1] + ax[kNay], 1.0f + ax[kNaz]};
  if (b & kVShake) r[0] += wave, r[2] += wave;
  if (b & kVNcShake) n[0] += wave, n[2] += wave;
  for (int i = 0; i < 3; ++i) {
    st.accel[i] = uint16_t(std::clamp(0x200 + int(std::lround(r[i] * 104.0f)), 0, 0x3FF));
    st.nc_accel[i] = uint16_t(std::clamp(0x200 + int(std::lround(n[i] * 204.0f)), 0, 0x3FF));
  }
}

}  // namespace shsm::input
