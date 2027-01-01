# How the game is built

Facts about the PAL disc, SHLPA4; the addresses below are that disc's. The American disc has its own section. Addresses and
counts only.

| | |
|---|---|
| Title | 00010000 / `SHLP`, IOS 53 |
| Program | `sys/main.dol`, entry 0x80006310; no loadable modules used by the game |
| Libraries | Nintendo's RVL SDK of February 2009, FMOD for sound |
| Data | `files/data.arc` (1.5 GB) and `files/igc.arc` (1.4 GB), movies in `files/MOVIES` |
| Code | 13,998 functions, 999,413 instructions, 310 switch tables, no code left untranslated |

## The American disc, R5WEA4

The same game built again: 13,984 functions, 997,946 instructions, 309 switch tables. 13,923 functions have a partner on the
PAL disc, 13,760 of them with the same instructions (`tools/dol/port_title.py`). Title 00010000 / `R5WE`, IOS 53, NTSC.
Languages: English, French, Spanish; asked for another one it stays English.

Its addresses are in `tools/recomp/config/R5WEA4/symbols.txt`, under the same names as the PAL disc's. Two objects are laid
out differently, so places in them are listed there too: the cutscene is 4 bytes shorter (clock +0x700, not +0x704), the
interface 8 bytes (page +0x15B4, not +0x15BC; phone mode +0x6A4, not +0x6AC).

## Main loop and clock

The main loop (0x801909AC) runs once per picture. Its clock (0x8020387C) takes the real time since the last picture,
limits it to 1/60 – 1/10 s, and gives it to every system. So the game's speed follows real time, not the frame rate.
Only the lower limit stands in the way of more than 60 pictures a second: with it (0x80530834) lowered and the video
interface's rate raised, the game runs at any rate at the right speed (`runtime/os/unlock.cpp`). Checked at 60 and
120: the same scene at the same time after 196 s, with movies and cutscenes in between.

## Motions

The game reads both accelerometers itself. Gravity is taken out by the controller library, then:

| Motion | Rule |
|---|---|
| Swing of the remote | mean of a frame's samples at 1 g or more, within 30° of one direction, for 0.07 s |
| Swing of the Nunchuk | 0.5 g or more, within 35°, for 0.15 s |
| Shake of the Nunchuk (easy, middle, hard) | \|x\| + \|y\| + \|z\| over 1, 2, 3 g for 0.10, 0.15, 0.20 s, with short gaps allowed |

`runtime/input/input.cpp` makes motions that meet these rules, and whose end does not count as a swing back.

### Pursuers

These do not go through the swing rules above. Pursuers hold Harry in four places: player + 0x12C8 + 0x24 * place (0 back,
1 front, 2 left, 3 right), their number at + 0x1388; the hint's direction is at + 0x1394 (4 = none). Once a picture
0x8005D29C looks at four flags of the controls (0x804591F0 + 0x70 .. 0x73, in the same order): a flag set for a held place
throws that one off (0x80066FBC), if the leap is over and every holder has settled (0x80060FF8). With nobody at the back a
push counts for a pull and the other way round. The port sets the flags from sticks, keys and mouse
(`runtime/input/game_fixes.cpp`).

A pursuer that catches Harry on a fence or in a crawl space starts another scene (player + 0x6E4). Between the marks
TTGrabGestureStart and TTGrabGestureEnd of its animation (+0x156E; 1.35 s on a fence) any one of the next four flags (+ 0x74 ..
0x77) frees him; without one he is dragged down.

### Obstacles

Obstacles are listed from 0x80479E78 on. While Harry runs, 0x8005ADB8 picks the one in reach (+0x1464) and the way to swing
(+0x1468: 1 left, 2 right), which is away from the side it stands on. The flag at + 0x88 of the controls pulls it down
(0x8017E660). The hint is two poses fading into each other, each a figure and an arrow, drawn mirrored for the left side; `runtime/gpu/prompts.cpp`
puts the button there.

## The main menu

Menu pages are trees of objects in the order of their XAML files; the class layouts are described in
`runtime/input/main_menu.cpp`. Buttons call functions by number from the list at + 0x90 of the menus' object (its address is at
0x8052BAD0). "Quit to Desktop" is a copy of the button "Options" in memory the game leaves alone, added to the same canvas
when the page comes up and taken off before the page goes.

