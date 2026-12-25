// Process exit codes of the game exe that other programs read (the PC launcher, docs/LAUNCHER.md).
// Header only, no dependencies: frontend/ includes it too.
#pragma once

namespace shsm::exit_code {
constexpr int kOk = 0;          // window closed, time limit reached
constexpr int kFatal = 3;       // shsm::fatal, crash handler
constexpr int kBackToMenu = 64; // the game asked for another program (OSExec)
constexpr int kToDesktop = 65;  // "Quit to Desktop" in the main menu: the PC launcher ends too
}  // namespace shsm::exit_code
