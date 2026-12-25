// Host audio output: what the AI DMA plays (16-bit big-endian stereo frames) goes to the default
// Windows device through WASAPI shared mode, and moves to a new default device (headphones
// plugged in) or a replacement for a lost one mid-game. SHSM_MUTE=1 (headless runs) keeps the
// device closed.
#pragma once
#include <cstdint>

namespace shsm::audio {

void audio_out_init(uint32_t rate);
// One AI DMA block: `bytes` of big-endian interleaved s16 frames.
void audio_out_push(const uint8_t* be_frames, uint32_t bytes, uint32_t rate);
// Milliseconds between a frame pushed now and the moment it leaves the PC (0 with no device): the ring, the device's
// buffer and what Windows says the device adds.
float audio_out_delay_ms();
// How far what is heard is behind the mixer, for cutscenes: this program's buffer, what the device has
// not played yet, and SHSM_SOUND_DELAY=<ms>.
float audio_out_heard_ms();
float audio_out_device_ms();  // the device's part of it
uint64_t audio_out_pushed();  // frames the AI has played since the start
uint64_t audio_underruns();  // times the output ran dry (logged with the AX line)
// --selftest audio: close and reopen the stream as a default-device change does; frames played so far.
void audio_out_selftest_reopen();
uint64_t audio_out_played();

}  // namespace shsm::audio
