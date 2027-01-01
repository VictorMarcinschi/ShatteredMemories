// The settings table and settings.ini (settings.h).
#include "core/settings.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace shsm::settings {

const std::vector<Setting>& table() {
  static const std::vector<Choice> kOnOff = {{"1", "On", "1"}, {"0", "Off", "0"}};
  static const std::vector<Choice> kOffOn = {{"0", "Off", "0"}, {"1", "On", "1"}};
  static const std::vector<Setting> t = {
      {"game", "language", "SHSM_LANGUAGE", "Language", "The language of the game's texts and menus, from your disc. The American disc has English, French and Spanish only. It changes the next time the game starts.", "en",
       {{"en", "English", "1"}, {"de", "Deutsch", "2"}, {"fr", "Français", "3"}, {"es", "Español", "4"}, {"it", "Italiano", "5"}}},
      {"video", "resolution", "SHSM_RES_SCALE", "Resolution",
       "What the game is drawn at. The Wii drew 640 x 480; Match Display follows your monitor, up to 4K, and starts lower the next time if your graphics card was too slow.", "auto",
       {{"auto", "Match Display", "auto"}, {"native", "Wii (480 lines)", "1"}, {"720p", "720p", "720p"}, {"1080p", "1080p", "1080p"},
        {"1440p", "1440p", "1440p"}, {"4k", "4K", "4k"}}},
      {"video", "fps", "SHSM_FPS", "Frame Rate",
       "The game measures time itself, so a higher rate is smoother and not faster. The Wii's is 60.", "60",
       {{"60", "60", "60"}, {"75", "75", "75"}, {"90", "90", "90"}, {"120", "120", "120"}, {"144", "144", "144"}, {"165", "165", "165"},
        {"240", "240", "240"}}},
      {"video", "fullscreen", "SHSM_FULLSCREEN", "Fullscreen", "Fills the screen without a border. F11 or Alt+Enter switches while you play.",
       "1", kOnOff},
      {"video", "smaa", "SHSM_SMAA", "Edge Smoothing", "Smooths jagged edges in the picture (SMAA). F3 switches it while you play.", "0", kOnOff},
      {"video", "aniso", "SHSM_ANISO", "Texture Filtering",
       "Keeps floors and walls sharp where you look along them. The Wii's own filtering is Original.", "0",
       {{"0", "Original", "0"}, {"4", "4x", "4"}, {"8", "8x", "8"}, {"16", "16x", "16"}}},
      {"video", "hd_textures", "SHSM_HD_TEXTURES", "HD Textures",
       "Draws the textures of your own HD texture pack. Without one it changes nothing.", "1", kOnOff},
      {"video", "sharpen", "SHSM_SHARPEN", "Sharper Scaling",
       "A sharper filter where the drawn picture and your screen differ in size. F4 switches it while you play.", "0",
       {{"0", "Off", "0"}, {"1", "On", "30"}}},
      {"video", "fov", "SHSM_FOV", "Field of View", "How much the camera behind Harry shows from left to right in the first streets; some places are a little wider. Cutscenes and puzzles keep theirs.", "80",
       {{"80", "Original (80°)", ""}, {"85", "85°", "85"}, {"90", "90°", "90"}, {"95", "95°", "95"}, {"100", "100°", "100"}, {"105", "105°", "105"},
        {"110", "110°", "110"}}},
      {"video", "hdr", "SHSM_HDR", "HDR", "Brighter lights on an HDR screen. Needs HDR switched on in Windows; without it the picture stays as it is.", "0", kOffOn},
      {"video", "hdr_white", "SHSM_HDR_WHITE", "HDR Brightness", "How bright the picture as a whole is with HDR, in nits.", "200",
       {{"100", "100", "100"}, {"150", "150", "150"}, {"200", "200", "200"}, {"250", "250", "250"}, {"300", "300", "300"}, {"400", "400", "400"}}},
      {"video", "hdr_peak", "SHSM_HDR_PEAK", "HDR Highlights", "How bright the brightest spots get with HDR, in nits. Not more than your screen can show.", "600",
       {{"400", "400", "400"}, {"600", "600", "600"}, {"800", "800", "800"}, {"1000", "1000", "1000"}, {"1500", "1500", "1500"}}},
      {"video", "crosshair_size", "SHSM_CROSSHAIR_SIZE", "Crosshair Size", "The circle in the middle of the flashlight's light.", "100",
       {{"100", "Original", ""}, {"75", "75 %", "75"}, {"50", "50 %", "50"}, {"35", "35 %", "35"}}},
      {"video", "hide_crosshair", "SHSM_HIDE_CROSSHAIR", "Hide Crosshair", "Takes away the circle in the middle of the flashlight's light.", "0", kOffOn},
      {"video", "hide_eye", "SHSM_HIDE_EYE", "Hide Eye Icon", "Takes away the eye that shows where you can look closer.", "0", kOffOn},
      {"video", "hide_bars", "SHSM_HIDE_BARS", "Hide Black Bars", "Shows the whole picture in cutscenes. The bars may have covered things at its edges that were not meant to be seen.", "0", kOffOn},
      {"sound", "mute", "SHSM_MUTE", "Sound", "Off closes the sound device altogether.", "0", {{"0", "On", ""}, {"1", "Off", "1"}}},
      {"sound", "delay", "SHSM_SOUND_DELAY", "Cutscene Sound Delay",
       "Cutscenes wait for the delay Windows measures for your device. More if lips move too early, less if they move too late.", "0",
       {{"-200", "200 ms less", "-200"}, {"-150", "150 ms less", "-150"}, {"-100", "100 ms less", "-100"},
        {"-50", "50 ms less", "-50"}, {"0", "As measured", "0"}, {"50", "50 ms more", "50"},
        {"100", "100 ms more", "100"}, {"150", "150 ms more", "150"}, {"200", "200 ms more", "200"},
        {"300", "300 ms more", "300"}, {"500", "500 ms more", "500"}}},
      {"controls", "prompts", "SHSM_PROMPTS", "Button Pictures",
       "The game's hints show your keys or your controller's buttons, or the Wii Remote's as on the disc.", "1",
       {{"1", "My Controls", "1"}, {"0", "Wii Remote", "0"}}},
      {"controls", "prompts_device", "SHSM_PROMPTS_DEVICE", "Pictures For", "Automatic follows whatever you used last.", "auto",
       {{"auto", "Automatic", ""}, {"keyboard", "Keyboard and Mouse", "keyboard"}, {"xbox", "Xbox", "xbox"},
        {"playstation", "PlayStation", "playstation"}}},
      {"controls", "mouse_sensitivity", "SHSM_MOUSE_SENS", "Mouse Sensitivity", "How far the pointer and the flashlight move with the mouse.",
       "1.00", {}, 0.25f, 4.0f, 0.05f},
      {"controls", "stick_sensitivity", "SHSM_STICK_SENS", "Stick Sensitivity", "How fast the right stick moves the pointer and the flashlight.",
       "1.00", {}, 0.25f, 4.0f, 0.05f},
      {"controls", "stick_aim", "SHSM_STICK_AIM", "Right Stick",
       "Pointer: moves the circle, like the Wii Remote. Camera: turns Harry and the view, and the circle stays in the middle.", "pointer",
       {{"pointer", "Pointer", ""}, {"camera", "Camera", "camera"}}},
      {"controls", "invert_y", "SHSM_INVERT_Y", "Invert Up and Down", "Moving up looks down.", "0", {{"0", "Off", "0"}, {"1", "On", "1"}}},
      {"controls", "rumble", "SHSM_RUMBLE", "Rumble", "Vibration on Xbox and PlayStation controllers.", "1", kOnOff},
  };
  return t;
}

