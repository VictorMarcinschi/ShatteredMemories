// Constants of the game that both discs share, the European SHLPA4 and the American R5WEA4. Facts from the discs'
// partition tables and the DATA partitions' TMDs (docs/DISCOVERY.md). What differs between the discs is in
// tools/recomp/config/<disc>/symbols.txt and reaches the runtime as shsm::sym (os/title_symbols.h).
#pragma once
#include <cstdint>

#include "os/title_symbols.h"

namespace shsm::title {
constexpr const char* kWindowTitle = "Silent Hill: Shattered Memories";
inline uint64_t title_id() { return 0x0001000000000000ull | sym::TitleIdLow; }  // 00010000 / "SHLP" or "R5WE"
inline bool american() { return sym::Region == 0; }
constexpr uint32_t kDataPartitionOffset = 0x0F800000;
constexpr uint32_t kIos = 53;                          // the TMD's IOS
constexpr uint32_t kIosVersionWord = 0x0035161F;       // IOS53 v5663, as OSInit reads it at 0x80003140
constexpr uint32_t kIosBuildDateWord = 0x00030110;     // build date at 0x80003144 (only printed; unverified)
constexpr const char* kSysconfNickname = "Harry";      // the console nickname in SYSCONF (any name works)
// FNV-1a of the first 0x40 bytes of the WPAD library's extension decrypt routine
// (sym::WPADDecryptExtension), without the low halves of lis and addi, which hold an address; runtime/input/wiimote.cpp checks it and the routine's table loads.
constexpr uint64_t kWpadDecryptHash = 0x2CC98DAF547F2BCFull;
constexpr uint32_t kWpadXorLoad = 0xA0, kWpadAddLoad = 0xAC;  // offsets of its first two table loads
// FNV-1a of the DSP task image (0x2000 bytes): the AX microcode, run by the native
// mixer (runtime/audio/ax_hle.cpp).
constexpr uint64_t kDspAxImageHash = 0x4E002B028F797CB2ull;
}  // namespace shsm::title
