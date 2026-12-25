// Wii Remote speaker (see remote_speaker.h). Facts from WiiBrew "Wiimote", section Speaker: registers
// 0xA20001 = {0, format (0x00 ADPCM, 0x40 signed PCM8), rate divider (little endian, 12 MHz / rate;
// for ADPCM the page says 6 MHz, half the pace at which the library sends its 40-sample reports), volume (0-0xFF; PCM8 up to 0xFF, ADPCM 0x40 is loud), 0, 0}; the ADPCM is
// Yamaha's 4-bit kind, high nibble first.
//
// Most speaker sounds do not come this way: the sound mixer adds them itself (ax_hle.cpp, g_remote). What the
// game encodes on its own does.
//
// The reports come in on the Bluetooth tick, 40 samples (6.7 ms) at a time and unevenly; the output takes
// 3 ms blocks. A queue sits between them: sound starts once 40 ms are there and stops when it runs dry.
#include "audio/remote_speaker.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <mutex>

#include "core/log.h"

namespace shsm::audio {
namespace {
constexpr int kTaps = 16;
constexpr double kPi = 3.14159265358979323846;

struct Speaker {
  std::mutex m;
  std::deque<int16_t> q;
  bool adpcm = true, on = false, muted = false, playing = false;
  uint32_t rate = 6000;
  float gain = 0;
  int32_t pred = 0, step = 127;
  double pos = 0;               // between hist[7] and hist[8]
  float hist[kTaps] = {};
  uint64_t reports = 0;
  std::chrono::steady_clock::time_point first;
};
Speaker g;

void decode(Speaker& s, const uint8_t* d, size_t n) {
  static const int kDiff[8] = {1, 3, 5, 7, 9, 11, 13, 15};
  static const int kScale[8] = {230, 230, 230, 230, 307, 409, 512, 614};
  for (size_t i = 0; i < n; ++i) {
    if (!s.adpcm) {
      s.q.push_back(int16_t(int8_t(d[i]) << 8));
      continue;
    }
    for (int nib : {d[i] >> 4, d[i] & 15}) {
      int32_t delta = s.step * kDiff[nib & 7] / 8;
      s.pred = std::clamp(s.pred + ((nib & 8) ? -delta : delta), -32768, 32767);
      s.step = std::clamp((s.step * kScale[nib & 7]) >> 8, 127, 24576);
      s.q.push_back(int16_t(s.pred));
    }
  }
}

void mix(Speaker& s, int16_t* out, size_t frames, uint32_t rate) {
  if (!s.playing) {
    if (s.q.size() < s.rate / 25) return;
    s.playing = true;
  }
  const double inc = double(s.rate) / rate;
  int empty = 0;
  for (size_t i = 0; i < frames; ++i) {
    for (s.pos += inc; s.pos >= 1; s.pos -= 1) {
      std::copy(s.hist + 1, s.hist + kTaps, s.hist);
      s.hist[kTaps - 1] = s.q.empty() ? 0.0f : float(s.q.front());
      if (s.q.empty()) ++empty;
      else s.q.pop_front();
    }
    float v = 0;
    for (int k = 0; k < kTaps; ++k) {  // Hann-windowed sinc
      double x = double(k) - (kTaps / 2 - 1) - s.pos;
      double w = std::abs(x) >= kTaps / 2 ? 0 : 0.5 + 0.5 * std::cos(kPi * x / (kTaps / 2));
      v += s.hist[k] * float(w * (std::abs(x) < 1e-9 ? 1.0 : std::sin(kPi * x) / (kPi * x)));
    }
    int32_t a = int32_t(std::lround(v * s.gain));
    for (int c = 0; c < 2; ++c) out[2 * i + c] = int16_t(std::clamp(out[2 * i + c] + a, -32768, 32767));
  }
  if (empty && s.q.empty() && std::all_of(s.hist, s.hist + kTaps, [](float x) { return x == 0; })) {
    s.playing = false;
    s.pos = 0;
  }
}
}  // namespace

void remote_speaker_config(const uint8_t* r, size_t n, bool on, bool muted) {
  std::lock_guard<std::mutex> lk(g.m);
  if (on && !g.on) g.pred = 0, g.step = 127;
  g.on = on;
  g.muted = muted;
  if (n < 7) return;
  bool adpcm = r[1] != 0x40;
  uint32_t div = uint32_t(r[2] | r[3] << 8), rate = div ? 12000000u / div : 6000u;
  rate = std::clamp(rate, 1000u, 24000u);
  float gain = std::min(1.0f, float(r[4]) / (adpcm ? 127.0f : 255.0f));
  if (adpcm != g.adpcm || rate != g.rate || gain != g.gain)
    log_write(LogLevel::Info, "remote speaker: %s, %u Hz, volume 0x%02X", adpcm ? "ADPCM" : "PCM8", rate, r[4]);
  g.adpcm = adpcm;
  g.rate = rate;
  g.gain = gain;
}

void remote_speaker_data(const uint8_t* d, size_t bytes) {
  std::lock_guard<std::mutex> lk(g.m);
  if (++g.reports == 1) log_write(LogLevel::Info, "remote speaker: first sound data (%zu bytes, on %d muted %d)", bytes, g.on, g.muted);
  if (g.reports == 21 || g.reports == 201 || g.reports == 2001) {  // the pace the game really sends at, against the rate its registers name
    double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - g.first).count();
    log_write(LogLevel::Info, "remote speaker: %.0f samples a second arrive, played at %u Hz", double(g.reports - 1) * bytes * (g.adpcm ? 2 : 1) / sec, g.rate);
  }
  if (g.reports == 1) g.first = std::chrono::steady_clock::now();
  if (!g.on || g.muted) return;
  decode(g, d, bytes);
  while (g.q.size() > g.rate / 4) g.q.pop_front();  // never more than a quarter of a second behind
}

