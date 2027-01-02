// Entry point of the recompiled game.
//   shsm_game [--headless] [--seconds N] [--gamedata DIR] [--user DIR] [--log FILE] [--selftest threads|audio|display|speaker|notice|controls|presenter|hdr|prompts|input|resolution]
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <chrono>

#include "audio/remote_speaker.h"
#include "core/crash.h"
#include "core/loader.h"
#include "core/settings.h"
#include "core/log.h"
#include "core/profiler.h"
#include "core/memory.h"
#include "cpu/guest.h"

#if SHSM_HAVE_GENERATED
#include "gx/gx.h"
#include "audio/audio_out.h"
#include "gx/capture.h"
#include "gx/present.h"
#include "input/bindings.h"
#include "input/input.h"
#include "input/pads.h"
#if SHSM_HAVE_VULKAN
#include "gpu/auto_scale.h"
#include "gpu/gpu_thread.h"
#include "gpu/hdr.h"
#include "gpu/prompts.h"
#include "gpu/renderer.h"
#endif
#include "window.h"
#include "hw/display_sync.h"
#include "hw/vi.h"
#include "ios/di_reader.h"
#include "ios/ios.h"
#include "os/boot.h"
#include "os/guest_call.h"
#include "os/interrupts.h"
#include "os/threads.h"
#include "os/unlock.h"
#include "os/title.h"
#include "os/title_symbols.h"
#include "os/exit_codes.h"
#endif

namespace shsm {
int selftest_threads(CPU& c);
int selftest_audio();
int selftest_notice(const std::string& dir);
int selftest_presenter();
namespace input {
int selftest_controls(const std::string& dir);
}
}

namespace {
struct Options {
  bool headless = false;
  double seconds = 0.0;  // 0 = no limit
  std::string gamedata = "gamedata/extracted";
  std::string userdata = "userdata";
  std::string log = "";
  std::string selftest = "";
};

Options parse(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    auto is = [&](const char* s) { return std::strcmp(argv[i], s) == 0; };
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) shsm::fatal("option %s needs a value", argv[i]);
      return argv[++i];
    };
    if (is("--headless")) o.headless = true;
    else if (is("--seconds")) o.seconds = std::atof(next());
    else if (is("--gamedata")) o.gamedata = next();
    else if (is("--user")) o.userdata = next();
    else if (is("--log")) o.log = next();
    else if (is("--selftest")) o.selftest = next();
    else shsm::fatal("unknown option %s", argv[i]);
  }
  return o;
}

#if SHSM_HAVE_GENERATED
// Time limit for bounded runs (recomp-test-runs rules) and a heartbeat showing where the guest
// is, so a stall is visible in the log. Reads guest state racily: diagnostics only.
void start_watchdog(double seconds) {
  std::thread([seconds] {
    using clock = std::chrono::steady_clock;
    auto t0 = clock::now();
    for (int beat = 1;; ++beat) {
      std::this_thread::sleep_for(std::chrono::seconds(5));
      double el = std::chrono::duration<double>(clock::now() - t0).count();
      if (const shsm::CPU* c = shsm::os::current_cpu())
        SHSM_INFO("heartbeat %.0f s: guest function 0x%08X lr 0x%08X", el, c->pc, c->lr);
      SHSM_INFO("%s", shsm::ios::ios_debug_state().c_str());
      SHSM_INFO("%s", shsm::ios::di_debug_state().c_str());
      SHSM_INFO("%s", shsm::os::tick_debug_state().c_str());
      SHSM_INFO("%s; %s", shsm::os::sched_debug_state().c_str(), shsm::hw::dsp_debug_state().c_str());
      // GPU output stall: no new XFB copy for 10 s after the game had been drawing. Logs the CP
      // and every guest thread once per stall.
      {
        static uint64_t last_xfb = 0, same = 0;
        static bool reported = false;
        uint64_t x = shsm::gx::stats().xfb_copies;
        same = (x == last_xfb) ? same + 1 : 0;
        last_xfb = x;
        SHSM_INFO("%s", shsm::gx::cp_debug_state().c_str());
        if (same >= 2 && x > 300 && !reported) {
          reported = true;
          SHSM_WARN("GPU output stalled: no XFB copy for %llu s (after %llu); guest threads:",
                   (unsigned long long)(same * 5), (unsigned long long)x);
          shsm::os::dump_threads();
        }
        if (!same) reported = false;
      }
      if (seconds > 0 && el >= seconds) {
        SHSM_INFO("time limit of %.0f s reached: stopping", seconds);
        shsm::os::dump_threads();
        std::fflush(nullptr);
        TerminateProcess(GetCurrentProcess(), 0);  // _Exit ran DLL shutdown, which can block in the GPU driver
      }
    }
  }).detach();
}
#endif

