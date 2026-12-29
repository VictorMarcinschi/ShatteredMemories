// GX -> Vulkan renderer. Draws arrive through gx::hooks() on the thread that runs
// the command processor; EFB copies are written back to guest memory (XFB as YUYV, textures in
// their GX format), so presenting and render-to-texture go through the same paths as on the
// console. First version: synchronous (each EFB copy submits and waits).
#pragma once
#include <cstdint>
#include <string>

namespace shsm::gpu {

bool renderer_init(std::string* err);
void renderer_shutdown();
// Any thread: returns once every XFB copy made so far is in guest memory (SHSM_FRAME_DEFER=1 lets
// the frame's write-back finish behind the command processor; a no-op otherwise).
void renderer_xfb_settle();
// How many EFB copies to a guest address are in guest memory (any thread), counted from the first call for it: for
// game code that reads a copy without waiting and must know which one it sees.
uint32_t renderer_copies_landed(uint32_t phys);

// Called with the RGBA pixels (bytes R G B A) of each EFB -> XFB copy, before conversion (replay
// tool: PNG output).
void set_xfb_rgba_hook(void (*fn)(const uint32_t* rgba, uint32_t w, uint32_t h));

// Called with the mean brightness (0-255) of the 3D area of each XFB copy (dark-frame trigger).
void set_xfb_brightness_hook(void (*fn)(uint32_t mean));

struct RendererStats {
  uint64_t draws = 0, skipped_draws = 0, vertices = 0, textures_created = 0, texture_uploads = 0, pipelines = 0,
           submits = 0, efb_copies = 0;
};
const RendererStats& renderer_stats();

// Ray-traced ambient occlusion (gpu/rt.h, SHSM_RT_AO=1): live on / off from the window (any thread).
void rt_ao_toggle();
void rt_gi_toggle();  // bounce light (SHSM_RT_GI=1)
void rt_shadows_toggle();
void rt_refl_toggle();  // F9: ray-traced reflections on / off (SHSM_RT_REFL=1 runs)
void rt_refl_debug();   // F5: next reflection debug view (off, material classes, materials by primary rays, reflections alone)  // shadows of the game's local lights (SHSM_RT_SHADOWS=1)
// Post passes (gpu/post.h): live on / off from the window in runs with their switch (any thread).
namespace post {
void smaa_toggle();            // F3 (SHSM_SMAA=1)
void present_filter_toggle();  // F4 (SHSM_PRESENT_FILTER=1 / SHSM_SHARPEN=N)
}  // namespace post

// PC display (docs/GX.md "Internal resolution and presenting").
// Internal resolution: SHSM_RES_SCALE (1-8, or 720p / 1080p / 1440p / 4k / auto: 2x / 3x / 4x / 6x /
// the monitor's 16:9 width over 640); 1 = the Wii's EFB.
uint32_t renderer_scale();

// Replay tool, after a capture's start state is loaded: the clear the frame's previous EFB copy made
// (BP 0x52 bit 11) before the capture began. Without it every depth-tested draw of the replay fails
// against a stale Z buffer when the game clears the EFB only with each XFB copy.
void renderer_replay_start_clear();
// Replay tool (--copies): every pending EFB copy written to guest memory now. Copies reach guest
// memory only when the renderer resolves (XFB copy, token, full ring), so a dump right after the
// copy read memory nothing had written yet.
void renderer_replay_resolve_copies();
// Swapchain presenter (swapchain.cpp): wanted for windowed runs with SHSM_RES_SCALE > 1 or
// SHSM_PRESENT=vulkan. attach: from the window thread once the window exists (false: GDI stays).
bool presenter_wanted();
bool presenter_attach(void* hwnd);
void presenter_resized();                                   // window size or mode changed
// VI scanout, at every retrace: the XFB shown and the size VI shows of it (width, lines per frame).
void presenter_retrace(uint32_t xfb_top, bool enabled, uint32_t vi_width = 0, uint32_t vi_lines = 0);
void* presenter_window();   // the window it draws in (null: not yet)
double presenter_delay();   // seconds from a retrace until its picture is ready, smoothed
bool presenter_wants_cpu_frame();                           // VI shows an XFB no copy went to
void presenter_cpu_frame(const uint32_t* rgba, uint32_t w, uint32_t h);

}  // namespace shsm::gpu
