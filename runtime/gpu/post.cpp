// Post passes on finished pictures (gpu/post.h, docs/GRAPHICS_OPTIONS.md).
#include "gpu/post.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>

#include "core/log.h"
#include "post_scale_comp.h"
#include "post_sharpen_comp.h"
#include "smaa_blend_comp.h"
#include "smaa_edges_comp.h"
#include "smaa_weights_comp.h"
#include "../../third_party/smaa/AreaTex.h"
#include "../../third_party/smaa/SearchTex.h"

#include <cstring>

namespace shsm::gpu::post {
namespace {
struct Push {
  int32_t rect[4];
  int32_t dsz[2];
  float sharp;
  float pad;
};

#define POSTCHECK(x)                                                                          \
  do {                                                                                        \
    VkResult r_ = (x);                                                                        \
    if (r_ != VK_SUCCESS) fatal("post: %s failed (%d) at line %d", #x, r_, __LINE__);         \
  } while (0)

float read_sharpen() {
  const char* e = std::getenv("SHSM_SHARPEN");
  return e ? std::clamp(float(std::atoi(e)) / 100.0f, 0.0f, 1.0f) : 0.0f;
}
}  // namespace

float sharpen() {
  static const float s = read_sharpen();
  return s;
}

bool present_filter_on() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_PRESENT_FILTER");
    return (e && *e == '1') || sharpen() > 0.0f;
  }();
  return on;
}

namespace {
std::atomic<bool> g_filter_active{true}, g_smaa_active{true};
}

bool present_filter_active() { return g_filter_active.load(std::memory_order_relaxed); }

void present_filter_toggle() {
  if (!present_filter_on()) return;
  const bool on = !g_filter_active.load();
  g_filter_active.store(on);
  log_write(LogLevel::Info, "presenter: Lanczos-2 scale%s %s (F4)", sharpen() > 0.0f ? " + sharpening" : "", on ? "on" : "off");
}

bool smaa_active() { return g_smaa_active.load(std::memory_order_relaxed); }

void smaa_toggle() {
  if (!smaa_on()) return;
  const bool on = !g_smaa_active.load();
  g_smaa_active.store(on);
  log_write(LogLevel::Info, "SMAA 1x: %s (F3)", on ? "on" : "off");
}