// Windowed runs: the player's settings.ini (core/settings.h), then the renderer switches this game needs above
// the console's resolution. Only variables that are not set are filled; SHSM_PC_DEFAULTS=0 skips it all (the
// console's behaviour, for comparisons). Headless runs keep the console's behaviour so checks stay comparable.
void apply_pc_defaults(bool headless, const std::string& user) {
  const char* d = std::getenv("SHSM_PC_DEFAULTS");
  if (headless || (d && *d == '0')) return;
  SHSM_INFO("%s", shsm::settings::apply(user).c_str());
  static const char* const kDefaults[][2] = {
      {"SHSM_GPU_THREAD", "1"}, {"SHSM_DST_ALPHA", "1"}, {"SHSM_MASKED_CLEAR", "1"},
      {"SHSM_LINE_WIDTH", "1"}, {"SHSM_EFB_PAL", "1"},   {"SHSM_Z_CLAMP", "1"},
      {"SHSM_SHADOW_DEPTH", "1"}, {"SHSM_FRAME_DEFER", "1"}, {"SHSM_DISPLAY_SYNC", "1"},
  };
  for (const auto& kv : kDefaults) {
    const char* e = std::getenv(kv[0]);
    if (!e || !*e) _putenv_s(kv[0], kv[1]);
  }
}

std::string find_dol(const std::string& root) {
  namespace fs = std::filesystem;
  for (const fs::path p : {fs::path(root) / "sys" / "main.dol", fs::path(root) / "DATA" / "sys" / "main.dol"})
    if (fs::exists(p)) return p.string();
  return "";
}
}  // namespace

