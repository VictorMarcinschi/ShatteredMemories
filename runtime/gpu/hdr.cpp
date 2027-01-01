// See hdr.h.
#include "gpu/hdr.h"

#include <windows.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "core/log.h"
#include "gpu/vk_shared.h"
#include "hdr_out_comp.h"

namespace shsm::gpu {
namespace {
struct Push {
  int32_t w, h;
  float white, peak;
};

#define HDRCHECK(x)                                                                            \
  do {                                                                                         \
    VkResult r_ = (x);                                                                         \
    if (r_ != VK_SUCCESS) fatal("Vulkan HDR: %s failed (%d) at line %d", #x, r_, __LINE__); \
  } while (0)

float number(const char* env, float def, float lo, float hi) {
  const char* e = std::getenv(env);
  const float v = e ? float(std::atof(e)) : def;
  return v >= lo && v <= hi ? v : def;
}
float white() {
  static const float v = number("SHSM_HDR_WHITE", 200.0f, 80.0f, 1000.0f);
  return v;
}
float peak() {
  static const float v = std::max(white(), number("SHSM_HDR_PEAK", 600.0f, 80.0f, 10000.0f));
  return v;
}

double pq(double nits) {  // SMPTE ST 2084
  const double y = std::pow(std::clamp(nits / 10000.0, 0.0, 1.0), 0.1593017578125);
  return std::pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), 78.84375);
}
void hdr_pixel(const double c[3], double w, double p, double out[3]) {  // as shaders/hdr_out.comp
  double l[3];
  for (int i = 0; i < 3; ++i) l[i] = std::pow(c[i], 2.2);
  const double m = std::max({l[0], l[1], l[2]}), k = w * (1.0 + (p / w - 1.0) * m * m);
  constexpr double M[3][3] = {{0.6274, 0.3293, 0.0433}, {0.0691, 0.9195, 0.0114}, {0.0164, 0.0880, 0.8956}};
  for (int i = 0; i < 3; ++i) out[i] = pq(k * (M[i][0] * l[0] + M[i][1] * l[1] + M[i][2] * l[2]));
}

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < g_core.memprops.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (g_core.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
  fatal("Vulkan HDR: no memory type 0x%X with flags 0x%X", bits, want);
}

void barrier(VkCommandBuffer cmd, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
             VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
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
}  // namespace

bool hdr_wanted() {
  static const bool on = [] {
    const char* e = std::getenv("SHSM_HDR");
    return e && *e == '1';
  }();
  return on;
}

bool hdr_monitor(void* hwnd) {
  // A factory keeps what it saw when it was made, and says when that is no longer so: only then the monitors are gone through.
  static IDXGIFactory1* f = nullptr;
  static HMONITOR asked = nullptr;
  static bool on = false;
  const HMONITOR mon = MonitorFromWindow(static_cast<HWND>(hwnd), MONITOR_DEFAULTTONEAREST);
  if (f && mon == asked && f->IsCurrent()) return on;
  using Create = HRESULT(WINAPI*)(REFIID, void**);
  static const Create create = [] {
    const HMODULE m = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m ? reinterpret_cast<Create>(reinterpret_cast<void*>(GetProcAddress(m, "CreateDXGIFactory1"))) : nullptr;
  }();
  if (f) f->Release();
  f = nullptr;
  on = false;
  asked = mon;
  if (!create || FAILED(create(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f)))) return false;
  bool found = false;
  IDXGIAdapter1* a = nullptr;
  for (UINT i = 0; !found && f->EnumAdapters1(i, &a) == S_OK; ++i) {
    IDXGIOutput* o = nullptr;
    for (UINT k = 0; !found && a->EnumOutputs(k, &o) == S_OK; ++k) {
      IDXGIOutput6* o6 = nullptr;
      DXGI_OUTPUT_DESC1 d{};
      if (SUCCEEDED(o->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&o6)))) {
        if (SUCCEEDED(o6->GetDesc1(&d)) && d.Monitor == mon) {
          found = true;
          on = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        }
        o6->Release();
      }
      o->Release();
    }
    a->Release();
  }
  return on;
}

