// The set-up: runs tools/setup.ps1, which makes the game from the player's disc (docs/LAUNCHER.md).
#pragma once
#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>

#include "game.h"

namespace fe {
// Microsoft's licences for the compiler and the Windows SDK, which the set-up downloads to a PC without Visual Studio, and
// only when the player has accepted both; and whether it may fetch Dolphin's DolphinTool.exe, which reads a disc image.
struct Accepted {
  bool msvc = false, sdk = false, dolphin = false;
};
inline constexpr const wchar_t* kLicences[] = {L"https://go.microsoft.com/fwlink/?LinkId=2327714", L"https://aka.ms/WinSDKLicenseURL"};

// Without a window, its lines passed on (RecompLauncher's protocol); returns the exit code.
int run_prepare(const Paths& p, const std::string& game, const std::string& textures, Accepted accepted);

struct Setup {  // the same in the background for the launcher's own page
  enum State { kIdle, kRunning, kDone, kFailed };
  State state = kIdle;
  std::string text;
  float progress = 0;

  void start(const Paths& p, const std::string& game, const std::string& textures, Accepted accepted);
  bool poll();  // main thread, every frame; true when it has just ended
  void stop();  // ends the set-up and everything it started
  ~Setup() { stop(); }

 private:
  void read(HANDLE pipe, HANDLE process);
  std::thread reader_;
  HANDLE job_ = nullptr;
  std::mutex mu_;
  std::string line_, last_;
  float at_ = 0;
  std::atomic<int> code_{-1};
};
}  // namespace fe
