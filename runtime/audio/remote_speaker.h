// The Wii Remote's speaker: what the game sends to the remote plays through the PC's output instead.
#pragma once
#include <cstddef>
#include <cstdint>

namespace shsm::audio {

// Registers 0xA20001.. as the game writes them (format, rate, volume); on: report 0x14, muted: report 0x19.
void remote_speaker_config(const uint8_t* regs, size_t n, bool on, bool muted);
void remote_speaker_data(const uint8_t* d, size_t bytes);  // one report 0x18's sound bytes
// Adds the speaker's sound to `frames` interleaved stereo frames at `rate`.
void remote_speaker_mix(int16_t* stereo, size_t frames, uint32_t rate);
bool remote_speaker_selftest();

}  // namespace shsm::audio
