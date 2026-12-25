// Post passes on finished pictures (docs/GRAPHICS_OPTIONS.md), all opt-in:
//   - presenter filter: the picture at the internal resolution scaled to the window with a Lanczos-2 kernel
//     instead of the linear blit (SHSM_PRESENT_FILTER=1), optionally sharpened (SHSM_SHARPEN=N, 1-100: also turns
//     the filter on). Used by the swapchain presenter and, for checks, by SHSM_SHOT_HIRES (screen_*.png).
// A Scaler belongs to one thread (its images and descriptor sets are not shared).
#pragma once
#include <vulkan/vulkan.h>

#include <cstdint>
#include <map>
#include <utility>

namespace shsm::gpu::post {

bool present_filter_on();  // SHSM_PRESENT_FILTER=1 or SHSM_SHARPEN > 0
float sharpen();           // 0-1 (SHSM_SHARPEN / 100)
// Live A/B in runs with the switch set (F4 in the window): the filter on / off; starts on.
bool present_filter_active();
void present_filter_toggle();

class Scaler {
 public:
  // dev / memory properties of the renderer's device.
  void init(VkDevice dev, const VkPhysicalDeviceMemoryProperties& mp);
  // Records the filter: src (an RGBA8 image view with storage usage, GENERAL layout, written before this with
  // its writes made visible to compute) region x0, y0, w x h -> an RGBA8 image of dw x dh in GENERAL layout,
  // returned, readable by transfer commands after this. The returned image stays valid until the next call
  // with another size; the caller must have waited for earlier uses of it.
  VkImage record(VkCommandBuffer cmd, VkImageView src, int32_t x0, int32_t y0, uint32_t w, uint32_t h, uint32_t dw,
                 uint32_t dh);
  bool ready() const { return pipe_scale_ != VK_NULL_HANDLE; }

 private:
  struct Img {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  void make(Img& im, uint32_t w, uint32_t h);
  void drop(Img& im);
  VkDescriptorSet set_for(VkImageView a, VkImageView b);

  VkDevice dev_ = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties mp_{};
  VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkPipeline pipe_scale_ = VK_NULL_HANDLE, pipe_sharpen_ = VK_NULL_HANDLE;
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  std::map<std::pair<VkImageView, VkImageView>, VkDescriptorSet> sets_;
  Img scaled_, sharp_;
  uint32_t w_ = 0, h_ = 0;
  bool new_images_ = false;
};

// SMAA 1x (SHSM_SMAA=1): edge antialiasing of the 3D scene in the EFB, run by the renderer when the world pass
// is complete and before anything else (bloom, HUD) is drawn or copied. Lookup textures and algorithm from the
// SMAA reference implementation (MIT, third_party/smaa); no diagonal patterns.
bool smaa_on();
// Live A/B in SHSM_SMAA=1 runs (F3 in the window): SMAA on / off; starts on.
bool smaa_active();
void smaa_toggle();

class Smaa {
 public:
  // color: the EFB colour image (RGBA8, sampled usage) of w x h, its view. In GENERAL layout when record() is
  // called, readable by compute; on return it holds the result in the region, written by a transfer.
  void record(VkCommandBuffer cmd, VkImage color, VkImageView color_view, uint32_t w, uint32_t h, int32_t x0, int32_t y0,
              uint32_t rw, uint32_t rh);
  // ts_period_ns: the device's timestampPeriod (0: no GPU timing).
  void init(VkDevice dev, const VkPhysicalDeviceMemoryProperties& mp, float ts_period_ns = 0.0f);

 private:
  struct Img {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
  };
  void setup(VkCommandBuffer cmd, VkImageView color_view, uint32_t w, uint32_t h);
  Img image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage);

  VkDevice dev_ = VK_NULL_HANDLE;
  VkPhysicalDeviceMemoryProperties mp_{};
  bool ready_ = false;
  uint32_t w_ = 0, h_ = 0;
  Img edges_, blend_, out_, area_, search_;
  VkBuffer staging_ = VK_NULL_HANDLE;
  VkDeviceMemory staging_mem_ = VK_NULL_HANDLE;
  VkSampler linear_ = VK_NULL_HANDLE, point_ = VK_NULL_HANDLE;
  VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
  VkPipelineLayout layout_ = VK_NULL_HANDLE;
  VkPipeline pipe_[3] = {};
  VkDescriptorPool pool_ = VK_NULL_HANDLE;
  VkDescriptorSet set_[3] = {};
  uint64_t runs_ = 0;
  static constexpr uint32_t kTsSlots = 8;
  VkQueryPool ts_pool_ = VK_NULL_HANDLE;
  double ts_period_ns_ = 0.0, ts_sum_ = 0.0, ts_max_ = 0.0;
  uint32_t ts_n_ = 0, ts_lines_ = 0;
};

}  // namespace shsm::gpu::post
