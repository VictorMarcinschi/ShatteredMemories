// The launcher (docs/LAUNCHER.md): a native window whose menus are drawn by Vulkan (vk_ui.cpp). It sets the game up
// from the player's own disc (prepare.cpp), changes settings.ini (core/settings.h) and the bindings
// (input/bindings.h), starts the game and shows again when it ends. The look is original: shapes and the
// backdrop are shaders, the text is Windows' own Bahnschrift made into a distance-field atlas at start-up.
//
//   ShatteredMemories                          the menu
//   ShatteredMemories --play [game options]    straight into the game (RecompLauncher's Play); its exit code
//   ShatteredMemories --prepare --game=DIR     set up without a window, progress on stdout (RecompLauncher's setup)
//   ShatteredMemories --preview DIR [--size WxH]   every page as PNG, offscreen
//   --user DIR                                 another user folder (settings, saves)
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "core/png.h"
#include "core/settings.h"
#include "font.h"
#include "game.h"
#include "input/bindings.h"
#include "input/pads.h"
#include "prepare.h"
#include "vk_ui.h"
#include "os/exit_codes.h"

namespace fs = std::filesystem;
namespace st = shsm::settings;
namespace in = shsm::input;

namespace fe {
namespace {

constexpr uint32_t rgba(int r, int g, int b, float a = 1.0f) {  // R G B A in memory order
  return uint32_t(r) | (uint32_t(g) << 8) | (uint32_t(b) << 16) | (uint32_t(std::clamp(a, 0.0f, 1.0f) * 255.0f + 0.5f) << 24);
}
uint32_t with_alpha(uint32_t c, float a) {
  const float ca = float(c >> 24) / 255.0f;
  return (c & 0x00FFFFFFu) | (uint32_t(std::clamp(ca * a, 0.0f, 1.0f) * 255.0f + 0.5f) << 24);
}
const uint32_t kIce = rgba(206, 226, 240), kText = rgba(214, 222, 230), kDim = rgba(138, 150, 162), kFaint = rgba(92, 102, 112),
               kLight = rgba(255, 244, 214), kRed = rgba(236, 108, 96), kPanel = rgba(10, 14, 20, 0.62f);
constexpr const char* kName = "Silent Hill: Shattered Memories";

// ---- drawing in layout units (1920 x 1080, centred and scaled into the window) ------------------
struct Canvas {
  std::vector<Vertex> q;
  const Font* font = nullptr;
  float s = 1.0f, ox = 0.0f, oy = 0.0f;
  float W = 1920.0f, H = 1080.0f;

  void quad(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1, uint32_t c,
            const float p[4], const float qq[4]) {
    Vertex v{};
    v.rgba = c;
    std::memcpy(v.p, p, sizeof v.p);
    std::memcpy(v.q, qq, sizeof v.q);
    v.x = x0, v.y = y0, v.u = u0, v.v = v0;
    q.push_back(v);
    v.x = x1, v.y = y0, v.u = u1, v.v = v0;
    q.push_back(v);
    v.x = x0, v.y = y1, v.u = u0, v.v = v1;
    q.push_back(v);
    v.x = x1, v.y = y1, v.u = u1, v.v = v1;
    q.push_back(v);
  }
  float X(float x) const { return ox + x * s; }
  float Y(float y) const { return oy + y * s; }

