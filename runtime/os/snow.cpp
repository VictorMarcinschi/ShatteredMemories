// Snowflakes against the height map they are hidden by.
//
// The game draws what is above and around the camera from the top into a 256x256 depth map (fn_800958F4), copies it
// to memory and, on the next picture, reads it with the CPU: a flake below the height at its place is under a roof
// and hidden (fn_80095724). It reads the map without waiting, together with the camera position it asked for last.
// On the console that map is there by then. Here it can be one to three pictures late (several are in flight, the
// more so above 60 per second and at high resolutions): after a cut the flakes of the new place were tested with
// the old place's map, vanished, and took about a second to come back. Now every map carries the position it was
// drawn for, and the test uses the position of the one that is in memory.
#include <chrono>
#include <cstdint>
#include <cstdlib>

#include "core/log.h"
#include "cpu/guest.h"
#include "gpu/renderer.h"
#include "os/guest_call.h"
#include "os/title_symbols.h"

namespace shsm::hle {
namespace {
const uint32_t kTest = sym::SnowTest, kList = sym::SnowList, kRasterExt = sym::RasterExtension;
constexpr uint32_t kZ16 = 0x13, kRing = 64;
struct Map {
  uint32_t addr = 0, asked = 0, base = 0;  // copies asked for; the landed count when this map was first seen
  uint32_t pos[kRing][3] = {};             // the position each was drawn for (three floats)
} g_maps[4];
bool g_inside = false;
uint64_t g_tests = 0, g_late = 0;

bool fix_on() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_SNOW_FIX");
    return !e || std::atoi(e) != 0;
  }();
  return on;
}

// SHSM_SNOW_DEBUG=1: how many flakes the last tests hid and how many melt, eight times a second.
void count_flakes(CPU& c, uint32_t s, uint32_t asked, uint32_t landed) {
  static const bool on = std::getenv("SHSM_SNOW_DEBUG") != nullptr;
  if (!on) return;
  static uint64_t last = 0;
  const uint64_t now = uint64_t(std::chrono::steady_clock::now().time_since_epoch() / std::chrono::milliseconds(125));
  if (now == last) return;
  last = now;
  const uint32_t list = rd32(c, s + 0x34), n = rd32(c, s + 0x38);
  uint32_t visible = 0, hidden = 0, melting = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t f = rd8(c, list + 16 * i + 0xC);
    visible += f & 1;
    hidden += (f >> 2) & 1;
    melting += rd16(c, list + 16 * i + 0xE) != 0;
  }
  log_write(LogLevel::Info, "snow: %u flakes, visible %u, hidden %u, melting %u; maps asked %u landed %u", n, visible,
            hidden, melting, asked, landed);
}

uint32_t map_addr(CPU& c, uint32_t raster) { return rd32(c, raster + rd32(c, kRasterExt) + 0x1C) & 0x1FFFFFFF; }

Map* find(uint32_t addr) {
  for (Map& m : g_maps)
    if (m.addr == addr) return &m;
  return nullptr;
}
}  // namespace

// Raster copies (fn_802B02C4: raster, GX format, half size): counts the height maps of the snow.
bool snow_map_copy(CPU& c) {
  if (c.r[4] != kZ16) return false;
  uint32_t snow = rd32(c, kList);
  while (snow && rd32(c, snow + 0xD8) != c.r[3]) snow = rd32(c, snow + 0x114);
  if (!snow) return false;
  const uint32_t addr = map_addr(c, c.r[3]);
  const uint32_t landed = gpu::renderer_copies_landed(addr);
  Map* m = find(addr);
  if (!m) {
    static uint32_t next = 0;
    m = &g_maps[next++ % 4];
    *m = Map{};
    m->addr = addr;
    m->base = landed;
  }
  ++m->asked;
  return false;
}

// After fn_800958F4: the position the newest map was drawn for.
void snow_map_drawn(CPU& c, uint32_t, uint32_t, uint32_t) {
  for (uint32_t s = rd32(c, kList); s; s = rd32(c, s + 0x114)) {
    if (!rd8(c, s + 0xF0) || !rd32(c, s + 0xD8)) continue;
    if (Map* m = find(map_addr(c, rd32(c, s + 0xD8))))
      for (uint32_t i = 0; i < 3; ++i) m->pos[m->asked % kRing][i] = rd32(c, s + 0xE4 + 4 * i);
  }
}

bool snow_test(CPU& c) {
  if (g_inside) return false;
  const uint32_t s = c.r[3];
  Map* m = find(map_addr(c, rd32(c, s + 0xD8)));
  if (!m) return false;
  uint32_t landed = gpu::renderer_copies_landed(m->addr) - m->base;
  if (landed > m->asked || m->asked - landed >= kRing) {  // a copy that was not the snow's, or one lost: start over
    m->base += landed - m->asked;
    landed = m->asked;
  }
  ++g_tests;
  if (landed != m->asked) ++g_late;
  if ((g_tests & 0x3FFF) == 0)
    log_write(LogLevel::Info, "snow: %llu height map tests, %llu with a map from an earlier picture",
              (unsigned long long)g_tests, (unsigned long long)g_late);
  count_flakes(c, s, m->asked, landed);
  if (!fix_on()) return false;
  if (landed == 0) return true;  // none yet: nothing is known about any flake
  if (landed == m->asked) return false;
  uint32_t now[3];
  for (uint32_t i = 0; i < 3; ++i) {
    now[i] = rd32(c, s + 0xE4 + 4 * i);
    wr32(c, s + 0xE4 + 4 * i, m->pos[landed % kRing][i]);
  }
  g_inside = true;
  call_guest(c, kTest, {s});
  g_inside = false;
  for (uint32_t i = 0; i < 3; ++i) wr32(c, s + 0xE4 + 4 * i, now[i]);
  return true;
}

}  // namespace shsm::hle