void HdrOut::make(Img& im, VkFormat fmt, VkImageUsageFlags usage) {
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w_, h_, 1};
  ci.mipLevels = ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  HDRCHECK(vkCreateImage(g_core.dev, &ci, nullptr, &im.img));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(g_core.dev, im.img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  HDRCHECK(vkAllocateMemory(g_core.dev, &ai, nullptr, &im.mem));
  HDRCHECK(vkBindImageMemory(g_core.dev, im.img, im.mem, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  vi.image = im.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  HDRCHECK(vkCreateImageView(g_core.dev, &vi, nullptr, &im.view));
}

void HdrOut::drop(Img& im) {
  if (im.view) vkDestroyImageView(g_core.dev, im.view, nullptr);
  if (im.img) vkDestroyImage(g_core.dev, im.img, nullptr);
  if (im.mem) vkFreeMemory(g_core.dev, im.mem, nullptr);
  im = {};
}

void HdrOut::init() {
  VkDescriptorSetLayoutBinding b[2]{};
  for (uint32_t i = 0; i < 2; ++i) b[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
  VkDescriptorSetLayoutCreateInfo dci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dci.bindingCount = 2;
  dci.pBindings = b;
  HDRCHECK(vkCreateDescriptorSetLayout(g_core.dev, &dci, nullptr, &dsl_));
  VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  lci.setLayoutCount = 1;
  lci.pSetLayouts = &dsl_;
  lci.pushConstantRangeCount = 1;
  lci.pPushConstantRanges = &pr;
  HDRCHECK(vkCreatePipelineLayout(g_core.dev, &lci, nullptr, &layout_));
  VkShaderModuleCreateInfo sci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  sci.codeSize = sizeof hdr_out_comp;
  sci.pCode = hdr_out_comp;
  VkShaderModule m;
  HDRCHECK(vkCreateShaderModule(g_core.dev, &sci, nullptr, &m));
  VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main"};
  ci.layout = layout_;
  HDRCHECK(vkCreateComputePipelines(g_core.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe_));
  vkDestroyShaderModule(g_core.dev, m, nullptr);
  VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2};
  VkDescriptorPoolCreateInfo pci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pci.maxSets = 1;
  pci.poolSizeCount = 1;
  pci.pPoolSizes = &ps;
  HDRCHECK(vkCreateDescriptorPool(g_core.dev, &pci, nullptr, &pool_));
  VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  ai.descriptorPool = pool_;
  ai.descriptorSetCount = 1;
  ai.pSetLayouts = &dsl_;
  HDRCHECK(vkAllocateDescriptorSets(g_core.dev, &ai, &set_));
  log_write(LogLevel::Info, "HDR: white at %.0f nits, the brightest at %.0f", white(), peak());
}

void HdrOut::size(uint32_t w, uint32_t h) {
  if (!pipe_) init();
  if (w == w_ && h == h_) return;
  drop(canvas_);
  drop(out_);
  w_ = w, h_ = h;
  make(canvas_, kCanvas, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  make(out_, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
  const VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, canvas_.view, VK_IMAGE_LAYOUT_GENERAL},
                                       {VK_NULL_HANDLE, out_.view, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet wr[2]{};
  for (uint32_t i = 0; i < 2; ++i) {
    wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr[i].dstSet = set_;
    wr[i].dstBinding = i;
    wr[i].descriptorCount = 1;
    wr[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    wr[i].pImageInfo = &ii[i];
  }
  vkUpdateDescriptorSets(g_core.dev, 2, wr, 0, nullptr);
}

void HdrOut::record(VkCommandBuffer cmd) {
  constexpr VkPipelineStageFlags2 kCopy = VK_PIPELINE_STAGE_2_TRANSFER_BIT, kComp = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
  barrier(cmd, canvas_.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, kComp,
          VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
  barrier(cmd, out_.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, kCopy, 0, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  const Push pc{int32_t(w_), int32_t(h_), white(), peak()};
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &set_, 0, nullptr);
  vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
  vkCmdDispatch(cmd, (w_ + 7) / 8, (h_ + 7) / 8, 1);
  barrier(cmd, out_.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, kComp, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kCopy,
          VK_ACCESS_2_TRANSFER_READ_BIT);
}

// 16 x 16 x 16 colours through the real pass, read back and compared. Known points of the curve: 100 nits 0.5081, 10000 nits 1.
int hdr_selftest() {
  constexpr uint32_t W = 64, H = 64;
  HdrOut h;
  h.size(W, H);
  VkBuffer buf;
  VkDeviceMemory mem;
  VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  bi.size = W * H * 12;  // colours in, half floats out
  bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  HDRCHECK(vkCreateBuffer(g_core.dev, &bi, nullptr, &buf));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(g_core.dev, buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  HDRCHECK(vkAllocateMemory(g_core.dev, &ai, nullptr, &mem));
  HDRCHECK(vkBindBufferMemory(g_core.dev, buf, mem, 0));
  uint8_t* map = nullptr;
  HDRCHECK(vkMapMemory(g_core.dev, mem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&map)));
  for (uint32_t i = 0; i < W * H; ++i) {
    const uint8_t px[4] = {uint8_t((i & 15) * 17), uint8_t((i >> 4 & 15) * 17), uint8_t((i >> 8 & 15) * 17), 255};
    std::memcpy(map + 4 * i, px, 4);
  }
  VkCommandPool pool;
  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.queueFamilyIndex = g_core.qfam;
  HDRCHECK(vkCreateCommandPool(g_core.dev, &pci, nullptr, &pool));
  VkCommandBuffer cmd;
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool;
  cai.commandBufferCount = 1;
  HDRCHECK(vkAllocateCommandBuffers(g_core.dev, &cai, &cmd));
  VkCommandBufferBeginInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  HDRCHECK(vkBeginCommandBuffer(cmd, &cbi));
  barrier(cmd, h.canvas(), VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
  VkBufferImageCopy bc{};
  bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  bc.imageExtent = {W, H, 1};
  vkCmdCopyBufferToImage(cmd, buf, h.canvas(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bc);
  h.record(cmd);
  bc.bufferOffset = W * H * 4;
  vkCmdCopyImageToBuffer(cmd, h.out(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &bc);
  HDRCHECK(vkEndCommandBuffer(cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cmd;
  {
    std::lock_guard<std::mutex> lk(queue_mutex());
    HDRCHECK(vkQueueSubmit(g_core.queue, 1, &si, VK_NULL_HANDLE));
    HDRCHECK(vkQueueWaitIdle(g_core.queue));
  }
  double worst = 0;
  for (uint32_t i = 0; i < W * H; ++i) {
    const double c[3] = {(i & 15) / 15.0, (i >> 4 & 15) / 15.0, (i >> 8 & 15) / 15.0};
    double want[3];
    hdr_pixel(c, white(), peak(), want);
    for (int k = 0; k < 3; ++k) {
      uint16_t v;
      std::memcpy(&v, map + W * H * 4 + 8 * i + 2 * k, 2);
      const int e = v >> 10 & 31;  // all values are in 0..1
      const double got = e ? std::ldexp(1.0 + (v & 1023) / 1024.0, e - 15) : std::ldexp((v & 1023) / 1024.0, -14);
      worst = std::max(worst, std::fabs(got - want[k]));
    }
  }
  const double grey[3] = {1, 1, 1};
  double top[3];
  hdr_pixel(grey, white(), peak(), top);
  const bool curve = std::fabs(pq(100) - 0.5081) < 1e-4 && std::fabs(pq(10000) - 1.0) < 1e-9 && std::fabs(top[1] - pq(peak())) < 1e-4;
  const bool ok = curve && worst < 1.0 / 1023.0;
  vkDestroyCommandPool(g_core.dev, pool, nullptr);
  vkDestroyBuffer(g_core.dev, buf, nullptr);
  vkFreeMemory(g_core.dev, mem, nullptr);
  log_write(ok ? LogLevel::Info : LogLevel::Error, "selftest hdr: %s (curve %s, shader at most %.5f off; one step of the screen is %.5f)",
            ok ? "PASS" : "FAILED", curve ? "right" : "WRONG", worst, 1.0 / 1023.0);
  return ok ? 0 : 1;
}

}  // namespace shsm::gpu
