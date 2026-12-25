// WASAPI shared-mode output (see audio_out.h). The guest thread pushes blocks into a ring; a host
// thread feeds the device and follows Windows' default playback device (below).
// AUTOCONVERTPCM lets Windows resample 32 kHz to the mix format.
#include "audio/audio_out.h"

#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/remote_speaker.h"
#include "core/log.h"

namespace shsm::audio {
namespace {
std::mutex g_mutex;
std::vector<int16_t> g_ring;  // interleaved stereo, host order
size_t g_read = 0, g_write = 0, g_fill = 0;
std::atomic<bool> g_open{false};
uint32_t g_rate = 32000;
bool g_muted = false;
bool g_silent = false;  // SHSM_MUTE=2 (tests): the device runs, but gets silence
FILE* g_dump = nullptr;  // SHSM_AUDIO_DUMP=<file.wav>: everything the AI plays (also when muted)
uint32_t g_dump_bytes = 0;
std::atomic<bool> g_wireless{false};     // the device is a Bluetooth one
std::atomic<uint64_t> g_pushed{0};
std::atomic<float> g_device_ms{0};       // written but not yet played, by the stream's own clock
std::atomic<float> g_queue_ms{0};        // the same by the time stamps of what leaves Windows' mixer (DeviceQueue)
// The stream's clock leaves out what already waits in the device when another program plays there, and after a dropout:
// 40 ms instead of 224 with one pair of headphones. The stamps do not.
float device_ms() { return std::max(g_device_ms.load(), g_queue_ms.load()); }

void dump_header() {
  if (!g_dump) return;
  uint32_t data = g_dump_bytes, riff = 36 + data, rate = g_rate, br = g_rate * 4;
  uint16_t fmt = 1, ch = 2, align = 4, bits = 16;
  uint32_t fmt_len = 16;
  std::fseek(g_dump, 0, SEEK_SET);
  std::fwrite("RIFF", 1, 4, g_dump); std::fwrite(&riff, 4, 1, g_dump); std::fwrite("WAVEfmt ", 1, 8, g_dump);
  std::fwrite(&fmt_len, 4, 1, g_dump); std::fwrite(&fmt, 2, 1, g_dump); std::fwrite(&ch, 2, 1, g_dump);
  std::fwrite(&rate, 4, 1, g_dump); std::fwrite(&br, 4, 1, g_dump); std::fwrite(&align, 2, 1, g_dump);
  std::fwrite(&bits, 2, 1, g_dump); std::fwrite("data", 1, 4, g_dump); std::fwrite(&data, 4, 1, g_dump);
  std::fseek(g_dump, 0, SEEK_END);
}

void push_frames(const int16_t* s, size_t frames) {
  std::lock_guard<std::mutex> lk(g_mutex);
  size_t cap = g_ring.size() / 2;
  for (size_t i = 0; i < frames; ++i) {
    if (g_fill == cap) {  // full (device stalled): drop the oldest
      g_read = (g_read + 1) % cap;
      --g_fill;
    }
    g_ring[2 * g_write] = s[2 * i];
    g_ring[2 * g_write + 1] = s[2 * i + 1];
    g_write = (g_write + 1) % cap;
    ++g_fill;
  }
}

// Jitter buffer: the guest delivers 3 ms blocks unevenly (catch-up after busy frames), so play starts at a target
// fill and, after running dry, waits until that is back instead of chopping. The guest's clock and the device's never
// run at quite the same rate: left alone the surplus piles up (7 ms a minute with one pair of headphones) until the
// ring is full and every sound comes a fifth of a second late. So the ring is read a little faster or slower, up to
// 1 %, to keep its mean fill at the target. Running dry raises the target.
bool g_primed = false;
uint64_t g_underruns = 0;
constexpr double kFirstMs = 40, kMostMs = 90;
double g_target_ms = kFirstMs, g_mean_fill = 0, g_phase = 0;  // g_phase: 0..1 between frame g_read and the next
size_t pop_frames(int16_t* d, size_t frames) {
  std::lock_guard<std::mutex> lk(g_mutex);
  const size_t cap = g_ring.size() / 2;
  const double target = g_rate * g_target_ms / 1000.0;
  if (!g_primed) {
    if (double(g_fill) < target) return 0;
    g_primed = true;
    g_mean_fill = double(g_fill);
    g_phase = 0;
  }
  g_mean_fill += (double(g_fill) - g_mean_fill) * 0.02;
  const double off = (g_mean_fill - target) / target;
  const double step = 1.0 + (std::abs(off) < 0.05 ? 0.0 : std::clamp(off * 0.02, -0.01, 0.01));
  size_t n = 0;
  for (; n < frames && g_fill >= 2; ++n) {
    const size_t next = (g_read + 1) % cap;
    for (int k = 0; k < 2; ++k)
      d[2 * n + k] = int16_t(std::lround(g_ring[2 * g_read + k] * (1.0 - g_phase) + g_ring[2 * next + k] * g_phase));
    g_phase += step;
    while (g_phase >= 1.0 && g_fill > 0) g_phase -= 1.0, g_read = (g_read + 1) % cap, --g_fill;
  }
  if (n < frames) {  // ran dry: refill to a higher target
    g_primed = false;
    ++g_underruns;
    g_target_ms = std::min(kMostMs, g_target_ms + 10);
  }
  return n;
}

}  // namespace
uint64_t audio_underruns() { return g_underruns; }
uint64_t audio_out_pushed() { return g_pushed; }
float audio_out_device_ms() { return device_ms(); }
float audio_out_delay_ms() {
  if (!g_open) return 0;
  size_t fill;
  {
    std::lock_guard<std::mutex> lk(g_mutex);
    fill = g_fill;
  }
  return float(fill) * 1000.0f / float(g_rate) + device_ms();
}
float audio_out_heard_ms() {
  static const float set = [] {
    const char* e = std::getenv("SHSM_SOUND_DELAY");
    return e ? std::clamp(float(std::atof(e)), -500.0f, 1000.0f) : 0.0f;  // not a number: 0
  }();
  return g_open ? std::max(0.0f, audio_out_delay_ms() + set) : 0.0f;
}
namespace {

std::atomic<uint64_t> g_played{0};  // frames handed to the device (self-test)

// The output follows Windows' default playback device (headphones plugged in
// while the game runs). The device is opened once per default device: a change of default
// (IMMNotificationClient::OnDefaultDeviceChanged, render / console role) or a lost device
// (AUDCLNT_E_DEVICE_INVALIDATED from the stream) closes the stream and opens the new default;
// with no device at all it waits for one (device added / state changed, or every 2 s). The ring
// keeps the newest 200 ms meanwhile, and the jitter buffer refills before play resumes.
std::atomic<bool> g_reopen{false};
std::atomic<int> g_reopen_test{0};  // selftest: forced reopens requested
HANDLE g_wake = nullptr;            // auto-reset: the device thread looks at g_reopen / retries

struct DeviceNotify final : IMMNotificationClient {
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }  // one static instance for the process
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** p) override {
    if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
      *p = static_cast<IMMNotificationClient*>(this);
      return S_OK;
    }
    *p = nullptr;
    return E_NOINTERFACE;
  }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
    if (flow == eRender && role == eConsole) {
      g_reopen = true;
      SetEvent(g_wake);
    }
    return S_OK;
  }
  // A device appearing or becoming active matters only while none is open (the retry below).
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
    SetEvent(g_wake);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
    SetEvent(g_wake);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
};
DeviceNotify g_notify;