const Setting* find(const std::string& section, const std::string& key) {
  for (const Setting& s : table())
    if (section == s.section && key == s.key) return &s;
  return nullptr;
}

static fs::path u8path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

bool load(const std::string& path, Values* out) {
  out->clear();
  std::ifstream f(u8path(path), std::ios::binary);
  if (!f) return false;
  std::string line, section;
  bool first = true;
  while (std::getline(f, line)) {
    if (first && line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);  // a BOM from Notepad
    first = false;
    const auto trim = [](std::string s) {
      const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
      return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    line = trim(line);
    if (line.empty() || line[0] == ';' || line[0] == '#') continue;
    if (line[0] == '[') {
      section = trim(line.substr(1, line.find(']') - 1));
      continue;
    }
    const size_t eq = line.find('=');
    if (eq != std::string::npos) (*out)[section][trim(line.substr(0, eq))] = trim(line.substr(eq + 1));
  }
  return true;
}

bool save(const std::string& path, const Values& v, std::string* err) {
  std::error_code ec;
  const fs::path p = u8path(path), tmp = u8path(path + ".tmp");
  fs::create_directories(p.parent_path(), ec);
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    f << "; Settings of Silent Hill: Shattered Memories. The launcher writes this file; editing it by hand is fine.\r\n";
    for (const auto& [sec, kv] : v) {
      f << "\r\n[" << sec << "]\r\n";
      for (const auto& [k, x] : kv) f << k << "=" << x << "\r\n";
    }
    f.flush();
    if (!f) {
      if (err) *err = "cannot write " + path;
      return false;
    }
  }
  fs::rename(tmp, p, ec);
  if (ec && err) *err = "cannot write " + path + ": " + ec.message();
  return !ec;
}

