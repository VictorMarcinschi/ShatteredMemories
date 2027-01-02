# ShatteredMemories.exe

The one program a player starts. Its menus are drawn with Vulkan (`frontend/vk_ui.cpp`); the look is made of shaders
and Windows' own Bahnschrift font, with nothing from the game.

| Page | What it does |
|---|---|
| Play | starts the game and hides until it ends (Quit to Desktop in the game's main menu ends both); says why when it stopped with an error |
| Set Up | shown in place of Play until the game is built: choose the disc image or the extracted disc and, if you have one, an HD texture pack; see the progress |
| Update | shown in place of Play when the built game is of another version than the release (`gamedata\ready.txt` and `VERSION`): compiles it again from the kept files |
| Settings | every setting with its explanation, saved at once |
| Controls | every action with its keys and controller buttons; select one and press the new input |

Mouse, keyboard, Xbox and PlayStation controllers all work in the menus. F11 switches fullscreen.

## Command line

| | |
|---|---|
| (nothing) | the menu |
| `--play [game options]` | straight into the game; the exit code is the game's |
| `--prepare --game=<folder or image> [--textures=<pack>]` | the set-up without a window, progress on standard output; `--accept-msvc-license --accept-sdk-license` let it download the compiler, `--fetch-dolphin-tool` the tool that reads a disc image ([PACKAGING.md](PACKAGING.md)) |
| `--user <folder>` | another place for settings, saves and logs |
| `--preview <folder> [--size WxH]` | every page as a PNG, without a window |

With `RECOMPLAUNCHER=1` in the environment the menu is skipped, as RecompLauncher has its own settings and Play button.
Exit codes: 0 closed normally, 3 the game stopped with an error, 20 not set up yet, 21 Windows could not start the game,
22 built by another version: the set-up has to run again.

## Files

Everything is under `userdata\` beside the program, or `%RECOMPLAUNCHER_DATA%\user` under RecompLauncher:

| | |
|---|---|
| `settings.ini` | `[game]`, `[video]`, `[sound]`, `[controls]`, `[keys]`, `[pad]`; the table is in `runtime/core/settings.cpp` |
| `nand\` | the game's saves |
| `logs\game.log` | the last five runs |
| `cache\shaders.bin` | which shader variants this PC has needed, compiled again at the next start |
| `cache\auto_scale.txt` | the resolution "Match Display" uses if the graphics card was too slow for the monitor's |