// PKEY_Device_FriendlyName ({a45c254e-df1c-4efd-8020-67d146a850e0}, 14; functiondiscoverykeys_devpkey.h),
// spelled out so this file needs no INITGUID.
constexpr PROPERTYKEY kFriendlyName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

std::string device_name(IMMDevice* dev) {
  std::string out = "?";
  IPropertyStore* ps = nullptr;
  if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps))) return out;
  PROPVARIANT v;
  PropVariantInit(&v);
  if (SUCCEEDED(ps->GetValue(kFriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, nullptr, 0, nullptr, nullptr);
    if (n > 1) {
      out.assign(size_t(n - 1), '\0');
      WideCharToMultiByte(CP_UTF8, 0, v.pwszVal, -1, out.data(), n, nullptr, nullptr);
    }
  }
  PropVariantClear(&v);
  ps->Release();
  return out;
}

// PKEY_Device_EnumeratorName: the bus the endpoint's device hangs on ("BTHENUM", "BTHLEENUM", "USB", "HDAUDIO").
bool is_wireless(IMMDevice* dev) {
  constexpr PROPERTYKEY kBus = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 24};
  IPropertyStore* ps = nullptr;
  if (FAILED(dev->OpenPropertyStore(STGM_READ, &ps))) return false;
  PROPVARIANT v;
  PropVariantInit(&v);
  const bool bt = SUCCEEDED(ps->GetValue(kBus, &v)) && v.vt == VT_LPWSTR && v.pwszVal && !wcsncmp(v.pwszVal, L"BTH", 3);
  PropVariantClear(&v);
  ps->Release();
  return bt;
}

struct Stream {
  IMMDevice* dev = nullptr;
  IAudioClient* client = nullptr;
  IAudioRenderClient* render = nullptr;
  IAudioClock* clock = nullptr;
  UINT64 freq = 0, written = 0;
  UINT32 frames = 0;
  void close() {
    if (client) client->Stop();
    if (render) render->Release();
    if (clock) clock->Release();
    if (client) client->Release();
    if (dev) dev->Release();
    *this = {};
  }
};

