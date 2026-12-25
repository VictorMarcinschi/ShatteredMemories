# Releases and the set-up

A release is a zip: `ShatteredMemories.exe`, `recomplauncher.json`, the source, and `tools\setup.ps1`. It holds
nothing from the game. The set-up makes the game on the player's PC:

1. checks for Visual Studio (or its Build Tools) with C++, clang and CMake, and for the Vulkan SDK;
2. checks every file of the extracted disc against `tools/recomp/config/SHLPA4/extract_sha1.txt` (hashes only) and
   copies it to `gamedata\extracted\DATA`;
3. builds the recompiler and translates `main.dol` to C++ in `generated\`;
4. makes `gamedata\icon.ico` from the title logo in the disc's channel banner (`shsm_recomp icon`,
   `tools/recomp/src/icon.cpp`);
5. compiles the translated code with the runtime, and that icon, to `build\release\shsm_game.exe`.

`ShatteredMemories.exe` is in the release, so its file carries the project's own icon (`frontend/icon/own.ico`, drawn by
`tools/release/own_icon.py`). Its window and taskbar button show the disc's icon as soon as that is there. The game gets
the project's own icon too if the one from the disc cannot be made. `package.ps1` lets no other icon into a release.

`gamedata\ready.txt` holds the version and is written last, so a cancelled set-up never looks finished. Running the
set-up again skips what is done; with the same version it prints `progress 1 Already built`. An update builds
again from the kept files, without the disc.

A disc image works when Dolphin's `DolphinTool.exe` is on the PC (in the PATH, in Program Files, or named by the
`DOLPHIN_TOOL` variable). This project never decrypts and contains no keys.

## Making a release

1. Raise `VERSION`. Any change to what the set-up builds needs a new version.
2. `tools\build.ps1 -Config Release -Target shsm_frontend`
3. `tools\release\package.ps1` writes `out\ShatteredMemories-<version>-Windows-x64.zip`.

`recomplauncher.json` repeats the settings table (`runtime/core/settings.cpp`) and the action table
(`runtime/input/bindings.cpp`); change them together. Its schema: https://recomplauncher.com/schema/recomplauncher.json
