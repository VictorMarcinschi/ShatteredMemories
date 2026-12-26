# Third-party notices

This project's own source is MIT-licensed ([LICENSE](LICENSE)). It contains two pieces of third-party
source, listed first. Nothing was copied from emulators or decompilers. The other tools below were used
to build, analyse or check it. Each keeps its own licence; none of them is redistributed here.

## Included in the source

| Part | Used for | Licence |
|---|---|---|
| [SMAA](https://github.com/iryoku/smaa) lookup tables (`third_party/smaa`), Copyright (C) 2013 Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro, Diego Gutierrez | The edge smoothing option | MIT ([LICENSE.txt](third_party/smaa/LICENSE.txt)) |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) (`third_party/vulkan`), Copyright 2015-2026 The Khronos Group Inc. | The renderer and the menu | MIT, chosen from Apache-2.0 OR MIT ([LICENSE.txt](third_party/vulkan/LICENSE.txt)) |

## Linked or used by the build

| Tool | Used for | Licence |
|---|---|---|
| [Vulkan SDK](https://vulkan.lunarg.com/) (LunarG): `glslangValidator`, validation layers | Compiling the shaders for a release, validation runs | Validation Layers: Apache-2.0 |
| [glslang](https://github.com/KhronosGroup/glslang) (`glslangValidator`, part of the Vulkan SDK) | Compiling the GLSL shaders to SPIR-V at build time | BSD-3-Clause (with parts under other permissive licences; see its LICENSE.txt) |
| [LLVM / clang-cl](https://llvm.org/) | C++ compiler | Apache-2.0 WITH LLVM-exception |
| [Visual Studio Build Tools](https://visualstudio.microsoft.com/) / Windows SDK | Linker, headers, Win32 / XInput / WASAPI import libraries. The set-up downloads parts of them from Microsoft to a PC without Visual Studio, after the player accepted the licences | Microsoft licence terms |
| [CMake](https://cmake.org/) | Build configuration | BSD-3-Clause |
| [Ninja](https://ninja-build.org/) | Build runner | Apache-2.0 |
| [Python](https://www.python.org/) | Tool and test scripts | PSF License |

## Analysis and reference tools (not part of the build)

| Tool | Used for | Licence |
|---|---|---|
| [decomp-toolkit (dtk)](https://github.com/encounter/decomp-toolkit) | Function and symbol discovery, cross-checking the recompiler's own analysis | Apache-2.0 / MIT (dual) |
| [Ghidra](https://github.com/NationalSecurityAgency/ghidra) | Headless analysis (tools/ghidra/ scripts) | Apache-2.0 |
| [Ghidra GameCube / Wii loader](https://github.com/Cuyler36/Ghidra-GameCube-Loader) | Loading the disc's DOLs into Ghidra | Apache-2.0 |
| [GNU Binutils](https://www.gnu.org/software/binutils/) (`powerpc-eabi-objdump`) | Reference disassembler for checking the instruction decoder | GPL-3.0-or-later (output compared only; no code used) |
| [Dolphin](https://dolphin-emu.org/) (`Dolphin.exe`, `DolphinTool.exe`) | Extracting the game partition, also in the set-up, which downloads `DolphinTool.exe` from dolphin-emu.org to a PC without it and runs it as a separate program; behavioural reference for float / paired-single results through its GDB stub | GPL-2.0-or-later (used as a tool only; no Dolphin code is in this project) |
| [FFmpeg](https://ffmpeg.org/) | Reference decodes of movies and audio; resizing screenshots | LGPL-2.1-or-later / GPL-2.0-or-later depending on the build (used as a tool only) |

## Documentation sources

Hardware and format facts come from public documentation, credited next to where they are used:
[WiiBrew](https://wiibrew.org/), Yet Another GameCube Documentation (YAGCD), the IBM PowerPC 750CL
user's manual and Programming Environments Manual, the Bluetooth HID / HCI specifications, the
PNG specification and the zlib / deflate RFCs, Dolphin's public documentation.

## Trademarks

*Silent Hill* and *Silent Hill: Shattered Memories* are trademarks of Konami Digital Entertainment;
the game was developed by Climax Studios and published by Konami. Nintendo, Wii, Wii Remote and
Nunchuk are trademarks of Nintendo. PlayStation is a trademark of Sony Interactive Entertainment.
RenderWare, FMOD and other middleware names belong to their owners. Vulkan and the Vulkan logo are registered trademarks of the Khronos Group Inc.
Windows, Xbox, XInput and Visual Studio are trademarks of Microsoft Corporation. NVIDIA and RTX
are trademarks of NVIDIA Corporation. All other trademarks belong to their respective owners.

This project is not affiliated with, endorsed or sponsored by Konami, Climax Studios, Nintendo or any
other company named here.
