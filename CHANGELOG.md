# Changes

## Unreleased

- After an update, the menu now says "Update" until the game is compiled again. Before, it still said "Play" and started the
  old game without a word, in which new settings such as Hide Eye Icon did nothing.
- The first line of the log names the game's version.

## 0.1.25

- The set-up no longer uses a Visual Studio whose Clang is older than version 22, such as Visual Studio 2022's: a game built with
  one crashed right at the start ("exit code 3", issue 9). It downloads the tested compiler instead.
- The set-up no longer stops with "manifest 'build.ninja' still dirty" when a new release is set up within hours in a time zone
  west of where it was made.
- An update unpacked over an older version compiles every changed file. Before, it could leave out some of them without a word,
  depending on their dates. The first set-up with this version compiles the whole game once.

## 0.1.24

- New settings, all at the game's original until you change them (issue 12):
  - Field of View, 80 to 110 degrees, for the camera behind Harry.
  - Crosshair Size: the circle in the flashlight's light at 75, 50 or 35 %.
  - Right Stick "Camera": the stick turns Harry and the view, and the circle stays in the middle of the picture.
  - HDR, with its brightness and highlights, for screens with HDR switched on in Windows.

## 0.1.23

- No more crash after two to three hours of play in one go ("out of EFB copy descriptor sets" in the log). The game also no
  longer takes up more and more video memory from place to place.
- The set-up no longer stops near its end ("RC1107" in `setup.log`) on PCs where another program has installed its own CMake: it uses
  the one of Visual Studio.

## 0.1.22

- No more bright line at the right and bottom edge of the picture, which showed in dark places.

## 0.1.21

- Mirrors that stayed black or blank now show their reflection, such as the wardrobe and the bathroom mirror in Lisa's flat and
  the mirror behind the bar in the brothel.

## 0.1.20

- Resolution "Match Display" goes lower at the next start if the graphics card was too slow for the monitor's resolution, down
  to 720p, and back up when there is room. A resolution you choose yourself is never changed.
- Faster on slower graphics cards: drawing takes over 40 % less of the card's time at 1080p, with the same picture
  (measured on a small AMD Radeon). Shaders are compiled again once.
