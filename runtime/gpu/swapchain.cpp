// Swapchain presenter (docs/GX.md "Internal resolution and presenting"): the game window
// shows the picture from the GPU instead of the guest-memory XFB through GDI. At each EFB -> XFB
// copy the renderer copies the picture, at the internal resolution, into one of four slots
// (presenter_slot_acquire / publish). At each VI retrace the newest slot whose XFB address is the one
// VI scans out is chosen (gpu/present_slots.h) and the present thread shows it, so frames reach the screen when the game flips them,
// as on the console. When VI shows an XFB no copy went to (the CPU drew it), the guest-memory frame
// (present.cpp's conversion) is shown instead. The picture is scaled into the window with the
// 16:9 letterbox of the GDI path (launcher/window.cpp kAspect) by a linear blit, or with
// SHSM_PRESENT_FILTER=1 / SHSM_SHARPEN=N (opt-in, gpu/post.h) by a Lanczos-2 scale (+ sharpening) in compute.
//
// Used when the window runs with SHSM_RES_SCALE > 1 or SHSM_PRESENT=vulkan (SHSM_PRESENT=gdi keeps
// GDI). SHSM_PRESENT_AT_COPY=1 (opt-in): while VI shows pictures the GPU made, each copy is shown
// when it is published instead of at the next retrace; at retraces two copies in one interval
// cost one of them (docs/PERFORMANCE.md "Frames that never reach the screen").
// SHSM_HDR=1 (opt-in, gpu/hdr.h): while Windows shows HDR on the window's monitor, the swapchain is HDR10 and the finished
// picture goes through one more pass; otherwise it is the usual one.
// Present mode: mailbox (no tearing, no blocking; the game's own limiter paces), FIFO when
// the driver has no mailbox.
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "core/log.h"
#include "gpu/hdr.h"
#include "gpu/post.h"
#include "gpu/present_slots.h"
#include "gpu/renderer.h"
#include "gpu/notice_vk.h"
#include "gpu/vk_shared.h"

namespace shsm::gpu {

VkCore g_core;
std::mutex& queue_mutex() {
  static std::mutex m;
  return m;
}

namespace {
constexpr int kSlots = PresentSlots::kCount;
constexpr uint32_t kCpuMax = 1024;
constexpr double kAspect = 16.0 / 9.0;

struct Slot {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;  // with the presenter filter (storage usage)
  uint32_t w = 0, h = 0;
};

struct Presenter {
  bool active = false;
  HWND hwnd = nullptr;
  VkSurfaceKHR surf = VK_NULL_HANDLE;
  VkSwapchainKHR sc = VK_NULL_HANDLE;
  VkFormat fmt = VK_FORMAT_B8G8R8A8_UNORM, sdr_fmt = VK_FORMAT_B8G8R8A8_UNORM;
  VkColorSpaceKHR space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
  bool hdr = false;  // the swapchain is HDR10
  ULONGLONG hdr_asked = 0;
  HdrOut hdr_out;
  VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
  VkExtent2D ext{};
  std::vector<VkImage> images;
  std::vector<VkSemaphore> done;
  VkSemaphore acq = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  HANDLE ev = nullptr;
  std::atomic<bool> resized{true};

  std::mutex m;  // slots, order, cpu frame
  Slot slots[kSlots];
  PresentSlots order;
  std::atomic<uint32_t> top{0};
  std::atomic<int64_t> retrace_qpc{0};
  std::atomic<double> delay{0};  // seconds from a retrace until its picture is ready, smoothed (hw/display_sync.h)
  std::atomic<bool> vi_on{false};
  std::atomic<uint32_t> vi_width{0}, vi_lines{0};  // what VI shows of an XFB (0: not known, show the whole copy)
  std::atomic<bool> want_cpu{false};