// How far ahead Windows stamps what leaves its mixer: each packet of a loopback capture carries the time at which the
// device plays it. Open for one second after a stream has settled; only the time stamps are read, never the sound.
struct DeviceQueue {
  IAudioClient* client = nullptr;
  IAudioCaptureClient* cap = nullptr;
  double most = 0;
  void open(IMMDevice* dev) {
    WAVEFORMATEX* wf = nullptr;
    HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client));
    if (SUCCEEDED(hr)) hr = client->GetMixFormat(&wf);
    if (SUCCEEDED(hr)) hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, wf, nullptr);
    if (SUCCEEDED(hr)) hr = client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap));
    if (SUCCEEDED(hr)) hr = client->Start();
    if (wf) CoTaskMemFree(wf);
    if (FAILED(hr)) close();
  }
  void poll() {
    UINT32 n = 0;
    while (cap && SUCCEEDED(cap->GetNextPacketSize(&n)) && n) {
      BYTE* b = nullptr;
      DWORD flags = 0;
      UINT64 pos = 0, at = 0;  // at: 100 ns
      if (FAILED(cap->GetBuffer(&b, &n, &flags, &pos, &at))) return;
      LARGE_INTEGER now, f;
      QueryPerformanceCounter(&now), QueryPerformanceFrequency(&f);
      const double ahead = double(at) / 1e4 - double(now.QuadPart) * 1000.0 / double(f.QuadPart);
      if (!(flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) && ahead < 2000) most = std::max(most, ahead);
      cap->ReleaseBuffer(n);
    }
  }
  void close() {
    if (client) client->Stop();
    if (cap) cap->Release();
    if (client) client->Release();
    client = nullptr, cap = nullptr;
  }
};

HRESULT open_stream(IMMDeviceEnumerator* en, HANDLE ev, Stream& s, std::string& name) {
  WAVEFORMATEX wf{};
  wf.wFormatTag = WAVE_FORMAT_PCM;
  wf.nChannels = 2;
  wf.nSamplesPerSec = g_rate;
  wf.wBitsPerSample = 16;
  wf.nBlockAlign = 4;
  wf.nAvgBytesPerSec = g_rate * 4;
  HRESULT hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &s.dev);
  if (SUCCEEDED(hr)) {
    name = device_name(s.dev);
    hr = s.dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&s.client));
  }
  if (SUCCEEDED(hr))
    hr = s.client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                              AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                  AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                              200000 /* 20 ms */, 0, &wf, nullptr);
  if (SUCCEEDED(hr)) hr = s.client->SetEventHandle(ev);
  if (SUCCEEDED(hr)) hr = s.client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&s.render));
  if (SUCCEEDED(hr)) hr = s.client->GetBufferSize(&s.frames);
  if (SUCCEEDED(hr) && SUCCEEDED(s.client->GetService(__uuidof(IAudioClock), reinterpret_cast<void**>(&s.clock))))
    s.clock->GetFrequency(&s.freq);
  if (SUCCEEDED(hr)) hr = s.client->Start();
  if (FAILED(hr)) s.close();
  return hr;
}