- Smoother: now and then a picture was shown too early and the one before it after it, which looked like a short judder.
- Three new settings under Display, off until you turn them on: Hide Crosshair (the circle in the flashlight's light), Hide Eye
  Icon and Hide Black Bars (in cutscenes).
- No more bright line at the top and left of the black bars in cutscenes at higher resolutions.

## 0.1.19

- Smoother: the game's clock now follows the monitor's. On most 60 Hz screens the two drifted apart, and motion became uneven
  for about a second every 10 to 17 seconds.

## 0.1.18

- Faster on slower graphics cards: the game no longer waits for the card to finish a picture before it starts the next.

## 0.1.17

- The American disc (R5WEA4) works too, in English, French and Spanish. One folder holds the game of one disc.

## 0.1.16

- Saving no longer gets stuck when another program, such as a virus scanner or a cloud drive, holds the save file for a
  moment. The "Save" box and the clock on the phone then stayed up after a photo.

## 0.1.15

- The game can be played in German, French, Spanish and Italian: "Language" in the settings. It was always English before.
- The hints for holding things now always name the stick; now and then one or two did not.

## 0.1.14

- Faster: a heavy scene at 4K went from 65 to over 200 pictures a second
  ([docs/PERFORMANCE.md](docs/PERFORMANCE.md)).
- Textures are no longer white and characters green on a Radeon RX 9070 XT. AMD's driver compiled the older shaders wrongly.

## 0.1.13

- HD textures: the set-up checks a pack before it does anything else. One for another game or console, or one of PNG files, is
  refused at once with the reason. Files that cannot be used are left out and counted, with the reason
  ([what a pack needs](docs/HD_TEXTURES.md#what-a-pack-needs)).

## 0.1.12

- HD textures: the set-up takes your own copy of an HD pack made for the Wii version in Dolphin (.rar, .zip, .7z or a
  folder), and the game draws it. No pack is included. It can be added later in Settings, "HD Textures", which also
  switches it off ([docs/HD_TEXTURES.md](docs/HD_TEXTURES.md)).

## 0.1.11

- Setting up needs neither Visual Studio nor the Vulkan SDK any more. If this PC has no Visual Studio, the set-up downloads
  Microsoft's compiler and Windows SDK (130 MB) into the game's folder, once you have accepted their licences. Nothing is
  installed in Windows.
- The set-up takes a disc image directly (ISO, RVZ, WBFS, CISO, GCZ, WIA). If Dolphin is not on this PC, it downloads
  Dolphin's disc tool (20 MB) from dolphin-emu.org. A wrong disc is refused before anything is downloaded.

## 0.1.10

- Textures no longer turn white after a long session. The renderer had room for 4,096 textures and never gave one back;
  now those not seen for the longest time make room for new ones, which also keeps the video memory in use bounded.

## 0.1.9

- The game's main menu has a third line, "Quit to Desktop", in the language of the game. It closes the PC menu too.
- RecompLauncher: the two buttons for pulling down obstacles can be changed there as well, and its page says that Play
  goes straight into the game.

## 0.1.8

- Pulling obstacles down in a chase takes one button: LB when it stands on the left, RB on the right (L1 / R1, on the
  keyboard Q / E). The game's hint shows the button, and its arrow points at the obstacle. The controls page can change them.
- Shaking a pursuer off while climbing or crawling works the way it does when one jumps Harry: push a stick, W A S D, an
  arrow key or the mouse, any way. The shake button (a click of the right stick, Space) does too. The game gives a little
  over a second for it.

## 0.1.7

- Throwing pursuers off: while one holds Harry, push either stick the way it is to go; on the keyboard W A S D, the arrow
  keys or a flick of the mouse. Pushing again, or holding on, tries again. LB + right stick still works.
- The phone's camera shows its picture. Copies of a picture without transparency were taken over as see-through.
- Leaving the game alone for a few minutes no longer brings up the "Wii Remote disconnected" message: the game switched
  the idle remote off, and nothing could switch it on again. If the link is ever closed, the remote now comes back.
- Fixed a crash that could come when a movie started, for one the title screen's after five minutes without a press.

## 0.1.6

- The game's own hints show the new control: "A + LT + LS Grab" and "A + LT + LS Turn" (the mouse on the keyboard), the
  left stick beside "Tilt" for mementos, and the lesson and the Hints page about holding things say so too.

## 0.1.5

- On a controller the left stick pulls and turns what you hold, so the right thumb can stay on A (hold A + LT, or RB).
  RT + left stick turns an object in the hand. Walking waits meanwhile; the right stick still works as before.

## 0.1.4

- The sound no longer comes before the lips in cutscenes. 0.1.3 added a guessed delay on top of the measured one; now only
  the measured one counts. It also stays right after a dropout and while other programs play sound: Windows then named
  40 ms where one pair of headphones took 224. "Cutscene Sound Delay" in the menu adds to it or takes away.
- Harry is in the car again after the crash. The way 0.1.3 made a cutscene wait for its sound removed him.

## 0.1.3

- Lips and voices in cutscenes: the sound's own delay no longer grows while you play, and a cutscene's picture now waits
  for its sound. A setting in the menu changes the amount.
- With a dial in the hand (both mouse buttons, or the middle one), moving the mouse sideways turns it. On a controller
  the right stick does. The mouse wheel turns whatever is held; Z and X work as before.
- Mementos turn and tip with the mouse or the right stick.
- While the phone is out, the arrow keys and the controller's D-pad move through its menus. The game's hint shows them.

## 0.1.2

- Shadows are smooth. The game stores a shadow's depth in 256 steps, which drew dashed bands on nearby surfaces and
  dropped the shadows of low things far from the light; they are now drawn and compared in 65,536 steps.
- Above the original resolution, strips of light and shadow no longer appear on the ground and change with the picture:
  the edge of the shadow map kept a line of the previous picture.
- Snow no longer thins out for two seconds after a cut. The flakes of the new place were tested against the roofs of
  the old one.
- Saving a picture's data with F12 stops the game's time meanwhile. Before, a cutscene raced to catch up with its sound
  and things could vanish from it, such as the car after the crash.

## 0.1.1

- The pointer reaches the whole screen at every frame rate. Above 100 pictures a second it moved only an eighth of the
  way: the game's own list of recent pointer samples lost one entry whenever a single new sample came in.
- Above 60 pictures a second the game no longer takes a slow moment for a hung graphics unit: it waits a full second
  again, as on the console.
- The game has an icon. Set-up makes it on your PC from the title logo on your disc; the menu window uses it too.

## 0.1.0

First version. Vulkan renderer up to 4K, 60 to 240 pictures a second, menu, keyboard and mouse, Xbox and PlayStation
controllers with matching button pictures, help on F1, RecompLauncher support.
