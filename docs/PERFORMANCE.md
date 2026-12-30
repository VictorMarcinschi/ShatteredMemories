# Performance

Measured on one PC at 4K with a limit of 120: menus 99–120, the therapist's room 79–88, the heaviest scene so far 67,
the first street 75–86 pictures a second. These are from before the cuts below.

## Where the time goes

The frozen building yard (`DT_Frozen_BuildingYard`, about 1,450 draws a copy in view), 4K, no window, about 9 s a run, on a
Ryzen 9 9950X3D2 and an RTX 5080:

| | limit | pictures a second (median time) |
|---|---|---|
| before all cuts | 240 | 65 (15.4 ms) |
| after the graphics card's, before the game code's | 240 | 173 (5.8 ms) |
| after the game code's | 360 | 142 to 250 in four runs (3.9 to 6.6 ms) |
| after the renderer thread's | 360 | about 200 to 235 in three runs (4.2 to 4.8 ms) |
| with the blur put right (the three rows above drew it wrong) | 360 | 275 and 318 in two runs (3.6 and 3.1 ms) |

The same build differs that much from run to run, because of what else the PC is doing ([below](#why-runs-differ)). The two
rows before the last were run in turn. What holds in every run: the renderer's thread needs about half the
time for a draw's vertices and commands, and the command thread waits for it 0.03 to 0.12 ms a picture instead of 2.4 to 3.3.
With less in view (880 draws) one run gave 350. 240 pictures a second leave 4.2 ms for each.

The limit is again the game's own code, on one thread. The graphics card needs about 1.8 ms of a 4K picture there (9 ms
before its shaders were rewritten). Single pictures of 28 to 61 ms came up in some runs, before and after the last cuts
([below](#why-runs-differ)).

## Why runs differ

Measured in this scene by changing one thing at a time from outside, for about a second each, within one run:

| | median time of a picture |
|---|---|
| no added load | 2.9 ms |
| one busy program on the other half of the game thread's core | 5.1 to 5.6 ms |
| the same beside the renderer's thread | about 4.1 ms |
| the same beside the command thread, or on the processor's other half | 2.9 ms |
| 4 to 8 programs filling the cache of the game's half of the processor | 35 to 95 % longer |
| the same on the other half | no longer |
| 12 threads that only calculate, anywhere | under 10 % longer |

The game's three busy threads run wherever Windows puts them. With the scene and the load around it unchanged, a run went
between 4.4 and 2.9 ms and stayed at each for up to 45 s, most likely as Windows moved a thread to or from a shared core (which
core it was on was not read). Which cores the three threads have among themselves matters by about 10 %, their priority not at
12 busy threads. The graphics card's clock and bus and the processor's clock did not change.

Hitches came while other programs compiled on 20 to 29 threads: up to 2.8 s for one picture in a test run, which has a low
priority. 60 s without that had no picture over 8 ms.

So before measuring: nothing else busy on the PC, and more than one run.

What was cut:

- **The pixel shader.** It was nearly all of the graphics card's time (with an empty one a 4K picture took 1 ms). The
  registers that choose what it does indexed arrays; the driver kept those in memory and did not unroll the stages.
  Switches and an `[[unroll]]` cut a captured picture of this scene from 7.9 to 1.8 ms, the shadow map in it from 1.8 to
  0.3 ms. Its registers now also come from a uniform buffer, and it asks for a texture's size only where that differs
  from what the game set. A new shader takes about 100 ms to compile (65 before); until then the general one draws.
- **Draws are joined.** The game sends its geometry in thousands of small draws. Those that follow each other with the
  same state become one Vulkan draw (first street: 2,354 → 115). `SHSM_MERGE=0` switches it off; it is off with ray tracing.
- **Registers count as changed only when their value changes**, and the vertex shader reads a smaller copy of them.
- **Vertices and registers go straight into the graphics card's memory** (`SHSM_NEAR_RINGS=0`: into main memory).
- **No waiting for copied pictures.** The blur copies small pictures into the corners of a larger texture and draws from
  it, which waited for the graphics card three times a picture. The texture is now put together on the card.
  `SHSM_COPY_PATCH=0` waits as before, `=check` does both and compares (its wait hides mistakes in what came before it).
  A copy that a later one has partly written over must not be drawn from any more (`CopyTex::covered`); without that the
  picture doubled. Check changes here against a build from before them, above 1x: 114 recorded frames equal 0.1.13 at 2x.
- **Floating point:** ordinary numbers take a short inline path, the rare ones the full one.
- **The game's registers are local variables** of each translated function and go back to memory only where other code can
  see them ([RECOMPILER.md](RECOMPILER.md)). Paired singles use SSE.
- **Interrupts nobody listens to.** The game marks each draw with a token, about 88,000 interrupts a second, and never
  sets a function to be told. They are left out while that is so and the handler is the known one. `SHSM_SKIP_TOKENS=0`
  delivers them.
- **Small draws on the renderer's thread.** The scene has about 8,700 draws of 8 vertices a picture. A vertex format's
  attributes are now read one at a time for the whole draw instead of one call for each vertex's; draws that follow with the
  same state skip looking the format up; vertices and indices go straight to the graphics card's memory.
  `SHSM_VTX_PLAN=check` compares with the plain reader.
- **Graphics commands** go into the queue 32 bytes at a time, without a look at the reader's position for each write.

With a limit of 60 at 4K, five minutes of walking there held 59.9 (averages over 5 s, up to 2,300 draws a picture).
Without the GPU thread the same walk fell to 46.

## On a slow graphics card

Measured on the graphics part of a Ryzen 9 9950X3D2 (two of AMD's compute units), chosen with `SHSM_GPU=AMD` (a part of the
card's name). `gxreplay` on three recorded pictures at 1080p (3x), the graphics card's time from `SHSM_GPU_SPLIT=1`:

| | before | after |
|---|---|---|
| building yard, 13,700 draws | 23.2 ms | 13.4 ms |
| a second picture | 25.5 ms | 13.9 ms |
| a third | 18.3 ms | 10.0 ms |

At 1x they went from 8.0, 7.0 and 5.6 to 4.0, 4.1 and 3.4 ms; the second at 2x from
14.6 to 8.1. An RTX 5080 at 4K went from 1.2 and 1.5 to 1.08 and 1.26 ms; the last step below made the first 0.08 ms slower there and the second 0.06 faster, cause not looked into.

At 4K (6x) the last step alone, "nothing worked out at every pixel" below, measured in turn with the build before it:

| | before that step | after |
|---|---|---|
| building yard | 37.3 ms | 31.5 ms |
| a second picture | 47.1 ms | 39.3 ms |
| a third | 33.1 ms | 26.7 ms |
| main menu | 13.3 ms | 10.1 ms |
| "Nunchuk is required" | 5.2 ms | 4.9 ms |

The pictures are those of 0.1.18: of 985 at 1x from 107 recorded frames, 979 are equal and 6 differ in one pixel by 1 or 2 of
255 levels; samples with the general shader, ray tracing and on AMD agree as closely. There are more shaders (149 for the three frames instead of 128), each a little quicker to compile.

With an empty pixel shader the first one took 9.4 ms: the shader's arithmetic was more than half. What the driver made of the
shaders (`VK_AMD_shader_info` gives the machine code) showed why:

- **Constants the compiler did not see.** The fog function and the alpha test's comparisons were constants joined with
  bits read at run time, then taken apart again. AMD's compiler kept every fog function and a possible `discard` in every
  shader. They are now read apart. The soft effects' lookup and destination alpha are constants too.
- **Whole numbers in floats.** The stages' values stay below 2^24, which a float holds exactly, and AMD's cards multiply
  32-bit integers at a quarter of the speed. A shader of four stages went from 477 to 197 vector instructions.
- **No division where a coordinate's third part is always 1**, and none of the low 8 bits taken where a value cannot
  exceed them.
- **The vertex shader is specialised as well**: lights, coordinates, and only what the pixel shader reads.
  (`SHSM_SPEC_VERTEX=0`: not.) About a tenth of the picture's time at 1x, little at 3x.
- **The copy shaders are made per format**, a few milliseconds each at first use, and the one that writes the game's tiled bytes
  a 32-bit word at a time instead of byte by byte. `SHSM_EFB_GPU_TEX=check` compares its bytes with the processor's.
- **No whole-number division for a texture's size.** Passes over the whole picture give coordinates in texels, and two divisions
  for the size were some 60 instructions of every pixel.
- **No clamp where a result cannot leave 0 to 255.**
- **Nothing worked out at every pixel that is the same for the whole draw.** AMD's scalar unit has no floats, so the TEV
  registers' forms, the fog's numbers and a texture's size against its coordinate's took vector instructions. The processor
  now puts them next to the registers (`reg_floats`) and in the push constants. A draw with one colour is not interpolated,
  and alpha that nothing reads is not made. A glow pass over the whole picture went from 67 vector instructions to 21.
- **The division by 1, again:** the game leaves the post matrices on for nearly every draw, which hid that they are identities.
  Only on AMD: NVIDIA's interpolation returns a value next to 1, and leaving the division out changed a few pixels.

The main menu needed 13 ms at 4K on this card with some 25 draws: they are layers over the whole picture (video, noise, glow,
lines), 75 million shaded pixels. The processor was idle. A plain layer costs 1.3 ms there whatever its shader does, which is
the card's fill rate, and the textured ones, 3.1 ms before, now cost about the same.

Tried without gain: clearing the picture as the shadow map's pass begins, and a target that shaders cannot write to.

What is left at 3x is mostly the scene itself: its draws blend, and hidden parts are drawn in the game's order.

## GPU thread

`SHSM_GPU_THREAD=1` (on in play): reading the command stream and recording Vulkan work run on two threads.

## The wait at the frame's XFB copy

`SHSM_FRAME_DEFER=1` (on in play; `0` waits as before): the game starts the next picture while the graphics card finishes
the last. It matters on slower cards. In a player's log (Radeon RX 580, 1080p, 0.1.14) the heaviest scene ran at 49: of
20.4 ms a picture about 8 went into recording it and 9 into waiting here for the card.

The building yard, two headless games side by side with one frozen while the other was measured in turn, 5120 x 4224 on an
RTX 5080 (median):

| | waiting | overlapped |
|---|---|---|
| no smoothing | 3.66 ms | 3.20 ms |
| SMAA, 16x filtering and sharpening on, for a slower card's load | 6.17 ms | 5.67 ms |

Five recorded frames are the same with both. Not measured: an RX 580 itself. At 1080p about 70 % of the graphics card's
time in this scene is the same at any resolution, spread over some hundred draws; no single pass stands out.

The log's "GPU ms" counted time twice up to 0.1.17 where command buffers overlapped, so older logs can show too much.

## In step with the monitor

`SHSM_DISPLAY_SYNC=1` (on in play; `0` leaves the clock alone): the game's video clock ran by itself at 59.94 Hz (or exactly
the chosen frame rate), a monitor at its own rate. The pictures drifted through the monitor's refresh and crossed its edge
every 17 s at 60.00 Hz, every 12.5 s at 60.02. Around that moment small differences in timing made some pictures show twice
and others not at all. A player reported it as motion that gets less smooth for a second every 10 to 15.

The clock now takes the monitor's rate and keeps pictures ready in the middle between two refreshes (`runtime/hw/display_sync.h`).
It does so only where the rates are within 0.5 % of a whole ratio, such as 60 on 60, 60 on 120 or 120 on 60. 60 on 75 or
144 Hz stays uneven all the time; there a frame rate that matches the monitor helps.

`--selftest display` plays it through with simulated monitors: 145 uneven pictures in two minutes at 60.00 Hz before, none
after. On a real 239.98 Hz monitor, without a window, the clock stayed within 0.06 ms of it at 60, 120 and 240
(`SHSM_DISPLAY_SYNC=test`). The log has a `display:` line every 5 s. In a window
(30 s each, from the start of the game) it stayed within 0.07 ms at 60, with all 300 pictures of every 5 s handed to the screen
after the first; at 240, where the time a picture takes changes more against 4.2 ms, within 1.2 ms. Not tried: a 60 Hz
monitor, variable refresh rates.

## Pictures in their order

The game has two buffers for finished pictures and shows them in turn. When it has moved on to the next one, the picture after
that is often waiting already and is written into the buffer just shown 0.06 to 0.08 ms later. Up to 0.1.19 the present thread
looked up the picture in that buffer when it woke; when it woke later than that, it showed the newer picture, and the older
one after it. A player's log (0.1.19, RTX 2080 Ti, 60 Hz) had up to 14 such pictures in 5 s, with the clock in step. A rate of
120 on that screen hides most of them.

The picture is now chosen at the video tick, on the game's thread, and kept (`runtime/gpu/present_slots.h`). In recorded runs
a wake-up 0.1 ms late gave 123 steps back in 35 s before; chosen at the tick, none. `--selftest presenter` plays it
through. The log's `presenter:` line now counts pictures "out of order": none
in a window at 240 and at 60, 30 s each from the start of the game, where 0.1.19 had about 6 at 240. Not tried in play in a window.

## Match Display on a slow card

"Match Display" (`SHSM_RES_SCALE=auto`) looked only at the monitor. In a player's log (Radeon RX 550, 1600 x 900, so 3x) play ran
at 23 pictures a second (median) with the card busy 96 % of the time, 42 ms a picture; a view with 1,100 draws took as long as one
with 13,000, so it was mostly pixels.

The game now looks at the card every 5 s of play (at least 500 draws a picture, so no menus and films). After a minute:

- If more than half of that was under 57 pictures a second because the card needed over 16.7 ms, the next start uses the highest scale
  that would fit were all of the time pixels, but not below 2x (720p). Where that was not enough, the next session goes on.
- Below the monitor's scale it goes up again once nine tenths would fit in 13.3 ms at the higher one.

A limit above 60 does not count as too slow. The scale is kept with the card's number in `userdata\cache\auto_scale.txt`; delete it to
start afresh. The log says `Match Display:` when it changes. `--selftest resolution` tests the rule. Not measured: an RX 550 at 720p.

## Frames that never reach the screen

`SHSM_PRESENT_AT_COPY=1`: shows a picture when it is finished instead of at the next video tick. Off by default.

## Texture decoding on several cores

`SHSM_TEX_THREADS=<n>` decodes textures on worker threads. Off by default.

## Disc reads on their own thread

`SHSM_DISC_THREAD=1`: for slow disks. Off by default.

The game does not read constantly. Over 4,864 stretches of 5 s from earlier logs, half had no read at all; the median of
the others was 0.5 MB in 0.4 ms, the busiest 12.4 MB in 2.4 ms, the longest wait for one read 1.5 ms. With Windows' file
cache bypassed, 512 KB from the SSD took 0.5 ms (0.6 at most). Keeping levels in RAM would gain nothing there; Windows
already keeps files that were read. A hard disk was not measured.