## Sound

The DSP program is Nintendo's AX mixer, replaced by a native one (`runtime/audio/ax_hle.cpp`). Sounds for the Wii
Remote's speaker (flashlight click, phone) are voices of the same mixer and come out of the PC's speakers.

## What else hangs on the frame rate

- **Pointer samples** (0x80009DF0, once per picture): the last 16 controller samples are kept at 0x804596C8 (0xB0 bytes
  each) and 0x8000A794 takes the mean position of the first 8. Making room for n new samples moves the old ones back
  by n, but the loop (0x80009E48 to 0x80009E74) ends one slot early, so slot n keeps its old sample. With two or more new
  samples per picture it hardly shows; with one, slot 1 is never filled again and seven of the eight samples are stale.
  Put right after the call by `runtime/input/game_fixes.cpp`.
- **Wait for the graphics unit** (0x802AFB5C): up to 60 retraces, counted down in the retrace callback 0x802AF950, then a
  "hang" report. `gpu_wait_tick` in `runtime/os/unlock.cpp` lets 60 of them count per second.

## Shadows

A lamp's shadow map is a 512 x 512 pass. Casters write the red byte of a 256-texel ramp looked up with 1 - 3 / distance;
the lamp's picture is multiplied into green afterwards. The copy becomes an IA8 texture (depth, picture), which each
receiver compares with its own place on the ramp (TEV R8 greater-than). `SHSM_SHADOW_DEPTH=1` keeps the ramp's value with
16 bits: the low byte travels in blue, in the renderer's own copy only. The game's bytes stay as they were.

Everything outside a lamp's cone reads the edge of its map. The game fills the map with a plain quad from pixel 0.5 on, which
at 640 x 480 covers every pixel centre, but above it leaves the first finer pixels as they were: a line of the previous
picture. `fill_from_edge` in `runtime/gpu/renderer.cpp` starts such quads at the edge (`SHSM_FILL_EDGE=0` turns it off).
The black bars of cutscenes are strips from pixel 0.5 on, with the same line; of those only the corners at the edge move.

## The glow's edge

The game makes its glow at 160 x 120, copies it into the corner of the 320 x 240 texture that still holds the scene at half size,
and stretches that corner over the screen. At the right and bottom edge the linear filter reads one texel past the corner: a
line of the scene, two pixels wide at 640 x 480, seen in dark places. The numbers are the game's own, so the Wii should show it
too. `inside_corner` in `runtime/gpu/renderer.cpp` cuts such a quad at the last texel's centre (`SHSM_CORNER_EDGE=0` turns it off).

## Mirrors

