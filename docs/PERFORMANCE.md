# Performance

Measured on one PC at 4K with a limit of 120: menus 99–120, the therapist's room 79–88, the heaviest scene so far 67,
the first street 75–86 pictures a second. The graphics card has time left; the limit is the processor.

With a limit of 60 at 4K, five minutes of walking there held 59.9 (averages over 5 s, up to 2,300 draws a picture).
Without the GPU thread the same walk fell to 46.

## GPU thread

`SHSM_GPU_THREAD=1` (on in play): reading the command stream and recording Vulkan work run on two threads.

## The wait at the frame's XFB copy

`SHSM_FRAME_DEFER=1`: the game starts the next picture while the graphics card finishes the last. Off by default.

## Frames that never reach the screen

`SHSM_PRESENT_AT_COPY=1`: shows a picture when it is finished instead of at the next video tick. Off by default.

## Texture decoding on several cores

`SHSM_TEX_THREADS=<n>` decodes textures on worker threads. Off by default.

## Disc reads on their own thread

`SHSM_DISC_THREAD=1`: for slow disks. Off by default.
