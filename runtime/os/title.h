// Per-title constants of the disc the runtime boots (SHLPA4, PAL). Facts from the disc's partition
// table and the DATA partition's TMD (docs/DISCOVERY.md). Everything title-specific in the runtime
// outside the recompiler config lives here.
#pragma once
#include <cstdint>

namespace shsm::title {
constexpr const char* kGameId = "SHLPA4";
constexpr const char* kWindowTitle = "Silent Hill: Shattered Memories";
constexpr uint64_t kTitleId = 0x0001000053484C50ull;   // 00010000 / "SHLP"
constexpr uint32_t kDataPartitionOffset = 0x0F800000;
constexpr uint32_t kIos = 53;                          // the TMD's IOS
constexpr uint32_t kIosVersionWord = 0x0035161F;       // IOS53 v5663, as OSInit reads it at 0x80003140
constexpr uint32_t kIosBuildDateWord = 0x00030110;     // build date at 0x80003144 (only printed; unverified)
constexpr const char* kSysconfNickname = "Harry";      // the console nickname in SYSCONF (any name works)
// FNV-1a of the first 0x40 bytes of the WPAD library's extension decrypt routine
// (sym::WPADDecryptExtension); runtime/input/wiimote.cpp checks it and the routine's table loads.
constexpr uint64_t kWpadDecryptHash = 0xEAE664230C310797ull;
constexpr uint32_t kWpadXorLoad = 0xA0, kWpadAddLoad = 0xAC;  // offsets of its first two table loads
// FNV-1a of the DSP task image (0x2000 bytes at 0x8043F360): the AX microcode, run by the native
// mixer (runtime/audio/ax_hle.cpp).
constexpr uint64_t kDspAxImageHash = 0x4E002B028F797CB2ull;
}  // namespace shsm::title
