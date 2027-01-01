# Controls

F1 (or a click of the left stick) shows this list in the game, with your own bindings, for the device you used last.
All of it can be changed on the Controls page of the menu. The game's own hints show the same keys and buttons.

| Action | Keyboard and mouse | Xbox | PlayStation |
|---|---|---|---|
| Walk | W A S D | Left stick | Left stick |
| Look, aim the flashlight, point | Mouse | Right stick | Right stick |
| Action: open, climb, answer, select | Left mouse, E | A | Cross |
| Zoom in (hold) | Right mouse | LT | L2 |
| Grab and move things (hold) | Middle mouse, G | RB, or A + LT | R1, or Cross + L2 |
| Run (hold) | Shift | RT | R2 |
| Flashlight on / off | F | X | Square |
| Light / drop a flare | Q | Y | Triangle |
| Phone; back in menus | Tab, Backspace | B | Circle |
| Pause | Esc | Start | Options |
| Look behind | C | D-pad down | D-pad down |
| Phone: dial, map, camera | T, M, V | D-pad up, left, right | D-pad up, left, right |
| Move through the phone's menus, while it is out | Arrow keys | D-pad | D-pad |
| Shake: pull things down, break free | Space | Right stick click | R3 |
| Throw a pursuer off: push the way it is to go | W A S D, arrow keys or a flick of the mouse | Either stick | Either stick |
| The same while climbing or crawling: any way | W A S D, arrow keys, mouse or Space | Either stick, or its click (right) | Either stick, or R3 |
| Pull down an obstacle on the left / right in a chase | Q / E | LB / RB | L1 / R1 |
| Swing both hands left / right / forwards / backwards | Arrow keys | Hold LB + right stick | Hold L1 + right stick |
| Pull or move what you hold | Mouse | Left stick (or right) | Left stick (or right) |
| Turn a dial that is held | Mouse left / right | Left stick (or right) | Left stick (or right) |
| Turn a dial or object | Z, X, mouse wheel | Hold RT + left stick while holding it | Hold R2 + left stick while holding it |
| Turn and tip a memento | Mouse | Left or right stick | Left or right stick |
| Delete a profile | Delete | Back | Create |

On the PC side: F1 help, F2 release the mouse, F11 or Alt+Enter fullscreen, F12 capture a frame for a bug report,
Alt+F4 quit. The game's main menu has Quit to Desktop. On a controller, holding Start + Back (Options + Create) for two seconds quits.

While an obstacle can be pulled down, Q does not light a flare and RB does not grab; E still opens and climbs. The press may
come up to 0.4 seconds early.

## How the motions are made

The game sees a Wii Remote and a Nunchuk (`runtime/input/`). The pointer is a point on the picture that the mouse or
the right stick moves and that stays where it is left. A shake, a swing or a turn is played as the acceleration a
hand would make. "Grab" presses A and B together, which is the game's own pinch. Nodding for yes is moving the pointer
up and down, shaking the head is moving it from side to side.

With the setting Right Stick at "Camera" (`SHSM_STICK_AIM=camera`) the right stick turns Harry and tilts the view, up to 45 degrees up and
down, and the circle and the light stay in the middle of the picture. Let go, and the view stands still where it is. Moving the mouse
brings the free pointer back. In menus and puzzles, with the phone and while something is held, the stick moves the pointer as usual.

A dial is held with "grab" (both mouse buttons do the same). While it is held, or while a memento is shown, the mouse and
the sticks turn the remote and the pointer rests.

On a controller "grab" is RB, or A and LT together. While it is pressed the left stick moves the pointer in place of
walking, because the right thumb may be on A. If you were walking when you pressed it, you keep walking until the stick
has been back in the middle. LB + left stick turns an object as well, also without holding it.