int main(int argc, char** argv) {
  Options opt = parse(argc, argv);
  shsm::log_init(opt.log.empty() ? nullptr : opt.log.c_str());
  SHSM_INFO("Silent Hill: Shattered Memories (%s), native build %s", shsm::title::american() ? "R5WEA4" : "SHLPA4", SHSM_VERSION);
  SHSM_INFO("gamedata=%s user=%s headless=%d seconds=%.1f vulkan=%d generated=%d", opt.gamedata.c_str(),
           opt.userdata.c_str(), opt.headless, opt.seconds, SHSM_HAVE_VULKAN, SHSM_HAVE_GENERATED);
  if (const char* m = std::getenv("RECOMPLAUNCHER_MODE"); m && !std::strcmp(m, "bigpicture")) _putenv_s("SHSM_FULLSCREEN", "1");
  apply_pc_defaults(opt.headless, opt.userdata);
  if (!std::getenv("SHSM_SHADER_CACHE")) _putenv_s("SHSM_SHADER_CACHE", (opt.userdata + "/cache").c_str());
#if !SHSM_HAVE_GENERATED
  SHSM_WARN("no generated guest code linked (run the recompiler on the extracted main.dol first)");
  return 0;
#else
  shsm::crash_handler_install();
  const char* merr = nullptr;
  if (!shsm::memory_init(&merr)) shsm::fatal("guest memory: %s", merr);
  std::string dol = find_dol(opt.gamedata), err;
  if (!std::getenv("SHSM_HD_FILE")) {  // the player's texture pack: gamedata\hd_textures.bin, above the disc's files
    std::error_code ec;
    std::filesystem::path p = std::filesystem::absolute(opt.gamedata, ec);
    for (int up = 0; up < 3 && !ec; ++up, p = p.parent_path())
      if (std::filesystem::exists(p / "hd_textures.bin", ec)) {
        _putenv_s("SHSM_HD_FILE", (p / "hd_textures.bin").string().c_str());
        break;
      }
  }
  if (dol.empty()) shsm::fatal("sys/main.dol not found under %s (README: extraction)", opt.gamedata.c_str());
  uint32_t entry = shsm::load_dol(dol, &err);
  if (!entry) shsm::fatal("loading %s: %s", dol.c_str(), err.c_str());
  SHSM_INFO("loaded %s, entry 0x%08X", dol.c_str(), entry);

  static shsm::CPU boot{};
  boot.r[1] = shsm::sym::stack_top - 0x40;
  boot.r[2] = shsm::sym::r2;
  boot.r[13] = shsm::sym::r13;
  boot.msr = 0x2032;            // FP | IR | DR | RI, interrupts off (as after the apploader)
  boot.hid2 = 0xA0000000u;      // LSQE | PSE: paired singles and quantized loads enabled
  boot.gqr[0] = 0;
  shsm::fpscr_changed(boot);
  shsm::os::threads_init(boot);
  shsm::os::interrupts_init();

  if (opt.selftest == "threads") return shsm::selftest_threads(boot);
  if (opt.selftest == "audio") return shsm::selftest_audio();  // SHSM_MUTE unset; plays silence
  if (opt.selftest == "speaker") return !shsm::audio::remote_speaker_selftest();
  if (opt.selftest == "display") return shsm::hw::selftest_display_sync();  // the field clock beside simulated monitors
  if (opt.selftest == "notice") return shsm::selftest_notice(opt.userdata + "/notice_test");  // PNGs of the "Saved" text
  if (opt.selftest == "input") return shsm::input::selftest_pads() + shsm::input::selftest_bindings();  // pad reports, bindings
  if (opt.selftest == "settings") return shsm::settings::selftest(opt.userdata);  // settings.ini
  if (opt.selftest == "controls") return shsm::input::selftest_controls(opt.userdata + "/controls_test");  // F1 overlay PNGs
#if SHSM_HAVE_VULKAN
  if (opt.selftest == "resolution") return shsm::gpu::selftest_auto_scale(opt.userdata);  // Match Display on a slow card
  if (opt.selftest == "hdr") {  // the pass for HDR10 screens, on the graphics card, without a window
    std::string why;
    if (!shsm::gpu::renderer_init(&why)) shsm::fatal("selftest hdr: %s", why.c_str());
    const int rc = shsm::gpu::hdr_selftest();
    shsm::gpu::renderer_shutdown();  // ends its threads
    return rc;
  }
  if (opt.selftest == "presenter") return shsm::selftest_presenter();  // the order pictures are shown in
  if (opt.selftest == "prompts") return shsm::gpu::prompts::selftest((opt.userdata + "/prompts_test").c_str());  // button icons
#endif
  if (!opt.selftest.empty()) shsm::fatal("unknown self-test '%s'", opt.selftest.c_str());

  // Boot: what the apploader / IOS leave behind, then the DOL entry on the boot fiber.
  shsm::os::BootOptions bo;
  bo.disc_root = std::filesystem::path(dol).parent_path().parent_path().string();
  if (!shsm::os::boot_environment(boot, bo, &err)) shsm::fatal("boot environment: %s", err.c_str());
  shsm::ios::ios_init(bo.disc_root, opt.userdata);
  shsm::os::unlock_init(boot);  // SHSM_FPS
  shsm::hw::vi_init();
  shsm::hw::ai_init();
  shsm::hw::dsp_init();
  shsm::audio::audio_out_init(32029);  // the DSP's 32 kHz is 54 MHz / 1686
  shsm::gx::gx_init();
#if SHSM_HAVE_VULKAN
  if (!std::getenv("SHSM_NO_RENDER")) {  // SHSM_NO_RENDER=1: parse GX only
    std::string rerr;
    // Button pictures for the device the player used last (gpu/prompts.h)
    shsm::gpu::prompts::set_device_source([] { return int(shsm::input::last_device()); });
    shsm::gpu::prompts::set_pull_source(&shsm::input::pull_side);
    if (!shsm::gpu::renderer_init(&rerr)) shsm::fatal("renderer: %s", rerr.c_str());
    // SHSM_GPU_THREAD=1: recording and submission off the CP thread (SHSM_PROFILE_THREAD=gpu samples it)
    shsm::gpu::gpu_thread_init([] { shsm::profiler_start_thread("gpu"); });
    shsm::gx::set_before_read(&shsm::gpu::renderer_xfb_settle);  // SHSM_FRAME_DEFER: a frame still on its way to the XFB
    // SHSM_CAPTURE_DARK=1: capture two frames when the picture turns black after bright frames
    // (up to 3 times per run): the dark-frame bug.
    if (std::getenv("SHSM_CAPTURE_DARK"))
      shsm::gpu::set_xfb_brightness_hook([](uint32_t mean) {
        static uint32_t bright_frames = 0, triggers = 0;
        if (mean >= 20) ++bright_frames;
        else if (mean < 3 && bright_frames >= 900 && triggers < 3) {  // 30 s bright first: skips the intro
          ++triggers;
          bright_frames = 0;
          SHSM_INFO("capture: picture turned black (mean %u): capturing the next 2 frames", mean);
          shsm::gx::capture_request_next(2);
        }
      });
  }
#endif
  shsm::input::input_init(!opt.headless);
  bool vk_present = false;
#if SHSM_HAVE_VULKAN
  // Swapchain presenter (SHSM_RES_SCALE > 1 / SHSM_PRESENT=vulkan): VI retraces pick the frame;
  // guest-memory frames only for XFBs the CPU drew. The GDI window then takes no frames.
  if (!opt.headless && !std::getenv("SHSM_NO_RENDER") && shsm::gpu::presenter_wanted()) {
    vk_present = true;
    shsm::gx::set_scanout_listener([](uint32_t top, bool on) {
      const shsm::hw::Scanout s = shsm::hw::vi_scanout();
      shsm::gpu::presenter_retrace(top, on, s.width, s.interlaced ? 2 * s.field_lines : s.field_lines);
    });
    shsm::gx::set_frame_listener(
        [](const shsm::gx::Frame& f) { shsm::gpu::presenter_cpu_frame(f.rgba.data(), f.width, f.height); },
        [] { return shsm::gpu::presenter_wants_cpu_frame(); });
    shsm::hw::display_sync_init(&shsm::gpu::presenter_window, &shsm::gpu::presenter_delay);
  }
#endif
  if (opt.headless) shsm::hw::display_sync_init(nullptr, nullptr);  // SHSM_DISPLAY_SYNC=test only
  shsm::gx::present_init(!opt.headless && !vk_present);
  if (!opt.headless) shsm::start_window();
  start_watchdog(opt.seconds);
  if (opt.headless)  // no window to close
    std::thread([] {
      while (!shsm::input::input_take_quit_request()) std::this_thread::sleep_for(std::chrono::milliseconds(50));
      SHSM_INFO("asked to quit: stopping");
      std::fflush(nullptr);
      TerminateProcess(GetCurrentProcess(), shsm::input::quit_to_desktop() ? shsm::exit_code::kToDesktop : shsm::exit_code::kOk);
    }).detach();
  // SHSM_MEMDUMP=<s>[,<s>...]: write MEM1 (24 MB at 0x80000000) next to the log at those seconds
  // (SHSM_MEMDUMP_MEM2=1: MEM2 too)
  // (dev: finding game variables by diffing; racy by design).
  if (const char* md = std::getenv("SHSM_MEMDUMP"); md && !opt.log.empty()) {
    std::string dir = opt.log.substr(0, opt.log.find_last_of("/\\") + 1), list = md;
    std::thread([dir, list] {
      auto t0 = std::chrono::steady_clock::now();
      size_t pos = 0;
      while (pos < list.size()) {
        size_t e = list.find(',', pos);
        double at = std::atof(list.substr(pos, e == std::string::npos ? std::string::npos : e - pos).c_str());
        pos = e == std::string::npos ? list.size() : e + 1;
        std::this_thread::sleep_until(t0 + std::chrono::duration<double>(at));
        char name[64];
        std::snprintf(name, sizeof name, "mem1_%07.2f.bin", at);
        if (FILE* f = std::fopen((dir + name).c_str(), "wb")) {
          std::fwrite(shsm::host(0x80000000u), 1, 24u << 20, f);
          std::fclose(f);
          SHSM_INFO("memdump: %s", name);
        }
        if (const char* m2 = std::getenv("SHSM_MEMDUMP_MEM2"); m2 && *m2 == '1') {  // + MEM2 (64 MB at 0x90000000)
          std::snprintf(name, sizeof name, "mem2_%07.2f.bin", at);
          if (FILE* f = std::fopen((dir + name).c_str(), "wb")) {
            std::fwrite(shsm::host(0x90000000u), 1, 64u << 20, f);
            std::fclose(f);
          }
        }
      }
    }).detach();
  }
  if (!opt.log.empty()) {  // SHSM_PROFILE: report next to the log
    std::string dir = opt.log.substr(0, opt.log.find_last_of("/\\") + 1);
    shsm::profiler_start((dir + "profile.txt").c_str());
  }
  SHSM_INFO("starting __start at 0x%08X", entry);
  shsm::call_guest(boot, entry);
  shsm::fatal("__start returned (function 0x%08X)", boot.pc);
#endif
}
