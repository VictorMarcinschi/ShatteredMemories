# Releases and the set-up

A release is a zip: `ShatteredMemories.exe`, `recomplauncher.json`, the source, the compiled shaders
(`prebuilt\shaders`), and `tools\setup.ps1`. It holds nothing from the game. The set-up makes the game on the player's PC:

1. looks for Visual Studio (or its Build Tools) with C++, clang 22 or newer and CMake; without it, downloads the compiler (below);
2. extracts the disc image with Dolphin's tool (below), checks every file against the list of that disc, `tools/recomp/config/<disc>/extract_sha1.txt` (hashes only), and
   keeps it in `gamedata\extracted\DATA`;
3. builds the recompiler and translates `main.dol` to C++ in `generated\`;
4. makes `gamedata\icon.ico` from the title logo in the disc's channel banner (`shsm_recomp icon`,
   `tools/recomp/src/icon.cpp`);
5. compiles the translated code with the runtime, and that icon, to `build\release\shsm_game.exe`.

A player's own HD texture pack is converted along the way ([HD_TEXTURES.md](HD_TEXTURES.md)). Neither the pack nor
`gamedata\hd_textures.bin` ever goes into a release.

`ShatteredMemories.exe` is in the release, so its file carries the project's own icon (`frontend/icon/own.ico`, drawn by
`tools/release/own_icon.py`). Its window and taskbar button show the disc's icon as soon as that is there. The game gets
the project's own icon too if the one from the disc cannot be made. `package.ps1` lets no other icon into a release.

`gamedata\ready.txt` holds the version and is written last, so a cancelled set-up never looks finished. Running the
set-up again skips what is done; with the same version it prints `progress 1 Already built`. An update builds
again from the kept files, without the disc.

Ninja goes by the dates of the files, and those in a zip do not tell what is new on the player's PC. `gamedata\sources.txt`
holds the SHA-256 of every source file of the last set-up: the set-up dates those that changed, and any dated in the future, now.

## The disc image

Dolphin's `DolphinTool.exe` reads it: the one of this PC (in the PATH, in Program Files, or named by the `DOLPHIN_TOOL`
variable) or, with `--fetch-dolphin-tool`, one downloaded to `buildtools\dolphin`. That is one official release from
dolphin-emu.org, named with its SHA-256 at `$DolphinRelease` in `tools\toolchain.ps1`; only that program is kept of it. It is
run as a separate program and is neither in the release nor in the repository (it is under the GPL). This project never
decrypts and contains no keys.

The European (SHLPA4) and the American disc (R5WEA4) work. One folder holds the game of one of them: with the other one the
set-up stops and says so. Any other disc is refused before anything is downloaded. The extracted files are moved, not copied, so the set-up needs
3.5 GB for them once.

## The compiler

A PC without Visual Studio, or with a clang older than 22 in it (Visual Studio 2022 has 19), gets the compiler in `buildtools\`, in the game's folder: clang-cl, lld, CMake, Ninja, the C++
library and the Windows SDK, 130 MB to download and about 500 MB on the drive. Nothing is installed in Windows, no
administrator rights are needed, and later updates use it again.

`tools\toolchain.txt` lists every file: which of Microsoft's packages it is in, where, and its SHA-256. The packages are
zips on Microsoft's own servers (Visual Studio's and nuget.org), and `tools\toolchain.ps1` fetches only the parts it needs.
An interrupted download goes on where it stopped. None of it is in the release or the repository.

The player accepts Microsoft's two licences first: the ticks in RecompLauncher (`prepare.options`), the button in the menu,
or `--accept-msvc-license --accept-sdk-license`. Without them the set-up stops with code 2 and downloads nothing.

`python -I tools\release\toolchain_list.py` writes the list anew from the Visual Studio installed here, after an update of it.
Microsoft may remove old packages one day; a new list in a new release is the remedy.

Nobody needs the Vulkan SDK to build a release: the headers and the loader's export list are in `third_party/vulkan`. A
checkout has no `prebuilt\shaders` and needs `glslangValidator`, which is in that SDK.

## Making a release

1. Raise `VERSION`. Any change to what the set-up builds needs a new version.
2. `tools\build.ps1 -Config Release -Target shsm_frontend`
3. Try the set-up of a machine without tools, from a disc image: `tools\release\test_toolchain.ps1 -Image <file>`.
4. `tools\release\package.ps1` writes `out\ShatteredMemories-<version>-Windows-x64.zip`.

`recomplauncher.json` repeats the settings table (`runtime/core/settings.cpp`) and the action table
(`runtime/input/bindings.cpp`); change them together. Its schema: https://recomplauncher.com/schema/recomplauncher.json
