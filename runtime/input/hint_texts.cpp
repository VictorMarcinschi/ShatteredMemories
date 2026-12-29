// The game's own hints for holding things name the buttons only ("A + B Grab", "A + B Turn"). On a controller the left
// stick then moves what is held (input.cpp), so its picture joins them; on the keyboard it is the mouse. The hint of a
// memento shows the same picture.
//
// The texts are one table, made ready when the language is loaded: 2, the count, then hash and address of each text, in
// 16-bit characters. A 3 and a code stand for a button's picture: 3 A, 5 B, 14 the remote, 15 the Nunchuk's stick
// sideways, which no hint in the game needs (gpu/prompts.cpp draws it for this). A changed text goes to memory below the
// program that the game leaves alone, and the table points there. A text is changed only if it reads as expected.
#include <cstdint>
#include <cstdlib>
#include <string>

#include "core/log.h"
#include "cpu/guest.h"
#include "input/input.h"
#include "os/title_symbols.h"

namespace shsm::input {
namespace {
const uint32_t kTable = sym::TextTable;                        // the address of the table
constexpr uint32_t kRoom = 0x80001800, kRoomEnd = kMainMenuRoom;  // free
constexpr uint32_t kHolds[] = {0x354DAE90, 0xECD1DEA7, 0x35A8A6F6, 0xB6CF4214, 0xE0431C86, 0x355026A7, 0x093F8735};
constexpr uint32_t kTilt = 0x8AC564BC;   // the picture beside "Tilt"
constexpr uint32_t kPinch = 0x4A4B798A;  // the first lesson in holding things
constexpr uint32_t kPage = 0x8B9D4C0D;   // the page about it in the pause menu

bool in_memory(uint32_t a) { return !(a & 1) && ((a >= 0x80004000 && a < 0x817F0000) || (a >= 0x90000000 && a < 0x93FF0000)); }

bool replace(std::u16string& s, const std::u16string& was, const std::u16string& now) {
  const size_t k = s.find(was);
  if (k == s.npos) return false;
  s.replace(k, was.size(), now);
  return true;
}

// The text with the stick in it; false: not the text this is for.
bool change(uint32_t hash, std::u16string& s) {
  static const std::u16string a = u"\x03\x03", b = u"\x03\x05", stick = u"\x03\x0F";
  if (hash == kTilt) return replace(s, u"\x03\x0E", stick);
  if (hash == kPinch) {
    if (s.find(a) == s.npos || s.find(b) == s.npos) return false;
    s += s.find(u"To grab hold") != s.npos ? u" Then move " + stick + u" to pull or turn them." : u" " + a + u" + " + b + u" + " + stick;
    return true;
  }
  if (hash == kPage) {  // English only
    const bool pull = replace(s, u"Hold the buttons and move the cursor to", u"Hold the buttons and move " + stick + u" to");
    return replace(s, u"Rotate the Wii Remote in your hand to", u"Move " + stick + u" sideways to") || pull;
  }
  return replace(s, a + u" + " + b + u" ", a + u" + " + b + u" + " + stick + u" ");
}

// The place of a text's address in the table, 0 if there is none.
uint32_t entry(CPU& c, uint32_t table, uint32_t n, uint32_t hash) {
  for (uint32_t i = 0; i < n; ++i)
    if (rd32(c, table + 8 + 8 * i) == hash) return table + 12 + 8 * i;
  return 0;
}
}  // namespace

void hint_texts(CPU& c) {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_PROMPTS");
    return !e || *e != '0';  // with the game's own pictures its own texts
  }();
  static uint32_t room_used = 0;  // 0: not looked at yet
  static uint32_t mark = 0;       // the entry that shows whether this table is done
  if (!on || room_used > kRoomEnd) return;
  const uint32_t table = rd32(c, kTable);
  if (!in_memory(table) || (table & 3) || rd32(c, table) != 2) return;
  const uint32_t n = rd32(c, table + 4);
  if (n < 1000 || n > 20000) return;
  if (!in_memory(rd32(c, table + 12 + 8 * (n - 1)))) return;  // the game fills in the addresses from first to last
  if (mark > table && mark < table + 8 + 8 * n && rd32(c, mark - 4) == kHolds[0] && rd32(c, mark) >= kRoom && rd32(c, mark) < kRoomEnd) return;
  const uint32_t first = entry(c, table, n, kHolds[0]);
  if (!first || !in_memory(rd32(c, first)) || rd16(c, rd32(c, first)) != 1) return;  // still loading
  if (!room_used)
    for (uint32_t at = kRoom; at < kRoomEnd; at += 4)
      if (rd32(c, at)) {
        log_write(LogLevel::Error, "hints: 0x%08X is in use: the texts stay as they are", at);
        room_used = ~0u;
        return;
      }
  uint32_t at = kRoom, done = 0, all = 0;  // a new language takes the place of the last one
  auto text = [&](uint32_t hash) {
    ++all;
    const uint32_t e = entry(c, table, n, hash);
    const uint32_t from = e ? rd32(c, e) : 0;
    if (!in_memory(from)) return;
    std::u16string s;
    for (uint32_t p = from; s.size() < 2500 && rd16(c, p); p += 2) s += char16_t(rd16(c, p));
    if (!change(hash, s) || at + 2 * (s.size() + 1) > kRoomEnd) return;
    const uint32_t to = at;
    for (char16_t ch : s) wr16(c, at, ch), at += 2;
    wr16(c, at, 0);
    at = (at + 2 + 3) & ~3u;
    wr32(c, e, to);
    ++done;
  };
  for (uint32_t h : kHolds) text(h);
  text(kTilt);
  text(kPinch);
  text(kPage);
  room_used = at;
  mark = first;
  log_write(LogLevel::Info, "hints: %u of %u texts name the stick (%u bytes)", done, all, at - kRoom);
  if (rd32(c, mark) < kRoom || rd32(c, mark) >= kRoomEnd) room_used = ~0u;  // not the text expected: do not try again
}
}  // namespace shsm::input
