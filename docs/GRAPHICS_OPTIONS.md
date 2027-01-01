# Picture options

In the menu: resolution, frame rate, fullscreen, edge smoothing, texture filtering, HD textures, sharper scaling,
field of view, HDR, the crosshair's size, hiding the crosshair, the eye icon and the black bars. All but the resolution, frame rate and HD textures are off, or at
the game's original, until you turn them on. HD textures do nothing until you add a pack.

| Setting | Variable | In the game |
|---|---|---|
| Edge Smoothing (SMAA) | `SHSM_SMAA=1` | F3 switches it |
| Texture Filtering | `SHSM_ANISO=4, 8, 16` | |
| HD Textures ([HD_TEXTURES.md](HD_TEXTURES.md)) | `SHSM_HD_TEXTURES=1` | |
| Sharper Scaling | `SHSM_SHARPEN=30` (1–100) | F4 switches it |
| Field of View of the camera behind Harry, from left to right; the game has 80 in the first street and 85 in some places, which get wider alike | `SHSM_FOV=95` (60–120) | |
| HDR (below) | `SHSM_HDR=1`, `SHSM_HDR_WHITE=200`, `SHSM_HDR_PEAK=600` | |
| Crosshair Size in percent | `SHSM_CROSSHAIR_SIZE=50` (10–100) | |
| Hide Crosshair: the circle in the flashlight's light | `SHSM_HIDE_CROSSHAIR=1` | |
| Hide Eye Icon | `SHSM_HIDE_EYE=1` | |
| Hide Black Bars, in cutscenes the game draws itself; not those that are part of a movie | `SHSM_HIDE_BARS=1` | |
| Scaling filter without sharpening | `SHSM_PRESENT_FILTER=1` | F4 switches it |
| 16-bit shadow depth (on when played in a window) | `SHSM_SHADOW_DEPTH=1` | |
| Softer thin streaks in effects above 1x | `SHSM_SOFT_FX=1` | |
| Ray tracing, experimental | `SHSM_RT_AO`, `SHSM_RT_SHADOWS`, `SHSM_RT_GI`, `SHSM_RT_REFL` | |

## HDR

The game draws in 8 bits a colour and its picture ends at white. HDR here does not bring back light the game never had: it
puts the picture's white at a brightness of your choice and lets bright places rise above it, the flashlight's middle the
most. Dark and middle tones stay where they are (`runtime/gpu/hdr.cpp`).

It works while Windows shows HDR on the monitor the window is on, and follows when you switch that (it looks every two seconds).
Otherwise the picture is the usual one and the log says why ("presenter: HDR off: ..."). Screenshots
stay as without HDR. Set the highlights no higher than your screen can show: menus and letters in full white get that bright too.
