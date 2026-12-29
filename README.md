# Silent Hill: Shattered Memories, native for Windows

**Play the Wii version of Silent Hill: Shattered Memories as a native Windows game, in up to 4K at 60 fps and more.**

Silent Hill: Shattered Memories is a psychological horror game: Harry Mason searches a frozen town for his missing
daughter, with a flashlight, a phone and no weapons. This project turns the Wii release (Europe SHLPA4 or USA R5WEA4) into a Windows
program. It is a static recompilation, not an emulator: the game's own code is translated to C++ once and compiled on
your PC, and a new runtime takes the console's place, with Vulkan graphics, sound, saves and modern controls.

The pointing, swinging and shaking of the Wii Remote is on keyboard and mouse or an Xbox or PlayStation controller, and
the hints in the game show the buttons you use.

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

<table>
<tr>
<td><a href="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/flashlight-in-the-snow.jpg"><img src="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/flashlight-in-the-snow.jpg" alt="Harry in a snowy yard at night with his flashlight; the hint shows the W key"></a></td>
<td><a href="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/the-crash.jpg"><img src="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/the-crash.jpg" alt="The wrecked red car from above, Harry lying in the snow"></a></td>
</tr>
<tr>
<td><a href="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/map-of-silent-hill.jpg"><img src="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/map-of-silent-hill.jpg" alt="A framed map of Silent Hill in the light of the flashlight"></a></td>
<td><a href="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/settings-menu.jpg"><img src="https://raw.githubusercontent.com/VictorMarcinschi/ShatteredMemories/main/screenshots/settings-menu.jpg" alt="The settings page of the PC menu"></a></td>
</tr>
</table>

- Resolution up to 4K, 60 to 240 frames per second at the right game speed
- Keyboard and mouse, Xbox and PlayStation controllers, with matching pictures in the game's hints
- F1 shows the current controls; everything can be rebound
- Takes your own HD texture pack ([docs/HD_TEXTURES.md](docs/HD_TEXTURES.md); not included)
- A menu for settings and controls, or RecompLauncher's

**No game files are included.** You need your own disc.

## How to play

1. Start `ShatteredMemories.exe`, choose Set Up and select your disc image (ISO, RVZ, WBFS, CISO, GCZ or WIA), or the
   folder of its extracted Data Partition.
2. Wait a few minutes: the game is compiled once on your PC. What is missing there is downloaded into the game's folder:
   Microsoft's compiler and Windows SDK (130 MB), once you have accepted their licences, and
   [Dolphin](https://dolphin-emu.org/)'s disc tool (20 MB) to read a disc image. Nothing is installed in Windows.
3. Play.

You need Windows 10 or 11 (64-bit), a processor with AVX2, a graphics card with Vulkan 1.3 and about 8 GB of space.

Settings, saves and logs are in `userdata\` beside the program ([docs/LAUNCHER.md](docs/LAUNCHER.md)).

## State

This is an early version: the opening, the menus and the first streets run; the whole game has not been played
through yet. See [docs/STATUS.md](docs/STATUS.md).

## Documents

[Controls](docs/CONTROLS.md) · [The menu](docs/LAUNCHER.md) · [HD textures](docs/HD_TEXTURES.md) · [Status](docs/STATUS.md) ·
[How it works](docs/DISCOVERY.md) · [Releases and the set-up](docs/PACKAGING.md)

## Licence

MIT for this project's code ([LICENSE](LICENSE)). The game, its name and its content belong to their owners; this
project is not affiliated with them. Tools used: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
