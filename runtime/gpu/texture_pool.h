// Texture decoding on worker threads, a cache of decoded textures by content, and texture decode
// statistics (docs/PERFORMANCE.md "Texture decoding on several cores").
//
// "CP thread" below means the renderer's thread: the CP thread, or the GPU thread with SHSM_GPU_THREAD=1
// (gpu/gpu_thread.h). Every call comes from that one thread.
// SHSM_TEX_THREADS=n (1-16; default 0 = off: textures decode on the CP thread at first use, as before)
//   The CP thread copies a texture's guest bytes (and its palette) when the draw that samples it is
//   recorded, records the upload as before and goes on with the FIFO; workers hash the copy, take
//   the texels from the cache or decode them (large levels split into block rows, small levels
//   grouped) straight into the upload ring. finish() runs before every queue submit, so the GPU
//   never reads a ring region a worker has not written; the CP thread helps with queued work while
//   it waits there.
// SHSM_TEX_CACHE_MB=n (default 256, 0 = no cache): decoded textures kept by a hash of the guest
//   bytes, palette, format, size and levels, least recently used dropped first. A texture whose
//   contents come back (at the same address or another one) is copied, not decoded again.
// SHSM_TEX_CHECK=1 (with SHSM_TEX_THREADS): the CP thread also decodes every texture the old way;
//   finish() compares the bytes (cache hits included) and the 5-second line counts differences.
// SHSM_TEX_LOG=1: one Info line per texture decode (format, size, levels, bytes, microseconds).
// SHSM_RENDER_STATS=0 silences the 5-second texture line with the renderer's own.
#pragma once
#include <cstdint>

namespace shsm::gpu::texpool {

void init();
bool on();     // workers running
bool check();  // SHSM_TEX_CHECK=1

// Bytes the palette of a paletted format occupies (C4 16, C8 256, C14X2 16384 entries), else 0.
uint32_t tlut_bytes(uint32_t fmt);

// Queues the decode of a texture: `levels` levels of w x h from guest bytes src[0, bytes) (copied
// now) with the palette tlut (copied now, paletted formats). The texels of all levels, back to back
// as R8G8B8A8, go to dst (upload ring, mapped). With expect (check mode) dst may be null: the result
// goes to a private buffer and finish() compares it with expect. CP thread.
void queue(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels, const uint8_t* src, uint32_t bytes,
           const uint8_t* tlut, uint32_t tlut_fmt, uint8_t* dst, const uint8_t* expect);

// Returns once every queued texture is in its destination. CP thread, before each queue submit.
void finish();

// Statistics, both paths. note_sync: a decode on the CP thread (the old path) took s seconds.
void note_sync(uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels, uint32_t bytes, double s);
// Per XFB copy (the frame boundary): closes the frame's sums, logs every 5 seconds.
void frame_end();

}  // namespace shsm::gpu::texpool