std::vector<std::pair<std::string, std::string>> to_env(const Values& v, std::vector<std::string>* notes) {
  std::vector<std::pair<std::string, std::string>> env;
  auto value = [&](const char* sec, const std::string& key, const std::string& def) {
    auto s = v.find(sec);
    if (s == v.end()) return def;
    auto k = s->second.find(key);
    return k == s->second.end() ? def : k->second;
  };
  for (const Setting& s : table()) {
    const std::string x = value(s.section, s.key, s.def);
    if (s.choices.empty()) {
      char* end = nullptr;
      float f = std::strtof(x.c_str(), &end);
      if (end == x.c_str() || !(f >= s.min && f <= s.max)) {
        if (notes) notes->push_back(std::string(s.key) + "=" + x + " is not a number from " + std::to_string(s.min) + " to " + std::to_string(s.max));
        f = std::strtof(s.def, nullptr);
      }
      char b[32];
      std::snprintf(b, sizeof b, "%.2f", f);
      env.emplace_back(s.env, b);
      continue;
    }
    const auto pick = [&](const std::string& want) {
      return std::find_if(s.choices.begin(), s.choices.end(), [&](const Choice& c) { return want == c.value; });
    };
    auto c = pick(x);
    if (c == s.choices.end()) {
      if (notes) notes->push_back(std::string(s.key) + "=" + x + " is not a choice");
      c = pick(s.def);
    }
    if (*c->env) env.emplace_back(s.env, c->env);
  }
  for (const auto& [sec, var] : {std::pair{"keys", "SHSM_KEYS"}, std::pair{"pad", "SHSM_PAD"}}) {
    std::string b;
    if (auto s = v.find(sec); s != v.end())
      for (const auto& [k, x] : s->second)
        if (!x.empty()) b += (b.empty() ? "" : ",") + k + "=" + x;
    if (!b.empty()) env.emplace_back(var, b);
  }
  return env;
}

std::string apply(const std::string& user_dir) {
  Values v;
  std::vector<std::string> notes;
  const std::string path = user_dir + "/settings.ini";
  const bool found = load(path, &v);
  std::string line = found ? "settings: " + path + ":" : "settings: no settings.ini, defaults:";
  for (const auto& [k, x] : to_env(v, &notes)) {
    const char* e = std::getenv(k.c_str());
    if (e && *e) {
      line += " (" + k + " set outside)";
      continue;
    }
    _putenv_s(k.c_str(), x.c_str());
    line += " " + k + "=" + x;
  }
  for (const std::string& n : notes) line += "; ignored: " + n;
  return line;
}

int selftest(const std::string& dir) {
  int bad = 0;
  auto check = [&](bool ok, const char* what) {
    std::printf("settings %s: %s\n", ok ? "ok  " : "FAIL", what);
    bad += !ok;
  };
  const std::string p = dir + "/settings_test.ini";
  Values v, w;
  v["video"]["resolution"] = "4k";
  v["video"]["fps"] = "120";
  v["game"]["language"] = "es";
  v["controls"]["mouse_sensitivity"] = "1.5";
  v["keys"]["run"] = "Shift|Mouse4";
  std::string err;
  check(save(p, v, &err) && load(p, &w) && v == w, "written and read back");
  std::vector<std::string> notes;
  auto env = to_env(w, &notes);
  auto get = [&](const char* k) {
    for (auto& [a, b] : env)
      if (a == k) return b;
    return std::string("-");
  };
  check(notes.empty() && get("SHSM_RES_SCALE") == "4k" && get("SHSM_FPS") == "120" && get("SHSM_LANGUAGE") == "4" && get("SHSM_MOUSE_SENS") == "1.50" &&
            get("SHSM_KEYS") == "run=Shift|Mouse4" && get("SHSM_MUTE") == "-" && get("SHSM_FULLSCREEN") == "1",
        "values become variables, defaults fill the rest");
  v["video"]["fps"] = "9000";
  v["controls"]["mouse_sensitivity"] = "fast";
  env = to_env(v, &notes);
  check(notes.size() == 2 && get("SHSM_FPS") == "60" && get("SHSM_MOUSE_SENS") == "1.00", "bad values fall back to the default");
  bool defs = true;
  for (const Setting& s : table())
    defs &= s.choices.empty() ? std::atof(s.def) >= s.min && std::atof(s.def) <= s.max
                              : std::any_of(s.choices.begin(), s.choices.end(), [&](const Choice& c) { return std::string(c.value) == s.def; });
  check(defs, "every default is one of the choices");
  return bad ? 1 : 0;
}

}  // namespace shsm::settings
