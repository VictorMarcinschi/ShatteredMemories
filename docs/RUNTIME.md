# The runtime

The game's own operating system library runs recompiled. The runtime supplies what lies below it: processor state,
time, interrupts, IOS, the disc, controllers, the sound mixer and the graphics chip.

- **Threads.** Every game thread is a fiber on one Windows thread, so the game's scheduler decides who runs.
- **Interrupts** are delivered at safe points: loop ends and waits. The time base runs at 60.75 MHz from the PC's clock.
- **Online** services report "no such device", which the game accepts.

## /dev/di reads

The disc is a folder of extracted files. Reads finish on the game's thread, or on a reader thread with
`SHSM_DISC_THREAD=1`.

## IPC replies wait for the sending thread to block

The sound library starts a read whose completion wakes the calling thread, and only then puts that thread to sleep.
On the console the disc is always slower. Here the answer could come first, the wake-up was lost and music stopped.
A reply to a thread now waits until that thread has gone to sleep or has run on for a while.

## Failure reports

A crash writes the game function and address, the registers, the call chain and all threads to the log
(`userdata\logs`). The exit code is then 3. The registers are those of the function's last call or interrupt check.

## Developer switches

Environment variables. `SHSM_PC_DEFAULTS=0` leaves out the PC's defaults and the settings file.

| Variable | Does |
|---|---|
| `SHSM_PAD_SCRIPT`, `SHSM_CMD_FILE` | input from a script or, while running, from a file |
| `SHSM_CAPTURE=<n>` | saves the graphics commands of a frame for `gxreplay` |
| `SHSM_CUTSCENE_DEBUG=1`, `SHSM_CUTSCENE_CAPTURE=<s,s>` | a cutscene's clock in the log; captures at these seconds |
| `SHSM_AUDIO_DUMP=<file>` | writes the sound to a WAV file |
| `SHSM_MUTE=1`, `2` | no sound device; a sound device that plays silence |
| `SHSM_LANGUAGE=1` to `5` | the console's language ("Language"): English, German, French, Spanish, Italian (the American disc has no German and Italian and stays English); written into the saved `SYSCONF` at each start |
| `SHSM_SOUND_DELAY=<ms>` | cutscenes wait this much longer (or, below 0, shorter) than measured for their sound ("Cutscene Sound Delay"); default 0 |
| `SHSM_LIP_SYNC=0` | cutscenes follow the mixer, not what is heard |
| `SHSM_START=<zone>,<filter>,<link>` | tests: a new game starts at this place |
| `SHSM_REMOTE_SLEEP=<minutes>` | tests: the game switches an idle remote off again |
| `SHSM_MEMENTOS=1` | tests: the box in the pause menu holds every memento |
| `SHSM_PROFILE=1` | time by function, next to the log |
| `SHSM_PROFILE_UNDER=<part of a name>` | also what runs below that function |
| `SHSM_GPU_SPLIT=1`, `2` | the graphics card's time by kind of work, every 40 pictures |
| `SHSM_GPU=name` | the graphics card whose name contains this, to measure on another one |
| `SHSM_SPEC_VERTEX=0` | the general vertex shader in specialised pipelines |
| `SHSM_MERGE=0`, `SHSM_NEAR_RINGS=0`, `SHSM_COPY_PATCH=0`, `SHSM_SKIP_TOKENS=0` | switch off a saving ([PERFORMANCE.md](PERFORMANCE.md)) |
| `SHSM_TEX_EVICT=0`, `SHSM_TEX_IDLE=<pictures>` | tests: textures and screen copies stay for the whole run; or go after this long without a use (300) |
| `SHSM_COPY_TEX=<n>` | tests: screen copies kept before the longest idle go (512) |
| `SHSM_VK_VALIDATION=1` | Vulkan's own checks |

`shsm_game.exe --selftest speaker | input | controls | settings | prompts | threads | display | presenter | resolution | hdr` tests one part and quits.
