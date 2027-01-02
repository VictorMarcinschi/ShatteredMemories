// Where things are, starting the game, and why it ended (docs/LAUNCHER.md).
#pragma once
#include <windows.h>

#include <string>

namespace fe {
constexpr int kExitNotBuilt = 20;     // the set-up has not run yet
constexpr int kExitCannotStart = 21;  // Windows could not start the game program
constexpr int kExitOutdated = 22;     // the built game is of another version than this release

std::wstring wide(const std::string& s);
std::string utf8(const std::wstring& s);

struct Paths {
  std::string root;  // the program's folder
  std::string game;  // the built game program
  std::string disc;  // the extracted game files
  std::string user;  // settings, saves, logs
};
Paths find_paths(const std::string& user);
bool game_ready(const Paths& p);     // built, and by this version's set-up
// Built by another version's set-up, or an update's set-up did not finish: the old game would run without a word and know
// nothing of the new settings. In a release only; a checkout has no set-up.
bool game_outdated(const Paths& p);
void forget_ready(const Paths& p);  // RecompLauncher then sees that the set-up has to run again

struct Launch {
  HANDLE process = nullptr;
  DWORD pid = 0;
  std::string log;
};
// Starts the game fullscreen or windowed as settings.ini says; `extra` is appended to its command line.
bool launch_game(const Paths& p, const std::string& extra, Launch* out, std::string* err);
std::string exit_reason(const Launch& l, DWORD code);  // one sentence for the player
bool pick_folder(HWND owner, const char* title, std::string* out);
bool pick_disc_image(HWND owner, const char* title, std::string* out);
bool pick_archive(HWND owner, const char* title, std::string* out);  // a .rar, .zip or .7z
}  // namespace fe
