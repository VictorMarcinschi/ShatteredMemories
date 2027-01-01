// Faults of the game's own input code that only show above the console's frame rate.
//
// fn_80009DF0 reads the controller library's new samples once per picture and keeps the last 16; the pointer is
// the mean of the first 8. To make room for n new samples it moves the old ones back by n, but its loop ends one
// slot early (bgt at 0x80009E74 where >= is meant): slot n keeps what it had. At 60 pictures per second mostly
// two samples come at once, the slots after it still get fresh ones, and nothing shows. Above 100 pictures only
// one comes at a time: slot 1 is never filled again, slots 2 to 15 are copies of it, and the pointer moves an
// eighth of the way. Here the slot gets the sample it should have had.
#include <bit>
#include <cstdint>
#include <cstring>

#include "core/log.h"
#include "cpu/guest.h"
#include "input/input.h"
#include "os/title_symbols.h"

namespace shsm::hle {
namespace {
const uint32_t kBranch = sym::PointerLoopEnd;
constexpr uint32_t kBranchWas = 0x4181FFD4;
const uint32_t kData = sym::PointerData;  // u8 connected; + 8 samples[16]; + 0xB08 samples held; + 0xB0C new ones
const uint32_t kSamples = kData + 8;
constexpr uint32_t kSize = 0xB0, kCount = 16;
void pointer_rest(CPU& c);
}  // namespace

void pointer_history(CPU& c, uint32_t, uint32_t, uint32_t) {
  struct Rest {
    CPU& c;
    ~Rest() { pointer_rest(c); }
  } rest{c};
  static const bool on = [&] {
    const bool same = rd32(c, kBranch) == kBranchWas;
    if (!same) log_write(LogLevel::Error, "pointer: 0x%08X is not the code this fix is for: left as it is", kBranch);
    return same;
  }();
  static uint8_t newest[kSize];  // slot 0 as the last call left it
  if (!on || rd8(c, kData) == 0) return;
  const uint32_t held = rd32(c, kData + 0xB08), n = rd32(c, kData + 0xB0C);
  if (n == 0) return;
  if (n < kCount && held > n) std::memcpy(host(kSamples + n * kSize), newest, kSize);
  std::memcpy(newest, host(kSamples), kSize);
}

// fn_800D5A88 turns the object of a memento, found in the world or taken out of the box in the pause menu, by the
// remote's gravity: about its long axis as far as the remote rolls, about the other twice as far as it tips.
void memento_shown(CPU&, uint32_t, uint32_t, uint32_t) { input::memento_shown(); }

// fn_8005D29C(player) turns the controls into what Harry does, once a picture. Pursuers hold him in four places: player +
// 0x12C8 + 0x24 * place (0 back, 1 front, 2 left, 3 right), their number at +0x1388. One comes off when the controls'
// flag for its place is set (0x804591F0 + 0x70 .. 0x73). The game sets those when it recognises a push of both hands; here
// the direction the player gives sets them, so a throw does not hang on a motion being recognised.
//
// Caught on a fence or in a crawl space (+0x6E4) it is another scene: from TTGrabGestureStart to TTGrabGestureEnd of its
// animation (+0x156E, 1.35 s on a fence) one of the next four flags (+0x74 .. 0x77), whichever, frees him.
//
// An obstacle to pull down behind him is chosen by 0x8005ADB8 (+0x1464, the way to swing at +0x1468: 1 left, 2 right, away from
// the side it stands on). The flag at +0x88 pulls it (0x8017E660).
//
// With the setting Right Stick at "Camera" the stick turns Harry and tilts the view: both are added to what the pointer's place
// gave, which is nothing in the middle. The turn is at +0xC of the controls, the tilt at +8.
namespace {
void player_looks(CPU& c) {
  static const bool on = [&] {
    const bool same = rd32(c, sym::TurnRead) == 0xC063000C && rd32(c, sym::TurnRead + 0x10) == 0xC0630008;
    if (!same) log_write(LogLevel::Error, "looking about: 0x%08X is not the code this option is for: off", sym::TurnRead);
    return same;
  }();
  float yaw, tilt;
  if (!on || !input::player_turns(&yaw, &tilt)) return;
  auto add = [&](uint32_t a, float v) { wr32(c, a, std::bit_cast<uint32_t>(std::bit_cast<float>(rd32(c, a)) + v)); };
  add(sym::Controls + 0xC, yaw);
  add(sym::Controls + 8, tilt);
}
}  // namespace

bool throw_input(CPU& c) {
  player_looks(c);
  const uint32_t kFlags = sym::Controls + 0x70u;
  static const bool on = [&] {
    const bool same = rd32(c, sym::ThrowReadFirst) == 0x886E0070 && rd32(c, sym::ThrowReadLast) == 0x880E0073;  // reads the first and last flag
    if (!same) log_write(LogLevel::Error, "throws: 0x%08X is not the code this fix is for: off", sym::ThrowReadFirst);
    return same;
  }();
  const uint32_t player = c.r[3];
  static uint32_t was = 0;
  uint32_t held = 0;
  if (int32_t(rd32(c, player + 0x1388)) > 0)
    for (uint32_t i = 0; i < 4; ++i) held |= (rd32(c, player + 0x12C8 + 0x24 * i) != 0) << i;
  if (held != was)
    log_write(LogLevel::Info, "throws: held%s%s%s%s", held & 1 ? " back" : "", held & 2 ? " front" : "",
              held & 4 ? " left" : "", held & 8 ? " right" : held ? "" : " no more");
  was = held;
  const bool caught = rd8(c, player + 0x6E4) != 0, open = caught && rd8(c, player + 0x156E) != 0;
  static uint32_t was_caught = 0;
  if (const uint32_t now = caught | open << 1; now != was_caught) {
    log_write(LogLevel::Info, "throws: caught on the way %s%s", caught ? "over or through something" : "no more", open ? ", can shake free" : "");
    was_caught = now;
  }
  static const bool on2 = [&] {
    const bool same = rd32(c, sym::ThrowReadCaught) == 0x880E0075 && rd32(c, sym::PullRead) == 0x880E0088;
    if (!same) log_write(LogLevel::Error, "throws: 0x%08X is not the code this fix is for: off", sym::ThrowReadCaught);
    return same;
  }();
  static uint32_t was_obstacle = 0;
  const uint32_t obstacle = rd32(c, player + 0x1464), swing = rd32(c, player + 0x1468);
  const int side = swing == 1 ? 2 : swing == 2 ? 1 : 0;  // 1 on the left, 2 on the right
  if (obstacle != was_obstacle) {
    if (obstacle) log_write(LogLevel::Info, "obstacle: %08X on the %s", obstacle, side == 2 ? "right" : side == 1 ? "left" : "?");
    else log_write(LogLevel::Info, "obstacle: out of reach");
    was_obstacle = obstacle;
  }
  if (on2 && obstacle && side && input::pull_wanted(side)) *host(kFlags + 0x18) = 1;
  if (caught) {  // from the start, so that a push made just before the moment counts
    if (on2 && input::throw_wanted() && open) *host(kFlags + 4) = 1;
    return false;
  }
  if (!on || !held) return false;
  const uint32_t ways = input::throw_wanted();
  for (uint32_t i = 0; i < 4; ++i)
    if (ways >> i & 1) *reinterpret_cast<uint8_t*>(host(kFlags + i)) = 1;
  return false;  // and on with the game's own
}

// While a dial is in the hand the pointer rests where it took hold (input.cpp). A remote rolled far would lose the
// sensor bar out of its camera's view, and the game would let go: the samples keep the position they had.
namespace {
void pointer_rest(CPU& c) {
  constexpr uint32_t kPos = 0x20, kPosEnd = 0x34, kSeen = 0x5E;  // position, its change and speed; bar seen
  static uint8_t pos[kPosEnd - kPos], seen = 0;
  static bool was = false;
  const bool now = input::dial_grabbed();
  if (now && !was) std::memcpy(pos, host(kSamples + kPos), sizeof pos), seen = rd8(c, kSamples + kSeen);
  was = now;
  if (!now) return;
  for (uint32_t i = 0; i < kCount; ++i) {
    std::memcpy(host(kSamples + i * kSize + kPos), pos, sizeof pos);
    *host(kSamples + i * kSize + kSeen) = seen;
  }
}
}  // namespace

}  // namespace shsm::hle
