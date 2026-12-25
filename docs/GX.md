# Graphics

`runtime/gx` reads the graphics chip's command stream; `runtime/gpu` draws it with Vulkan 1.3. One large shader can
do everything the chip can. For each combination the game uses, a specialised version is compiled in the background
and kept in `userdata\cache`, so new scenes do not stutter.

## Internal resolution and presenting

`SHSM_RES_SCALE` draws the scene at a multiple of 640 x 480 (4K, or a factor). Pictures the game copies from the
screen stay at that size as well; copies the processor reads are also made at the original size. The finished picture
goes to the window from the graphics card, in the television's 16:9 shape.

## Internal resolution

Blur filters take samples a few original pixels apart. At 4K those samples no longer touch, and bright spots can show
ghost copies. `SHSM_FILTER_NATIVE=1` makes only those filters' working pictures at the original size.

## Ray-traced ambient occlusion

`SHSM_RT_AO=1` darkens corners with rays against the scene's own triangles. Not checked in this game yet.

## Ray-traced reflections

`SHSM_RT_REFL=1` needs a table of shiny materials (`tools/recomp/config/SHLPA4/materials.txt`), which is still empty.