void device_thread() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IMMDeviceEnumerator* en = nullptr;
  HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                reinterpret_cast<void**>(&en));
  if (FAILED(hr)) {
    log_write(LogLevel::Warn, "audio: WASAPI not available (0x%08lX): no sound", hr);
    return;
  }
  if (FAILED(hr = en->RegisterEndpointNotificationCallback(&g_notify)))
    log_write(LogLevel::Warn, "audio: no device notifications (0x%08lX): the output will not follow a new default device", hr);
  HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::vector<int16_t> tmp;
  bool waiting_logged = false;
  for (;;) {
    g_reopen = false;
    Stream s;
    std::string name;
    hr = open_stream(en, ev, s, name);
    if (FAILED(hr)) {
      if (!waiting_logged)
        log_write(LogLevel::Warn, "audio: no output device (0x%08lX): no sound until one is available", hr);
      waiting_logged = true;
      WaitForSingleObject(g_wake, 2000);
      continue;
    }
    waiting_logged = false;
    log_write(LogLevel::Info, "audio: WASAPI shared output on \"%s\", %u Hz stereo, buffer %u frames", name.c_str(), g_rate,
              s.frames);
    {
      std::lock_guard<std::mutex> lk(g_mutex);
      g_primed = false;  // refill the jitter buffer on the new device
    }
    g_wireless = is_wireless(s.dev);
    REFERENCE_TIME lat = 0, period = 0, least = 0;
    s.client->GetStreamLatency(&lat);
    s.client->GetDevicePeriod(&period, &least);
    log_write(LogLevel::Info, "audio: stream latency %.1f ms, device period %.1f ms (least %.1f)%s", lat / 1e4, period / 1e4, least / 1e4,
              g_wireless ? ", Bluetooth" : "");
    g_open = true;
    g_device_ms = 0, g_queue_ms = 0;
    DeviceQueue queue;
    const uint64_t opened = GetTickCount64();
    int step = 0;  // of the queue's measurement: 0 not yet, 1 running, 2 done
    const char* why = nullptr;
    HANDLE waits[2] = {ev, g_wake};
    while (!why) {
      WaitForMultipleObjects(2, waits, FALSE, 100);
      if (g_reopen) {
        why = "the default device changed";
        break;
      }
      if (g_reopen_test > 0) {
        --g_reopen_test;
        why = "self-test";
        break;
      }
      UINT32 pad = 0;
      if (FAILED(hr = s.client->GetCurrentPadding(&pad))) {
        why = hr == AUDCLNT_E_DEVICE_INVALIDATED ? "the device went away" : "the stream failed";
        break;
      }
      const UINT32 want = s.frames - pad;
      if (!want) continue;
      BYTE* buf = nullptr;
      if (FAILED(hr = s.render->GetBuffer(want, &buf))) {
        why = hr == AUDCLNT_E_DEVICE_INVALIDATED ? "the device went away" : "the stream failed";
        break;
      }
      tmp.assign(size_t(want) * 2, 0);
      pop_frames(tmp.data(), want);  // underrun: silence
      if (g_silent) std::fill(tmp.begin(), tmp.end(), int16_t(0));
      std::memcpy(buf, tmp.data(), size_t(want) * 4);
      s.render->ReleaseBuffer(want, 0);
      g_played += want;
      s.written += want;
      UINT64 at = 0;
      if (s.clock && s.freq && SUCCEEDED(s.clock->GetPosition(&at, nullptr))) {  // what the device says it has played
        const double behind = (double(s.written) / g_rate - double(at) / double(s.freq)) * 1000.0;
        if (behind > 0 && behind < 2000) g_device_ms = float(g_device_ms + (behind - g_device_ms) * 0.05);
      }
      const uint64_t age = GetTickCount64() - opened;
      if (step == 0 && age > 1500) queue.open(s.dev), step = 1;
      if (step == 1) queue.poll();
      if (step == 1 && age > 2500) {
        queue.close(), step = 2;
        // The stamp is of a packet's first frame and one mixer period early: 20 ms, checked on a wired output.
        if (queue.most > 0) g_queue_ms = float(std::max(0.0, s.frames * 1000.0 / g_rate + queue.most - 20.0));
        log_write(LogLevel::Info, "audio: the device plays %.0f ms after the mixer by its stream, %.0f ms by the time stamps",
                  g_device_ms.load(), g_queue_ms.load());
      }
    }
    queue.close();
    log_write(LogLevel::Info, "audio: output on \"%s\" closed: %s (0x%08lX); opening the default device", name.c_str(), why,
              hr);
    s.close();
  }
}
}  // namespace

void audio_out_init(uint32_t rate) {
  const char* m = std::getenv("SHSM_MUTE");
  g_muted = m && *m == '1';
  g_silent = m && *m == '2';
  g_rate = rate;
  g_ring.assign(size_t(rate) / 5 * 2, 0);  // 200 ms
  if (const char* d = std::getenv("SHSM_AUDIO_DUMP")) {
    g_dump = std::fopen(d, "wb");
    if (g_dump) {
      dump_header();
      log_write(LogLevel::Info, "audio: dumping the AI output to %s", d);
    }
  }
  if (g_muted) {
    log_write(LogLevel::Info, "audio: muted (SHSM_MUTE=1)");
    return;
  }
  g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  std::thread(device_thread).detach();
}

void audio_out_selftest_reopen() {
  ++g_reopen_test;
  if (g_wake) SetEvent(g_wake);
}
uint64_t audio_out_played() { return g_played; }

void audio_out_push(const uint8_t* p, uint32_t bytes, uint32_t rate) {
  int16_t s[2 * 512];
  uint32_t frames = std::min<uint32_t>(bytes / 4, 512);
  for (uint32_t i = 0; i < 2 * frames; ++i) s[i] = int16_t(p[2 * i] << 8 | p[2 * i + 1]);
  remote_speaker_mix(s, frames, rate);
  g_pushed += frames;
  if (g_dump) {
    std::fwrite(s, 4, frames, g_dump);
    g_dump_bytes += frames * 4;
    if ((g_dump_bytes & 0xFFFF) < frames * 4) {  // keep the header current (the run ends with _Exit)
      dump_header();
      std::fflush(g_dump);
    }
  }
  if (g_muted || !g_open) return;
  if (rate != g_rate)
    log_once(0xA0D00000ull | rate, LogLevel::Warn, "audio: AI DMA at %u Hz, output opened at %u Hz", rate, g_rate);
  push_frames(s, frames);
}

}  // namespace shsm::audio