  VkBuffer staging = VK_NULL_HANDLE;
  VkDeviceMemory staging_mem = VK_NULL_HANDLE;
  uint8_t* staging_map = nullptr;
  Slot cpu;  // guest-memory frame (img kCpuMax x kCpuMax)
  std::vector<uint32_t> cpu_px;
  uint64_t cpu_serial = 0;

  uint64_t shown_serial = 0, shown_cpu = 0;
  uint64_t n_gpu = 0, n_cpu = 0;
  // Since the last 5-second line: where frames are lost between the renderer and the screen.
  std::atomic<uint64_t> n_retrace{0}, n_published{0};
  bool at_copy = false;  // SHSM_PRESENT_AT_COPY=1: present each copy when it is published (see present_thread)
  uint64_t n_back = 0;  // an older copy after a newer one
  uint64_t n_skipped = 0, n_idle = 0;  // copies never shown; retraces that found no new copy
  double present_ms = 0;
  bool mismatch_logged = false;
  bool filter = false;  // SHSM_PRESENT_FILTER / SHSM_SHARPEN (gpu/post.h)
  bool readable = false;  // swapchain images have TRANSFER_SRC usage (controls overlay blend)
  post::Scaler scaler;
} p;

#define PCHECK(x)                                                                           \
  do {                                                                                      \
    VkResult r_ = (x);                                                                      \
    if (r_ != VK_SUCCESS) fatal("Vulkan presenter: %s failed (%d) at line %d", #x, r_, __LINE__); \
  } while (0)

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < g_core.memprops.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (g_core.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
  fatal("Vulkan presenter: no memory type 0x%X with flags 0x%X", bits, want);
}

void make_slot_image(Slot& s, uint32_t w, uint32_t h, bool storage = false) {
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = VK_FORMAT_R8G8B8A8_UNORM;
  ci.extent = {w, h, 1};
  ci.mipLevels = ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
  PCHECK(vkCreateImage(g_core.dev, &ci, nullptr, &s.img));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(g_core.dev, s.img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  PCHECK(vkAllocateMemory(g_core.dev, &ai, nullptr, &s.mem));
  PCHECK(vkBindImageMemory(g_core.dev, s.img, s.mem, 0));
  if (storage) {
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = s.img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    PCHECK(vkCreateImageView(g_core.dev, &vi, nullptr, &s.view));
  }
}

void img_barrier(VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src, VkAccessFlags2 srca,
                 VkPipelineStageFlags2 dst, VkAccessFlags2 dsta) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = src;
  b.srcAccessMask = srca;
  b.dstStageMask = dst;
  b.dstAccessMask = dsta;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.imageMemoryBarrierCount = 1;
  di.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(p.cmd, &di);
}

void begin() {
  PCHECK(vkResetCommandBuffer(p.cmd, 0));
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  PCHECK(vkBeginCommandBuffer(p.cmd, &bi));
}

// Submits p.cmd (optionally waiting / signalling binary semaphores) and waits for it.
VkResult submit_wait(VkSemaphore wait, VkSemaphore signal) {
  PCHECK(vkEndCommandBuffer(p.cmd));
  VkPipelineStageFlags ws = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &p.cmd;
  if (wait) {
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &wait;
    si.pWaitDstStageMask = &ws;
  }
  if (signal) {
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &signal;
  }
  PCHECK(vkResetFences(g_core.dev, 1, &p.fence));
  VkResult r;
  {
    std::lock_guard<std::mutex> lk(queue_mutex());
    r = vkQueueSubmit(g_core.queue, 1, &si, p.fence);
  }
  return r;
}

void destroy_swapchain() {
  if (!p.sc) return;
  {
    std::lock_guard<std::mutex> lk(queue_mutex());
    vkQueueWaitIdle(g_core.queue);
  }
  for (VkSemaphore s : p.done) vkDestroySemaphore(g_core.dev, s, nullptr);
  p.done.clear();
  vkDestroySwapchainKHR(g_core.dev, p.sc, nullptr);
  p.sc = VK_NULL_HANDLE;
  p.images.clear();
}

// HDR as Windows has it now on the window's monitor. Asked when the swapchain is made and every two seconds.
void choose_format() {
  const bool monitor = hdr_wanted() && hdr_monitor(p.hwnd);
  VkFormat fmt = VK_FORMAT_UNDEFINED;
  if (monitor) {
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_core.phys, p.surf, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> fm(n);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_core.phys, p.surf, &n, fm.data());
    for (auto& f : fm)
      if (f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
          (f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)) {
        fmt = f.format;
        break;
      }
  }
  const bool hdr = fmt != VK_FORMAT_UNDEFINED;
  static bool said = false;
  if (hdr_wanted() && (!said || hdr != p.hdr))
    log_write(LogLevel::Info, "presenter: HDR %s", hdr ? "on" : monitor ? "off: the graphics driver offers no HDR10 for this window"
                                                                : "off: Windows does not show HDR on this monitor");
  said = true;
  if (hdr != p.hdr) p.resized = true;  // another swapchain
  p.hdr = hdr;
  p.fmt = hdr ? fmt : p.sdr_fmt;
  p.space = hdr ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
}

bool make_swapchain() {
  if (hdr_wanted() && (p.resized.load() || GetTickCount64() - p.hdr_asked >= 2000)) {
    p.hdr_asked = GetTickCount64();
    choose_format();
  }
  RECT rc;
  GetClientRect(p.hwnd, &rc);
  if (rc.right <= 0 || rc.bottom <= 0) return false;  // minimised
  VkSurfaceCapabilitiesKHR caps;
  PCHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_core.phys, p.surf, &caps));
  VkExtent2D e = caps.currentExtent.width != 0xFFFFFFFFu ? caps.currentExtent
                                                          : VkExtent2D{uint32_t(rc.right), uint32_t(rc.bottom)};
  if (!e.width || !e.height) return false;
  if (p.sc && e.width == p.ext.width && e.height == p.ext.height && !p.resized.load()) return true;
  p.resized = false;
  destroy_swapchain();
  VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
  ci.surface = p.surf;
  ci.minImageCount = std::max(caps.minImageCount, 3u);
  if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
  ci.imageFormat = p.fmt;
  ci.imageColorSpace = p.space;
  ci.imageExtent = e;
  ci.imageArrayLayers = 1;
  ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  // read back under the controls overlay to blend it (gpu/notice_vk.h); opaque without
  p.readable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
  if (p.readable) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
  ci.preTransform = caps.currentTransform;
  ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  ci.presentMode = p.mode;
  ci.clipped = VK_TRUE;
  PCHECK(vkCreateSwapchainKHR(g_core.dev, &ci, nullptr, &p.sc));
  uint32_t n = 0;
  vkGetSwapchainImagesKHR(g_core.dev, p.sc, &n, nullptr);
  p.images.resize(n);
  vkGetSwapchainImagesKHR(g_core.dev, p.sc, &n, p.images.data());
  p.done.resize(n);
  VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  for (auto& s : p.done) PCHECK(vkCreateSemaphore(g_core.dev, &sci, nullptr, &s));
  p.ext = e;
  if (p.hdr) p.hdr_out.size(e.width, e.height);
  log_write(LogLevel::Info, "presenter: swapchain %ux%u, %u images, %s%s", e.width, e.height, n,
            p.mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "FIFO", p.hdr ? ", HDR10" : "");
  return true;
}

