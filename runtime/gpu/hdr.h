// HDR10 output of the presenter (SHSM_HDR=1, docs/GRAPHICS_OPTIONS.md). The presenter puts the picture, the controls and the
// notices together as always, on an image of its own in place of the window's; this turns that into what an HDR10 screen
// takes. The image belongs to the present thread.
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>

namespace shsm::gpu {

bool hdr_wanted();  // SHSM_HDR=1
// Windows shows HDR on the monitor this window is on; the player can switch it at any time. Present thread only.
bool hdr_monitor(void* hwnd);

class HdrOut {
 public:
  static constexpr VkFormat kCanvas = VK_FORMAT_R8G8B8A8_UNORM;
  // Makes the images for a window of w x h. The caller has waited for earlier uses of them.
  void size(uint32_t w, uint32_t h);
  VkImage canvas() const { return canvas_.img; }
  // canvas in TRANSFER_DST_OPTIMAL, written by transfers -> out(), in TRANSFER_SRC_OPTIMAL, ready to be blitted.
  void record(VkCommandBuffer cmd);
  VkImage out() const { return out_.img; }

 private:
  struct Img {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  void make(Img& im, VkFormat fmt, VkImageUsageFlags usage);
  void drop(Img& im);
  void init();
  Img canvas_, out_;
  uint32_t w_ = 0, h_ = 0;
  VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkPipeline pipe_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSet set_ = VK_NULL_HANDLE;
};

int hdr_selftest();  // after renderer_init; 0: the shader agrees with the arithmetic and the curve with its standard

}  // namespace shsm::gpu