  void backdrop(float lx, float ly, float power) {  // the flashlight's spot in layout units
    const float p[4] = {2, X(lx), Y(ly), power}, z[4] = {0, 0, 0, 0};
    quad(0, 0, W, H, 0, 0, 1, 1, 0xFFFFFFFFu, p, z);
  }
  // panel with cut corners; border 0 = filled; inner = fill alpha inside a border
  void panel(float x, float y, float w, float h, uint32_t c, float chamfer = 0, float border = 0, float glow = 0,
             float inner = 0) {
    const float hw = w * 0.5f * s, hh = h * 0.5f * s, m = glow * 3.0f * s + 1.0f;
    const float cx = X(x) + hw, cy = Y(y) + hh;
    const float p[4] = {1, hw, hh, chamfer * s}, qq[4] = {border * s, glow * s, inner, 0};
    quad(cx - hw - m, cy - hh - m, cx + hw + m, cy + hh + m, -hw - m, -hh - m, hw + m, hh + m, c, p, qq);
  }
  void fade(float x, float y, float w, float h, uint32_t c, float fin = 0.2f, float fout = 0.2f, bool additive = false) {
    const float p[4] = {4, fin, fout, 0}, qq[4] = {additive ? 1.0f : 0.0f, 0, 0, 0};
    quad(X(x), Y(y), X(x + w), Y(y + h), 0, 0, 1, 1, c, p, qq);
  }
  void ring(float cx, float cy, float r, float thick, uint32_t c, float arc = 1, float rot = 0, float segs = 0,
            float gap = 0, float glow = 0) {
    const float R = (r + thick + glow * 3.0f) * s + 1.0f;
    const float p[4] = {3, r * s, thick * s, arc}, qq[4] = {rot, segs, gap, glow * s};
    quad(X(cx) - R, Y(cy) - R, X(cx) + R, Y(cy) + R, -R, -R, R, R, c, p, qq);
  }
  // text at the baseline; align 0 left, 1 centre, 2 right; returns the width in layout units
  float text(int face, const std::string& str, float x, float y, float size, uint32_t c, int align = 0,
             float tracking = 0, float glow = 0, float weight = 0) {
    const float w = font->measure(face, str, size, tracking);
    if (align == 1) x -= w * 0.5f;
    if (align == 2) x -= w;
    const float k = size / Font::kEm;
    const float p[4] = {0, k * s, weight * s, glow}, z[4] = {0, 0, 0, 0};
    float pen = x;
    for (size_t i = 0; i < str.size();) {
      const uint32_t cp = next_codepoint(str, &i);
      const Glyph& g = font->glyph(face, cp);
      if (g.valid && cp != ' ') {
        const float gx = pen + g.ox * k, gy = y + g.oy * k;
        quad(X(gx), Y(gy), X(gx + g.w * k), Y(gy + g.h * k), g.u0, g.v0, g.u1, g.v1, c, p, z);
      }
      pen += g.advance * k + tracking;
    }
    return w;
  }
  std::vector<std::string> wrap(int face, const std::string& str, float size, float maxw) const {
    std::vector<std::string> lines;
    std::string line, word;
    auto flush_word = [&]() {
      if (word.empty()) return;
      std::string t = line.empty() ? word : line + " " + word;
      if (!line.empty() && font->measure(face, t, size) > maxw) {
        lines.push_back(line);
        line = word;
      } else {
        line = t;
      }
      word.clear();
    };
    for (char ch : str) {
      if (ch == ' ') flush_word();
      else if (ch == '\n') {
        flush_word();
        lines.push_back(line);
        line.clear();
      } else word += ch;
    }
    flush_word();
    if (!line.empty()) lines.push_back(line);
    return lines;
  }
};

float approach(float cur, float target, float rate, float dt) { return target + (cur - target) * std::exp(-rate * dt); }

enum class Page { Home, Settings, Controls, Setup };
enum : int { kIdHome = 100, kIdSetting = 1000, kIdLess = 2000, kIdMore = 3000, kIdKey = 4000, kIdPad = 5000, kIdBack = 1, kIdReset = 2 };
struct Hit {
  float x, y, w, h;
  int id;
};

// "Mouse1|E" as the player reads it.
std::string pretty_key(const std::string& names) {
  std::string out;
  for (size_t b = 0; b <= names.size() && !names.empty();) {
    size_t e = names.find('|', b);
    if (e == std::string::npos) e = names.size();
    std::string n = names.substr(b, e - b);
    static const std::pair<const char*, const char*> kNice[] = {
        {"Mouse1", "Left mouse"}, {"Mouse2", "Right mouse"}, {"Mouse3", "Middle mouse"}, {"Mouse4", "Mouse 4"}, {"Mouse5", "Mouse 5"},
        {"LeftArrow", "Left arrow"}, {"RightArrow", "Right arrow"}, {"UpArrow", "Up arrow"}, {"DownArrow", "Down arrow"},
        {"PageUp", "Page Up"}, {"PageDown", "Page Down"}, {"CapsLock", "Caps Lock"}, {"none", "-"}};
    for (auto& [k, v] : kNice)
      if (n == k) n = v;
    out += (out.empty() ? "" : ", ") + n;
    b = e + 1;
  }
  return out;
}

struct App {
  Paths paths;
  st::Values values;
  Font font;
  VkUi vk;
  HWND hwnd = nullptr;
  bool no_save = false, fullscreen = false, want_quit = false;
  WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT)};

  Page page = Page::Home;
  int sel = 0, col = 0;
  int home_sel = 0;
  double time = 0, page_time = -10;
  int device = in::kStyleXbox;  // the pad's button names in the hints
  bool pad_used = false;
  float lx = 1250, ly = 420, tx = 1250, ty = 420;  // flashlight: now and where it goes
  bool mouse_light = false;
  std::string toast;
  uint32_t toast_color = 0;
  double toast_until = 0;
  std::vector<Hit> hits;
  float mouse_x = -1, mouse_y = -1;
  bool mouse_moved = false;
  int capture = 0;  // 1 a key, 2 a pad button for the action `sel`
  double capture_until = 0;
  uint32_t pad_prev = ~0u;
  int pad_dir = 0;
  double pad_repeat = 0;
  Launch running{};
  bool game_running = false;
  Setup setup;
  std::string pack;  // the HD texture pack chosen on the Set Up page
  bool preview_update = false;  // --preview: the pages as after an update

  // ---- values ----
  std::string value(const st::Setting& s) const {
    auto a = values.find(s.section);
    if (a != values.end())
      if (auto b = a->second.find(s.key); b != a->second.end()) return b->second;
    return s.def;
  }
  void save() {
    std::string err;
    if (!no_save && !st::save(paths.user + "/settings.ini", values, &err)) say(err, kRed);
  }
  void change(int i, int dir) {
    const st::Setting& s = st::table()[size_t(i)];
    std::string v = value(s);
    if (!std::strcmp(s.key, "hd_textures") && ready() && !no_save && GetFileAttributesW(wide(paths.root + "\\gamedata\\hd_textures.bin").c_str()) == INVALID_FILE_ATTRIBUTES) {
      if (!pick_archive(hwnd, "Your HD texture pack for Silent Hill: Shattered Memories", &pack)) return;
      values[s.section].erase(s.key);  // on
      save();
      go(Page::Setup);
      setup.start(paths, "", pack, {});
      return;
    }
    if (s.choices.empty()) {
      float f = std::clamp(std::strtof(v.c_str(), nullptr) + float(dir) * s.step, s.min, s.max);
      char b[32];
      std::snprintf(b, sizeof b, "%.2f", f);
      v = b;
    } else {
      const int n = int(s.choices.size());
      int c = 0;
      for (int k = 0; k < n; ++k)
        if (v == s.choices[size_t(k)].value) c = k;
      v = s.choices[size_t((c + dir + n) % n)].value;
    }
    values[s.section][s.key] = v;
    save();
  }
  std::string bound(int action, bool pad) const {
    const in::ActionInfo& a = in::action_info(action);
    auto s = values.find(pad ? "pad" : "keys");
    if (s != values.end())
      if (auto k = s->second.find(a.id); k != s->second.end()) return k->second;
    return pad ? a.pad : a.keys;
  }
  static bool pad_bindable(int action) { return *in::action_info(action).pad != 0; }
  void bind(int action, bool pad, const std::string& name) {
    const char* sec = pad ? "pad" : "keys";
    // the same input on another action goes away there: one input, one action
    for (int o = 0; o < in::kActions; ++o) {
      if (o == action || in::may_share(o, action)) continue;
      const std::string was = bound(o, pad);
      std::string left;
      for (size_t b = 0; b <= was.size() && !was.empty();) {
        size_t e = was.find('|', b);
        if (e == std::string::npos) e = was.size();
        if (was.substr(b, e - b) != name) left += (left.empty() ? "" : "|") + was.substr(b, e - b);
        b = e + 1;
      }
      if (left != was) {
        values[sec][in::action_info(o).id] = left.empty() ? "none" : left;
        say(std::string("\"") + in::action_info(o).label + "\" no longer uses " + pretty_key(name) + ".", kLight);
      }
    }
    values[sec][in::action_info(action).id] = name;
    save();
  }

