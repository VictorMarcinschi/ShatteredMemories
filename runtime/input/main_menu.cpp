// "Quit to Desktop" as a third line of the game's main menu.
//
// A page is a tree of objects. Each has: +0x00 its class, +0x04 the parent, +0x18 the margins (left, right, top, bottom),
// +0x28 the hash of its name, +0x34 its rectangle, +0x44 shown, +0x48 an animation of "shown", +0x60 highlighted. A line of
// this menu is a canvas (+0x58 the list of its children, +0x5C the list's end, +0x60 the end of its room) that holds a
// button; the button holds (+0x84) a canvas with the bar, the text (+0x74) and the arrow. +0x74 / +0x78 of a button are its
// neighbours above and below, +0x8C, +0xA0 and +0xA4 the numbers of what it calls when clicked, entered and left.
//
// When the page is up, the button "Options" is copied to memory below the program that the game leaves alone, and the
// copy joins it on its canvas, one line lower: the game then draws it, lights it up and clicks it like its own. The three
// lines move closer together, so the window stays as it is. Before the page goes, its canvas gets its own list back.
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>

#include "core/log.h"
#include "cpu/guest.h"
#include "input/input.h"
#include "os/title_symbols.h"

namespace shsm::input {
namespace {
const uint32_t kUi = sym::UiObject, kPageAt = sym::UiPage;  // the menus' object; in it: the page that is up
constexpr uint32_t kPage = 0xCBE17BFC, kPlay = 0x7CE9FE11, kOptions = 0xA942CDCD;  // UI_MainMenu and its two buttons
const uint32_t kCanvasClass = sym::CanvasClass, kButtonClass = sym::ButtonClass, kTextClass = sym::TextClass;
constexpr uint32_t kTextPlay = 0xAB50F90B;
const uint32_t kTexts = sym::TextTable;  // hint_texts.cpp

constexpr uint32_t kRoom = kMainMenuRoom;  // up to 0x80003000
constexpr uint32_t kButton = kRoom, kCanvas = kButton + 0xB0, kPart = kCanvas + 0x70, kPartSize = 0x90, kParts = 3;
constexpr uint32_t kPartList = kPart + kParts * kPartSize, kList = kPartList + 0x10, kText = kList + 0x10, kEnd = kText + 0x60;
static_assert(kEnd <= 0x80003000);
constexpr uint32_t kArrow = kPart + 2 * kPartSize;

// From 217, 272 (and nothing) to 199, 244 and 289: the blue field reaches from 191 to 328.
constexpr float kPlayUp = 18, kOptionsUp = 28, kStep = 45;

uint32_t g_line = 0, g_list = 0, g_list_end = 0, g_list_room = 0;  // the canvas of "Options" and its own list
std::atomic<int> g_quit_in{0};
std::atomic<bool> g_desktop{false};
int g_lit = 0;  // polls since the pointer came onto the line, 0: it is not on it

bool in_memory(uint32_t a) { return !(a & 3) && ((a >= 0x80004000 && a < 0x817F0000) || (a >= 0x90000000 && a < 0x93FF0000)); }
void add(CPU& c, uint32_t at, float by) { wr32(c, at, std::bit_cast<uint32_t>(std::bit_cast<float>(rd32(c, at)) + by)); }

// Moves what is drawn; the margins do it for the next time the page is laid out.
void move(CPU& c, uint32_t o, float by) {
  add(c, o + 0x38, by);
  add(c, o + 0x40, by);
  const uint32_t cls = rd32(c, o);
  if (cls == kButtonClass && in_memory(rd32(c, o + 0x84))) move(c, rd32(c, o + 0x84), by);
  if (cls == kCanvasClass)
    for (uint32_t p = rd32(c, o + 0x58); p < rd32(c, o + 0x5C); p += 4) move(c, rd32(c, p), by);
}

const char16_t* label(CPU& c) {
  const uint32_t table = rd32(c, kTexts);
  if (!in_memory(table) || rd32(c, table) != 2) return nullptr;
  const uint32_t n = rd32(c, table + 4);
  uint32_t play = 0;
  for (uint32_t i = 0; i < n && i < 20000 && !play; ++i)
    if (rd32(c, table + 8 + 8 * i) == kTextPlay) play = rd32(c, table + 12 + 8 * i);
  if (!in_memory(play & ~3u)) return nullptr;
  switch (rd16(c, play + 4)) {  // after 1 1: Play Game, Jouer, Jugar al juego, Spielen, Giocare
    case u'J': return rd16(c, play + 6) == u'o' ? u"\x01\x01Quitter vers le bureau" : u"\x01\x01Salir al escritorio";
    case u'S': return u"\x01\x01Spiel beenden";
    case u'G': return u"\x01\x01" u"Esci e vai al desktop";
    default: return u"\x01\x01Quit to Desktop";
  }
}

// The canvas of the page's line whose button has this name.
uint32_t line_of(CPU& c, uint32_t canvas, uint32_t name) {
  const uint32_t from = rd32(c, canvas + 0x58), to = rd32(c, canvas + 0x5C);
  if (!in_memory(from) || to < from || to - from > 4 * 64) return 0;
  for (uint32_t p = from; p < to; p += 4) {
    const uint32_t line = rd32(c, p);
    if (!in_memory(line) || rd32(c, line) != kCanvasClass) continue;
    const uint32_t first = rd32(c, line + 0x58);
    if (!(in_memory(first) || first == kList) || rd32(c, line + 0x5C) == first) continue;
    const uint32_t button = rd32(c, first);
    if (in_memory(button) && rd32(c, button) == kButtonClass && rd32(c, button + 0x28) == name) return line;
  }
  return 0;
}

bool code_is_known(CPU& c) {
  const bool same = rd32(c, kButtonClass + 0x54) == sym::ButtonEnter && rd32(c, kButtonClass + 0x58) == sym::ButtonLeave &&
                    rd32(c, kButtonClass + 0x5C) == sym::ButtonClick && rd32(c, kCanvasClass + 0x2C) == sym::CanvasGone1 &&
                    rd32(c, kCanvasClass + 0x30) == sym::CanvasGone2;
  if (!same) log_write(LogLevel::Error, "main menu: not the classes this is for: no line to quit");
  return same;
}

// The room is free, or holds what this wrote before.
bool room_is_free(CPU& c) {
  for (uint32_t at = kRoom; at < kEnd; at += 4)
    if (rd32(c, at)) {
      log_write(LogLevel::Error, "main menu: 0x%08X is in use: no line to quit", at);
      return false;
    }
  return true;
}
}  // namespace

void main_menu(CPU& c) {
  if (const int left = g_quit_in; left > 0 && (g_quit_in = left - 1) == 0) {
    g_desktop = true;
    request_quit();
  }
  if (g_lit) wr32(c, kArrow + 0x44, ++g_lit / 10 % 2);  // blinks as fast as the game's arrows
  const uint32_t ui = rd32(c, kUi);
  if (!in_memory(ui)) return;
  const uint32_t page = rd32(c, ui + kPageAt);
  if (!in_memory(page) || rd32(c, page + 0x28) != kPage) return;
  const uint32_t canvas = rd32(c, page + 0x58);
  if (!in_memory(canvas) || rd32(c, canvas) != kCanvasClass) return;
  const uint32_t line = line_of(c, canvas, kOptions);
  if (!line || rd32(c, line + 0x58) == kList) return;
  static const bool on = code_is_known(c) && room_is_free(c);
  if (!on) return;
  const uint32_t play = line_of(c, canvas, kPlay);
  const uint32_t button = rd32(c, rd32(c, line + 0x58)), inner = rd32(c, button + 0x84);
  if (!play || rd32(c, button + 0x74) != rd32(c, rd32(c, play + 0x58))) return;  // neighbours still names: not ready
  if (rd32(c, line + 0x5C) - rd32(c, line + 0x58) != 4 || !in_memory(inner) || rd32(c, inner) != kCanvasClass) return;
  const uint32_t parts = rd32(c, inner + 0x58);
  if (!in_memory(parts) || rd32(c, inner + 0x5C) - parts != 4 * kParts) return;
  if (rd32(c, rd32(c, parts + 4)) != kTextClass) return;
  const char16_t* text = label(c);
  if (!text) return;

  move(c, play, -kPlayUp);
  add(c, play + 0x20, -kPlayUp);  // hangs from the top
  move(c, line, -kOptionsUp);
  add(c, line + 0x24, kOptionsUp);  // stands on the bottom

  std::memcpy(host(kButton), host(button), 0xB0);
  std::memcpy(host(kCanvas), host(inner), 0x70);
  for (uint32_t i = 0; i < kParts; ++i) {
    const uint32_t part = kPart + i * kPartSize;
    std::memcpy(host(part), host(rd32(c, parts + 4 * i)), kPartSize);
    wr32(c, part + 0x04, kCanvas);
    wr32(c, part + 0x60, 0);
    wr32(c, kPartList + 4 * i, part);
  }
  wr32(c, kButton + 0x28, 0);
  wr32(c, kButton + 0x60, 0);
  wr32(c, kButton + 0x74, button);
  wr32(c, kButton + 0x78, 0);
  wr32(c, kButton + 0x84, kCanvas);
  for (uint32_t at : {0x8Cu, 0xA0u, 0xA4u}) wr32(c, kButton + at, ~0u);  // calls nothing of the game's
  wr32(c, kCanvas + 0x04, kButton);
  wr32(c, kCanvas + 0x58, kPartList);
  wr32(c, kCanvas + 0x5C, kPartList + 4 * kParts);
  wr32(c, kCanvas + 0x60, kPartList + 4 * kParts);
  wr32(c, kArrow + 0x44, 0);
  wr32(c, kArrow + 0x48, 0);
  uint32_t at = kText;
  for (; *text && at < kEnd - 2; ++text, at += 2) wr16(c, at, *text);
  wr16(c, at, 0);
  wr32(c, kPart + kPartSize + 0x74, kText);
  move(c, kButton, kStep);
  add(c, kButton + 0x20, kStep);
  add(c, kButton + 0x24, -kStep);

  wr32(c, button + 0x78, kButton);
  g_line = line;
  g_list = rd32(c, line + 0x58), g_list_end = rd32(c, line + 0x5C), g_list_room = rd32(c, line + 0x60);
  wr32(c, kList, button);
  wr32(c, kList + 4, kButton);
  wr32(c, line + 0x58, kList);
  wr32(c, line + 0x5C, kList + 8);
  wr32(c, line + 0x60, kList + 8);
  log_write(LogLevel::Info, "main menu: a line to quit added");
}

void main_menu_line_gone(CPU& c, uint32_t canvas) {
  if (canvas != g_line || !g_line || rd32(c, canvas + 0x58) != kList) return;
  wr32(c, canvas + 0x58, g_list);
  wr32(c, canvas + 0x5C, g_list_end);
  wr32(c, canvas + 0x60, g_list_room);
  g_line = 0;
  g_lit = 0;
}

void main_menu_focus(CPU& c, uint32_t button, bool in) {
  if (button != kButton) return;
  g_lit = in ? 10 : 0;
  wr32(c, kArrow + 0x44, in);
}

bool quit_to_desktop() { return g_desktop; }

void main_menu_click(uint32_t button) {
  if (button != kButton || g_quit_in) return;
  log_write(LogLevel::Info, "main menu: quit to desktop");
  g_quit_in = 30;  // polls, 0.3 s: the click is heard
}
}  // namespace shsm::input

namespace shsm::hle {
bool menu_button_enter(CPU& c) { return input::main_menu_focus(c, c.r[3], true), false; }
bool menu_button_leave(CPU& c) { return input::main_menu_focus(c, c.r[3], false), false; }
bool menu_button_click(CPU& c) { return input::main_menu_click(c.r[3]), false; }
bool menu_canvas_gone(CPU& c) { return input::main_menu_line_gone(c, c.r[3]), false; }
}  // namespace shsm::hle
