# HD texture pack

The game can draw the textures of an HD pack made for the Wii version in Dolphin: `.dds` files named `tex1_...`.
**No pack is part of this project or its releases.** You bring your own copy, and the set-up converts it on your PC.

Tested with the pack for the American disc (`R5WEA4_DDS`, 6,897 files at four times the size, 4.4 GB as a `.rar`).

## Using it

- **While setting up:** on the Set Up page choose "HD texture pack..." first, then the disc.
- **Later:** in Settings, change "HD Textures"; with no pack there yet, this asks for the file.
- **RecompLauncher:** in Easy Setup it is under Add-ons, optional (`inputs` in `recomplauncher.json`).
- **Command line:** `ShatteredMemories.exe --prepare --game=<disc> --textures=<pack>`, or `tools\setup.ps1 -Game <disc> -Textures <pack>`.

The pack can be the `.rar`, `.zip` or `.7z` as it came, or the unpacked folder. Converting the tested one needs 25 GB free for
a few minutes; the result, `gamedata\hd_textures.bin`, is 7.3 GB. Delete that file to be rid of the pack.
"HD Textures" in Settings switches it off and on, from the next start of the game. It is on by default, and does nothing without a pack.

## What a pack needs

- It was made for the Wii version in Dolphin. PlayStation 2 and PSP packs do not fit. Another region's pack can still cover much.
- Dolphin's file names, unchanged: `tex1_<width>x<height>_<hash>_<format>.dds`, some with `m_` after the size or a second hash.
  Wildcard names (`$`) and separate `_mip1` files are not read: the smaller sizes are made here.
- DXT5 (BC3) `.dds` files. Not PNG, not BC7, not DXT1.
- At most 4096 x 4096, and a whole multiple of the original width and height.

It need not be complete: what has no file in it stays as it is. The set-up looks at the names first and refuses a pack with no
file for this game before it unpacks, downloads or builds anything. Single files that cannot be used are left out, with the
number and the reason in its output.

## What to expect

6,779 of the 8,485 different textures on the European disc (four in five) have a file in the tested pack. The names are hashes of the
textures' content, so a file can only replace the texture it was made from. The rest stay as they are.

The pictures were enlarged by a program, which now and then invents things: one skull has eyes.

Formats I4 to IA8 are left alone. No picture on the disc has one, but the film grain and the fonts do, and enlarged grain is weaker
grain over the whole screen. The game's button hints keep showing the buttons you use.

## How it works

`tools/recomp/config/SHLPA4/texture_hashes.txt` lists the hashes of the disc's textures; `tools/setup.ps1` compares a pack's names with it.

Dolphin's names hold the size, the XXH64 hash of a texture's first level, that of the palette entries it uses, and its GX format.

`shsm_recomp textures <pack folder> <out file>` (`tools/recomp/src/hdtex.cpp`) reads the BC3 (DXT5) files, adds the smaller
sizes, and stores pictures without transparency as BC1: the same colours in half the space. Its exit code 3 means that the folder
is not such a pack.

The renderer (`runtime/gpu/hd_textures.cpp`) hashes a texture's content when the game first draws it. The replacement is read
from the file by a second thread, and the game's own is drawn until it is there. Those not drawn for the longest time make room for others.

| Variable | Does |
|---|---|
| `SHSM_HD_TEXTURES=0`, `1` | the setting |
| `SHSM_HD_FILE=<file>` | another `hd_textures.bin` |
| `SHSM_HD_MB=<n>` | video memory for them, default 1536 |
| `SHSM_HD_SYNC=1` | waits for each texture and logs it; for `gxreplay` |

The renderer's 5-second line in the log says how many are loaded.