void Scaler::init(VkDevice dev, const VkPhysicalDeviceMemoryProperties& mp) {
  dev_ = dev;
  mp_ = mp;
  VkDescriptorSetLayoutBinding b[2]{};
  for (uint32_t i = 0; i < 2; ++i) {
    b[i].binding = i;
    b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.bindingCount = 2;
  dci.pBindings = b;
  POSTCHECK(vkCreateDescriptorSetLayout(dev_, &dci, nullptr, &dsl_));
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pSetLayouts = &dsl_;
  lci.pushConstantRangeCount = 1;
  lci.pPushConstantRanges = &pr;
  POSTCHECK(vkCreatePipelineLayout(dev_, &lci, nullptr, &layout_));
  auto pipe = [&](const uint32_t* code, size_t size) {
    VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    sci.codeSize = size;
    sci.pCode = code;
    VkShaderModule m;
    POSTCHECK(vkCreateShaderModule(dev_, &sci, nullptr, &m));
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main"};
    ci.layout = layout_;
    VkPipeline p;
    POSTCHECK(vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
    vkDestroyShaderModule(dev_, m, nullptr);
    return p;
  };
  pipe_scale_ = pipe(post_scale_comp, sizeof post_scale_comp);
  pipe_sharpen_ = pipe(post_sharpen_comp, sizeof post_sharpen_comp);
  VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * 64};
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = 64;
  pci.poolSizeCount = 1;
  pci.pPoolSizes = &ps;
  POSTCHECK(vkCreateDescriptorPool(dev_, &pci, nullptr, &pool_));
}

void Scaler::make(Img& im, uint32_t w, uint32_t h) {
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = VK_FORMAT_R8G8B8A8_UNORM;
  ci.extent = {w, h, 1};
  ci.mipLevels = ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  POSTCHECK(vkCreateImage(dev_, &ci, nullptr, &im.img));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev_, im.img, &req);
  uint32_t type = 0;
  for (uint32_t i = 0; i < mp_.memoryTypeCount; ++i)
    if ((req.memoryTypeBits & (1u << i)) && (mp_.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      type = i;
      break;
    }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  POSTCHECK(vkAllocateMemory(dev_, &ai, nullptr, &im.mem));
  POSTCHECK(vkBindImageMemory(dev_, im.img, im.mem, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = im.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = VK_FORMAT_R8G8B8A8_UNORM;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  POSTCHECK(vkCreateImageView(dev_, &vi, nullptr, &im.view));
}

void Scaler::drop(Img& im) {
  if (im.view) vkDestroyImageView(dev_, im.view, nullptr);
  if (im.img) vkDestroyImage(dev_, im.img, nullptr);
  if (im.mem) vkFreeMemory(dev_, im.mem, nullptr);
  im = Img{};
}

VkDescriptorSet Scaler::set_for(VkImageView a, VkImageView b) {
  auto it = sets_.find({a, b});
  if (it != sets_.end()) return it->second;
  if (sets_.size() >= 64) {  // views come and go (window resizes): start over
    POSTCHECK(vkResetDescriptorPool(dev_, pool_, 0));
    sets_.clear();
  }
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = pool_;
  ai.descriptorSetCount = 1;
  ai.pSetLayouts = &dsl_;
  VkDescriptorSet s;
  POSTCHECK(vkAllocateDescriptorSets(dev_, &ai, &s));
  VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, a, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, b, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet w[2]{};
  for (uint32_t i = 0; i < 2; ++i) {
    w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[i].dstSet = s;
    w[i].dstBinding = i;
    w[i].descriptorCount = 1;
    w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[i].pImageInfo = &ii[i];
  }
  vkUpdateDescriptorSets(dev_, 2, w, 0, nullptr);
  sets_[{a, b}] = s;
  return s;
}

VkImage Scaler::record(VkCommandBuffer cmd, VkImageView src, int32_t x0, int32_t y0, uint32_t w, uint32_t h, uint32_t dw,
                       uint32_t dh) {
  const bool sharp = sharpen() > 0.0f;
  if (dw != w_ || dh != h_) {
    drop(scaled_);
    drop(sharp_);
    POSTCHECK(vkResetDescriptorPool(dev_, pool_, 0));
    sets_.clear();
    make(scaled_, dw, dh);
    if (sharp) make(sharp_, dw, dh);
    w_ = dw, h_ = dh;
    new_images_ = true;
  }
  auto barrier = [&](VkImage img, VkImageLayout from, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds,
                     VkAccessFlags2 da) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = ss;
    b.srcAccessMask = sa;
    b.dstStageMask = ds;
    b.dstAccessMask = da;
    b.oldLayout = from;
    b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
  };
  // the outputs: from their last read (a transfer of the previous frame) or undefined when new
  const VkImageLayout from = new_images_ ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
  barrier(scaled_.img, from, VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  if (sharp)
    barrier(sharp_.img, from, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  new_images_ = false;
  Push pc{{x0, y0, int32_t(w), int32_t(h)}, {int32_t(dw), int32_t(dh)}, sharpen(), 0.0f};
  VkDescriptorSet s1 = set_for(src, scaled_.view);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_scale_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &s1, 0, nullptr);
  vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
  vkCmdDispatch(cmd, (dw + 7) / 8, (dh + 7) / 8, 1);
  VkImage out = scaled_.img;
  if (sharp) {
    barrier(scaled_.img, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    VkDescriptorSet s2 = set_for(scaled_.view, sharp_.view);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_sharpen_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &s2, 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd, (dw + 7) / 8, (dh + 7) / 8, 1);
    out = sharp_.img;
  }
  barrier(out, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
  return out;
}

// ---- SMAA 1x ---------------------------------------------------------------------------------------
namespace {
struct SmaaPush {
  int32_t rect[4];
  float metrics[4];
};

void img_barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 ss,
                 VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = ss;
  b.srcAccessMask = sa;
  b.dstStageMask = ds;
  b.dstAccessMask = da;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.imageMemoryBarrierCount = 1;
  di.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &di);
}

constexpr VkPipelineStageFlags2 kComp = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr VkPipelineStageFlags2 kXfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
}  // namespace

bool smaa_on() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_SMAA");
    return e && *e == '1';
  }();
  return on;
}

