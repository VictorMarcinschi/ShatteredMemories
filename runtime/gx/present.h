#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace shsm::gx {

struct Frame {
  uint32_t width = 0, height = 0;
  std::vector<uint32_t> rgba;  // R G B A bytes in memory order
};

// window: keep the latest converted frame for the presenting window (latest_frame).
void present_init(bool window);
// The next frame as <run folder>/shots/<name>.png (guest thread; SHSM_CMD_FILE "shot").
void shot_request(const std::string& name);
// Copies the newest frame if it is newer than `serial` (updated); false if nothing new.
bool latest_frame(Frame& out, uint64_t& serial);
// Called at every VI retrace with the XFB address VI scans out (top field) and whether video is
// on, and with the converted frame whenever wants() says so (swapchain presenter, launcher/main.cpp).
void set_scanout_listener(void (*fn)(uint32_t xfb_top, bool enabled));
void set_frame_listener(void (*fn)(const Frame& f), bool (*wants)());
// Called before the guest-memory XFB is read for a screenshot, the window or the listener: the
// renderer finishes writing a frame that is still on its way there (SHSM_FRAME_DEFER).
void set_before_read(void (*fn)());
// The frame VI shows now, converted (guest thread; quick save's thumbnails). False when video is off.
bool current_frame(Frame& out);

}  // namespace shsm::gx