  // ---- actions ----
  void say(const std::string& s, uint32_t c, double secs = 6) {
    toast = s;
    toast_color = c;
    toast_until = time + secs;
  }
  bool outdated() const { return preview_update || game_outdated(paths); }
  bool ready() const { return !preview_update && game_ready(paths); }
  // The icon set-up made from the player's disc, once it is there; until then the project's own.
  void disc_icon() {
    const std::wstring file = wide(paths.root + "/gamedata/icon.ico");
    const UINT dpi = GetDpiForWindow(hwnd);
    for (const auto& [kind, metric] : {std::pair{ICON_BIG, SM_CXICON}, std::pair{ICON_SMALL, SM_CXSMICON}}) {
      const int n = GetSystemMetricsForDpi(metric, dpi);
      if (HANDLE i = LoadImageW(nullptr, file.c_str(), IMAGE_ICON, n, n, LR_LOADFROMFILE)) SendMessageW(hwnd, WM_SETICON, WPARAM(kind), LPARAM(i));
    }
  }
  std::vector<std::string> home_items() const {
    return {ready() ? "Play" : outdated() ? "Update" : "Set Up", "Settings", "Controls", "Quit"};
  }
  void go(Page p) {
    if (page == Page::Home) home_sel = sel;
    page = p;
    sel = p == Page::Home ? home_sel : 0;
    col = 0;
    page_time = time;
    capture = 0;
    mouse_light = false;
  }
  int count() const {
    switch (page) {
      case Page::Home: return int(home_items().size());
      case Page::Settings: return int(st::table().size());
      case Page::Controls: return in::kActions;
      case Page::Setup: return setup.state == Setup::kIdle || setup.state == Setup::kFailed ? (outdated() ? 2 : 4) : 1;
      default: return 1;
    }
  }
  void move(int dy, int dx) {
    if (capture) return;
    mouse_light = false;
    if (dy) sel = (sel + dy + count()) % count();
    if (dx && page == Page::Settings) change(sel, dx);
    if (dx && page == Page::Setup) sel = std::clamp(sel + dx, 0, count() - 1);
    if (dx && page == Page::Controls) col = std::clamp(col + dx, 0, 1);
  }
  void activate() {
    if (capture) return;
    switch (page) {
      case Page::Home:
        if (sel == 0) ready() ? play() : go(Page::Setup);
        if (sel == 1) go(Page::Settings);
        if (sel == 2) go(Page::Controls);
        if (sel == 3) want_quit = true;
        break;
      case Page::Settings: change(sel, 1); break;
      case Page::Controls:
        if (col == 1 && !pad_bindable(sel)) say("The sticks do this on a controller.", kDim);
        else {
          capture = col + 1;
          capture_until = time + 5;
        }
        break;
      case Page::Setup:
        if (setup.state == Setup::kRunning) break;
        if (setup.state == Setup::kDone) go(Page::Home);
        else if (outdated()) {
          if (sel == 1) read_licences();
          else setup.start(paths, "", "", {true, true, true}), sel = 0;  // from the files kept; the page says what it accepts
        }
        else if (sel == 3) pick_archive(hwnd, "Your HD texture pack (optional)", &pack);
        else if (sel == 2) read_licences();
        else choose_disc(sel == 1);
        break;
    }
  }
  void back() {
    if (capture) return;
    if (page == Page::Home) sel = 3;
    else if (page == Page::Setup && setup.state == Setup::kRunning) say("Still setting up. Close the window to stop it.", kDim);
    else go(Page::Home);
  }
  void reset() {
    if (capture) return;
    if (page == Page::Settings) {
      for (const st::Setting& s : st::table()) values[s.section].erase(s.key);
      say("Every setting is back to its default.", kLight);
    } else if (page == Page::Controls) {
      values.erase("keys");
      values.erase("pad");
      say("Every control is back to its default.", kLight);
    } else return;
    save();
  }
  void play() {
    std::string err;
    if (!launch_game(paths, "", &running, &err)) {
      say(err, kRed, 10);
      return;
    }
    game_running = true;
  }
  void game_ended(DWORD code) {
    CloseHandle(running.process);
    game_running = false;
    if (code) say("The game stopped: " + exit_reason(running, code), kRed, 20);
  }
  void read_licences() {
    for (const wchar_t* url : kLicences) ShellExecuteW(hwnd, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
  }
  void choose_disc(bool folder) {
    std::string disc;
    if (folder ? pick_folder(hwnd, "The extracted DATA partition of your disc (the folder with sys and files)", &disc)
               : pick_disc_image(hwnd, "Your disc image of Silent Hill: Shattered Memories (Wii, Europe or USA)", &disc)) {
      setup.start(paths, disc, pack, {true, true, true});  // the page says so
      sel = 0;
    }
  }

  // ---- drawing ----
  void layout(Canvas& c, uint32_t w, uint32_t h) {
    c.W = float(w), c.H = float(h);
    c.s = std::min(float(w) / 1920.0f, float(h) / 1080.0f);
    c.ox = (float(w) - 1920.0f * c.s) * 0.5f;
    c.oy = (float(h) - 1080.0f * c.s) * 0.5f;
  }
  void light(float x, float y) {
    if (!mouse_light) tx = x, ty = y;
  }
  void hint(Canvas& c, float& x, const std::string& key, const std::string& label) {
    const float w = c.font->measure(0, key, 22) + 24;
    c.panel(x, 1000, w, 36, rgba(200, 214, 226, 0.55f), 4, 1.5f);
    c.text(0, key, x + w / 2, 1025, 22, kText, 1);
    x += w + 12;
    x += c.text(0, label, x, 1025, 22, kDim) + 40;
  }
  void hints(Canvas& c, std::initializer_list<std::array<const char*, 4>> list) {  // keyboard, Xbox, PlayStation, label
    float x = 160;
    for (const auto& h : list) {
      const char* k = pad_used ? h[device == in::kStylePlayStation ? 2 : 1] : h[0];
      if (*k) hint(c, x, k, h[3]);
    }
  }
  void header(Canvas& c, const char* title, float a) {
    c.text(1, title, 160, 150, 64, with_alpha(kIce, a), 0, 2);
    c.fade(160, 176, 1600, 2, rgba(206, 226, 240, 0.45f * a), 0.0f, 0.7f);
  }
  void draw_home(Canvas& c, float a) {
    c.text(1, "SILENT HILL", 160, 300, 46, with_alpha(kDim, a), 0, 18);
    c.text(1, "SHATTERED MEMORIES", 156, 392, 104, with_alpha(kIce, a), 0, 4);
    const auto items = home_items();
    for (int i = 0; i < int(items.size()); ++i) {
      const float y = 590 + float(i) * 76;
      const bool f = i == sel;
      if (f) {
        light(320, y - 12);
        c.fade(130, y - 46, 520, 64, rgba(255, 244, 214, 0.13f * a), 0.0f, 0.8f, true);
        c.panel(130, y - 46, 4, 64, with_alpha(kLight, a));
      }
      c.text(1, items[size_t(i)], 164, y, 46, with_alpha(f ? kLight : kDim, a), 0, 1);
      hits.push_back({130, y - 46, 520, 64, kIdHome + i});
    }
    if (!ready()) c.text(0, outdated() ? "This is a new version. The game has to be compiled again before you can play; your disc is not needed."
                                     : "The game is made on this PC from your own disc. Set it up once to play.", 164, 926, 26, with_alpha(kText, a));
    hints(c, {{"Enter", "A", "Cross", "Select"}, {"F11", "", "", "Fullscreen"}});
  }
  void draw_settings(Canvas& c, float a) {
    header(c, "Settings", a);
    const auto& t = st::table();
    float y = 226;
    int sections = 0;
    for (size_t i = 0; i < t.size(); ++i) sections += !i || std::strcmp(t[i].section, t[i - 1].section);
    // as far apart as they fit above the hints
    const float row = std::min(41.0f, (972 - y) / (float(t.size()) - 1 + 0.88f * float(sections))), k0 = row / 41, size = std::max(24.0f, 28 * k0);
    const float up = 29 * k0, tall = row - 1;
    std::string section;
    for (int i = 0; i < int(t.size()); ++i) {
      const st::Setting& s = t[size_t(i)];
      if (section != s.section) {
        section = s.section;
        c.text(0, section == "game" ? "GAME" : section == "video" ? "DISPLAY" : section == "sound" ? "SOUND" : "CONTROLS", 160, y + 1, 20, with_alpha(kFaint, a), 0, 4);
        y += 0.88f * row;
      }
      const bool f = i == sel;
      if (f) {
        light(960, y);
        c.fade(130, y - up, 1090, tall, rgba(255, 244, 214, 0.12f * a), 0.0f, 0.3f, true);
        c.panel(130, y - up, 4, tall, with_alpha(kLight, a));
      }
      c.text(0, s.label, 160, y, size, with_alpha(f ? kLight : kText, a));
      const std::string v = value(s);
      if (s.choices.empty()) {
        const float k = std::clamp((std::strtof(v.c_str(), nullptr) - s.min) / (s.max - s.min), 0.0f, 1.0f);
        c.panel(800, y - 12, 260, 5, with_alpha(kFaint, a), 2);
        c.panel(800, y - 12, 260 * k, 5, with_alpha(f ? kLight : kIce, a), 2);
        c.panel(794 + 260 * k, y - 19, 12, 19, with_alpha(f ? kLight : kIce, a), 3);
        c.text(0, v, 1084, y, 24, with_alpha(kDim, a));
      } else {
        std::string label = v;
        for (const st::Choice& ch : s.choices)
          if (v == ch.value) label = ch.label;
        c.text(0, label, 930, y, size, with_alpha(f ? kLight : kIce, a), 1);
      }
      if (f) {
        c.text(1, "<", 760, y, 30, with_alpha(kLight, a), 1);
        c.text(1, ">", 1160, y, 30, with_alpha(kLight, a), 1);
        c.panel(1290, 236, 470, 330, with_alpha(kPanel, a), 10);
        c.text(1, s.label, 1326, 292, 34, with_alpha(kIce, a));
        float hy = 340;
        for (const std::string& l : c.wrap(0, s.help, 25, 400)) c.text(0, l, 1326, hy, 25, with_alpha(kText, a)), hy += 35;
      }
      hits.push_back({130, y - up, 600, tall, kIdSetting + i});
      hits.push_back({730, y - up, 200, tall, kIdLess + i});
      hits.push_back({930, y - up, 290, tall, kIdMore + i});
      y += row;
    }
    hints(c, {{"Left / Right", "D-pad", "D-pad", "Change"}, {"R", "Y", "Triangle", "Defaults"}, {"Esc", "B", "Circle", "Back"}});
  }
  void draw_controls(Canvas& c, float a) {
    header(c, "Controls", a);
    const float kx = 760, px = 1290;
    c.text(0, "KEYBOARD AND MOUSE", kx, 222, 20, with_alpha(kFaint, a), 0, 3);
    c.text(0, device == in::kStylePlayStation ? "PLAYSTATION CONTROLLER" : "XBOX CONTROLLER", px, 222, 20, with_alpha(kFaint, a), 0, 3);
    for (int i = 0; i < in::kActions; ++i) {
      const float y = 255 + float(i) * 27.9f;
      const bool f = i == sel;
      if (f) {
        const float cx = col ? px : kx;
        light(cx + 120, y);
        c.fade(130, y - 21, 1630, 28, rgba(255, 244, 214, 0.08f * a), 0.0f, 0.3f, true);
        c.panel(cx - 14, y - 22, 450, 29, with_alpha(kLight, a), 4, 1.5f, 0, capture ? 0.18f : 0.05f);
      }
      c.text(0, in::action_info(i).label, 160, y, 22, with_alpha(f ? kLight : kText, a));
      std::string k = pretty_key(bound(i, false)), p;
      if (pad_bindable(i)) {
        const std::string raw = bound(i, true);
        for (size_t b = 0; b <= raw.size();) {
          size_t e = std::min(raw.find('|', b), raw.size());
          const uint32_t bit = in::pad_code(raw.substr(b, e - b));
          p += (p.empty() ? "" : ", ") + (bit ? in::pad_name(bit, device) : std::string("-"));
          b = e + 1;
        }
      } else if (i <= in::kActRight) p = "Left stick";
      else p = "Hold " + in::pad_name(in::kPadLB, device) + (i >= in::kActTwistLeft ? " + left stick" : " + right stick");
      if (f && capture == 1) k = "Press a key or mouse button...";
      if (f && capture == 2) p = "Press a controller button...";
      c.text(0, k, kx, y, 22, with_alpha(f && !col ? kLight : kIce, a));
      c.text(0, p, px, y, 22, with_alpha(!pad_bindable(i) ? kFaint : f && col ? kLight : kIce, a));
      hits.push_back({130, y - 21, kx - 150, 28, kIdKey + i});
      hits.push_back({kx - 14, y - 21, 510, 28, kIdKey + i});
      hits.push_back({px - 14, y - 21, 470, 28, kIdPad + i});
    }
    hints(c, {{"Enter", "A", "Cross", "Change"}, {"R", "Y", "Triangle", "Defaults"}, {"Esc", "B", "Circle", "Back"}});
  }
  void draw_setup(Canvas& c, float a) {
    const bool update = outdated();
    header(c, update ? "Update" : "Set Up", a);
    light(1100, 480);
    float y = 260;
    auto para = [&](const std::string& s, uint32_t col_) {
      for (const std::string& l : c.wrap(0, s, 28, 1150)) c.text(0, l, 160, y, 28, with_alpha(col_, a)), y += 40;
      y += 18;
    };
    auto buttons = [&](std::initializer_list<const char*> labels) {
      int i = 0;
      for (const char* label : labels) {
        const float x = 150 + float(i) * 390;
        const uint32_t col_ = with_alpha(i == sel ? kLight : kDim, a);
        c.panel(x, y, 370, 66, col_, 6, 2, 0, i == sel ? 0.10f : 0.0f);
        c.text(1, label, x + 185, y + 44, 32, col_, 1);
        hits.push_back({x, y, 370, 66, kIdHome + i++});
      }
      y += 110;
    };
    if (update && (setup.state == Setup::kIdle || setup.state == Setup::kFailed)) {
      para("This is a new version, but the game on this PC was compiled by an older one. It has to be compiled again to get the changes and the new settings.", kText);
      para("Your disc is not needed, and your saves and settings stay. The set-up may download Microsoft's compiler and SDK (130 MB) into the game's folder. "
           "Updating accepts Microsoft's licences.", kText);
      if (setup.state == Setup::kFailed) para(setup.text, kRed);
      buttons({"Update now", "Read the licences"});
    } else if (setup.state == Setup::kIdle || setup.state == Setup::kFailed) {
      para("This program contains nothing from the game. It turns your own copy into a Windows program, on this PC, once.", kText);
      para("You need the European or the American disc of the Wii game (SHLPA4, R5WEA4): a disc image (ISO, RVZ, WBFS), or the folder of its extracted Data Partition.", kText);
      para("The game is compiled on this PC. The set-up downloads what is missing into the game's folder: Microsoft's compiler and SDK "
           "(130 MB) and Dolphin's disc tool (20 MB). Nothing is installed in Windows. Choosing your disc accepts Microsoft's licences.", kText);
      if (setup.state == Setup::kFailed) para(setup.text, kRed);
      buttons({"Choose disc image", "Choose folder", "Read the licences", "HD texture pack..."});
      para(pack.empty() ? "Optional: your own HD texture pack for the Wii version, made for Dolphin (.rar, .zip, .7z). Choose it first." : "HD textures: " + pack, kDim);
    } else {
      para(setup.state == Setup::kDone ? "Everything is ready." : setup.text, kText);
      c.panel(160, y, 1150, 14, with_alpha(kFaint, a), 4, 1.5f);
      c.panel(160, y, std::max(14.0f, 1150 * setup.progress), 14, with_alpha(kLight, a), 4);
      y += 70;
      if (setup.state == Setup::kRunning) para("Most of the time goes into compiling. You can leave this window open and do something else.", kDim);
    }
    hints(c, {{"Enter", "A", "Cross", setup.state == Setup::kDone ? "Continue" : "Select"}, {"Esc", "B", "Circle", "Back"}});
  }
  void draw(Canvas& c) {
    hits.clear();
    c.backdrop(lx, ly, 1.0f);
    const float a = std::clamp(float(time - page_time) * 5.0f, 0.0f, 1.0f);
    if (page == Page::Home) draw_home(c, a);
    if (page == Page::Settings) draw_settings(c, a);
    if (page == Page::Controls) draw_controls(c, a);
    if (page == Page::Setup) draw_setup(c, a);
    if (time < toast_until) {
      const float ta = std::clamp(float(toast_until - time) * 2.0f, 0.0f, 1.0f);
      const auto lines = c.wrap(0, toast, 24, 1100);
      float y = 984 - 32 * float(lines.size());
      c.panel(140, y - 34, 1160, 32 * float(lines.size()) + 24, rgba(6, 8, 12, 0.90f * ta), 6);
      for (const auto& l : lines) c.text(0, l, 160, y, 24, with_alpha(toast_color, ta)), y += 32;
    }
  }
  void update(double dt) {
    time += dt;
    lx = approach(lx, tx, 5, float(dt));
    ly = approach(ly, ty, 5, float(dt));
    if (capture && time > capture_until) capture = 0;
    if (setup.poll() && setup.state == Setup::kDone) say("The game is ready to play.", kLight), disc_icon();
  }

  // ---- mouse ----
  void to_layout(const Canvas& c, float mx, float my, float* x, float* y) const {
    *x = (mx - c.ox) / c.s;
    *y = (my - c.oy) / c.s;
  }
  int hit(float x, float y) const {
    for (const Hit& h : hits)
      if (x >= h.x && x < h.x + h.w && y >= h.y && y < h.y + h.h) return h.id;
    return 0;
  }
  void hover(float x, float y) {
    mouse_light = true;
    pad_used = false;
    tx = x, ty = y;
    if (capture) return;
    const int id = hit(x, y);
    if (id >= kIdPad) sel = id - kIdPad, col = 1;
    else if (id >= kIdKey) sel = id - kIdKey, col = 0;
    else if (id >= kIdSetting) sel = id % 1000;
    else if (id >= kIdHome && (page == Page::Home || page == Page::Setup)) sel = id - kIdHome;
  }
  void click(float x, float y) {
    const int id = hit(x, y);
    if (!id) return;
    if (id >= kIdLess && id < kIdMore) return change(id - kIdLess, -1);
    if (id >= kIdMore && id < kIdKey) return change(id - kIdMore, 1);
    hover(x, y);
    activate();
  }
};

App* g_app = nullptr;
Canvas g_canvas;

void toggle_fullscreen(App& app) {
  HWND h = app.hwnd;
  const LONG style = GetWindowLongW(h, GWL_STYLE);
  if (!app.fullscreen) {
    GetWindowPlacement(h, &app.placement);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi);
    SetWindowLongW(h, GWL_STYLE, (style & ~WS_OVERLAPPEDWINDOW) | WS_POPUP);
    SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                 mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  } else {
    SetWindowLongW(h, GWL_STYLE, (style & ~WS_POPUP) | WS_OVERLAPPEDWINDOW);
    SetWindowPlacement(h, &app.placement);
    SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  }
  app.fullscreen = !app.fullscreen;
  app.values["launcher"]["fullscreen"] = app.fullscreen ? "1" : "0";
  app.save();
}