Smaa::Img Smaa::image(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage) {
  Img im;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  POSTCHECK(vkCreateImage(dev_, &ci, nullptr, &im.img));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(dev_, im.img, &req);
  uint32_t type = 0;
  for (uint32_t i = 0; i < mp_.memoryTypeCount; ++i)
    if ((req.memoryTypeBits & (1u << i)) && (mp_.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
      type = i;
      break;
    }
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = type;
  POSTCHECK(vkAllocateMemory(dev_, &ai, nullptr, &im.mem));
  POSTCHECK(vkBindImageMemory(dev_, im.img, im.mem, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = im.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  POSTCHECK(vkCreateImageView(dev_, &vi, nullptr, &im.view));
  return im;
}

void Smaa::setup(VkCommandBuffer cmd, VkImageView color_view, uint32_t w, uint32_t h) {
  w_ = w, h_ = h;
  edges_ = image(w, h, VK_FORMAT_R8G8_UNORM,
                 VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
  blend_ = image(w, h, VK_FORMAT_R8G8B8A8_UNORM,
                 VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
  out_ = image(w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  area_ = image(AREATEX_WIDTH, AREATEX_HEIGHT, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
  search_ = image(SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
  // the two lookup textures, through a staging buffer kept for the run (tiny)
  {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = sizeof areaTexBytes + sizeof searchTexBytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    POSTCHECK(vkCreateBuffer(dev_, &bi, nullptr, &staging_));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev_, staging_, &req);
    uint32_t type = 0;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp_.memoryTypeCount; ++i)
      if ((req.memoryTypeBits & (1u << i)) && (mp_.memoryTypes[i].propertyFlags & want) == want) {
        type = i;
        break;
      }
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = type;
    POSTCHECK(vkAllocateMemory(dev_, &ai, nullptr, &staging_mem_));
    POSTCHECK(vkBindBufferMemory(dev_, staging_, staging_mem_, 0));
    uint8_t* map = nullptr;
    POSTCHECK(vkMapMemory(dev_, staging_mem_, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&map)));
    std::memcpy(map, areaTexBytes, sizeof areaTexBytes);
    std::memcpy(map + sizeof areaTexBytes, searchTexBytes, sizeof searchTexBytes);
    vkUnmapMemory(dev_, staging_mem_);
    for (Img* im : {&area_, &search_})
      img_barrier(cmd, im->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0, kXfer,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageExtent = {AREATEX_WIDTH, AREATEX_HEIGHT, 1};
    vkCmdCopyBufferToImage(cmd, staging_, area_.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    c.bufferOffset = sizeof areaTexBytes;
    c.imageExtent = {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, 1};
    vkCmdCopyBufferToImage(cmd, staging_, search_.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    for (Img* im : {&area_, &search_})
      img_barrier(cmd, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kXfer,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  }
  for (Img* im : {&edges_, &blend_, &out_})
    img_barrier(cmd, im->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0, kXfer | kComp, 0);
  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  si.magFilter = si.minFilter = VK_FILTER_LINEAR;
  si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  POSTCHECK(vkCreateSampler(dev_, &si, nullptr, &linear_));
  si.magFilter = si.minFilter = VK_FILTER_NEAREST;
  POSTCHECK(vkCreateSampler(dev_, &si, nullptr, &point_));
  VkDescriptorSetLayoutBinding b[4]{};
  for (uint32_t i = 0; i < 4; ++i) {
    b[i].binding = i;
    b[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b[i].descriptorCount = 1;
    b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  }
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.bindingCount = 4;
  dci.pBindings = b;
  POSTCHECK(vkCreateDescriptorSetLayout(dev_, &dci, nullptr, &dsl_));
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SmaaPush)};
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pSetLayouts = &dsl_;
  lci.pushConstantRangeCount = 1;
  lci.pPushConstantRanges = &pr;
  POSTCHECK(vkCreatePipelineLayout(dev_, &lci, nullptr, &layout_));
  const std::pair<const uint32_t*, size_t> code[3] = {{smaa_edges_comp, sizeof smaa_edges_comp},
                                                      {smaa_weights_comp, sizeof smaa_weights_comp},
                                                      {smaa_blend_comp, sizeof smaa_blend_comp}};
  for (int i = 0; i < 3; ++i) {
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = code[i].second;
    smi.pCode = code[i].first;
    VkShaderModule m;
    POSTCHECK(vkCreateShaderModule(dev_, &smi, nullptr, &m));
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main"};
    ci.layout = layout_;
    POSTCHECK(vkCreateComputePipelines(dev_, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe_[i]));
    vkDestroyShaderModule(dev_, m, nullptr);
  }
  VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 9}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3}};
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = 3;
  pci.poolSizeCount = 2;
  pci.pPoolSizes = ps;
  POSTCHECK(vkCreateDescriptorPool(dev_, &pci, nullptr, &pool_));
  VkDescriptorSetLayout l3[3] = {dsl_, dsl_, dsl_};
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = pool_;
  ai.descriptorSetCount = 3;
  ai.pSetLayouts = l3;
  POSTCHECK(vkAllocateDescriptorSets(dev_, &ai, set_));
  // per pass: three sampled inputs (linear, linear, point) and the storage output
  struct In {
    VkImageView view;
    VkImageLayout layout;
  };
  const VkImageLayout G = VK_IMAGE_LAYOUT_GENERAL, R = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  const In ins[3][3] = {{{color_view, G}, {color_view, G}, {color_view, G}},
                        {{edges_.view, G}, {area_.view, R}, {search_.view, R}},
                        {{color_view, G}, {blend_.view, G}, {blend_.view, G}}};
  const VkImageView outs[3] = {edges_.view, blend_.view, out_.view};
  for (int pass = 0; pass < 3; ++pass) {
    VkDescriptorImageInfo ii[4];
    VkWriteDescriptorSet wr[4]{};
    for (int i = 0; i < 4; ++i) {
      ii[i] = i < 3 ? VkDescriptorImageInfo{i == 2 ? point_ : linear_, ins[pass][i].view, ins[pass][i].layout}
                    : VkDescriptorImageInfo{VK_NULL_HANDLE, outs[pass], G};
      wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      wr[i].dstSet = set_[pass];
      wr[i].dstBinding = uint32_t(i);
      wr[i].descriptorCount = 1;
      wr[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      wr[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(dev_, 4, wr, 0, nullptr);
  }
  ready_ = true;
  log_write(LogLevel::Info, "SMAA 1x: ready (%ux%u, luma edges, threshold 0.1, 16 search steps, no diagonals; SHSM_SMAA=1)", w, h);
}

void Smaa::init(VkDevice dev, const VkPhysicalDeviceMemoryProperties& mp, float ts_period_ns) {
  dev_ = dev, mp_ = mp;
  if (ts_period_ns > 0.0f) {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = kTsSlots * 2;
    if (vkCreateQueryPool(dev_, &qi, nullptr, &ts_pool_) == VK_SUCCESS) ts_period_ns_ = ts_period_ns;
    else ts_pool_ = VK_NULL_HANDLE;
  }
}

void Smaa::record(VkCommandBuffer cmd, VkImage color, VkImageView color_view, uint32_t w, uint32_t h, int32_t x0, int32_t y0,
                  uint32_t rw, uint32_t rh) {
  if (!ready_) setup(cmd, color_view, w, h);
  x0 = std::clamp(x0, 0, int32_t(w_)), y0 = std::clamp(y0, 0, int32_t(h_));
  rw = std::min(rw, w_ - uint32_t(x0)), rh = std::min(rh, h_ - uint32_t(y0));
  if (!rw || !rh) return;
  if (++runs_ == 1) log_write(LogLevel::Info, "SMAA 1x: engaged on %ux%u at (%d,%d)", rw, rh, x0, y0);
  // GPU time: two timestamps per run in a ring of kTsSlots; a slot's last result is read (without waiting) when it
  // comes round again, which is frames later. A line after 16 timed runs, then every 600.
  const uint32_t slot = uint32_t(runs_ % kTsSlots);
  if (ts_pool_ != VK_NULL_HANDLE) {
    uint64_t t[2];
    if (runs_ > kTsSlots && vkGetQueryPoolResults(dev_, ts_pool_, slot * 2, 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) ==
                                VK_SUCCESS) {
      const double ms = double(t[1] - t[0]) * ts_period_ns_ / 1e6;
      ts_sum_ += ms, ts_max_ = std::max(ts_max_, ms);
      if (++ts_n_ == (ts_lines_ ? 600u : 16u)) {  // the first line early (replays), then every 600
        ++ts_lines_;
        log_write(LogLevel::Info, "SMAA 1x: GPU %.3f ms per run (mean of %u, max %.3f) on %ux%u", ts_sum_ / ts_n_, ts_n_, ts_max_,
                  rw, rh);
        ts_sum_ = ts_max_ = 0.0, ts_n_ = 0;
      }
    }
    vkCmdResetQueryPool(cmd, ts_pool_, slot * 2, 2);
    vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, ts_pool_, slot * 2);
  }
  // clear the edges and weights (the passes write only edge pixels)
  for (Img* im : {&edges_, &blend_})
    img_barrier(cmd, im->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, kComp, 0, kXfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
  VkClearColorValue zero{};
  VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  vkCmdClearColorImage(cmd, edges_.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rr);
  vkCmdClearColorImage(cmd, blend_.img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rr);
  for (Img* im : {&edges_, &blend_})
    img_barrier(cmd, im->img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, kXfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, kComp,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  img_barrier(cmd, out_.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, kXfer, 0, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  SmaaPush pc{{x0, y0, int32_t(rw), int32_t(rh)}, {1.0f / float(w_), 1.0f / float(h_), float(w_), float(h_)}};
  const uint32_t gx = (rw + 7) / 8, gy = (rh + 7) / 8;
  for (int pass = 0; pass < 3; ++pass) {
    if (pass) {
      VkImage written = pass == 1 ? edges_.img : blend_.img;
      img_barrier(cmd, written, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kComp,
                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_[pass]);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &set_[pass], 0, nullptr);
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cmd, gx, gy, 1);
  }
  // the result back into the colour image's region
  img_barrier(cmd, out_.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kXfer,
              VK_ACCESS_2_TRANSFER_READ_BIT);
  img_barrier(cmd, color, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, kComp, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, kXfer,
              VK_ACCESS_2_TRANSFER_WRITE_BIT);
  VkImageCopy ic{};
  ic.srcSubresource = ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  ic.srcOffset = ic.dstOffset = {x0, y0, 0};
  ic.extent = {rw, rh, 1};
  vkCmdCopyImage(cmd, out_.img, VK_IMAGE_LAYOUT_GENERAL, color, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
  if (ts_pool_ != VK_NULL_HANDLE) vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, ts_pool_, slot * 2 + 1);
}

}  // namespace shsm::gpu::post
