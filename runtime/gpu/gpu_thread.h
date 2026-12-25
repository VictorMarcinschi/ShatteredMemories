// GPU thread (SHSM_GPU_THREAD=1, opt-in, default off): the command processor's thread keeps
// decoding the GX FIFO; the renderer's work (texture lookups, vertex loading, Vulkan recording and
// submission, EFB copies, draw done / token answers) moves to its own thread behind a bounded
// queue of decoded register stores and draws. See gpu_thread.cpp for the ordering rules.
#pragma once
#include <cstddef>
#include <cstdint>

namespace shsm::gpu {

// After renderer_init (game only, needs the CP thread): takes over the renderer's GX hooks when
// SHSM_GPU_THREAD=1. on_start runs on the new thread first (the launcher's profiler hook; the
// replay tool links no profiler). Returns true when the GPU thread runs.
bool gpu_thread_init(void (*on_start)() = nullptr);
bool gpu_thread_on();
// The renderer's 5-second line: the queue's numbers since the last call (frames: XFB copies since).
int gpu_thread_stats(char* buf, size_t n, uint64_t frames);
// The replay tool: after it loads a whole GX state and TMEM into the parser's copy (gx::state(),
// gx::tmem()), hand both to the GPU thread in stream order. No effect when the thread is off.
void gpu_thread_sync_state();
// The replay tool: run fn where the renderer runs (the GPU thread in stream order, or here when the
// thread is off).
void gpu_thread_call(void (*fn)());

}  // namespace shsm::gpu
