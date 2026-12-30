#include "gpu/auto_scale.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <memory>

#include "core/log.h"

namespace shsm::gpu {
namespace {
constexpr double kBudgetMs = 1000.0 / 60;  // the game's own rate; a higher limit is no reason to draw less
constexpr double kSlowFps = 57;
constexpr double kPlayDraws = 500;         // menus, films and forms have under 100
constexpr size_t kMinWindows = 12;         // a minute of play
constexpr uint32_t kFloor = 2;             // 720p: the Wii's own resolution stays the player's choice

double at(std::vector<double> v, double part) {
  if (v.empty()) return 0;
  auto it = v.begin() + ptrdiff_t(part * double(v.size() - 1));
  std::nth_element(v.begin(), it, v.end());
  return *it;
}
// The highest scale from lo to hi whose picture would take at most `budget`, were the time all pixels.
uint32_t fitting(double ms, uint32_t now, double budget, uint32_t lo, uint32_t hi) {
  uint32_t s = hi;
  while (s > lo && ms * s * s / (double(now) * now) > budget) --s;
  return s;
}
}  // namespace

void AutoScale::add(double fps, double gpu_ms, double draws) {
  if (draws < kPlayDraws || fps <= 0 || gpu_ms <= 0) return;
  ms_.push_back(gpu_ms);
  slow_ += gpu_ms > kBudgetMs && fps < kSlowFps;
}

double AutoScale::median_ms() const { return at(ms_, 0.5); }

uint32_t AutoScale::next() const {
  if (ms_.size() < kMinWindows) return current_;
  // Down: too slow more than half the time. Not all of the time is pixels, so this goes no further than it must; if it
  // was not enough, the next session sees that.
  if (slow_ * 2 > ms_.size()) {
    if (current_ <= kFloor) return current_;
    return fitting(median_ms(), current_, kBudgetMs, kFloor, current_ - 1);
  }
  // Up again (another program had kept the card busy, or the game got faster): only as far as the heavy parts would fit
  // with room to spare even if all of their time grew with the pixels. That is stricter than the way down, so the two
  // do not take turns.
  if (current_ < wanted_) return fitting(at(ms_, 0.9), current_, 0.8 * kBudgetMs, current_, wanted_);
  return current_;
}

namespace {
struct State {
  AutoScale rule;
  uint32_t wanted, stored;
  uint64_t card;
  std::string path;
};
std::unique_ptr<State> g;

uint32_t read_scale(const std::string& path, uint64_t card) {  // 0: nothing known about this card
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return 0;
  uint64_t c = 0;
  uint32_t s = 0;
  const int n = std::fscanf(f, "card %" SCNx64 " scale %" SCNu32, &c, &s);
  std::fclose(f);
  return n == 2 && c == card && s >= kFloor && s <= 8 ? s : 0;
}
}  // namespace

uint32_t auto_scale_init(uint32_t wanted, uint64_t card, const char* dir) {
  g.reset();
  if (!dir || !*dir || wanted <= kFloor) return wanted;
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const std::string path = std::string(dir) + "/auto_scale.txt";
  const uint32_t known = read_scale(path, card), use = known ? std::min(known, wanted) : wanted;
  if (use < wanted)
    log_write(LogLevel::Info, "renderer: Match Display: %ux instead of %ux, the graphics card was too slow before", use, wanted);
  g = std::make_unique<State>(State{AutoScale(wanted, use), wanted, use, card, path});
  return use;
}

void auto_scale_note(double fps, double gpu_ms, double draws) {
  if (!g) return;
  g->rule.add(fps, gpu_ms, draws);
  const uint32_t next = g->rule.next();
  if (next == g->stored) return;
  bool ok = true;
  if (next >= g->wanted) {  // no limit: a larger monitor later starts at its own scale
    std::error_code ec;
    std::filesystem::remove(g->path, ec);
    ok = !ec;
  } else if (FILE* f = std::fopen(g->path.c_str(), "wb")) {
    ok = std::fprintf(f, "card %" PRIx64 " scale %u\n", g->card, next) > 0;
    ok &= std::fclose(f) == 0;
  } else {
    ok = false;
  }
  g->stored = next;  // (a file that cannot be written is not tried every 5 s)
  log_write(ok ? LogLevel::Info : LogLevel::Warn,
            "renderer: Match Display: %ux from the next start (graphics card %.1f ms a picture, median of %zu x 5 s of play)%s", next,
            g->rule.median_ms(), g->rule.windows(), ok ? "" : ": could not be saved");
}

int selftest_auto_scale(const std::string& dir) {
  int bad = 0;
  auto check = [&](bool ok, const char* what) {
    log_write(ok ? LogLevel::Info : LogLevel::Error, "selftest resolution: %s: %s", ok ? "ok" : "FAILED", what);
    bad += !ok;
  };
  auto play = [](uint32_t wanted, uint32_t now, int n, double fps, double ms, double draws) {
    AutoScale a(wanted, now);
    for (int i = 0; i < n; ++i) a.add(fps, ms, draws);
    return a.next();
  };
  check(play(3, 3, 60, 22.7, 42.3, 6000) == 2, "a Radeon RX 550's log at 1080p: 720p");
  check(play(3, 2, 60, 45, 21, 6000) == 2, "still slow at 720p: no lower");
  check(play(6, 6, 60, 45, 22, 6000) == 5, "a little slow at 4K: one step");
  check(play(6, 6, 60, 15, 66, 6000) == 3, "very slow at 4K: 1080p");
  check(play(6, 6, 11, 15, 66, 6000) == 6, "less than a minute of play: nothing");
  check(play(6, 6, 60, 57, 16.9, 12) == 6, "menus and films do not count");
  check(play(6, 6, 60, 40, 9, 6000) == 6, "a slow processor does not count");
  check(play(6, 6, 60, 59.9, 16.9, 6000) == 6, "60 a second is not slow");
  check(play(6, 2, 60, 60, 1.2, 6000) == 6, "a fast card goes back up");
  check(play(3, 2, 60, 60, 9, 6000) == 2, "no way up without room to spare");
  {
    AutoScale a(3, 3);
    for (int i = 0; i < 60; ++i) a.add(i % 5 < 2 ? 40 : 60, i % 5 < 2 ? 24 : 12, 6000);
    check(a.next() == 3, "slow in fewer than half of the places: stays");
  }
  {  // what one session chooses, the next must not undo in the same places, whatever part of the time is pixels
    bool steady = true;
    for (uint32_t s = 3; s <= 6; ++s)
      for (double ms = 18; ms < 90; ms += 1)  // (17 is 58.8 a second: not slow)
        for (double fixed = 0; fixed < 1; fixed += 0.1) {
          const uint32_t to = play(s, s, 60, 1000 / ms, ms, 6000);
          const double then = ms * (fixed + (1 - fixed) * to * to / (double(s) * s));
          steady &= to < s && play(s, to, 60, std::min(60.0, 1000 / then), then, 6000) <= to;
        }
    check(steady, "down and up do not take turns");
  }
  const std::string d = dir + "/auto_scale_test", file = d + "/auto_scale.txt";
  std::error_code ec;
  std::filesystem::remove(file, ec);
  auto session = [&](uint32_t wanted, uint64_t card, double fps, double ms) {
    const uint32_t used = auto_scale_init(wanted, card, d.c_str());
    for (int i = 0; i < 20; ++i) auto_scale_note(fps, ms, 6000);
    return used;
  };
  check(session(3, 0x1002699F, 23, 42) == 3 && session(3, 0x1002699F, 40, 25) == 2, "kept for the next start");
  check(session(6, 0x1002699F, 40, 25) == 2, "a larger monitor on the same card");
  check(auto_scale_init(3, 0x10DE2C02, d.c_str()) == 3, "another card starts afresh");
  check(session(3, 0x1002699F, 60, 2) == 2 && !std::filesystem::exists(file) && auto_scale_init(6, 0x1002699F, d.c_str()) == 6,
        "forgotten once the card is fast enough");
  if (FILE* f = std::fopen(file.c_str(), "wb")) std::fputs("card 1002699f scale 77", f), std::fclose(f);
  check(auto_scale_init(3, 0x1002699F, d.c_str()) == 3, "a damaged file is ignored");
  std::filesystem::remove_all(d, ec);
  g.reset();
  log_write(bad ? LogLevel::Error : LogLevel::Info, "selftest resolution: %s", bad ? "FAILED" : "ALL PASS");
  return bad;
}
}  // namespace shsm::gpu