void remote_speaker_mix(int16_t* out, size_t frames, uint32_t rate) {
  std::lock_guard<std::mutex> lk(g.m);
  if (rate) mix(g, out, frames, rate);
}

// A 500 Hz tone, encoded here with the inverse of the decoder's rule, must come out of the mixer as 500 Hz at
// its level; and nothing may play after the data ends.
bool remote_speaker_selftest() {
  Speaker s;
  s.gain = 1;
  int32_t pred = 0, step = 127;
  static const int kDiff[8] = {1, 3, 5, 7, 9, 11, 13, 15}, kScale[8] = {230, 230, 230, 230, 307, 409, 512, 614};
  std::deque<uint8_t> bytes;
  for (int i = 0, cur = 0; i < 6000; ++i) {
    int32_t want = int32_t(8000 * std::sin(2 * kPi * 500 * i / 6000.0)), diff = want - pred;
    int n = std::min(7, int(std::abs(diff)) * 4 / step);
    int32_t delta = step * kDiff[n] / 8;
    pred = std::clamp(pred + (diff < 0 ? -delta : delta), -32768, 32767);
    step = std::clamp((step * kScale[n]) >> 8, 127, 24576);
    cur = cur << 4 | n | (diff < 0 ? 8 : 0);
    if (i & 1) bytes.push_back(uint8_t(cur)), cur = 0;
  }
  double re = 0, im = 0, all = 0;
  int count = 0;
  for (int block = 0; block < 400; ++block) {  // 3 ms blocks, 20-byte reports as they fall due
    while (!bytes.empty() && s.q.size() < 400) {
      uint8_t r[20];
      size_t n = 0;
      for (; n < 20 && !bytes.empty(); ++n) r[n] = bytes.front(), bytes.pop_front();
      decode(s, r, n);
    }
    int16_t out[192] = {};
    mix(s, out, 96, 32000);
    for (int i = 0; i < 96 && block >= 50 && block < 250; ++i, ++count) {
      double a = 2 * kPi * 500 * count / 32000.0;
      re += out[2 * i] * std::cos(a), im += out[2 * i] * std::sin(a), all += double(out[2 * i]) * out[2 * i];
    }
  }
  double amp = 2 * std::sqrt(re * re + im * im) / count, rest = std::sqrt(std::max(0.0, all / count - amp * amp / 2));
  int16_t tail[192] = {};
  mix(s, tail, 96, 32000);
  bool quiet = std::all_of(tail, tail + 192, [](int16_t v) { return v == 0; });
  bool ok = std::abs(amp - 8000) < 400 && rest < 800 && quiet && !s.playing;
  log_write(ok ? LogLevel::Info : LogLevel::Error, "remote speaker self-test: tone %.0f of 8000, rest %.0f, silent after %d: %s", amp,
            rest, quiet, ok ? "ok" : "FAILED");
  return ok;
}

}  // namespace shsm::audio
