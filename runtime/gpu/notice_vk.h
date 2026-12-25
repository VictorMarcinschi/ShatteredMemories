// The Vulkan presenter's part of the on-screen notices (core/notice.h).
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>

namespace shsm::gpu {

// Records the current notice, if any, into dst (TRANSFER_DST_OPTIMAL, format fmt: B8G8R8A8 or
// R8G8B8A8 UNORM) in the bottom-right corner of the picture at (px, py) size pw x ph: a copy per
// run of outline / text pixels from a solid-colour staging row, so no box and no shader.
void notice_record(VkCommandBuffer cmd, VkImage dst, VkFormat fmt, int px, int py, int pw, int ph);

// Records the controls overlay (F2, input/controls_overlay.h), if shown, in the middle of the same
// picture, 80 % opaque: the picture under the panel is copied to a device buffer, blended with the
// panel there by a compute pass (shaders/overlay_blend.comp) and copied back. readable: dst has
// TRANSFER_SRC usage; without it the panel is copied opaque (logged once). The presenter waits for
// each frame before recording the next, so buffers may be replaced between calls.
void controls_record(VkCommandBuffer cmd, VkImage dst, VkFormat fmt, int px, int py, int pw, int ph, bool readable);

}  // namespace shsm::gpu
