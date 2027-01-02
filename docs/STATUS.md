# Status

2 January 2027, version 0.1.26.

## Checked

- Start, intro, menus, profile, the first therapy scene and form, the opening films, the first playable street with
  flashlight, walking and looking.
- 4K at 60 to 120 pictures a second in those places, measured before the renderer was made faster ([PERFORMANCE.md](PERFORMANCE.md)); game speed is the same at 60 and 120.
- The pointer reaches the same points at 60, 120 and 240 pictures a second, at 240 also in 4K.
- Swings, shakes and turns arrive as motions the game's own rules accept.
- Pursuers let go when pushed the right way (sticks, W A S D), in the first building yard; also when they catch
  Harry on a fence (sticks, keys, mouse, the shake button).
- Obstacles come down with the button for their side (LB / RB, Q / E), in a school corridor.
- The phone's camera shows its picture, and photos are saved until its memory is full, also while another program holds the
  save file for a moment.
- Overlapped pictures ([PERFORMANCE.md](PERFORMANCE.md)): five recorded frames unchanged; the building yard, the railway yard, a school
  corridor, the pawn shop and the phone's camera without a window, a short run in one; the American disc for two minutes.
- Ten idle minutes at the title: no lost remote, and the title's movie plays.
- HD textures from a player's Dolphin pack: in the pawn shop and the frozen railway yard with the same frame times as
  without them, and in 24 recorded frames, which are unchanged without a pack.
- Hide Crosshair on both discs (street, frozen corridor), Hide Black Bars on both in the first therapy scene, Hide Eye Icon with the icon put
  up by a test command (European disc). Without a window.
- The same three in a window, seven minutes of play on the American disc: also the eye where the game shows it itself. 60 pictures
  a second on a 240 Hz screen, none out of order.
- The line beside the black bars: gone in five recorded frames at 6x, nothing else in them changed.
- Field of View at 95 (both discs) and 110 degrees (European) in the first street, 110 in Lisa's flat; the first therapy scene keeps its
  own view. Crosshair Size at 50 % and Right Stick "Camera" in the first street on both discs; with that the phone works, and the
  pause menu's pointer is as before (European). Without a window; Right Stick "Camera" also in one, tried with an Xbox controller.
- HDR: the pass itself, on the graphics card against the arithmetic (`--selftest hdr`), and a minute on an HDR screen, in a window
  and at 4K (European disc): the picture looks good, 60 pictures a second.
- Screen copies given up when idle (issues 7 and 10), without a window: in the first building yard 20 kept and 47 given up where
  40 stayed before; with every idle one given up after two pictures, 17,000 in seven minutes, no Vulkan error and the same picture.
- Set-up from a disc image and from an extracted folder, through the program and as RecompLauncher calls it.
- Set-up from an ISO and an RVZ without Dolphin in reach; its disc tool downloaded from dolphin-emu.org, through RecompLauncher.
- Set-up with the compiler downloaded from Microsoft, on a PC whose Visual Studio and Vulkan SDK were left unused: the game
  has the same machine code as one built with Visual Studio.
- The set-up since issue 9 (European disc, extracted): with Visual Studio's clang 22 and with the compiler downloaded, each game
  then 35 seconds without a window; and an update with one source file changed and dated two days back, which was compiled.
- An update from 0.1.14 (European disc): the menu says Update, and its button compiles the game again without the disc; `--play`
  returns 22 until then. In the updated game Hide Eye Icon hides the eye in Cybil's car, where the game shows it itself. In a window.
- The American disc (R5WEA4): set-up from a WBFS image; start, menus with "Quit to Desktop", a new profile, a new game up to
  the first therapy scene, a save made with the European disc continued in the streets, flashlight, walking, the phone's
  camera, the pause menu; 60 and 120 pictures a second; the first screens in English, French and Spanish.
- German, French, Spanish and Italian: the first screens, and in Spanish the main menu; switching with a profile that is there.

## Not checked yet

- HDR on other screens and graphics cards, over a long session, and switching it in Windows while the game runs.
- Right Stick "Camera" together with the mouse, while something is held, in puzzles and in chases.
- Field of View in chases and when the camera goes over to a cutscene or puzzle and back.
- Hide Black Bars in later cutscenes: what the bars covered there.
- The line at the right and bottom edge (issue 7) is gone in recorded frames and in two places of the running game, without a window;
  not yet confirmed by the player who saw it.
- Pictures chosen at the video tick ([PERFORMANCE.md](PERFORMANCE.md)): on the 60 Hz TV of the player who saw the judder.
- The clock that follows the monitor ([PERFORMANCE.md](PERFORMANCE.md)): with G-Sync or FreeSync. On a player's 60 Hz TV, in fullscreen, it keeps in step (their log).
- The other languages after the main menu. The pause menu's page about holding things still describes the Wii Remote in them.
- The set-up on a PC that never had Visual Studio.
- The crash at the start of a game built with clang 19.1.5 (issue 9): the set-up now downloads clang 22 there. That clang is the
  cause fits the log, but was not reproduced. The player's 0.1.23, set up after Visual Studio was removed, starts.
- The set-up in a time zone west of the release's (issue 9): reproduced and mended with files dated three hours ahead, not yet
  by the player.
- The set-up from CISO, GCZ and WIA images.
- Whether RecompLauncher offers Set Up again after the exit code 22.
- On the American disc: pursuers, obstacles, dials, mementos, the other phone functions and HD textures. Their addresses were
  carried over from the European disc by comparing the two programs, but were not tried in play.
- Most of the game after the first street, and whole chases from start to end.
- The direction of dials.
- Controllers in the hand (buttons, vibration), and the sound by ear.
- The phone's sounds through the PC's speakers.
- Three hours of play in one go since the fix for issues 7 and 10. The crash itself was not reproduced, only its cause.
- HD textures beyond those places, and over a long session.
- The gain of overlapped pictures (0.1.18) on a slower graphics card, such as the Radeon RX 580 it is meant for.
- The faster shaders on a separate slow card, such as the Radeon RX 550 (measured on a processor's built-in Radeon only).
- "Match Display" going lower on a card that is really too slow, such as the Radeon RX 550 it is meant for.
- Ray tracing.