A mirror is a cReflector (list at 0x8052B388, next at +0x38; +0xA8 on, +0x54 in view). Before the scene, 0x8007D7CC draws it
again as seen in the mirror, cut to the mirror's box on the screen, and 0x8007E6F4 copies that box at half size to its place in
a 320 x 240 RGBA8 texture. The mirror's material adds this texture, times a strength (+0x48), in its last TEV stage. For some
materials that stage names C0 as its target, not PREV. The hardware shows the last stage's result whichever register it names
(Dolphin's pixel shader generator says so too); up to 0.1.20 `gx_uber.frag` always showed PREV, and the reflection was lost.

Only some places have one: the male toilet of the garage, the clothing store's flat, Lisa's flat and bathroom, the brothel, the
art studio, the Balkan night club (switched on by triggers) and its corridor, Cheryl's room, a basement and the cars. Other
mirrors, such as the female toilet's, are plain pictures of glass in the game's data.

## Black bars and the pointer's icons

- **Black bars** (0x800A8DE8): one object, on a list of its own while the bars are there. Its place is at +0xC (0 away, 1 there),
  its speed at +8. At or below 0 it stops and leaves the list. The scene is drawn behind the bars too.
- **Icons** (0x800D2D30): the first entry of the list at +0xC of the pointer's object says which icon it has, at +4, in the
  order of the names at 0x803EED90: 0 is the circle, 1 the menus' arrow, 10 the eye, from 12 on none. The opacity is at +0x84. The
  same function works out where the pointer is (+0x28), so it has to run even when nothing should show.

`runtime/os/hide.cpp` uses both.

The circle's size comes from a table of widths and heights by icon (`IconSizes`, 32 x 32 for the circle), which
`IconDraw` reads. Crosshair Size changes the circle's entry for the length of that call (`runtime/os/hide.cpp`).

## The field of view

`CameraFov` (0x80117B50, American 0x80116E2C) answers the camera director with the tangent of half the angle from left to right, 0.8391 for
the player's camera in the first street, which is 80 degrees, and 0.9163 (85) in places further on. The option widens both alike. The director hands it to the main camera before the scene is culled, so a wider view
loses nothing at the sides, and before the pointer becomes a direction, so the light stays under the circle. A camera's
class is at +0x2C; only the player's (`PlayerCameraClass`) is widened (`runtime/os/camera.cpp`).

## Turning and tilting

Once a picture the controls (`Controls`) are filled from the pointer: +0x28 and +0x2C are its place in the picture, where the light
aims, +0xC is how fast Harry turns (1 is 135 degrees a second to the left) and +8 how far the view is tilted (1 is 35 degrees up, -1
is 25 down; it gets there by itself, a third of the way left after 0.32 s). Harry's update (0x8005D29C) reads the last two at `TurnRead`
and does not limit them to 1. Right Stick "Camera" leaves the pointer in the middle and adds to both (`runtime/input/game_fixes.cpp`).

## Snow

10,000 flakes around the camera (update 0x8008D0EC, 16 bytes each). To hide those under roofs the game draws the
surroundings from above into a 256 x 256 depth map (0x800958F4), copies it to memory and tests the flakes against it on the
processor in the next picture (0x80095724), without waiting for the copy. Here the copy can arrive one to three pictures
later; `runtime/os/snow.cpp` tests with the camera position that belongs to the map in memory. `SHSM_SNOW_DEBUG=1` logs how
many flakes are visible.

## Cutscenes

A cutscene is a list of parts with a start and a length (0x800ADD90). Each picture, 0x800AEB64 compares the animations
with the position of the sound and speeds them up or holds the sound. A pause of seconds in which only the sound goes on
ends parts too early, so a frame capture slows the time base to 1/32 (`tb_slow` in `runtime/hw/timebase.cpp`).

The position the game compares with is that of the mixer, which runs ahead of what is heard by the output's buffer and the
headphones' own delay. `cutscene_sound_position` in `runtime/os/cutscene.cpp` takes that off, so the animations fall back
by that much in the first moments. Holding a cutscene's clock (+0x704) at the start does the same but makes characters
stay away later: the driver was missing from the car after the crash.

Measured without that correction: the recorded output matches the cutscene's own sound track within 5 ms of the position
the game believes in four scenes (30 ms in the first one), the animations are within 30 ms of it, also at six times the
resolution and 240 pictures a second, and a video's sound track keeps one distance from its pictures. So all of the
delay comes after the mixer.

That delay is measured in `runtime/audio/audio_out.cpp`. The stream's clock (IAudioClock) is only right for the first
program that uses a device: while the device starts, Windows takes in sound without the clock moving. A second stream, or
the same one after it ran dry, reports 40 ms on headphones that take 224. The time stamps of a loopback capture say when
a packet that leaves Windows' mixer is played, and agree for every stream (209 ms there, 45 ms on a wired output).

## Dials, mementos and the phone

- **Dial** (CTwistPuzzle): the motion object (pointer at 0x8052AF00) has 1 at +0x5139 while a dial is grabbed. The dial is
  let go as soon as the pointer leaves it.
- **Memento** (0x800D5A88, called for one that was found and by the box in the pause menu): the mean of 30 samples of
  gravity gives roll and tip; tip counts twice, and it follows by at most 4 degrees a picture.
- **Phone**: the interface (pointer at 0x8052BAD0) keeps the phone's mode at +0x6AC, 0 while it is away. Its menus go by
  the remote's D-pad.

## The phone's camera

The viewfinder is a second drawing of the scene (0x801D9318), copied to a 320x240 texture and drawn blended by its alpha. The
frame buffer has a format without alpha then, and the hardware gives such copies alpha 255.