// Shows src (w x h of a GENERAL image) letterboxed in the window. cpu: upload p.cpu_px first.
void present(const Slot& src, bool cpu) {
  if (!make_swapchain()) return;
  uint32_t idx = 0;
  VkResult r = vkAcquireNextImageKHR(g_core.dev, p.sc, 100000000ull, p.acq, VK_NULL_HANDLE, &idx);
  if (r == VK_ERROR_OUT_OF_DATE_KHR) {
    p.resized = true;
    return;
  }
  if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
    log_once(0x7F000000ull | uint32_t(r & 0xFFFF), LogLevel::Warn, "presenter: acquire failed (%d)", r);
    return;
  }
  begin();
  if (cpu) {
    img_barrier(src.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy bc{};
    bc.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bc.imageExtent = {src.w, src.h, 1};
    vkCmdCopyBufferToImage(p.cmd, p.staging, src.img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
  }
  // the renderer's copy into the slot (an earlier submission on the same queue)
  VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
  mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
  const bool filter = p.filter && post::present_filter_active() && !cpu && src.view;
  mb.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | (filter ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : 0);
  mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | (filter ? VK_ACCESS_2_SHADER_STORAGE_READ_BIT : 0);
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.memoryBarrierCount = 1;
  di.pMemoryBarriers = &mb;
  vkCmdPipelineBarrier2(p.cmd, &di);
  const VkImage dst = p.hdr ? p.hdr_out.canvas() : p.images[idx];  // where the picture is put together
  const VkFormat fmt = p.hdr ? HdrOut::kCanvas : p.fmt;
  const bool readable = p.hdr || p.readable;
  img_barrier(dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
              VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
  // Only the lines VI shows. The game copies 640 x 480 to the XFB but VI shows 448 lines of it (224 per
  // field); the 32 rows below are never drawn and stayed black, and showing them put a black band under
  // the picture and squashed it by 448 / 480. The CPU path's frames are VI-sized already.
  uint32_t sh = src.h;
  if (!cpu) {
    const uint32_t vw = p.vi_width.load(), vl = p.vi_lines.load();
    if (vw && vl && src.w % vw == 0 && vl * (src.w / vw) < sh) sh = vl * (src.w / vw);
  }
  int32_t W = int32_t(p.ext.width), H = int32_t(p.ext.height), dw = W, dh = int32_t(W / kAspect);
  if (dh > H) {
    dh = H;
    dw = int32_t(H * kAspect);
  }
  if (dw < W || dh < H) {  // black bars: nothing to clear where the picture covers the window
    VkClearColorValue black{};
    VkImageSubresourceRange rr{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(p.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rr);
    img_barrier(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT);
  }
  VkImageBlit b{};
  b.srcSubresource = b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  b.srcOffsets[1] = {int32_t(src.w), int32_t(sh), 1};
  b.dstOffsets[0] = {(W - dw) / 2, (H - dh) / 2, 0};
  b.dstOffsets[1] = {(W - dw) / 2 + dw, (H - dh) / 2 + dh, 1};
  if (filter) {  // scaled (and sharpened) in compute to the picture's size on screen, then copied 1:1
    VkImage scaled = p.scaler.record(p.cmd, src.view, 0, 0, src.w, sh, uint32_t(dw), uint32_t(dh));
    b.srcOffsets[1] = {dw, dh, 1};
    vkCmdBlitImage(p.cmd, scaled, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                   VK_FILTER_NEAREST);
  } else {
    vkCmdBlitImage(p.cmd, src.img, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b,
                   VK_FILTER_LINEAR);
  }
  controls_record(p.cmd, dst, fmt, (W - dw) / 2, (H - dh) / 2, dw, dh, readable);  // F2 (input/controls_overlay.h)
  notice_record(p.cmd, dst, fmt, (W - dw) / 2, (H - dh) / 2, dw, dh);  // "Saved" etc. (core/notice.h)
  if (p.hdr) {
    p.hdr_out.record(p.cmd);
    img_barrier(p.images[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit whole{};
    whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    whole.srcOffsets[1] = whole.dstOffsets[1] = {W, H, 1};
    vkCmdBlitImage(p.cmd, p.hdr_out.out(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &whole, VK_FILTER_NEAREST);
  }
  img_barrier(p.images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
              VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
  PCHECK(submit_wait(p.acq, p.done[idx]));
  VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
  pi.waitSemaphoreCount = 1;
  pi.pWaitSemaphores = &p.done[idx];
  pi.swapchainCount = 1;
  pi.pSwapchains = &p.sc;
  pi.pImageIndices = &idx;
  {
    std::lock_guard<std::mutex> lk(queue_mutex());
    r = vkQueuePresentKHR(g_core.queue, &pi);
  }
  PCHECK(vkWaitForFences(g_core.dev, 1, &p.fence, VK_TRUE, UINT64_MAX));
  if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) p.resized = true;
}

void present_thread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  ULONGLONG last_log = GetTickCount64();
  for (;;) {
    const bool woken = WaitForSingleObject(p.ev, 100) == WAIT_OBJECT_0;
    const int64_t retrace = p.retrace_qpc.load();
    Slot use;
    bool cpu = false, show = false;
    {
      std::lock_guard<std::mutex> lk(p.m);
      uint32_t top = p.top.load() & 0x1FFFFFFFu;
      const auto& e = p.order.e;
      int best = p.order.chosen;
      bool redraw = p.resized.load();
      p.want_cpu = best < 0;
      // SHSM_PRESENT_AT_COPY=1: while VI shows a picture the GPU made, the newest copy goes to the
      // screen as soon as it is published, not at the next retrace (the game flips to it there).
      // Never an older frame after a newer one.
      if (p.at_copy && best >= 0 && p.order.newest >= 0 && e[p.order.newest].serial >= p.shown_serial) best = p.order.newest;
      const bool newer = best >= 0 && (p.at_copy ? e[best].serial > p.shown_serial : e[best].serial != p.shown_serial);
      if (best >= 0 && (newer || redraw)) {
        use = p.slots[best];
        p.order.busy = best;
        const uint64_t serial = e[best].serial;
        if (p.shown_serial && serial > p.shown_serial + 1) p.n_skipped += serial - p.shown_serial - 1;
        if (serial < p.shown_serial) ++p.n_back;
        p.shown_serial = serial;
        show = true;
        ++p.n_gpu;
      } else if (best < 0 && p.vi_on.load() && p.cpu_serial && (p.cpu_serial != p.shown_cpu || redraw)) {
        use = p.cpu;
        p.shown_cpu = p.cpu_serial;
        std::memcpy(p.staging_map, p.cpu_px.data(), size_t(use.w) * use.h * 4);
        cpu = show = true;
        ++p.n_cpu;
        if (!p.mismatch_logged && p.order.newest >= 0) {
          p.mismatch_logged = true;
          log_write(LogLevel::Info, "presenter: VI shows XFB 0x%08X, newest copy went to 0x%08X: showing guest memory", top,
                    e[p.order.newest].addr);
        }
      }
    }
    if (show) {
      LARGE_INTEGER t0, t1, f;
      QueryPerformanceCounter(&t0);
      present(use, cpu);
      QueryPerformanceCounter(&t1);
      QueryPerformanceFrequency(&f);
      p.present_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
      if (woken && retrace && !p.at_copy) {
        const double d = std::clamp(double(t1.QuadPart - retrace) / double(f.QuadPart), 0.0, 0.03);
        p.delay = p.delay.load() + 0.03 * (d - p.delay.load());
      }
    } else if (woken) {
      ++p.n_idle;
    }
    {
      std::lock_guard<std::mutex> lk(p.m);
      p.order.busy = -1;
    }
    if (GetTickCount64() - last_log >= 5000) {
      last_log = GetTickCount64();
      const uint64_t shown = p.n_gpu + p.n_cpu;
      log_write(LogLevel::Info,
                "presenter: %llu frames from the GPU, %llu from guest memory in 5 s | %llu retraces, %llu copies published, %llu of "
                "them never shown, %llu out of order, %llu wake-ups without a new copy, %.1f ms per present",
                (unsigned long long)p.n_gpu, (unsigned long long)p.n_cpu, (unsigned long long)p.n_retrace.exchange(0),
                (unsigned long long)p.n_published.exchange(0), (unsigned long long)p.n_skipped, (unsigned long long)p.n_back, (unsigned long long)p.n_idle,
                shown ? p.present_ms / double(shown) : 0.0);
      p.n_gpu = p.n_cpu = 0;
      p.n_skipped = p.n_idle = p.n_back = 0;
      p.present_ms = 0;
    }
  }
}
}  // namespace

bool presenter_wanted() {
  const char* e = std::getenv("SHSM_PRESENT");
  if (e && std::strcmp(e, "gdi") == 0) return false;
  return g_core.swapchain && (renderer_scale() > 1 || hdr_wanted() || (e && std::strcmp(e, "vulkan") == 0));
}

bool presenter_attach(void* hwnd) {
  if (p.active || !presenter_wanted()) return false;
  p.hwnd = static_cast<HWND>(hwnd);
  VkWin32SurfaceCreateInfoKHR si{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
  si.hinstance = GetModuleHandleW(nullptr);
  si.hwnd = p.hwnd;
  auto create = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(vkGetInstanceProcAddr(g_core.inst, "vkCreateWin32SurfaceKHR"));
  if (!create || create(g_core.inst, &si, nullptr, &p.surf) != VK_SUCCESS) {
    log_write(LogLevel::Warn, "presenter: no Vulkan surface for the window: GDI presenting");
    return false;
  }
  VkBool32 ok = VK_FALSE;
  vkGetPhysicalDeviceSurfaceSupportKHR(g_core.phys, g_core.qfam, p.surf, &ok);
  if (!ok) {
    log_write(LogLevel::Warn, "presenter: the graphics queue cannot present to the window: GDI presenting");
    return false;
  }
  uint32_t n = 0;
  vkGetPhysicalDeviceSurfaceFormatsKHR(g_core.phys, p.surf, &n, nullptr);
  std::vector<VkSurfaceFormatKHR> fm(n);
  vkGetPhysicalDeviceSurfaceFormatsKHR(g_core.phys, p.surf, &n, fm.data());
  p.fmt = fm.empty() ? VK_FORMAT_B8G8R8A8_UNORM : fm[0].format;
  for (auto& f : fm)
    if (f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR &&
        (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM)) {
      p.fmt = f.format;
      break;
    }
  p.sdr_fmt = p.fmt;
  vkGetPhysicalDeviceSurfacePresentModesKHR(g_core.phys, p.surf, &n, nullptr);
  std::vector<VkPresentModeKHR> pm(n);
  vkGetPhysicalDeviceSurfacePresentModesKHR(g_core.phys, p.surf, &n, pm.data());
  p.mode = std::find(pm.begin(), pm.end(), VK_PRESENT_MODE_MAILBOX_KHR) != pm.end() ? VK_PRESENT_MODE_MAILBOX_KHR
                                                                                     : VK_PRESENT_MODE_FIFO_KHR;

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = g_core.qfam;
  PCHECK(vkCreateCommandPool(g_core.dev, &pci, nullptr, &p.pool));
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = p.pool;
  cai.commandBufferCount = 1;
  PCHECK(vkAllocateCommandBuffers(g_core.dev, &cai, &p.cmd));
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  PCHECK(vkCreateFence(g_core.dev, &fci, nullptr, &p.fence));
  VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  PCHECK(vkCreateSemaphore(g_core.dev, &sci, nullptr, &p.acq));

  // slots: the whole scaled EFB; the guest-memory frame: up to 1024 x 1024
  const uint32_t s = renderer_scale();
  p.filter = post::present_filter_on();
  if (p.filter) {
    p.scaler.init(g_core.dev, g_core.memprops);
    log_write(LogLevel::Info, "presenter: Lanczos-2 scale to the window%s (SHSM_PRESENT_FILTER / SHSM_SHARPEN)",
              post::sharpen() > 0.0f ? ", sharpened" : "");
  }
  begin();
  for (Slot& sl : p.slots) {
    make_slot_image(sl, 640 * s, 528 * s, p.filter);
    img_barrier(sl.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
  }
  make_slot_image(p.cpu, kCpuMax, kCpuMax);
  img_barrier(p.cpu.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
              VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
  PCHECK(submit_wait(VK_NULL_HANDLE, VK_NULL_HANDLE));
  PCHECK(vkWaitForFences(g_core.dev, 1, &p.fence, VK_TRUE, UINT64_MAX));
  {
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = VkDeviceSize(kCpuMax) * kCpuMax * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    PCHECK(vkCreateBuffer(g_core.dev, &bi, nullptr, &p.staging));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_core.dev, p.staging, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    PCHECK(vkAllocateMemory(g_core.dev, &ai, nullptr, &p.staging_mem));
    PCHECK(vkBindBufferMemory(g_core.dev, p.staging, p.staging_mem, 0));
    PCHECK(vkMapMemory(g_core.dev, p.staging_mem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&p.staging_map)));
  }
  p.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (const char* e = std::getenv("SHSM_PRESENT_AT_COPY")) p.at_copy = *e == '1';
  if (p.at_copy)
    log_write(LogLevel::Info, "presenter: each copy is shown when it is made (SHSM_PRESENT_AT_COPY=1), not at the next VI retrace");
  p.active = true;
  std::thread(present_thread).detach();
  log_write(LogLevel::Info, "presenter: Vulkan swapchain in the window (internal resolution %ux, %s)", s,
            p.mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "FIFO");
  return true;
}

void presenter_resized() {
  if (!p.active) return;
  p.resized = true;
  SetEvent(p.ev);
}

void presenter_retrace(uint32_t xfb_top, bool enabled, uint32_t vi_width, uint32_t vi_lines) {
  if (!p.active) return;
  p.top = xfb_top;
  {
    std::lock_guard<std::mutex> lk(p.m);
    p.order.retrace(xfb_top);
  }
  p.vi_on = enabled;
  p.vi_width = vi_width;
  p.vi_lines = vi_lines;
  p.n_retrace.fetch_add(1, std::memory_order_relaxed);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  p.retrace_qpc = now.QuadPart;
  SetEvent(p.ev);
}

void* presenter_window() { return p.active ? p.hwnd : nullptr; }
double presenter_delay() { return p.delay.load(); }

bool presenter_wants_cpu_frame() { return p.active && p.want_cpu.load(); }

void presenter_cpu_frame(const uint32_t* rgba, uint32_t w, uint32_t h) {
  if (!p.active || !w || !h) return;
  std::lock_guard<std::mutex> lk(p.m);
  w = std::min(w, kCpuMax);
  h = std::min(h, kCpuMax);
  p.cpu_px.assign(rgba, rgba + size_t(w) * h);
  p.cpu.w = w;
  p.cpu.h = h;
  ++p.cpu_serial;
}

VkImage presenter_slot_acquire(int* slot) {
  *slot = -1;
  if (!p.active) return VK_NULL_HANDLE;
  std::lock_guard<std::mutex> lk(p.m);
  *slot = p.order.acquire();
  return *slot < 0 ? VK_NULL_HANDLE : p.slots[*slot].img;
}

void presenter_slot_publish(int slot, uint32_t w, uint32_t h, uint32_t addr) {
  if (!p.active || slot < 0) return;
  std::lock_guard<std::mutex> lk(p.m);
  p.slots[slot].w = w;
  p.slots[slot].h = h;
  p.order.publish(slot, addr);
  p.n_published.fetch_add(1, std::memory_order_relaxed);
  if (p.at_copy) SetEvent(p.ev);  // shown now, not at the next retrace
}

}  // namespace shsm::gpu