void captured_key(App& app, uint32_t code) {
  const std::string n = in::key_name(code);
  if (!in::key_code(n)) return;  // a key without a name in settings.ini
  app.capture = 0;
  app.bind(app.sel, false, n);
}

LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  App* app = g_app;
  if (!app) return DefWindowProcW(hwnd, msg, wp, lp);
  const float mx = float(short(LOWORD(lp))), my = float(short(HIWORD(lp)));
  switch (msg) {
    case WM_SIZE:
      if (wp != SIZE_MINIMIZED) app->vk.resize(LOWORD(lp), HIWORD(lp));
      return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      const bool alt = (lp >> 29) & 1, repeat = (lp >> 30) & 1;
      if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;
      if (app->capture == 1) {
        if (!repeat) captured_key(*app, uint32_t(wp));
        return 0;
      }
      app->pad_used = false;
      if (wp == VK_F11 || (alt && wp == VK_RETURN)) {
        if (!repeat) toggle_fullscreen(*app);
        return 0;
      }
      switch (wp) {
        case VK_UP: app->move(-1, 0); break;
        case VK_DOWN: app->move(1, 0); break;
        case VK_LEFT: app->move(0, -1); break;
        case VK_RIGHT: app->move(0, 1); break;
        case VK_TAB: app->move((GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1, 0); break;
        case VK_RETURN:
        case VK_SPACE: if (!repeat) app->activate(); break;
        case VK_ESCAPE:
        case VK_BACK: if (!repeat) app->back(); break;
        case 'R': if (!repeat) app->reset(); break;
        default: break;
      }
      return 0;
    }
    case WM_MOUSEMOVE:
      if (mx != app->mouse_x || my != app->mouse_y) app->mouse_moved = app->mouse_x >= 0;
      app->mouse_x = mx, app->mouse_y = my;
      return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN: {
      if (app->capture == 1) {
        captured_key(*app, in::kMouseBase + (msg == WM_LBUTTONDOWN ? 0 : msg == WM_RBUTTONDOWN ? 1 : msg == WM_MBUTTONDOWN ? 2
                                                                       : HIWORD(wp) == XBUTTON1 ? 3 : 4));
        return 0;
      }
      float x, y;
      app->to_layout(g_canvas, mx, my, &x, &y);
      if (msg == WM_LBUTTONDOWN) app->click(x, y);
      if (msg == WM_RBUTTONDOWN) app->back();
      return 0;
    }
    case WM_CLOSE: app->want_quit = true; return 0;
    default: break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void poll_pad(App& app) {
  const in::PadState s = in::pads_read();
  if (!s.connected) {
    app.pad_prev = 0;
    return;
  }
  uint32_t b = s.buttons;
  if (s.lt > 0.5f) b |= in::kPadLT;
  if (s.rt > 0.5f) b |= in::kPadRT;
  const uint32_t pressed = b & ~app.pad_prev;
  app.pad_prev = b;
  if (pressed) app.device = s.style, app.pad_used = true;
  if (app.capture == 2) {
    if (pressed) {
      app.capture = 0;
      app.bind(app.sel, true, in::pad_name(pressed & (~pressed + 1), 0));
    }
    return;
  }
  if (app.capture) return;
  if (pressed & in::kPadA) app.activate();
  if (pressed & in::kPadB) app.back();
  if (pressed & in::kPadY) app.reset();
  if ((pressed & in::kPadStart) && app.page == Page::Home) app.activate();
  int dir = 0;
  if ((b & in::kPadUp) || s.ly > 0.5f) dir = 1;
  else if ((b & in::kPadDown) || s.ly < -0.5f) dir = 2;
  else if ((b & in::kPadLeft) || s.lx < -0.5f) dir = 3;
  else if ((b & in::kPadRight) || s.lx > 0.5f) dir = 4;
  const bool fresh = dir && dir != app.pad_dir;
  if (fresh || (dir && app.time >= app.pad_repeat)) {
    app.pad_repeat = app.time + (fresh ? 0.38 : 0.09);
    app.pad_used = true;
    app.device = s.style;
    app.move(dir == 1 ? -1 : dir == 2 ? 1 : 0, dir == 3 ? -1 : dir == 4 ? 1 : 0);
  }
  app.pad_dir = dir;
}

void render_frame(App& app) {
  g_canvas.q.clear();
  g_canvas.font = &app.font;
  app.layout(g_canvas, app.vk.width(), app.vk.height());
  app.draw(g_canvas);
  FrameParams fp;
  fp.time = float(app.time);
  fp.scale = g_canvas.s;
  app.vk.draw(g_canvas.q, fp);
}

int previews(App& app, const std::string& dir) {
  std::error_code ec;
  fs::create_directories(fs::path(wide(dir)), ec);
  int bad = 0;
  auto shot = [&](const char* name) {
    for (int i = 0; i < 90; ++i) app.update(1.0 / 60);
    render_frame(app);
    std::vector<uint32_t> px;
    const std::string p = dir + "/" + name + ".png";
    const bool ok = app.vk.read_back(&px) && shsm::write_png_rgba(p.c_str(), app.vk.width(), app.vk.height(), px.data());
    std::printf("%s %s\n", ok ? "wrote" : "FAILED", p.c_str());
    bad += !ok;
  };
  shot("home");
  app.go(Page::Settings);
  shot("settings");
  app.pad_used = true;
  while (app.sel + 1 < int(st::table().size()) && !st::table()[size_t(app.sel)].choices.empty()) ++app.sel;
  shot("settings_slider_xbox");
  app.go(Page::Controls);
  shot("controls_xbox");
  app.device = in::kStylePlayStation, app.sel = 6, app.col = 1;
  app.capture = 2, app.capture_until = 1e9;
  shot("controls_playstation_capture");
  app.capture = 0;
  app.bind(in::kActRun, false, "F");  // takes F from the flashlight
  app.pad_used = false;
  shot("controls_rebound");
  if (app.bound(in::kActFlashlight, false) != "none" || app.bound(in::kActRun, false) != "F") ++bad, std::printf("FAILED rebinding\n");
  app.go(Page::Setup);
  shot("setup");
  app.setup.state = Setup::kRunning, app.setup.text = "Compiling the game: 412 of 640 files", app.setup.progress = 0.62f;
  shot("setup_running");
  app.setup.state = Setup::kFailed, app.setup.text = "This is the disc RSBE01. The game needs the European (SHLPA4) or the American disc (R5WEA4) of Silent Hill: Shattered Memories for the Wii.";
  shot("setup_failed");
  app.preview_update = true, app.setup.state = Setup::kIdle;
  app.go(Page::Home);
  shot("home_update");
  app.go(Page::Setup);
  shot("setup_update");
  return bad ? 1 : 0;
}

}  // namespace
}  // namespace fe

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
  using namespace fe;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  App app;
  std::string preview, game, textures, extra, user;
  uint32_t pw = 1920, ph = 1080;
  bool prepare = false, play = false;
  Accepted accepted;
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; i < argc; ++i) {
    const std::string a = utf8(argv[i]);
    auto next = [&]() { return i + 1 < argc ? utf8(argv[++i]) : std::string(); };
    if (a == "--prepare") prepare = true;
    else if (a == "--play") play = true;
    else if (a == "--accept-msvc-license") accepted.msvc = true;
    else if (a == "--accept-sdk-license") accepted.sdk = true;
    else if (a == "--fetch-dolphin-tool") accepted.dolphin = true;
    else if (a.rfind("--game=", 0) == 0) game = a.substr(7);
    else if (a.rfind("--textures=", 0) == 0) textures = a.substr(11);
    else if (a == "--user") user = next();
    else if (a == "--preview") preview = next();
    else if (a == "--size") std::sscanf(next().c_str(), "%ux%u", &pw, &ph);
    else extra += " \"" + a + "\"";  // the game's own options
  }
  LocalFree(argv);
  app.paths = find_paths(user);
  if (prepare) return run_prepare(app.paths, game, textures, accepted);
  wchar_t rl[8] = {};
  if (GetEnvironmentVariableW(L"RECOMPLAUNCHER", rl, 8) && preview.empty()) play = true;  // it has its own menus
  if (play) {
    std::string err;
    Launch l;
    if (game_outdated(app.paths)) {
      forget_ready(app.paths);
      return kExitOutdated;
    }
    if (!game_ready(app.paths)) return kExitNotBuilt;
    if (!launch_game(app.paths, extra, &l, &err)) {
      MessageBoxW(nullptr, wide(err).c_str(), wide(kName).c_str(), MB_ICONERROR);
      return kExitCannotStart;
    }
    AllowSetForegroundWindow(l.pid);
    WaitForSingleObject(l.process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(l.process, &code);
    return code == shsm::exit_code::kToDesktop ? 0 : int(code);
  }

  g_app = &app;
  st::load(app.paths.user + "/settings.ini", &app.values);
  std::string err;
  if (!app.font.build(&err)) {
    MessageBoxW(nullptr, wide("Font: " + err).c_str(), wide(kName).c_str(), MB_ICONERROR);
    return 1;
  }
  auto vulkan = [&](HWND h, uint32_t w, uint32_t hh) {
    return app.vk.init(h, w, hh, &err) && app.vk.upload_font(app.font.atlas().data(), app.font.atlas_w(), app.font.atlas_h(), &err);
  };
  if (!preview.empty()) {
    app.no_save = true;
    if (!vulkan(nullptr, pw, ph)) {
      std::fprintf(stderr, "Vulkan: %s\n", err.c_str());
      return 1;
    }
    const int rc = previews(app, preview);
    app.vk.shutdown();
    std::fflush(nullptr);
    return rc;
  }

  // one window: 1600 x 900 in the middle of the screen, or fullscreen
  WNDCLASSEXW wc{sizeof wc};
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = wndproc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
  wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
  wc.lpszClassName = L"ShatteredMemoriesMenu";
  wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
  RegisterClassExW(&wc);
  RECT work;
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const UINT dpi = GetDpiForSystem();
  RECT r{0, 0, std::min<int>(MulDiv(1600, int(dpi), 96), (work.right - work.left) * 9 / 10),
         std::min<int>(MulDiv(900, int(dpi), 96), (work.bottom - work.top) * 9 / 10)};
  AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
  const int ww = r.right - r.left, wh = r.bottom - r.top;
  app.hwnd = CreateWindowExW(0, wc.lpszClassName, wide(kName).c_str(), WS_OVERLAPPEDWINDOW, work.left + (work.right - work.left - ww) / 2,
                             work.top + (work.bottom - work.top - wh) / 2, ww, wh, nullptr, nullptr, inst, nullptr);
  RECT cr;
  GetClientRect(app.hwnd, &cr);
  if (!vulkan(app.hwnd, uint32_t(cr.right), uint32_t(cr.bottom))) {
    MessageBoxW(app.hwnd, wide("Vulkan: " + err).c_str(), wide(kName).c_str(), MB_ICONERROR);
    return 1;
  }
  app.disc_icon();
  in::pads_init();
  ShowWindow(app.hwnd, SW_SHOW);
  if (app.values["launcher"]["fullscreen"] == "1") toggle_fullscreen(app);

  LARGE_INTEGER freq, prev, now;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&prev);
  MSG m;
  while (!app.want_quit) {
    while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
      if (m.message == WM_QUIT) app.want_quit = true;
      TranslateMessage(&m);
      DispatchMessageW(&m);
    }
    if (app.want_quit) break;
    if (app.game_running) {  // hidden while the game runs
      AllowSetForegroundWindow(app.running.pid);
      ShowWindow(app.hwnd, SW_HIDE);
      while (MsgWaitForMultipleObjects(1, &app.running.process, FALSE, INFINITE, QS_ALLINPUT) != WAIT_OBJECT_0)
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
          TranslateMessage(&m);
          DispatchMessageW(&m);
        }
      DWORD code = 0;
      GetExitCodeProcess(app.running.process, &code);
      if (code == shsm::exit_code::kToDesktop) break;  // the player is done here too
      app.game_ended(code);
      app.pad_prev = ~0u;  // a button still held from the game is not a press here
      ShowWindow(app.hwnd, SW_SHOW);
      SetForegroundWindow(app.hwnd);
      QueryPerformanceCounter(&prev);
      continue;
    }
    if (IsIconic(app.hwnd) && app.setup.state != Setup::kRunning) {
      WaitMessage();
      QueryPerformanceCounter(&prev);
      continue;
    }
    QueryPerformanceCounter(&now);
    const double dt = std::min(0.1, double(now.QuadPart - prev.QuadPart) / double(freq.QuadPart));
    prev = now;
    if (GetForegroundWindow() == app.hwnd) poll_pad(app);
    if (app.mouse_moved) {
      app.mouse_moved = false;
      float x, y;
      app.to_layout(g_canvas, app.mouse_x, app.mouse_y, &x, &y);
      app.hover(x, y);
    }
    app.update(dt);
    if (IsIconic(app.hwnd)) Sleep(50);
    else render_frame(app);
  }
  app.setup.stop();
  in::pads_shutdown();
  app.vk.shutdown();
  DestroyWindow(app.hwnd);
  return 0;
}
