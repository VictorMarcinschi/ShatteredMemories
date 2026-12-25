// Button pictures: the game's Wii Remote / Nunchuk buttons are drawn as keyboard and mouse keys, Xbox or
// PlayStation buttons, for the device the player used last and with the bindings in force
// (input/bindings.h). The game keeps all of them in one picture, recognised by the renderer's content hash of
// its GX data (prompts.cpp: a hash and cell positions only, nothing from the disc); the replacement is drawn
// here at run time (shapes and Windows' Bahnschrift) at eight times the size, so it stays sharp at 4K.
//
// SHSM_PROMPTS=0: the original pictures. SHSM_PROMPTS_DEVICE=keyboard | xbox | playstation (default: the
// device used last); flip (test aid): each by turns, 5 s each.
#pragma once
#include <cstdint>
#include <vector>

namespace shsm::gpu::prompts {

enum Device { kKeyboard = 0, kXbox = 1, kPlayStation = 2, kDevices = 3 };  // input::Device's values
constexpr uint32_t kIconScale = 8;  // icon pixels per picture pixel

bool on();
// The prompt picture a texture is, or -1: content hash (renderer hash64 of all levels' GX bytes), GX
// texture format, size and levels.
int kind_of(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels);
// The device whose icons are shown now (SHSM_PROMPTS_DEVICE, else the source, else keyboard).
int device();
// The game sets where "last device" comes from (input::last_device); gxreplay leaves it unset.
void set_device_source(int (*fn)());
// The side of the obstacle that can be pulled down now, for its hint: 1 left, 2 right, 0 none (input::pull_side).
void set_pull_source(int (*fn)());
int pull_side();
// The picture a kind stands for now, or -1: the game's own.
int now(int kind, int dev, int side);

struct Icon {
  uint32_t w = 0, h = 0;
  std::vector<uint32_t> px;  // R8G8B8A8 (little-endian words: R in the low byte), rows top-down, upright
};
// The icon for a prompt kind on a device, drawn at the first request and kept. Any thread.
const Icon& icon(int kind, int dev);
// Short names for logs.
const char* kind_name(int kind);
const char* device_name(int dev);

// --selftest prompts: the atlas of every device into <dir> as PNG, and checks its cells. 0 = passed.
int selftest(const char* dir);

}  // namespace shsm::gpu::prompts
