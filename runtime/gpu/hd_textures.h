// The player's own HD texture pack (docs/HD_TEXTURES.md): replacements for the game's textures, looked up by content.
// The set-up converts the pack to gamedata\hd_textures.bin (gpu/hd_format.h); nothing of it comes with this project.
// The renderer draws the game's own texture until the worker has read the replacement.
//
// SHSM_HD_TEXTURES=1 on; SHSM_HD_FILE=<file> (launcher/main.cpp sets it to the one beside the game files);
// SHSM_HD_MB=n video memory they may keep (default 1536); SHSM_HD_SYNC=1 read at first use, for picture comparisons.
#pragma once
#include <cstdint>
#include <vector>

#include "gpu/hd_format.h"

namespace shsm::gpu::hdtex {

bool init();  // true: on, and the file is there and sound
bool sync();
uint64_t budget();
// Does any replacement have this shape? Asked before the content is hashed.
bool may_match(uint32_t fmt, uint32_t w, uint32_t h);
int find(uint64_t key, uint32_t fmt, uint32_t w, uint32_t h);  // entry number, or -1
const hd::Entry& entry(int i);
bool read(int i, std::vector<uint8_t>* out);  // all levels, on the calling thread
void request(int i);                          // on the worker
bool take(int* i, std::vector<uint8_t>* out);  // one the worker has read (empty: it failed), oldest first; false: none

}  // namespace shsm::gpu::hdtex
