// GX -> Vulkan 1.3 renderer (see renderer.h). Facts for the BP state it maps: YAGCD "GX"
//   BP 0x00 GEN_MODE (14-15 cull: none / back / front / all), 0x20 / 0x21 scissor (x 12-22,
//   y 0-10, + 342 offset as set by BP 0x59), 0x40 Z mode (0 enable, 1-3 func, 4 update), 0x41
//   blend (0 blend, 1 logic op, 3 colour update, 4 alpha update, 5-7 dst factor, 8-10 src factor,
//   11 subtract, 12-15 logic op), 0x43 PE control (0-2 EFB format), 0x49 / 0x4A copy source
//   (x 0-9, y 10-19; width-1, height-1), 0x4B copy destination >> 5, 0x4D destination stride in
//   32-byte units, 0x4E XFB y scale (256 = 1:1), 0x4F / 0x50 clear colour (AR, GB), 0x51 clear Z,
//   0x52 copy control (3-6 target format, 9 half scale, 11 clear, 14 to XFB, 15 intensity),
//   0x80-0xBB texture maps (TEX_MODE0 / 1, TEX_IMAGE0-3, TLUT).
#include "gpu/renderer.h"
#include "gpu/materials.h"
#include "gpu/post.h"
#include "gpu/rt.h"

#include <windows.h>
#include <intrin.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <memory>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/png.h"
#include "gpu/auto_scale.h"
#include "gpu/gpu_thread.h"
#include "gpu/hdr.h"
#include "gpu/hd_textures.h"
#include "gpu/prompts.h"
#include "gpu/texture_decode.h"
#include "gpu/texture_pool.h"
#include "gpu/vk_shared.h"
#include "gpu/vertex_loader.h"
#include "gx/gx.h"
#include "efb_copy_hi_comp.h"
#include "efb_decode_comp.h"
#include "efb_decode_p_comp.h"
#include "efb_down_comp.h"
#include "efb_down_lin_comp.h"
#include "efb_down_z_comp.h"
#include "efb_encode_comp.h"
#include "efb_encode_z_comp.h"
#include "efb_tile_comp.h"
#include "efb_untile_comp.h"
#include "gx_uber_d_frag.h"
#include "efb_clear_vert.h"
#include "efb_clear_frag.h"
#include "gx_uber_frag.h"
#include "gx_uber_g_frag.h"
#include "gx_uber_g_vert.h"
#include "gx_uber_m_frag.h"
#include "gx_uber_vert.h"

namespace shsm::gpu {
namespace {

// Per-category CPU time, logged every 5 s with the XFB copy rate (SHSM_RENDER_STATS=0 silences).
// Rates count every EFB copy (XFB and render-to-texture).
enum Timer { kTexture, kVertex, kRecord, kFlush, kSubmit, kCopyOut, kTimers };
const char* const kTimerName[kTimers] = {"textures", "vertices", "record", "submit+wait", "(of it submit)", "copy-out"};
// The timers run on several calls per draw: they read the TSC (a few ns) instead of
// QueryPerformanceCounter (~30 ns here, ~15 % of the CP thread's samples at 10,000 draws per frame,
// profile cinefps-base-cp). Ticks are converted to seconds with the TSC rate measured against QPC
// (tsc_seconds); the TSC is invariant on every x64 CPU this runs on.
uint64_t g_time[kTimers];  // TSC ticks
LARGE_INTEGER g_qpf;
uint64_t g_tsc0 = 0;
LARGE_INTEGER g_qpc0{};
double tsc_seconds(double ticks) {
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  const double el = double(q.QuadPart - g_qpc0.QuadPart) / double(g_qpf.QuadPart);
  const double hz = el > 0.01 ? double(__rdtsc() - g_tsc0) / el : 3e9;
  return ticks / hz;
}
struct Scoped {
  Timer t;
  uint64_t a;
  explicit Scoped(Timer tt) : t(tt), a(__rdtsc()) {}
  ~Scoped() { g_time[t] += __rdtsc() - a; }
};

constexpr uint32_t kEfbW = 640, kEfbH = 528;
constexpr uint32_t kMaxTextures = 4096;
constexpr VkDeviceSize kVertexRing = 64ull << 20, kIndexRing = 16ull << 20, kXfRing = 16ull << 20,
                       kBpRing = 8ull << 20, kUploadRing = 64ull << 20;
constexpr uint32_t kBpRegs = 0x108, kBpWords = kBpRegs + 22 * 4, kBpAlign = 256;  // (256: the most Vulkan lets a card ask for a uniform buffer's place)
// The parts of XF memory the shaders read (gx_common.glsl xf_at): address, words. The whole of it is 16.7 KB, and
// it went to the graphics card with every new matrix.
constexpr uint32_t kXfParts[][2] = {{0x000, 0x108}, {0x400, 0x60}, {0x500, 0x108}, {0x600, 0x80}, {0x1000, 0x58}};
constexpr uint32_t kXfWords = 0x348;

struct Buffer {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  uint8_t* map = nullptr;
  VkDeviceSize size = 0, used = 0;
  VkDeviceSize lo = 0, hi = 0;  // the part in use as a ring: all of it, or one half per frame (Vk::defer)
};
struct Image {
  VkImage img = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  uint32_t w = 0, h = 0;
};
struct Texture {
  Image im;
  uint32_t w = 0, h = 0, levels = 1;
  uint64_t hash = 0, quick = 0;  // of the content: its name; to notice changes (quick_hash)
  uint64_t checked = ~0ull;  // frame the content was last verified
  uint64_t used = 0;         // Vk::xfb_copies when a draw last looked it up (evict_textures)
  uint64_t bytes = 0;        // of its image, all levels
  // materials (gpu/materials.h): content key (hash, with the palette's for paletted formats),
  // level 0's measurements, and (survey only) its texels
  uint64_t mat_key = 0;
  uint32_t fmt = 0;
  mat::Stats st;
  std::vector<uint32_t> px0;
  std::unordered_map<uint64_t, uint32_t> desc;  // sampler key -> descriptor index
  int hd = -1;      // its replacement in the player's texture pack (gpu/hd_textures.h): entry number, from the content
  int prompt = -1;  // a Wii button picture (gpu/prompts.h, SHSM_PROMPTS=1): its kind, from the content hash
};

// EFB copies to textures stay on the GPU (SHSM_EFB_GPU_TEX=0 off, =check compares every decode
// with the CPU path): at the copy, efb_encode.comp writes the texel values the CPU path would write
// to guest memory; a draw that samples the copy gets them decoded by efb_decode.comp in the
// texture format it reads. Guest memory is written from a readback at the next resolve point
// (XFB copy, draw done / token, a texture overlapping a copy the GPU path cannot serve, readback
// ring full), so a frame waits for the GPU once instead of once per copy.
struct DecodedTex {
  Image im;
  VkDescriptorSet set = VK_NULL_HANDLE;
  VkDescriptorSet fused_set = VK_NULL_HANDLE;  // scaled EFB -> im in one pass (efb_copy_hi.comp)
  uint64_t gen = ~0ull;  // copy generation decoded
  std::unordered_map<uint64_t, uint32_t> desc;
  bool pal = false;  // a C4 / C8 lookup (SHSM_EFB_PAL=1): palette in palbuf, decoded by pal_pipe
  Buffer palbuf;
  uint64_t pal_hash = 0;  // the palette palbuf holds (one image per format: a new palette re-decodes it)
};
struct CopyTex {
  Image enc;
  VkDescriptorSet enc_set = VK_NULL_HANDLE, tile_set = VK_NULL_HANDLE;
  VkDescriptorSet encz_set = VK_NULL_HANDLE;  // depth copies: depth buffer -> enc (efb_encode_z.comp)
  // Internal resolution above 1x: what draws sample comes from the scaled EFB, by one of two
  // routes. enc_hi: the copy encoded at the scaled size (valid for generation enc_hi_gen), decoded
  // when sampled. Or, when the previous copy here was sampled in exactly one texture format,
  // efb_copy_hi.comp writes that format's decoded image directly. A copy whose predecessor no draw
  // sampled gets neither (most are read by the CPU only); if it is sampled after all, that
  // generation is decoded from the native encode (dec key without kHiKey).
  Image enc_hi;
  VkDescriptorSet enc_hi_set = VK_NULL_HANDLE;
  uint64_t enc_hi_gen = ~0ull, sampled_gen = ~0ull;
  uint8_t sampled_hist = 0xFF;  // bit n: the copy n + 1 generations ago was sampled by a draw (debug dump)
  std::unordered_map<uint64_t, uint8_t> sampled_by_sig;  // copy signature -> was sampled, newest in bit 0
  uint64_t tapped_frame = ~0ull;  // SHSM_FILTER_NATIVE: the frame (XFB copy count) a draw last sampled a copy
                                 // here only through offset taps
  uint64_t sig = 0, frame = ~0ull;
  uint32_t ordinal = 0;
  bool force_enc = false;
  uint32_t dbg_route = 0;  // SHSM_RES_COPY_DEBUG: per generation, 2 bits: 0 none, 1 one pass, 2 encoded; newest low
  uint32_t dbg_native = 0, dbg_hidec = 0;  // sampled at native size / decoded from enc_hi, since the last dump  // sampled in more than one texture format: always through enc_hi
  uint32_t tw = 0, th = 0, cfmt = 0, stride = 0, bytes = 0;
  bool shadow16 = false;  // SHSM_SHADOW_DEPTH: a shadow map with 16-bit depth
  bool low_byte = false;  // and the image draws sample has the low byte (not the native-size fallback above 1x)
  uint64_t gen = 0;
  uint32_t addr = 0;
  bool pending = false;  // newest copy not written to guest memory yet
  bool covered = false;  // a later copy to another texture wrote over part of it: only guest memory has both
  bool valid = false;    // written, and guest memory still holds what was written
  uint64_t mem_hash = 0, mem_checked = ~0ull;
  std::unordered_map<uint64_t, DecodedTex> dec;  // by sampled texture format (| kHiKey | kPalKey)
  uint64_t used = 0;     // Vk::xfb_copies at the last copy here or lookup of it (evict_copies)
  uint64_t looked = 0;   // and when evict_copies last compared it with guest memory
};
struct PendingCopy {
  VkDeviceSize off;        // EFB pixels (CPU encode path, and check mode)
  VkDeviceSize tiled_off;  // guest bytes tiled on the GPU (efb_tile.comp), when tiled
  uint32_t w, h, fmt, dest, stride, bytes;
  uint32_t row_bytes, rows;
  bool half, intensity, tiled, efb;
  bool opaque;  // the EFB format has no alpha: the copy's is 255
  bool depth;  // a Z24 copy: readback holds float depth, converted at the resolve
  CopyTex* ct;
  uint64_t gen;
};
// A texture that lies over copies not in guest memory yet, put together on the GPU (patched_texture).
struct PatchTex {
  Image im;
  VkDescriptorSet set = VK_NULL_HANDLE;
  std::unordered_map<uint64_t, uint32_t> desc;  // by sampler registers
  uint64_t frame = ~0ull, epoch = 0;            // Vk::frame and Vk::tex_epoch it was made in
  uint64_t used = 0;                            // Vk::xfb_copies at the last lookup (evict_copies)
};
// A token whose copies the completion thread writes to guest memory once the GPU has made them
// (see defer_token). Owned by the CP thread; the completion thread works on it between queueing
// and the end of its service, and only reads `copies`.
struct Batch {
  VkFence fence = VK_NULL_HANDLE;  // signalled when the copies are in the readback buffer (none: no copies)
  std::vector<PendingCopy> copies;
  std::vector<uint64_t> hashes;  // guest bytes of each copy as written
  uint16_t token = 0;
  bool irq = false;
  bool closed = false;  // the token is being delivered: later ones need their own batch (under g_cq_mu)
  uint32_t tile_ok = 0, tile_bad = 0;
  LARGE_INTEGER t0{};
  double latency_ms = 0;  // queued -> interrupt raised
  // A frame handed over at its XFB copy (Vk::defer) instead of a token: after the copies the
  // completion thread writes the XFB to guest memory from the readback.
  bool frame = false;
  VkDeviceSize xfb_off = 0;
  uint32_t xfb_w = 0, xfb_h = 0, xfb_dest = 0, xfb_stride = 0, xfb_yscale = 0;
  uint64_t xfb_n = 0;
  uint32_t set = 0, ncmds = 0;  // its half of the command buffers (GPU time, read when it is taken over)
  std::atomic<bool> done{false};  // served (set under g_cq_mu)
};
constexpr uint32_t kHiKey = 0x100;  // CopyTex::dec key bit: decoded at the internal resolution
constexpr uint64_t kPalKey = 1ull << 63;  // CopyTex::dec key bit: a paletted (C4 / C8) lookup
// kWaitCmds / kWaitRings: out of command buffers or of space in the vertex / index / XF / BP /
// upload rings in the middle of a frame (a full GPU wait the frame did not ask for).
enum WaitReason { kWaitXfb, kWaitSample, kWaitSync, kWaitFull, kWaitCmds, kWaitRings, kWaitReasons };
const char* const kWaitName[kWaitReasons] = {"XFB", "sampled", "sync", "ring", "command buffers", "upload rings"};
// Wait probe (SHSM_WAIT_PROBE=1): what each GPU wait costs and whether the CP had or got more
// commands to parse meanwhile (= what a completion thread could overlap). Kinds: the wait
// reasons with "sync" split into draw done and token.
enum ProbeKind { kPkXfb, kPkSample, kPkDone, kPkToken, kPkFull, kPkKinds };
const char* const kPkName[kPkKinds] = {"XFB", "sampled", "draw done", "token", "ring"};
struct WaitProbe {
  uint64_t n = 0, with_backlog = 0, grew = 0, backlog_bytes = 0, grown_bytes = 0;
  double ms = 0, max_ms = 0;
};
WaitProbe g_probe[kPkKinds];
bool g_probe_on = false;
bool g_sync_token = false;  // the sync wait in progress is a token's

struct Vk {
  VkInstance inst = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  VkDevice dev = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t qfam = 0;
  VkPhysicalDeviceMemoryProperties memprops{};
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  // Early submits (SHSM_EARLY_SUBMIT=0 off): the open command buffer goes to the GPU after every
  // texture copy and every kEarlyDraws draws without waiting, so the GPU works while the CP thread
  // records on; the waits at the sync points (flush) then only wait for the rest. cmd is
  // cmds[cmd_i]; buffers 0 .. cmd_i - 1 are in flight until the next flush, which waits for all of
  // them (one queue: the last submit's fence covers the earlier ones) and only then resets the
  // rings. Two timestamp queries per buffer.
  // A draw submits early once the buffer holds kEarlyDraws draws and has been recorded for
  // early_us (SHSM_EARLY_US, default 200; 0 = by draw count alone, the old rule). By count alone,
  // A scene of 10,000 draws per frame made ~200 submits per frame at ~10 us
  // each and ran out of buffers 1-2 times per frame, each a full wait for the GPU (cinefps runs).
  static constexpr uint32_t kCmds = 256, kEarlyDraws = 48;
  VkCommandBuffer cmds[2 * kCmds] = {};
  uint32_t cmd_i = 0, draws_in_cmd = 0;
  bool early = true;
  int64_t early_qpc = 0;  // QPC ticks of early_us
  int64_t cmd_qpc = 0;    // when the open buffer began
  // Dynamic state and bindings already set in the open rendering pass (on_draw skips repeats; the
  // NVIDIA driver's share of the CP thread was ~28 % with every state set per draw). Reset by
  // begin_rendering, so anything recorded between passes (copies, compute) cannot leave it stale.
  bool dyn_valid = false;
  VkPipeline last_pipe = VK_NULL_HANDLE;
  VkRect2D last_sc{};
  uint32_t last_cull = ~0u, last_z = ~0u;
  // Frames in flight (SHSM_FRAME_DEFER=1, docs/PERFORMANCE.md "The wait at the frame's XFB copy"):
  // the XFB copy does not wait for the GPU. The frame's last command buffer goes out with a fence
  // and the completion thread writes the pending texture copies and the XFB to guest memory; the
  // game's draw done that follows the copy is answered once the frame's own tokens are (see the
  // draw-done hook), so the game builds the next frame while the GPU finishes this one's last
  // part. One frame is in flight at most: the rings, the readback ring
  // and the command buffers have two halves (fset), a frame records into one, and the next hand-over
  // first waits until the frame before has left the other (normally long done). Every other wait
  // (flush) still ends with nothing in flight.
  bool defer = false;
  uint32_t fset = 0, cmd_base = 0;  // this frame's half; cmd is cmds[cmd_base + cmd_i]
  Batch* inflight = nullptr;        // the frame handed over last, until it is taken over (reap)
  uint64_t n_handed = 0, n_settle_waits = 0, n_early_done = 0;
  double settle_ms = 0, token_wait_ms = 0;
  bool xfb_hash = false;  // SHSM_XFB_HASH=1: a log line with a hash of every XFB copy's pixels
  uint64_t early_submits = 0;
  // Completion thread (SHSM_COMPLETION=0 off): a token does not make the CP wait for the GPU. Its
  // pending copies go to the GPU with a fence and to the completion thread, which waits, writes
  // them to guest memory and then delivers the token; the CP records on. Order is kept: batches
  // are served first in, first out, and every other wait (flush) and the draw done drain them
  // first. The readback ring is not reset while batches are in flight.
  bool completion = true;
  std::vector<VkFence> free_fences;
  std::vector<Batch*> batches;  // queued and not reaped yet (CP thread)
  uint64_t n_tok_deferred = 0;
  uint64_t n_tok_merged = 0;  // tokens that replaced one still waiting (defer_token)
  double tok_ms = 0, tok_ms_max = 0;
  VkFence fence = VK_NULL_HANDLE;
  VkDescriptorSetLayout cdsl = VK_NULL_HANDLE;
  VkDescriptorPool cpool = VK_NULL_HANDLE;
  VkPipelineLayout clayout = VK_NULL_HANDLE;
  VkShaderModule enc_mod = VK_NULL_HANDLE, copy_hi_mod = VK_NULL_HANDLE, tile_mod = VK_NULL_HANDLE;
  std::unordered_map<uint64_t, VkPipeline> copy_pipes;                    // copy_pipeline
  VkPipeline dec_pipe = VK_NULL_HANDLE;
  VkDescriptorSetLayout tdsl = VK_NULL_HANDLE;
  VkPipelineLayout tlayout = VK_NULL_HANDLE;
  uint64_t tile_bad = 0, tile_ok = 0;
  std::unordered_map<uint64_t, CopyTex> copytex;
  std::vector<PendingCopy> pending;
  VkDeviceSize rb_used = 0;
  int gpu_tex = 1;  // 0 off, 1 on, 2 check
  uint64_t waits[kWaitReasons] = {}, xfb_copies = 0, check_ok = 0, check_bad = 0;
  Buffer check;
  VkQueryPool ts_pool = VK_NULL_HANDLE;  // two GPU timestamps per submit (busy time in the 5 s line)
  double ts_period_ns = 1.0;
  double gpu_ms = 0;
  uint64_t draws_logged = 0;
  VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
  VkDescriptorPool dpool = VK_NULL_HANDLE;
  VkDescriptorSet set = VK_NULL_HANDLE;
  VkPipelineLayout layout = VK_NULL_HANDLE;
  VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
  // Destination alpha (GXSetDstAlpha, BP 0x42; SHSM_DST_ALPHA=1, opt-in): the EFB stores the
  // constant as alpha while blending uses the TEV alpha. Blends that use source alpha take the
  // dual-source variant fs_dual (SRC1_ALPHA). Off: BP 0x42 is ignored, as before.
  bool dst_alpha = false, dual_ok = false;
  VkShaderModule fs_dual = VK_NULL_HANDLE;
  uint64_t n_dst_alpha = 0, n_dst_alpha_dual = 0, n_dst_alpha_skipped = 0;
  // Far-depth clamp (SHSM_Z_CLAMP=1, opt-in): GX clamps depth to 24 bits (0xFFFFFF). A viewport with
  // z range 0 and far 2^24 (skies) gives depth 2^24; in the D32F
  // buffer that is 1.0, behind a far clear (0xFFFFFF / 2^24), so LEQUAL fails and the sky is lost.
  // On: such draws take far 0xFFFFFF (gx_common.glsl kZClamp). Off: as before.
  bool z_clamp = false;
  // SHSM_SHADOW_DEPTH=1 (opt-in): the game's shadow maps with 16 bits of depth instead of 8 (shadow_role).
  bool shadow_depth = false;
  uint32_t shadow_casters = 0;  // draws into the shadow map since the last EFB copy
  uint64_t n_shadow_cast = 0, n_shadow_recv = 0;
  uint32_t ramp_addr = 0;       // the depth ramp last looked at, in which frame, and whether it is one
  uint64_t ramp_frame = ~0ull;
  bool ramp_ok = false;
  uint64_t n_z_clamp = 0;
  uint64_t n_masked_clears = 0;  // EFB clears with only colour or only alpha updates on an RGBA6 EFB
  // SHSM_MASKED_CLEAR=1 (opt-in): such clears keep the masked channel (a full-screen triangle with a write
  // mask, scissored to the copy's rectangle); off, vkCmdClearAttachments clears colour and alpha both.
  bool masked_clear = false;
  bool fill_edge = true;  // SHSM_FILL_EDGE=0 off: see fill_from_edge
  bool corner_edge = true;  // SHSM_CORNER_EDGE=0 off: see inside_corner
  struct Corner { uint32_t w, h, stride; };
  std::unordered_map<uint32_t, Corner> last_copy;  // by address: the size of the newest texture copy there
  VkPipelineLayout clear_layout = VK_NULL_HANDLE;
  VkPipeline clear_pipe[2] = {};  // [0] colour only (alpha kept), [1] alpha only (colour kept)
  uint64_t n_masked_drawn = 0;
  // SHSM_LINE_WIDTH=1 (opt-in): GX lines at their width (BP 0x22 bits 0-7, sixths of a pixel) times the
  // internal scale, through Vulkan wide lines (line pipelines get a dynamic line width). Off: 1 px.
  bool line_width = false;
  float line_max = 1.0f;
  float aniso = 0.0f;  // SHSM_ANISO=N: anisotropic filtering of the game's mipmapped textures (0 off)
  uint32_t aniso_samplers = 0;
  // SHSM_EFB_PAL=1 (opt-in): C4 / C8 lookups of EFB copies decoded on the GPU through the palette (from the
  // scaled copy above 1x) instead of from guest memory on the CPU. Off: such lookups read guest memory.
  bool pal_copies = false;
  VkDescriptorSetLayout pdsl = VK_NULL_HANDLE;
  VkPipelineLayout playout = VK_NULL_HANDLE;
  VkPipeline pal_pipe = VK_NULL_HANDLE;
  uint64_t n_pal_dec = 0;
  uint64_t n_pal_images = 0, pal_image_bytes = 0;  // paletted decoded images alive (VRAM check)
  uint64_t n_pal_updates = 0;                      // palettes replaced in place (per stats line)
  // Ray tracing (gpu/rt.h, SHSM_RT_AO=1; all of this idle otherwise). The world pass = the frame's
  // first perspective pass with a large viewport; while it runs and until the AO is applied
  // (world == 1) draws go to two colour targets, the second taking view-space normals (shader
  // variant vs_g / fs_g), and opaque draws are added to the frame's ray-tracing scene.
  bool rt_on = false;
  VkShaderModule vs_g = VK_NULL_HANDLE, fs_g = VK_NULL_HANDLE;
  int world = 0;              // this frame: 0 not seen yet, 1 running (before the AO point), 2 done, 3 done and the EFB cleared since
  bool gbuf = false;          // rendering with the normals target bound
  bool rt_share = false;      // SHSM_RT_SHADOWS=1: opaque world draws also write the share target (third attachment)
  bool world_opaque = false;  // the pass has drawn an opaque draw
  // Opaque draws with the world's camera per world pass of the frame (in the order the passes
  // start), this frame so far and in the whole previous frame: tells an early blended draw (a sky
  // layer before the scene) from the transparent draws that follow the scene.
  uint32_t world_pass_i = 0, world_n[4] = {}, world_prev_n[4] = {};
  bool mat_on = false;        // textures are measured for materials (reflections, or the survey)
  bool rt_mat = false;        // SHSM_RT_REFL=1: opaque world draws also write the material target (fourth attachment)
  Texture* map_tex[8] = {};   // texture_for_map's last answer per map (nullptr: none, or an EFB copy)
  // texture_for_map's last guest-memory answer per map (SHSM_TEX_MEMO=0 off): valid while the map's
  // six BP registers, the frame (content checks) and tex_epoch (TMEM / TLUT loads, EFB copies) are
  // unchanged. EFB-copy answers are never kept: their lookup has side effects (resolves, decodes).
  struct TexMemo {
    uint32_t regs[7] = {};
    uint64_t frame = ~0ull, epoch = ~0ull;
    uint32_t addr = 0, bytes = 0, idx = 0xFFFF;
    Texture* t = nullptr;
  };
  TexMemo tex_memo[8];
  // The same answers by the registers' contents: draws go back and forth between a few dozen materials, so
  // the last answer of a map alone missed one lookup in five.
  TexMemo tex_table[1024];
  uint64_t tex_epoch = 0;
  bool tex_memo_on = true;
  uint64_t tex_memo_hits = 0, tex_memo_misses = 0;
  uint32_t world_xf[12] = {}; // its viewport (XF 0x101A-0x101F) and projection (0x1020-0x1025)
  rt::View world_view{};
  Image efb_color, efb_depth;
  // Internal resolution (SHSM_RES_SCALE): the EFB images are scale x 640 x 528; copies the CPU reads
  // are made from native-size images (efb_native colour, depth_native float depth) that
  // efb_down.comp / efb_down_z.comp fill from the scaled ones. scale 1: efb_src is efb_color.
  uint32_t scale = 1;
  Image efb_native, depth_native;
  const Image* efb_src = nullptr;
  // efb_native / depth_native hold the downsample of this region of the current EFB content
  // (no draw or clear since): consecutive copies of the same picture downsample once.
  bool native_ok = false, depth_ok = false;
  uint32_t native_rect[4] = {}, depth_rect[4] = {};
  // Depth copies on the GPU path (SHSM_DEPTH_GPU=0: through guest memory with a GPU wait when a
  // draw samples one, as before).
  bool depth_gpu = true;
  VkDescriptorSetLayout ezdsl = VK_NULL_HANDLE;
  VkPipelineLayout ezlayout = VK_NULL_HANDLE;
  VkDescriptorPool ezpool = VK_NULL_HANDLE;
  VkSampler ezsampler = VK_NULL_HANDLE;
  VkPipeline encz_pipe = VK_NULL_HANDLE;
  uint64_t n_depth_gpu = 0;
  bool hi_opt = true;  // SHSM_RES_COPY_OPT=0: every copy downsamples and encodes at both sizes
  // SHSM_SOFT_FX=1 (opt-in): world effects (glows and particles, soft_fx_draw) whose texture is squeezed
  // much harder one way than the other on screen get the 1x footprint along that axis (gx_uber.frag
  // kSoftFx), filtered anisotropically (16x). A texture of fine streaks on a facet a few pixels wide is
  // one soft glow at 1x, but at 4K every facet's streaks are drawn sharp side by side.
  bool soft_fx = false;
  float soft_aniso = 0.0f;
  // SHSM_FILTER_NATIVE=1 (opt-in): screen copies that the game filters with offset taps are made at native size
  // above 1x. A typical glow copies the picture at half size, blurs it with taps 1.5 / 3.5 / 5.5 texels
  // apart (copying each pass back) and adds it over the picture; an outline filter uses taps one
  // texel apart. At native size the taps blend into one soft glow; on a 6x copy they are 9 / 21 / 33 sharp
  // texels apart, and thin bright things get parallel ghost copies (docs/GX.md
  // "Internal resolution"). An address whose copy a draw sampled
  // only through offset taps in the last two frames is a filter's work buffer: every copy to it (the glow's
  // half copy, bright pass, blur passes and result) is made at native size. Copies elsewhere, and filters that
  // also sample their copy 1:1 in the same draw (outlines drawn over the picture), keep the
  // internal resolution.
  bool filter_native = false;
  uint64_t n_filter_native = 0;
  bool last_copy_hi = false;  // the copy texture just looked up is sampled at the internal resolution
  uint64_t n_soft_fx = 0;
  uint64_t n_down = 0, n_down_skip = 0, n_hi_fused = 0, n_hi_enc = 0, n_hi_skip = 0, n_hi_dec = 0, n_native_fallback = 0;
  VkPipeline down_pipe = VK_NULL_HANDLE, downz_pipe = VK_NULL_HANDLE;
  VkDescriptorSetLayout zdsl = VK_NULL_HANDLE;
  VkPipelineLayout zlayout = VK_NULL_HANDLE;
  VkDescriptorSet down_set = VK_NULL_HANDLE, downz_set = VK_NULL_HANDLE;
  // The colour downsample with linear taps (efb_down_lin.comp, default) instead of one read per
  // scaled pixel; SHSM_RES_DOWN=exact keeps efb_down.comp.
  VkPipeline down_lin_pipe = VK_NULL_HANDLE;
  VkDescriptorSet down_lin_set = VK_NULL_HANDLE;
  VkSampler lin_sampler = VK_NULL_HANDLE;
  bool down_lin = true;
  // texture cache cost since the last 5-second line
  double tex_hash_s = 0, tex_upload_s = 0;  // TSC ticks (tsc_seconds)
  uint64_t tex_hash_bytes = 0, tex_hashes = 0, tex_uploads = 0, tex_upload_bytes = 0;
  VkSampler zsampler = VK_NULL_HANDLE;
  uint64_t shot_every = 0;  // SHSM_SHOT_HIRES=N: every N-th XFB copy at the internal resolution as PNG
  Buffer shot;
  // SHSM_SHOT_HIRES with the presenter filter (gpu/post.h): the picture as the presenter would show it on a
  // SHSM_SHOT_SCREEN (default 3840x2160) screen, as screen_*.png
  Buffer shot_screen;
  post::Scaler shot_scaler;
  // SMAA (SHSM_SMAA=1, gpu/post.h): a world pass has been drawn since the last run; the EFB pixels it covers
  bool smaa = false, aa_pending = false;
  int32_t aa_rect[4] = {0, 0, 0, 0};
  post::Smaa smaa_pass;
  uint32_t screen_w = 3840, screen_h = 2160, shot_dw = 0, shot_dh = 0;
  Buffer vtx, idx, xf, bp, upload, readback;
  std::unordered_map<uint64_t, VkPipeline> pipelines;
  std::unordered_map<uint64_t, VkSampler> samplers;
  std::unordered_map<uint64_t, Texture> textures;
  // PC button prompts (SHSM_PROMPTS=1, gpu/prompts.h): the icons drawn in place of the game's Wii
  // button pictures, per kind and device; prompt_dev is the device of the icons now shown.
  bool prompts_on = false;
  int prompt_dev = -1, prompt_side = 0;
  std::unordered_map<int, Texture> prompt_tex;
  // The player's HD texture pack (SHSM_HD_TEXTURES=1, gpu/hd_textures.h): its images by entry number. One without an
  // image yet is being read; the game's own texture is drawn until then.
  bool hd_on = false;
  std::unordered_map<int, Texture> hd_tex;
  uint64_t hd_bytes = 0, n_hd_loaded = 0, n_hd_dropped = 0;
  // Slots of the bindless texture table (alloc_desc / free_desc) and the eviction of idle textures.
  uint32_t next_desc = 0;            // slots handed out at least once
  std::vector<uint32_t> free_descs;  // given back by evicted textures
  uint32_t desc_limit = kMaxTextures;  // SHSM_TEX_SLOTS=n: fewer, to test running out
  bool evict = true;                   // SHSM_TEX_EVICT=0 off: textures stay for the whole run
  uint64_t evict_idle = 300;           // SHSM_TEX_IDLE=n: frames without a use before a texture may go
  bool evicting = false;
  uint64_t tex_bytes = 0, n_evicted = 0;
  // Copy textures given up (evict_copies) and their descriptor sets, by layout, for the next ones.
  std::unordered_map<VkDescriptorSetLayout, std::vector<VkDescriptorSet>> free_sets;
  uint32_t copy_limit = 512;              // SHSM_COPY_TEX=n: copy textures kept before idle ones go by age alone
  uint64_t copy_bytes = 0, n_copies_dropped = 0;  // as of the last evict_copies
  bool recording = false, rendering = false;
  bool xf_dirty = true;
  uint32_t xf_base = 0, bp_off = 0, last_bp_off = ~0u;  // bp_off: bytes, the uniform buffer's place
  VkDescriptorSetLayout bdsl = VK_NULL_HANDLE;
  VkDescriptorSet bset = VK_NULL_HANDLE;
  struct { uint32_t w = 0, h = 0; } desc_size[kMaxTextures];  // of the images in the texture table (set_desc)
  bool have_bp = false;
  // Strips drawn together (on_draw): the last draw stays open while no register, palette or copy changes, and the
  // draws after it add their vertices and indices to it. The game's models are lists of strips of a few triangles.
  bool patch = true;       // SHSM_COPY_PATCH=0: a texture over copies under way waits for the graphics card
  bool patch_check = false;  // =check: waits too, and compares the two
  uint64_t patch_ok = 0, patch_bad = 0, patch_texels = 0;
  std::unordered_map<uint64_t, PatchTex> patch_tex;
  VkPipeline untile_pipe = VK_NULL_HANDLE;
  uint64_t n_patched = 0;
  bool near_rings = true;  // SHSM_NEAR_RINGS=0: vertices, matrices and registers in system memory
  bool merge = true;       // SHSM_MERGE=0: one Vulkan draw for each of the game's
  bool state_new = true;   // something a draw depends on has changed since the last one
  bool bp_new = true;      // a BP register or konst colour a draw reads has
  struct {
    uint32_t n = 0, first = 0, verts = 0, topo = 0, vat = 0;
    int32_t base = 0;
    bool tri = false, flat = false;  // flat: drawn in one colour, no other vertices may join
    VkDeviceSize vend = 0, iend = 0;
  } open;
  uint64_t n_vk_draws = 0;
  // The last draw's textures and pipeline, for draws where only matrices or vertices changed
  bool tex_copy = false;   // a lookup since then answered with an EFB copy
  struct {
    bool ok = false;
    uint32_t tex[8] = {}, shadow = 0;
    uint64_t frame = 0, epoch = 0;
  } same_tex;
  struct {
    uint64_t key = ~0ull;
    uint32_t tex[8] = {}, shadow = 0;
    uint32_t vertex[13] = {};
    float su_scale[2] = {};
    VkPipeline pipe = VK_NULL_HANDLE;
  } same_pipe;
  uint32_t last_bp[kBpWords];
  uint64_t frame = 0;
  uint64_t tmem_gen = 1;  // bumped by every TMEM load (palette_hash); 0 never matches a cache entry
  std::vector<HostVertex> verts;
  std::vector<uint32_t> indices;
  RendererStats stats;
  void (*xfb_hook)(const uint32_t*, uint32_t, uint32_t) = nullptr;
  void (*bright_hook)(uint32_t) = nullptr;
  void (*prev_efb_copy)(uint32_t) = nullptr;
};
Vk v;

#define VKCHECK(x)                                                                         \
  do {                                                                                     \
    VkResult r_ = (x);                                                                     \
    if (r_ != VK_SUCCESS) fatal("Vulkan: %s failed (%d) at %s:%d", #x, r_, __FILE__, __LINE__); \
  } while (0)

uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < v.memprops.memoryTypeCount; ++i)
    if ((bits & (1u << i)) && (v.memprops.memoryTypes[i].propertyFlags & want) == want) return i;
  fatal("Vulkan: no memory type 0x%X with flags 0x%X", bits, want);
}

// readback: host-cached memory. Plain host-visible memory is write-combined on NVIDIA, and the
// CPU read 1.1 MB of EFB copy per frame from it at ~25 ms.
// near_gpu: in the graphics card's own memory where the CPU can write it (256 MB of it, or all with resizable BAR),
// for what shaders read: every pixel reads its draw's colours, and from system memory that crosses PCIe each time.
// System memory when there is none of it left. The CPU must only write there.
Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool readback = false, bool near_gpu = false) {
  Buffer b;
  b.size = b.hi = size;
  VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  ci.size = size;
  ci.usage = usage;
  VKCHECK(vkCreateBuffer(v.dev, &ci, nullptr, &b.buf));
  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements(v.dev, b.buf, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  if (readback) want |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
  if (near_gpu && v.near_rings) {
    const VkMemoryPropertyFlags local = want | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (uint32_t i = 0; i < v.memprops.memoryTypeCount && !b.mem; ++i)
      if ((req.memoryTypeBits >> i & 1) && (v.memprops.memoryTypes[i].propertyFlags & local) == local) {
        ai.memoryTypeIndex = i;
        if (vkAllocateMemory(v.dev, &ai, nullptr, &b.mem) != VK_SUCCESS) b.mem = VK_NULL_HANDLE;
      }
    if (!b.mem) log_write(LogLevel::Info, "renderer: %llu MB for shaders in system memory", (unsigned long long)(size >> 20));
  }
  if (!b.mem) {
    ai.memoryTypeIndex = mem_type(req.memoryTypeBits, want);
    VKCHECK(vkAllocateMemory(v.dev, &ai, nullptr, &b.mem));
  }
  VKCHECK(vkBindBufferMemory(v.dev, b.buf, b.mem, 0));
  VKCHECK(vkMapMemory(v.dev, b.mem, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&b.map)));
  return b;
}

Image make_image(uint32_t w, uint32_t h, uint32_t levels, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect) {
  Image im;
  VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  ci.imageType = VK_IMAGE_TYPE_2D;
  ci.format = fmt;
  ci.extent = {w, h, 1};
  ci.mipLevels = levels;
  ci.arrayLayers = 1;
  ci.samples = VK_SAMPLE_COUNT_1_BIT;
  ci.tiling = VK_IMAGE_TILING_OPTIMAL;
  ci.usage = usage;
  ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VKCHECK(vkCreateImage(v.dev, &ci, nullptr, &im.img));
  VkMemoryRequirements req;
  vkGetImageMemoryRequirements(v.dev, im.img, &req);
  VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  ai.allocationSize = req.size;
  ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VKCHECK(vkAllocateMemory(v.dev, &ai, nullptr, &im.mem));
  VKCHECK(vkBindImageMemory(v.dev, im.img, im.mem, 0));
  VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  im.w = w;
  im.h = h;
  vi.image = im.img;
  vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
  vi.format = fmt;
  vi.subresourceRange = {aspect, 0, levels, 0, 1};
  VKCHECK(vkCreateImageView(v.dev, &vi, nullptr, &im.view));
  return im;
}

void destroy_image(Image& im) {
  if (im.view) vkDestroyImageView(v.dev, im.view, nullptr);
  if (im.img) vkDestroyImage(v.dev, im.img, nullptr);
  if (im.mem) vkFreeMemory(v.dev, im.mem, nullptr);
  im = {};
}

void barrier(VkImage img, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src,
             VkAccessFlags2 srca, VkPipelineStageFlags2 dst, VkAccessFlags2 dsta, uint32_t levels = 1) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = src;
  b.srcAccessMask = srca;
  b.dstStageMask = dst;
  b.dstAccessMask = dsta;
  b.oldLayout = from;
  b.newLayout = to;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = img;
  b.subresourceRange = {aspect, 0, levels, 0, 1};
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.imageMemoryBarrierCount = 1;
  di.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(v.cmd, &di);
}

void mem_barrier(VkPipelineStageFlags2 src, VkAccessFlags2 srca, VkPipelineStageFlags2 dst, VkAccessFlags2 dsta) {
  VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
  b.srcStageMask = src;
  b.srcAccessMask = srca;
  b.dstStageMask = dst;
  b.dstAccessMask = dsta;
  VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  di.memoryBarrierCount = 1;
  di.pMemoryBarriers = &b;
  vkCmdPipelineBarrier2(v.cmd, &di);
}

// ---- where the graphics card's time goes (SHSM_GPU_SPLIT=1: the draws before every EFB copy of a frame, the
// copy, its clear; 2: every recorded draw too, which keeps draws from overlapping, so only the order counts) ----
struct GpuSplit {
  static constexpr uint32_t kMarks = 32768;
  int mode = 0;
  VkQueryPool pool = VK_NULL_HANDLE;
  std::vector<uint32_t> what;  // of each mark: copy of the frame << 16 | draw, or kCopy / kClear / kStart
  std::unordered_map<uint32_t, double> ms;
  std::unordered_map<uint32_t, std::string> note;
  uint32_t copy = 0, draw = 0, frames = 0;
  bool fresh = true;
} g_split;
constexpr uint32_t kSplitCopy = 0xFFFF, kSplitClear = 0xFFFE, kSplitDraws = 0xFFFD, kSplitStart = 0xFFFFFFFF;

void split_mark(uint32_t what) {
  if (!g_split.mode || g_split.what.size() >= GpuSplit::kMarks || !v.recording) return;
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, g_split.pool, uint32_t(g_split.what.size()));
  g_split.what.push_back(what);
}
void split_begin() {  // a command buffer begins
  if (!g_split.mode) return;
  if (g_split.fresh) {
    if (!g_split.pool) {
      VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
      qi.queryCount = GpuSplit::kMarks;
      VKCHECK(vkCreateQueryPool(v.dev, &qi, nullptr, &g_split.pool));
    }
    vkCmdResetQueryPool(v.cmd, g_split.pool, 0, GpuSplit::kMarks);
    g_split.fresh = false;
  }
  split_mark(kSplitStart);
}
void split_collect() {  // the graphics card has finished everything
  if (!g_split.mode || g_split.what.empty()) return;
  std::vector<uint64_t> t(g_split.what.size());
  if (vkGetQueryPoolResults(v.dev, g_split.pool, 0, uint32_t(t.size()), t.size() * 8, t.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
    for (size_t i = 1; i < t.size(); ++i)
      if (g_split.what[i] != kSplitStart && t[i] > t[i - 1]) g_split.ms[g_split.what[i]] += double(t[i] - t[i - 1]) * v.ts_period_ns / 1e6;
  g_split.what.clear();
  g_split.fresh = true;
}
void split_frame() {  // at the XFB copy, after its wait
  if (!g_split.mode) return;
  g_split.copy = 0;
  if (++g_split.frames < 40) return;
  std::vector<std::pair<double, uint32_t>> l;
  double sum = 0;
  for (auto& [k, ms] : g_split.ms) l.push_back({ms / g_split.frames, k}), sum += ms / g_split.frames;
  std::sort(l.rbegin(), l.rend());
  log_write(LogLevel::Info, "gpu split: %.2f ms a frame", sum);
  for (size_t i = 0; i < l.size() && i < 40; ++i) {
    const uint32_t d = l[i].second & 0xFFFF;
    const std::string part = d == kSplitCopy ? "copy" : d == kSplitClear ? "clear" : d == kSplitDraws ? "draws" : "draw " + std::to_string(d);
    log_write(LogLevel::Info, "gpu split: %.3f ms copy %u %s %s", l[i].first, l[i].second >> 16, part.c_str(), g_split.note[l[i].second].c_str());
  }
  g_split.ms.clear();
  g_split.frames = 0;
}

// ---- command buffer lifecycle -------------------------------------------------------------------
void begin_cmd() {
  if (v.recording) return;
  v.cmd = v.cmds[v.cmd_base + v.cmd_i];
  VKCHECK(vkResetCommandBuffer(v.cmd, 0));
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VKCHECK(vkBeginCommandBuffer(v.cmd, &bi));
  vkCmdResetQueryPool(v.cmd, v.ts_pool, 2 * (v.cmd_base + v.cmd_i), 2);
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i));
  v.recording = true;
  split_begin();
  v.draws_in_cmd = 0;
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  v.cmd_qpc = q.QuadPart;
}

// Records the open draw (Vk::open).
void close_draw() {
  if (!v.open.n) return;
  // The rings stay bound at offset 0: the draw's place in them is its first index / vertex.
  vkCmdDrawIndexed(v.cmd, v.open.n, 1, v.open.first, v.open.base, 0);
  if (g_split.mode == 2) split_mark(g_split.copy << 16 | std::min(g_split.draw++, 0xFFF0u));
  v.open.n = 0;
  ++v.n_vk_draws;
  ++v.draws_in_cmd;
}

void end_rendering() {
  if (!v.rendering) return;
  close_draw();
  vkCmdEndRendering(v.cmd);
  v.rendering = false;
}

void begin_rendering() {
  begin_cmd();
  if (v.rendering) return;
  VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
  ca.imageView = v.efb_color.view;
  ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  VkRenderingAttachmentInfo da = ca;
  da.imageView = v.efb_depth.view;
  da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
  VkRenderingAttachmentInfo cas[4] = {ca, ca, ca, ca};
  if (v.gbuf) cas[1].imageView = rt::normals_view(), cas[2].imageView = rt::share_view(), cas[3].imageView = rt::mat_view();
  const uint32_t gbuf_targets = v.rt_mat ? 4 : 3;  // the material target only in runs with reflections
  VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
  ri.renderArea = {{0, 0}, {kEfbW * v.scale, kEfbH * v.scale}};
  ri.layerCount = 1;
  ri.colorAttachmentCount = v.gbuf ? gbuf_targets : 1;
  ri.pColorAttachments = cas;
  ri.pDepthAttachment = &da;
  vkCmdBeginRendering(v.cmd, &ri);
  v.rendering = true;
  v.dyn_valid = false;
  VkDescriptorSet set = v.set;
  vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.layout, 0, 1, &set, 0, nullptr);
}

// Submits what is recorded and waits; resets the rings.
void flush();
void drain_completions();
void settle_frame();

// Hands what is recorded to the GPU without waiting (see Vk::cmds). The rings keep their
// contents: the buffers in flight still read them.
void submit_early() {
  if (!v.early || !v.recording) return;
  if (v.cmd_i + 1 >= Vk::kCmds) {  // out of buffers: a full flush frees them
    ++v.waits[kWaitCmds];
    flush();
    return;
  }
  end_rendering();
  split_mark(g_split.copy << 16 | kSplitDraws);  // (nothing is left of it where a copy has just been marked)
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
  VKCHECK(vkEndCommandBuffer(v.cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &v.cmd;
  texpool::finish();  // texture workers: every queued upload is in the ring
  {
    Scoped ts(kSubmit);
    std::lock_guard<std::mutex> lk(queue_mutex());
    VKCHECK(vkQueueSubmit(v.queue, 1, &si, VK_NULL_HANDLE));
  }
  v.recording = false;
  ++v.cmd_i;
  ++v.early_submits;
}

// GPU busy time over n command buffers from `first`, without the gaps between them. A buffer's first timestamp
// comes when the card reaches it, which is while it still works on the ones before: that part counts once.
void add_gpu_time(uint32_t first, uint32_t n) {
  uint64_t ts[2 * Vk::kCmds] = {};
  const uint32_t nq = 2 * n;
  if (vkGetQueryPoolResults(v.dev, v.ts_pool, 2 * first, nq, sizeof(uint64_t) * nq, ts, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
    for (uint64_t i = 0, end = 0; i < nq; i += 2) {
      const uint64_t from = std::max(ts[i], end);
      if (ts[i + 1] > from) v.gpu_ms += double(ts[i + 1] - from) * v.ts_period_ns / 1e6;
      end = std::max(end, ts[i + 1]);
    }
}

void flush() {
  if (!v.recording && v.cmd_i == 0) return;
  begin_cmd();  // nothing open but buffers in flight: an empty one carries the fence
  Scoped timer(kFlush);
  end_rendering();
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
  VKCHECK(vkEndCommandBuffer(v.cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &v.cmd;
  VKCHECK(vkResetFences(v.dev, 1, &v.fence));
  texpool::finish();  // texture workers: every queued upload is in the ring
  {
    Scoped ts(kSubmit);
    std::lock_guard<std::mutex> lk(queue_mutex());  // the present thread shares the queue
    VKCHECK(vkQueueSubmit(v.queue, 1, &si, v.fence));
  }
  VKCHECK(vkWaitForFences(v.dev, 1, &v.fence, VK_TRUE, UINT64_MAX));
  if (v.rt_on) rt::collect();
  drain_completions();  // their copies leave the readback ring before it is reused
  add_gpu_time(v.cmd_base, v.cmd_i + 1);  // this flush's command buffers
  split_collect();
  v.recording = false;
  v.cmd_i = 0;
  ++v.stats.submits;
  for (Buffer* b : {&v.vtx, &v.idx, &v.xf, &v.bp, &v.upload}) b->used = b->lo;
  v.xf_dirty = v.state_new = true;
  v.have_bp = false;
}

bool fits(const Buffer& b, VkDeviceSize n, VkDeviceSize align) {
  return ((b.used + align - 1) & ~(align - 1)) + n <= b.hi;
}

// The vertex ring: offsets are whole vertices from the buffer's start (the draw passes
// offset / stride as its vertex offset; the ring stays bound at 0).
VkDeviceSize stride_up(VkDeviceSize x, VkDeviceSize stride) { return (x + stride - 1) / stride * stride; }
bool fits_stride(const Buffer& b, VkDeviceSize n, VkDeviceSize stride) { return stride_up(b.used, stride) + n <= b.hi; }
VkDeviceSize ring_stride(Buffer& b, VkDeviceSize n, VkDeviceSize stride) {
  VkDeviceSize off = stride_up(b.used, stride);
  if (off + n > b.hi) {
    if (n > b.hi - b.lo)
      fatal("Vulkan: %llu bytes do not fit a %llu-byte ring", (unsigned long long)n, (unsigned long long)(b.hi - b.lo));
    ++v.waits[kWaitRings];
    flush();
    off = stride_up(b.lo, stride);
  }
  b.used = off + n;
  return off;
}

// Space in a ring (flushes when full). Returns the offset.
VkDeviceSize ring(Buffer& b, VkDeviceSize n, VkDeviceSize align) {
  VkDeviceSize off = (b.used + align - 1) & ~(align - 1);
  if (off + n > b.hi) {
    if (n > b.hi - b.lo)
      fatal("Vulkan: %llu bytes do not fit a %llu-byte ring", (unsigned long long)n, (unsigned long long)(b.hi - b.lo));
    ++v.waits[kWaitRings];
    flush();
    off = b.lo;
  }
  b.used = off + n;
  return off;
}

// ---- samplers / textures ------------------------------------------------------------------------
// game_tex: a texture from guest memory (not an EFB copy): with SHSM_ANISO it may be filtered anisotropically.
VkSampler sampler(uint32_t mode0, uint32_t mode1, bool game_tex = false, bool fx = false) {
  uint64_t key = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24 | uint64_t(game_tex) << 48 | uint64_t(fx) << 49;
  auto it = v.samplers.find(key);
  if (it != v.samplers.end()) return it->second;
  auto wrap = [](uint32_t w) {
    return w == 1 ? VK_SAMPLER_ADDRESS_MODE_REPEAT : w == 2 ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT
                                                            : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  };
  uint32_t minf = (mode0 >> 5) & 7;
  VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  ci.addressModeU = wrap(mode0 & 3);
  ci.addressModeV = wrap((mode0 >> 2) & 3);
  ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  ci.magFilter = (mode0 >> 4) & 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  ci.minFilter = (minf & 4) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;  // 0 near, 1/2 near+mip, 4 lin, 5/6 lin+mip
  ci.mipmapMode = (minf & 3) == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  ci.mipLodBias = float(int32_t((mode0 >> 9) & 0xFF) << 24 >> 24) / 32.0f;
  ci.minLod = float(mode1 & 0xFF) / 16.0f;
  ci.maxLod = (minf & 3) ? float((mode1 >> 8) & 0xFF) / 16.0f : 0.0f;
  if (fx && v.soft_aniso > 1.0f && ci.maxLod > 0.0f) {  // SHSM_SOFT_FX: the stretched footprint, averaged along its length
    ci.anisotropyEnable = VK_TRUE;
    ci.maxAnisotropy = v.soft_aniso;
  }
  // Anisotropic filtering only where the game asked for trilinear-class filtering of a texture with mip
  // levels (linear magnification and minification, mips used): not point-sampled or single-level textures.
  if (game_tex && v.aniso > 1.0f && ci.magFilter == VK_FILTER_LINEAR && ci.minFilter == VK_FILTER_LINEAR && ci.maxLod > 0.0f) {
    ci.anisotropyEnable = VK_TRUE;
    ci.maxAnisotropy = v.aniso;
    if (++v.aniso_samplers == 1) log_write(LogLevel::Info, "renderer: first anisotropic sampler (GX mode 0x%06X / 0x%06X)", mode0 & 0xFFFFFF, mode1 & 0xFFFFFF);
  }
  VkSampler s;
  VKCHECK(vkCreateSampler(v.dev, &ci, nullptr, &s));
  v.samplers[key] = s;
  return s;
}

uint64_t hash64(const uint8_t* p, size_t n, uint64_t h = 0xCBF29CE484222325ull) {
  // FNV-1a over 8-byte words (texture content check once per frame).
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t w;
    std::memcpy(&w, p + i, 8);
    h = (h ^ w) * 0x100000001B3ull;
  }
  for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
  return h;
}

// Has this texture changed since the last frame? 7 MB a frame go through here, so this one is made for speed (eight
// lanes, a different key for every 128 bytes); hash64 stays the content's name (prompts, materials).
uint64_t quick_hash(const uint8_t* p, size_t n) {
  if (n < 128) return hash64(p, n);
  const __m256i step = _mm256_set_epi64x(0x9E3779B185EBCA87ll, 0x27D4EB2F165667C5ll, 0x165667B19E3779F9ll, 0x2545F4914F6CDD1Dll);
  const __m256i mix = _mm256_set1_epi64x(0x9FB21C651E98DF25ll);
  __m256i key[4], acc[4];
  for (int k = 0; k < 4; ++k) {
    key[k] = _mm256_add_epi64(step, _mm256_set1_epi64x(int64_t(0xC2B2AE3D27D4EB4Full * uint64_t(k + 1))));
    acc[k] = _mm256_xor_si256(key[k], mix);
  }
  auto block = [&](const uint8_t* q) {
    for (int k = 0; k < 4; ++k) {
      const __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(q + 32 * k)), x = _mm256_xor_si256(d, key[k]);
      acc[k] = _mm256_add_epi64(acc[k], _mm256_add_epi64(_mm256_mul_epu32(x, _mm256_srli_epi64(x, 32)), _mm256_shuffle_epi32(d, 0x4E)));
      key[k] = _mm256_add_epi64(key[k], step);
      // turned every time: the order of the blocks counts, not only their sum
      acc[k] = _mm256_or_si256(_mm256_slli_epi64(acc[k], 23), _mm256_srli_epi64(acc[k], 41));
    }
  };
  size_t i = 0;
  for (; i + 128 <= n; i += 128) block(p + i);
  if (i < n) block(p + n - 128);
  uint64_t l[16];
  std::memcpy(l, acc, sizeof l);
  return hash64(reinterpret_cast<const uint8_t*>(l), sizeof l, 0xCBF29CE484222325ull ^ n);
}

// Drops up to n textures no draw has used for `idle` frames, the longest idle first. At least two frames,
// so the GPU is done with them: one frame at most is in flight (Vk::defer). Returns how many went.
size_t drop_textures(uint64_t idle, size_t n) {
  idle = std::max<uint64_t>(idle, 2);
  std::vector<std::pair<uint64_t, uint64_t>> old;  // last use, key
  for (const auto& [key, t] : v.textures)
    if (t.used + idle <= v.xfb_copies) old.push_back({t.used, key});
  n = std::min(n, old.size());
  if (!n) return 0;
  std::partial_sort(old.begin(), old.begin() + n, old.end());
  for (size_t i = 0; i < n; ++i) {
    auto it = v.textures.find(old[i].second);
    for (const auto& d : it->second.desc) v.free_descs.push_back(d.second);
    for (Texture*& t : v.map_tex)  // the lookup memos only answer for textures of this frame
      if (t == &it->second) t = nullptr;
    v.tex_bytes -= it->second.bytes;
    destroy_image(it->second.im);
    v.textures.erase(it);
  }
  v.n_evicted += n;
  if (v.rt_on) rt::textures_dropped();  // kept level geometry names its textures by slot
  return n;
}

// A free slot of the texture table, or 0xFFFF (the draw then samples nothing).
// Texture table entry idx: the shaders' lookups, and for spec_words the image's size.
void set_desc(uint32_t idx, const VkDescriptorImageInfo& ii, const Image& im) {
  VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  w.dstSet = v.set;
  w.dstBinding = 2;
  w.dstArrayElement = idx;
  w.descriptorCount = 1;
  w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  w.pImageInfo = &ii;
  vkUpdateDescriptorSets(v.dev, 1, &w, 0, nullptr);
  v.desc_size[idx] = {im.w, im.h};
}

uint32_t alloc_desc() {
  // more new textures in one frame than slots were free
  if (v.free_descs.empty() && v.next_desc >= v.desc_limit && v.evict) drop_textures(2, 64);
  if (!v.free_descs.empty()) {
    const uint32_t idx = v.free_descs.back();
    v.free_descs.pop_back();
    return idx;
  }
  if (v.next_desc < v.desc_limit) return v.next_desc++;
  log_once(0x7E200000ull, LogLevel::Error, "renderer: out of texture descriptors (%u)", v.desc_limit);
  return 0xFFFF;
}
// The same for the player's HD textures, which have a budget of their own (SHSM_HD_MB).
void evict_hd() {
  if (v.hd_bytes <= hdtex::budget()) return;
  std::vector<std::pair<uint64_t, int>> old;
  for (const auto& [i, t] : v.hd_tex)
    if (t.im.img && t.used + 60 <= v.xfb_copies) old.push_back({t.used, i});
  std::sort(old.begin(), old.end());
  size_t n = 0;
  for (; n < old.size() && n < 16 && v.hd_bytes > hdtex::budget(); ++n) {
    Texture& t = v.hd_tex[old[n].second];
    for (const auto& d : t.desc) v.free_descs.push_back(d.second);
    v.hd_bytes -= t.bytes;
    destroy_image(t.im);
    v.hd_tex.erase(old[n].second);
  }
  v.n_hd_dropped += n;
  if (n) {
    ++v.tex_epoch;
    if (v.rt_on) rt::textures_dropped();
  }
}
uint32_t descs_used() { return v.next_desc - uint32_t(v.free_descs.size()); }

// Once per frame, at the XFB copy: drops the textures that have been idle longest while the table or
// video memory fills up. Textures are kept by address and contents of the palette, so places left behind
// and animated palettes leave entries nothing asks for again; without this the table was full after half
// an hour of play and every new texture stayed white. A few per frame, so that it costs no hitch.
void evict_textures() {
  if (!v.evict) return;
  constexpr uint64_t kHighBytes = 1024ull << 20, kLowBytes = 768ull << 20;
  const uint32_t used = descs_used();
  if (used > v.desc_limit / 4 * 3 || v.tex_bytes > kHighBytes) v.evicting = true;
  else if (used <= v.desc_limit / 2 && v.tex_bytes <= kLowBytes) v.evicting = false;
  if (!v.evicting) return;
  const bool tight = used > v.desc_limit / 8 * 7;
  drop_textures(tight ? 2 : v.evict_idle, tight ? 64 : 16);
}

// A descriptor set for a copy texture: one given back, or a new one from the pool.
VkDescriptorSet take_set(VkDescriptorPool pool, VkDescriptorSetLayout layout) {
  if (auto it = v.free_sets.find(layout); it != v.free_sets.end() && !it->second.empty()) {
    const VkDescriptorSet set = it->second.back();
    it->second.pop_back();
    return set;
  }
  VkDescriptorSetAllocateInfo a{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  a.descriptorPool = pool;
  a.descriptorSetCount = 1;
  a.pSetLayouts = &layout;
  VkDescriptorSet set = VK_NULL_HANDLE;
  if (vkAllocateDescriptorSets(v.dev, &a, &set) != VK_SUCCESS)
    fatal("renderer: out of EFB copy descriptor sets (%zu copy textures)", v.copytex.size());
  return set;
}
void give_set(VkDescriptorSetLayout layout, VkDescriptorSet set) {
  if (set) v.free_sets[layout].push_back(set);
}

void drop_copy(CopyTex& t) {
  give_set(v.cdsl, t.enc_set);
  give_set(v.cdsl, t.enc_hi_set);
  give_set(v.tdsl, t.tile_set);
  give_set(v.ezdsl, t.encz_set);
  for (auto& [key, d] : t.dec) {
    give_set(d.pal ? v.pdsl : v.cdsl, d.set);
    give_set(v.cdsl, d.fused_set);
    for (const auto& s : d.desc) v.free_descs.push_back(s.second);
    if (d.pal) --v.n_pal_images, v.pal_image_bytes -= uint64_t(d.im.w) * d.im.h * 4;
    destroy_image(d.im);
    if (d.palbuf.buf) {
      vkDestroyBuffer(v.dev, d.palbuf.buf, nullptr);
      vkFreeMemory(v.dev, d.palbuf.mem, nullptr);
    }
  }
  destroy_image(t.enc);
  destroy_image(t.enc_hi);
}

// Once per frame, at the XFB copy: gives up copy textures no copy went to and no draw read for `evict_idle` frames. They are
// kept by address and size, and the game puts its copies elsewhere in every place, so without this they filled the video
// memory and, after two to three hours, the descriptor pool (issues 7 and 10). First those whose bytes in guest memory are
// something else by now: no lookup can be answered with them again. The others only when there are too many, the longest idle
// first: drawn again, they come from guest memory, at the native resolution.
void evict_copies() {
  if (!v.evict) return;
  constexpr uint64_t kHighBytes = 1024ull << 20;
  uint64_t idle = std::max<uint64_t>(v.evict_idle, 2);  // at least two frames: the GPU is done with them (drop_textures)
  if (v.copytex.size() > v.copy_limit * 2) idle = 2;
  auto size = [](const Image& im) { return uint64_t(im.w) * im.h * 4; };
  auto bytes = [&](const CopyTex& t) {
    uint64_t n = size(t.enc) + size(t.enc_hi);
    for (const auto& kv : t.dec) n += size(kv.second.im);
    return n;
  };
  auto waited_for = [](const CopyTex& t) {  // its bytes are still on their way to guest memory
    for (const PendingCopy& p : v.pending)
      if (p.ct == &t) return true;
    for (const Batch* b : v.batches)
      for (const PendingCopy& p : b->copies)
        if (p.ct == &t) return true;
    return false;
  };
  v.copy_bytes = 0;
  auto oldest = v.copytex.end(), next = v.copytex.end();
  for (auto it = v.copytex.begin(); it != v.copytex.end(); ++it) {
    const CopyTex& t = it->second;
    v.copy_bytes += bytes(t);
    if (t.used + idle > v.xfb_copies || t.pending || waited_for(t)) continue;
    if (oldest == v.copytex.end() || t.used < oldest->second.used) oldest = it;
    if (next == v.copytex.end() || t.looked < next->second.looked) next = it;
  }
  auto gone = v.copytex.end();
  if (next != v.copytex.end() && v.xfb_copies % 8 == 0) {  // one at a time, in turn
    CopyTex& t = next->second;
    t.looked = v.xfb_copies;
    if (!t.valid || hash64(gx::hooks().mem(t.addr), t.bytes) != t.mem_hash) gone = next;
  }
  if (gone == v.copytex.end() && (v.copytex.size() > v.copy_limit || v.copy_bytes > kHighBytes)) gone = oldest;
  bool dropped = false;
  if (gone != v.copytex.end()) {
    v.copy_bytes -= bytes(gone->second);
    drop_copy(gone->second);
    v.copytex.erase(gone);
    ++v.n_copies_dropped;
    dropped = true;
  }
  for (auto it = v.patch_tex.begin(); it != v.patch_tex.end(); ++it)  // made anew in every frame that draws them
    if (it->second.used + idle <= v.xfb_copies) {
      give_set(v.tdsl, it->second.set);
      for (const auto& s : it->second.desc) v.free_descs.push_back(s.second);
      destroy_image(it->second.im);
      v.patch_tex.erase(it);
      dropped = true;
      break;
    }
  if (!dropped) return;
  ++v.tex_epoch;
  if (v.rt_on) rt::textures_dropped();
}

uint32_t tex_reg(uint32_t map, uint32_t base) { return map < 4 ? base + map : base + 0x20 + (map - 4); }

void upload_texture(Texture& t, uint32_t fmt, const uint8_t* src, const uint8_t* tlut, uint32_t tlut_fmt) {
  std::vector<uint32_t> px;
  std::vector<VkBufferImageCopy> regions;
  bool in_render = v.rendering;
  end_rendering();
  begin_cmd();
  uint32_t w = t.w, h = t.h;
  VkDeviceSize total = 0;
  for (uint32_t l = 0; l < t.levels; ++l) total += VkDeviceSize(std::max(1u, w >> l)) * std::max(1u, h >> l) * 4;
  VkDeviceSize off = ring(v.upload, total, 16);
  // ring() may have flushed: rendering state is reset then
  begin_cmd();
  VkDeviceSize o = off;
  // Texture workers (gpu/texture_pool.h, SHSM_TEX_THREADS): the texels are written into the ring
  // before the next queue submit; material measurements need them now, so those runs decode here.
  const bool pooled = texpool::on() && !v.mat_on, sync = !pooled || texpool::check();
  const uint8_t* src0 = src;
  uint32_t src_bytes = 0;
  LARGE_INTEGER d0, d1;
  QueryPerformanceCounter(&d0);
  for (uint32_t l = 0; l < t.levels; ++l) {
    uint32_t lw = std::max(1u, w >> l), lh = std::max(1u, h >> l);
    if (sync) {
      px.assign(size_t(lw) * lh, 0xFFFF00FFu);
      if (!decode_texture(fmt, lw, lh, src, tlut, tlut_fmt, px.data()))
        log_once(0x7E000000ull | fmt, LogLevel::Error, "renderer: texture format 0x%X not decoded", fmt);
      std::memcpy(v.upload.map + o, px.data(), px.size() * 4);
      if (l == 0 && v.mat_on) {
        t.st = mat::measure(px.data(), lw, lh);
        if (mat::survey_on()) t.px0 = px;
      }
    }
    VkBufferImageCopy r{};
    r.bufferOffset = o;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
    r.imageExtent = {lw, lh, 1};
    regions.push_back(r);
    o += VkDeviceSize(lw) * lh * 4;
    src += level_bytes(fmt, lw, lh);
    src_bytes += level_bytes(fmt, lw, lh);
  }
  QueryPerformanceCounter(&d1);
  if (sync) texpool::note_sync(fmt, w, h, t.levels, src_bytes, double(d1.QuadPart - d0.QuadPart) / double(g_qpf.QuadPart));
  if (pooled)  // check mode: the workers' result goes to a private buffer, compared with the ring
    texpool::queue(fmt, w, h, t.levels, src0, src_bytes, tlut, tlut_fmt, sync ? nullptr : v.upload.map + off,
                   sync ? v.upload.map + off : nullptr);
  barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
          t.levels);
  vkCmdCopyBufferToImage(v.cmd, v.upload.buf, t.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
                         regions.data());
  barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, t.levels);
  ++v.stats.texture_uploads;
  if (in_render) begin_rendering();
}

// The button pictures of the player's device (gpu/prompts.h) in place of the game's: their own image with a mip
// chain (they are kIconScale times the original; the game samples them at any size), uploaded once per device.
// Returns the descriptor index with the size scale in bits 16+ (the shader's guest-texel size,
// gx_uber.frag), or 0xFFFF.
uint32_t prompt_desc(int kind, int dev, uint32_t mode0, uint32_t mode1) {
  Texture& t = v.prompt_tex[kind * prompts::kDevices + dev];
  const prompts::Icon& ic = prompts::icon(kind, dev);
  if (!t.im.img) {
    t.w = ic.w;
    t.h = ic.h;
    t.levels = 1;
    for (uint32_t s = std::max(ic.w, ic.h); s > 1; s >>= 1) ++t.levels;
    t.im = make_image(t.w, t.h, t.levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT);
    // levels: alpha-weighted 2 x 2 boxes (colour where there is coverage)
    std::vector<std::vector<uint32_t>> lv(t.levels);
    lv[0].resize(size_t(t.w) * t.h);
    for (uint32_t y = 0; y < t.h; ++y) std::memcpy(&lv[0][size_t(y) * t.w], &ic.px[size_t(y) * t.w], t.w * 4);
    for (uint32_t l = 1; l < t.levels; ++l) {
      const uint32_t pw = std::max(1u, t.w >> (l - 1)), ph = std::max(1u, t.h >> (l - 1));
      const uint32_t lw = std::max(1u, t.w >> l), lh = std::max(1u, t.h >> l);
      lv[l].resize(size_t(lw) * lh);
      for (uint32_t y = 0; y < lh; ++y)
        for (uint32_t x = 0; x < lw; ++x) {
          uint32_t sum[4] = {}, n = 0;
          for (uint32_t dy = 0; dy < 2; ++dy)
            for (uint32_t dx = 0; dx < 2; ++dx) {
              const uint32_t sx = std::min(pw - 1, 2 * x + dx), sy = std::min(ph - 1, 2 * y + dy);
              const uint32_t c = lv[l - 1][size_t(sy) * pw + sx], a = c >> 24;
              for (int k = 0; k < 3; ++k) sum[k] += ((c >> (8 * k)) & 0xFF) * a;
              sum[3] += a;
              ++n;
            }
          uint32_t o = (sum[3] + n / 2) / n << 24;
          if (sum[3])
            for (int k = 0; k < 3; ++k) o |= std::min(255u, (sum[k] + sum[3] / 2) / sum[3]) << (8 * k);
          lv[l][size_t(y) * lw + x] = o;
        }
    }
    bool in_render = v.rendering;
    end_rendering();
    begin_cmd();
    VkDeviceSize total = 0;
    for (auto& l : lv) total += l.size() * 4;
    VkDeviceSize off = ring(v.upload, total, 16);
    begin_cmd();
    std::vector<VkBufferImageCopy> regions;
    for (uint32_t l = 0; l < t.levels; ++l) {
      std::memcpy(v.upload.map + off, lv[l].data(), lv[l].size() * 4);
      VkBufferImageCopy r{};
      r.bufferOffset = off;
      r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
      r.imageExtent = {std::max(1u, t.w >> l), std::max(1u, t.h >> l), 1};
      regions.push_back(r);
      off += lv[l].size() * 4;
    }
    barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            t.levels);
    vkCmdCopyBufferToImage(v.cmd, v.upload.buf, t.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()),
                           regions.data());
    barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, t.levels);
    ++v.stats.texture_uploads;
    if (in_render) begin_rendering();
    log_write(LogLevel::Info, "prompts: %s icon for the %s drawn (%ux%u, %u levels)", prompts::kind_name(kind),
              prompts::device_name(dev), t.w, t.h, t.levels);
  }
  const uint32_t scale_bits = prompts::kIconScale << 16;
  // the game's wrap modes; trilinear filtering over the icon's levels whatever the game asked for
  const uint32_t m0 = (mode0 & 0xF) | 1u << 4 | 6u << 5, m1 = (t.levels - 1) * 16u << 8;
  const uint64_t skey = uint64_t(m0) | uint64_t(m1) << 24;
  auto d = t.desc.find(skey);
  if (d != t.desc.end()) return d->second | scale_bits;
  const uint32_t idx = alloc_desc();
  if (idx == 0xFFFF) return 0xFFFF;
  VkDescriptorImageInfo ii{sampler(m0, m1, false), t.im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  set_desc(idx, ii, t.im);
  t.desc[skey] = idx;
  return idx | scale_bits;
}

// Makes the image of an HD texture from its file data (all levels, BC1 or BC3).
void upload_hd(int entry, const std::vector<uint8_t>& data) {
  const hd::Entry& e = hdtex::entry(entry);
  Texture& t = v.hd_tex[entry];
  const bool in_render = v.rendering;
  end_rendering();
  begin_cmd();
  VkDeviceSize off = ring(v.upload, data.size(), 16);
  begin_cmd();  // ring() may have flushed
  std::memcpy(v.upload.map + off, data.data(), data.size());
  t.w = e.hd_w, t.h = e.hd_h, t.levels = e.levels, t.bytes = e.bytes;
  t.im = make_image(t.w, t.h, t.levels, e.bc == 1 ? VK_FORMAT_BC1_RGB_UNORM_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT);
  std::vector<VkBufferImageCopy> regions;
  for (uint32_t l = 0; l < t.levels; ++l) {
    const uint32_t lw = std::max(1u, t.w >> l), lh = std::max(1u, t.h >> l);
    VkBufferImageCopy r{};
    r.bufferOffset = off;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 1};
    r.imageExtent = {lw, lh, 1};
    regions.push_back(r);
    off += hd::level_bytes(lw, lh, e.bc);
  }
  barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, t.levels);
  vkCmdCopyBufferToImage(v.cmd, v.upload.buf, t.im.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data());
  barrier(t.im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, t.levels);
  v.hd_bytes += t.bytes;
  ++v.n_hd_loaded;
  ++v.stats.texture_uploads;
  if (in_render) begin_rendering();
}

// Once per frame: what the worker has read becomes images, a few megabytes at a time so that it costs no hitch.
void hd_frame() {
  if (!v.hd_on) return;
  std::vector<uint8_t> d;
  int i;
  for (uint64_t n = 0; n < 8ull << 20 && hdtex::take(&i, &d); n += d.size()) {
    if (d.empty()) log_once(0x7EB00000ull | uint64_t(i), LogLevel::Warn, "hd textures: entry %d could not be read, the original stays", i);
    else upload_hd(i, d);
  }
  evict_hd();
}

// The descriptor of an HD texture for the sampler state the game set, with its size against the original in bits 16-23
// (across) and 24-31 (down) for the shader; 0xFFFF while it is not there yet.
uint32_t hd_desc(int entry, uint32_t mode0, uint32_t mode1, bool fx) {
  auto [it, fresh] = v.hd_tex.try_emplace(entry);
  Texture& t = it->second;
  t.used = v.xfb_copies;
  if (fresh) {
    if (!hdtex::sync()) {
      hdtex::request(entry);
      return 0xFFFF;
    }
    std::vector<uint8_t> d;
    if (hdtex::read(entry, &d)) upload_hd(entry, d);
    const hd::Entry& n = hdtex::entry(entry);  // to find a picture that looks wrong
    log_write(LogLevel::Info, "hd textures: %016llx %u %u %u drawn at %ux%u", (unsigned long long)n.key, n.fmt, n.w, n.h, n.hd_w, n.hd_h);
  }
  if (!t.im.img) return 0xFFFF;
  const hd::Entry& e = hdtex::entry(entry);
  const uint32_t sx = e.hd_w / e.w, sy = e.hd_h / e.h;
  // As many levels more as it is larger, so the smallest one the game reaches is the size it was. A texture the game
  // gave no levels gets those between the two sizes, or it would shimmer where it is drawn small.
  uint32_t extra = 0;
  while ((1u << extra) < std::max(sx, sy)) ++extra;
  const uint32_t minf = (mode0 >> 5) & 7;
  if (minf & 3) {
    const uint32_t max_lod = std::min(255u, ((mode1 >> 8) & 0xFF) + extra * 16);
    mode1 = (mode1 & ~0xFF00u) | max_lod << 8;
  } else if (minf == 4) {
    mode0 = (mode0 & ~(7u << 5)) | 6u << 5;
    mode1 = extra * 16 << 8;
  }
  const uint64_t skey = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24 | uint64_t(fx) << 48;
  const uint32_t scale_bits = sx << 16 | sy << 24;
  if (auto d = t.desc.find(skey); d != t.desc.end()) return d->second | scale_bits;
  const uint32_t idx = alloc_desc();
  if (idx == 0xFFFF) return 0xFFFF;
  VkDescriptorImageInfo ii{sampler(mode0, mode1, true, fx), t.im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  set_desc(idx, ii, t.im);
  t.desc[skey] = idx;
  return idx | scale_bits;
}

void resolve_all(int reason);
void reap_done();
uint64_t copy_key(uint32_t addr, uint32_t w, uint32_t h);
CopyTex* copy_for_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt, uint32_t levels, bool pal, uint32_t bytes, bool* patch);
uint32_t copy_texture_desc(CopyTex& ct, uint32_t tfmt, uint32_t mode0, uint32_t mode1, uint32_t addr,
                           const uint8_t* tlut = nullptr, uint32_t tlut_fmt = 0, uint64_t pal_hash = 0);

// Hash of a palette in TMEM, kept until TMEM is loaded again (v.tmem_gen): the C8 / C14X2 palette of
// every paletted texture lookup was hashed again on every draw (hash64 ~1.7 % of the recording
// thread in the opening cinematic).
uint64_t palette_hash(const uint8_t* tlut, uint32_t bytes) {
  struct Entry {
    const uint8_t* p;
    uint32_t bytes;
    uint64_t gen, hash;
  };
  static Entry cache[64] = {};
  Entry& e = cache[(reinterpret_cast<uintptr_t>(tlut) >> 9) & 63];
  if (e.p != tlut || e.bytes != bytes || e.gen != v.tmem_gen) e = {tlut, bytes, v.tmem_gen, hash64(tlut, bytes)};
  return e.hash;
}

// SHSM_SOFT_FX: a world effect above 1x. Blending that blends, depth tested but not written and not an
// EQUAL pass (the floor's light passes), perspective; and additive (glows) or with
// positions the CPU wrote this frame (particle sprites). Alpha-blended models (glass) are left alone.
bool soft_fx_draw(const gx::GxState& g) {
  if (!v.soft_fx) return false;
  const uint32_t bl = g.bp[0x41], sf = (bl >> 8) & 7, df = (bl >> 5) & 7, z = g.bp[0x40];
  return (bl & 1) && !((bl >> 11) & 1) && !(sf == 1 && df == 0) && !((z >> 4) & 1) && ((z >> 1) & 7) != 2 &&
         g.xf[0x1026] == 0 && (df == 1 || ((g.cp[0x50] >> 9) & 3) == 1);
}

// Above 1x: does a TEV stage sample map m through a texgen whose matrix shifts the coordinates by a small
// amount (a filter tap: blur, glow, outline)? Such taps are spaced in native texels; on a copy kept at the
// internal resolution they land on separate sharp copies of the picture (ghosts). Logged once per copy
// (docs/GX.md "Internal resolution"), so effects not seen in captures show up in live logs.
bool map_offset_tap(const gx::GxState& g, uint32_t m, float& ox, float& oy) {
  const uint32_t stages = ((g.bp[0x00] >> 10) & 15) + 1, ntex = std::min<uint32_t>(g.xf[0x103F], 8);
  auto xff = [&](uint32_t i) {
    float f;
    std::memcpy(&f, &g.xf[i], 4);
    return f;
  };
  for (uint32_t st = 0; st < stages; ++st) {
    const uint32_t o = g.bp[0x28 + st / 2] >> ((st & 1) * 12);
    if (!((o >> 6) & 1) || (o & 7) != m) continue;
    const uint32_t c = (o >> 3) & 7;
    if (c >= ntex) continue;
    const uint32_t mi = c < 4 ? (g.xf[0x1018] >> (6 + 6 * c)) & 63 : (g.xf[0x1019] >> (6 * (c - 4))) & 63;
    const float tx = xff(mi * 4 + 3), ty = xff(mi * 4 + 7);
    if (tx == 0.0f && ty == 0.0f) return false;  // also sampled 1:1 in this draw (outlines drawn over
                                                 // its picture): not a blur, keep it sharp
    if (std::fabs(tx) < 0.05f && std::fabs(ty) < 0.05f) {
      ox = tx;
      oy = ty;
    }
  }
  return ox != 0.0f || oy != 0.0f;
}

// Descriptor index of texture map m for the current state (0xFFFF: none).
Image make_general_image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage);
// An RGBA8 texture over EFB copies that are not in guest memory yet. The game's blur does this three times a frame: it
// copies a small picture into the corner of a larger texture and draws from that. Waiting for the graphics card each
// time kept it and this thread from working side by side; instead the bytes are put together in the GPU's own order:
// what guest memory holds, then the copies' tiled bytes over it, as copy_out_data would write them.
uint32_t patched_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t bytes, uint32_t mode0, uint32_t mode1) {
  PatchTex& t = v.patch_tex[copy_key(addr, w, h)];
  t.used = v.xfb_copies;
  if (t.frame != v.frame || t.epoch != v.tex_epoch) {
    std::vector<PendingCopy> over;  // in the order they were made; by value: the ring below may flush
    auto take = [&](const PendingCopy& p) {
      if (addr < p.dest + p.bytes && p.dest < addr + bytes) over.push_back(p);
    };
    for (const Batch* b : v.batches)
      for (const PendingCopy& p : b->copies) take(p);
    for (const PendingCopy& p : v.pending) take(p);
    const bool in_render = v.rendering;
    begin_cmd();
    end_rendering();
    const VkDeviceSize off = ring(v.upload, bytes, 16);
    begin_cmd();
    // (The completion thread may be writing one of the copies there: those bytes are replaced below.)
    std::memcpy(v.upload.map + off, gx::hooks().mem(addr), bytes);
    std::vector<uint32_t> before;
    if (v.patch_check) before.resize(size_t(w) * h), decode_texture(6, w, h, gx::hooks().mem(addr), nullptr, 0, before.data());
    if (!t.im.img) {
      t.im = make_general_image(w, h, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
      t.set = take_set(v.cpool, v.tdsl);
      VkDescriptorImageInfo ii{VK_NULL_HANDLE, t.im.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo bi{v.upload.buf, 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet wd[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
      wd[0].dstSet = wd[1].dstSet = t.set;
      wd[1].dstBinding = 1;
      wd[0].descriptorCount = wd[1].descriptorCount = 1;
      wd[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      wd[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      wd[0].pImageInfo = &ii;
      wd[1].pBufferInfo = &bi;
      vkUpdateDescriptorSets(v.dev, 2, wd, 0, nullptr);
    }
    std::vector<VkBufferCopy> rows;
    for (const PendingCopy& p : over) {
      rows.clear();
      for (uint32_t r = 0; r < p.rows; ++r) {
        const uint32_t from = p.dest + r * p.stride, lo = std::max(from, addr), hi = std::min(from + p.row_bytes, addr + bytes);
        if (lo < hi) rows.push_back({p.tiled_off + VkDeviceSize(r) * p.row_bytes + (lo - from), off + (lo - addr), hi - lo});
      }
      // after the shader that wrote the bytes, and after the copy before this one
      mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
      if (!rows.empty()) vkCmdCopyBuffer(v.cmd, v.readback.buf, v.upload.buf, uint32_t(rows.size()), rows.data());
    }
    // the bytes before the decoder; the last picture's readers before the new one; the readback ring may be reused after
    mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.untile_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.tlayout, 0, 1, &t.set, 0, nullptr);
    const int32_t pc[8] = {int32_t(w), int32_t(h), int32_t((w + 3) / 4), int32_t(off / 4)};
    vkCmdPushConstants(v.cmd, v.tlayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(v.cmd, (w + 7) / 8, (h + 7) / 8, 1);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    if (v.patch_check && VkDeviceSize(w) * h * 4 <= v.check.size) {
      mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_READ_BIT);
      VkBufferImageCopy ic{};
      ic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      ic.imageExtent = {w, h, 1};
      vkCmdCopyImageToBuffer(v.cmd, t.im.img, VK_IMAGE_LAYOUT_GENERAL, v.check.buf, 1, &ic);
      resolve_all(kWaitSample);
      flush();
      drain_completions();
      std::vector<uint32_t> cpu(size_t(w) * h);
      decode_texture(6, w, h, gx::hooks().mem(addr), nullptr, 0, cpu.data());
      size_t bad = 0;
      for (size_t i = 0; i < cpu.size(); ++i) {
        bad += cpu[i] != reinterpret_cast<const uint32_t*>(v.check.map)[i];
        v.patch_texels += cpu[i] != before[i];
      }
      ++(bad ? v.patch_bad : v.patch_ok);
      if (bad || (v.patch_ok & (v.patch_ok - 1)) == 0)
        log_write(bad ? LogLevel::Warn : LogLevel::Info,
                  "copy check: texture 0x%08X %ux%u over %zu copies: %zu texels wrong; so far %llu right, %llu wrong, %llu texels changed by copies",
                  addr, w, h, over.size(), bad, (unsigned long long)v.patch_ok, (unsigned long long)v.patch_bad, (unsigned long long)v.patch_texels);
      begin_cmd();
    }
    if (in_render) begin_rendering();
    ++v.frame;  // as after a wait: textures looked up from here on are checked again
    t.frame = v.frame;
    t.epoch = v.tex_epoch;
    ++v.n_patched;
  }
  const uint64_t skey = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24;
  if (auto it = t.desc.find(skey); it != t.desc.end()) return it->second;
  const uint32_t idx = alloc_desc();
  if (idx == 0xFFFF) return 0xFFFF;
  VkDescriptorImageInfo ii{sampler(mode0, mode1, true), t.im.view, VK_IMAGE_LAYOUT_GENERAL};
  set_desc(idx, ii, t.im);
  t.desc[skey] = idx;
  return idx;
}

uint32_t texture_for_map(uint32_t m) {
  Scoped timer(kTexture);
  const gx::GxState& g = gx::render_state();
  uint32_t mode0 = g.bp[tex_reg(m, 0x80)], mode1 = g.bp[tex_reg(m, 0x84)];
  uint32_t img0 = g.bp[tex_reg(m, 0x88)], img1 = g.bp[tex_reg(m, 0x8C)], img3 = g.bp[tex_reg(m, 0x94)],
           tlutr = g.bp[tex_reg(m, 0x98)];
  const bool fx = soft_fx_draw(g);  // SHSM_SOFT_FX: its anisotropic sampler
  const uint32_t regs[7] = {mode0, mode1, img0, img1, img3, tlutr, uint32_t(fx)};
  if (v.prompts_on) {  // the player changed devices: look the prompt pictures up again
    const int dev = prompts::device();
    if (dev != v.prompt_dev) {
      if (v.prompt_dev >= 0)
        log_write(LogLevel::Info, "prompts: now showing %s icons", prompts::device_name(dev));
      v.prompt_dev = dev;
      ++v.tex_epoch;
    }
    if (const int side = prompts::pull_side(); side != v.prompt_side) v.prompt_side = side, ++v.tex_epoch;
  }
  Vk::TexMemo& mm = v.tex_memo[m];
  auto current = [&](const Vk::TexMemo& e) {
    return e.frame == v.frame && e.epoch == v.tex_epoch && !std::memcmp(e.regs, regs, sizeof regs);
  };
  bool known = v.tex_memo_on && current(mm);
  uint64_t rh = 0;
  for (uint32_t r : regs) rh = (rh ^ r) * 0x9E3779B97F4A7C15ull;
  Vk::TexMemo& tm = v.tex_table[rh >> 54];
  if (!known && v.tex_memo_on && current(tm)) mm = tm, known = true;
  if (known) {
    // What the full lookup would still do for a guest-memory texture: reap a served batch (a reap
    // may change the copy state: then look up in full) and resolve copies the texture overlaps.
    bool hit = true;
    if (v.inflight && v.inflight->done.load(std::memory_order_acquire)) hit = false;
    for (const PendingCopy& p : v.pending) hit &= !(mm.addr < p.dest + p.bytes && p.dest < mm.addr + mm.bytes);
    for (size_t bi = 0; bi < v.batches.size() && hit; ++bi)
      for (const PendingCopy& p : v.batches[bi]->copies) hit &= !(mm.addr < p.dest + p.bytes && p.dest < mm.addr + mm.bytes);
    if (hit) {
      ++v.tex_memo_hits;
      v.map_tex[m] = mm.t;
      return mm.idx;
    }
  }
  ++v.tex_memo_misses;
  mm.frame = ~0ull;
  auto remember = [&](Texture* t, uint32_t addr, uint32_t bytes, uint32_t idx) {
    std::memcpy(mm.regs, regs, sizeof regs);
    mm.frame = v.frame;
    mm.epoch = v.tex_epoch;
    mm.addr = addr;
    mm.bytes = bytes;
    mm.t = t;
    mm.idx = idx;
    tm = mm;
    return idx;
  };
  if (img1 & (1u << 21)) {
    log_once(0x7E100000ull, LogLevel::Warn, "renderer: texture preloaded in TMEM (map %u) not drawn yet", m);
    return 0xFFFF;
  }
  uint32_t w = (img0 & 0x3FF) + 1, h = ((img0 >> 10) & 0x3FF) + 1, fmt = (img0 >> 20) & 0xF;
  uint32_t addr = (img3 & 0xFFFFFF) << 5;
  uint32_t levels = 1;
  if ((mode0 >> 5) & 3) {
    levels = ((mode1 >> 8) & 0xFF) / 16 + 1;
    uint32_t maxl = 1;
    for (uint32_t s = std::max(w, h); s > 1; s >>= 1) ++maxl;
    levels = std::min(levels, maxl);
  }
  bool pal = fmt == kC4 || fmt == kC8 || fmt == kC14X2;
  uint32_t tlut_off = (tlutr & 0x3FF) << 9, tlut_fmt = (tlutr >> 10) & 3;
  uint32_t tlut_n = fmt == kC4 ? 16 : fmt == kC8 ? 256 : 16384;
  const uint8_t* tlut = gx::render_tmem() + std::min<uint32_t>(tlut_off, gx::kTmemSize - 2 * 16384);
  uint64_t key = uint64_t(addr) | uint64_t(fmt) << 32 | uint64_t(w) << 36 | uint64_t(h) << 46 | uint64_t(levels) << 56;
  const uint64_t pal_hash = pal ? palette_hash(tlut, 2 * tlut_n) ^ (uint64_t(tlut_fmt) << 62) : 0;
  key ^= pal_hash;
  v.map_tex[m] = nullptr;
  uint32_t bytes = 0;
  {
    uint32_t lw = w, lh = h;
    for (uint32_t l = 0; l < levels; ++l) {
      bytes += level_bytes(fmt, lw, lh);
      lw = std::max(1u, lw / 2);
      lh = std::max(1u, lh / 2);
    }
  }
  bool patch = false;
  if (v.gpu_tex)
    if (CopyTex* ct = copy_for_texture(addr, w, h, fmt, levels, pal, bytes, &patch)) {
      v.tex_copy = true;
      const uint32_t r = copy_texture_desc(*ct, fmt, mode0, mode1, addr, pal ? tlut : nullptr, tlut_fmt, pal_hash);
      float ox = 0, oy = 0;
      if (v.scale > 1 && map_offset_tap(g, m, ox, oy)) {
        ct->tapped_frame = v.xfb_copies;
        log_once(0x7E200000ull ^ (uint64_t(addr) << 20) ^ (uint64_t(w) << 8) ^ h, LogLevel::Info,
                 "renderer: a filter taps the copy @%08X %ux%u (texgen offset %.4f, %.4f), %s", addr, w, h, ox, oy,
                 v.filter_native ? "its copies made at native size from now on (SHSM_FILTER_NATIVE=1)"
                 : v.last_copy_hi ? "at the internal resolution: it may show ghost copies (SHSM_FILTER_NATIVE=1 helps)"
                                  : "at native size");
      }
      return r;
    }
  const uint8_t* src = gx::hooks().mem(addr);
  if (patch) return patched_texture(addr, w, h, bytes, mode0, mode1);
  Texture& t = v.textures[key];
  if (!t.im.img) {
    t.w = w;
    t.h = h;
    t.levels = levels;
    t.im = make_image(w, h, levels, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT);
    for (uint32_t l = 0; l < levels; ++l) t.bytes += uint64_t(std::max(1u, w >> l)) * std::max(1u, h >> l) * 4;
    v.tex_bytes += t.bytes;
    ++v.stats.textures_created;
  }
  t.used = v.xfb_copies;  // (the memo above only answers within a frame this has run in)
  if (t.checked != v.frame) {
    const uint64_t q0 = __rdtsc();
    const uint64_t quick = quick_hash(src, bytes);
    const bool changed = quick != t.quick || t.checked == ~0ull;
    const uint64_t hh = changed ? hash64(src, bytes) : t.hash;
    t.quick = quick;
    const uint64_t q1 = __rdtsc();
    v.tex_hash_s += double(q1 - q0);  // TSC ticks until the 5 s line converts them
    v.tex_hash_bytes += bytes;
    ++v.tex_hashes;
    if (changed) {
      t.hash = hh;
      if (v.prompts_on) {
        t.prompt = prompts::kind_of(hh, fmt, w, h, levels);
        if (t.prompt >= 0)
          log_once(0x7E900000ull | uint64_t(t.prompt), LogLevel::Info, "prompts: Wii picture %s at 0x%08X (%ux%u, format %u) replaced",
                   prompts::kind_name(t.prompt), addr, w, h, fmt);
      }
      t.hd = -1;
      if (v.hd_on && hdtex::may_match(fmt, w, h))
        t.hd = hdtex::find(hd::texture_key(src, level_bytes(fmt, w, h), fmt, tlut), fmt, w, h);
      upload_texture(t, fmt, src, tlut, tlut_fmt);
      v.tex_upload_s += double(__rdtsc() - q1);
      v.tex_upload_bytes += bytes;
      ++v.tex_uploads;
    }
    t.checked = v.frame;
  }
  t.mat_key = t.hash ^ pal_hash;
  t.fmt = fmt;
  v.map_tex[m] = &t;
  if (const int kind = v.prompts_on && t.prompt >= 0 ? prompts::now(t.prompt, v.prompt_dev, v.prompt_side) : -1; kind >= 0) {
    const uint32_t idx = prompt_desc(kind, v.prompt_dev, mode0, mode1);
    if (idx != 0xFFFF) return remember(&t, addr, bytes, idx);
  }
  const bool fx_s = fx && levels > 1;  // only mipmapped lookups have a footprint to filter
  if (v.hd_on && t.hd >= 0)
    if (const uint32_t idx = hd_desc(t.hd, mode0, mode1, fx_s); idx != 0xFFFF) return remember(&t, addr, bytes, idx);
  uint64_t skey = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24 | uint64_t(fx_s) << 48;
  auto d = t.desc.find(skey);
  if (d != t.desc.end()) return remember(&t, addr, bytes, d->second);
  const uint32_t idx = alloc_desc();
  if (idx == 0xFFFF) return 0xFFFF;
  VkDescriptorImageInfo ii{sampler(mode0, mode1, true, fx_s), t.im.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
  set_desc(idx, ii, t.im);
  t.desc[skey] = idx;
  return remember(&t, addr, bytes, idx);
}

// ---- pipelines --------------------------------------------------------------------------------
VkBlendFactor src_factor(uint32_t f) {
  static const VkBlendFactor t[8] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_DST_COLOR,
                                     VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
  return t[f & 7];
}
VkBlendFactor dst_factor(uint32_t f) {
  static const VkBlendFactor t[8] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
                                     VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA,
                                     VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA};
  return t[f & 7];
}

// key: topology (2 bits), blend register bits that matter, EFB has alpha (RGBA6); ray tracing:
// the normals target is bound (gbuf), and this draw writes it (normals)
// Blend (BP 0x41) whose factors read the source alpha (GX factor codes 4 / 5); subtract ignores them.
bool blend_reads_src_alpha(uint32_t blend) {
  const uint32_t s = (blend >> 8) & 7, d = (blend >> 5) & 7;
  return (blend & 1) && !((blend >> 11) & 1) && (s == 4 || s == 5 || d == 4 || d == 5);
}

// dst_alpha: destination alpha on for this draw (the EFB alpha is the shader's constant, not blended).
constexpr uint32_t kSpecPixel = 75, kSpecVertex = 13;  // gx_uber.frag constant ids 0-74, gx_uber.vert 75-87
constexpr uint32_t kSpecWords = kSpecPixel + kSpecVertex;

uint64_t pipeline_key(uint32_t topo, uint32_t blend, bool efb_alpha, bool gbuf, bool normals, bool dst_alpha) {
  return uint64_t(topo) | uint64_t(blend & 0xFFFF) << 2 | uint64_t(efb_alpha) << 18 | uint64_t(gbuf) << 19 |
         uint64_t(gbuf && normals) << 20 | uint64_t(dst_alpha) << 21;
}

// Any thread. spec: kSpecWords constants for gx_uber.frag and gx_uber.vert, or null for the general shader.
std::atomic<uint64_t> g_spec_us{0}, g_spec_max_us{0};  // time the driver took for specialised pipelines
VkPipeline make_pipeline(uint64_t key, const uint32_t* spec) {
  const uint32_t topo = key & 3, blend = uint32_t(key >> 2) & 0xFFFF;
  const bool efb_alpha = (key >> 18) & 1, gbuf = (key >> 19) & 1, normals = (key >> 20) & 1, dst_alpha = (key >> 21) & 1;

  VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                           {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
  st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
  st[0].module = gbuf ? v.vs_g : v.vs;
  st[0].pName = "main";
  st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  const bool dual = dst_alpha && !gbuf && blend_reads_src_alpha(blend);
  st[1].module = gbuf ? v.fs_g : dual ? v.fs_dual : v.fs;
  st[1].pName = "main";
  VkSpecializationMapEntry me[kSpecWords];
  VkSpecializationInfo si{kSpecWords, me, kSpecWords * 4, spec};
  for (uint32_t i = 0; i < kSpecWords; ++i) me[i] = {i, i * 4, 4};
  if (spec) st[0].pSpecializationInfo = st[1].pSpecializationInfo = &si;

  VkVertexInputBindingDescription bind{0, sizeof(HostVertex), VK_VERTEX_INPUT_RATE_VERTEX};
  VkVertexInputAttributeDescription at[11] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, pos)},
      {1, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, nrm)},
      {2, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, bin)},
      {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offsetof(HostVertex, tan)},
      {4, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(HostVertex, col0)},
      {5, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(HostVertex, col1)},
      {6, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 0},
      {7, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 16},
      {8, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 32},
      {9, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(HostVertex, tc) + 48},
      {10, 0, VK_FORMAT_R32G32B32_UINT, offsetof(HostVertex, mtx)},
  };
  VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vi.vertexBindingDescriptionCount = 1;
  vi.pVertexBindingDescriptions = &bind;
  vi.vertexAttributeDescriptionCount = 11;
  vi.pVertexAttributeDescriptions = at;
  VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  ia.topology = topo == 0 ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                             : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
  VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  vp.viewportCount = 1;
  vp.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  rs.polygonMode = VK_POLYGON_MODE_FILL;
  rs.lineWidth = 1.0f;
  rs.depthClampEnable = VK_FALSE;
  VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  VkPipelineColorBlendAttachmentState cb{};
  bool blend_on = blend & 1, logic_on = (blend >> 1) & 1;
  cb.colorWriteMask = ((blend >> 3) & 1 ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT) : 0) |
                      ((blend >> 4) & 1 && efb_alpha ? VK_COLOR_COMPONENT_A_BIT : 0);
  if (blend_on) {
    bool sub = (blend >> 11) & 1;
    // Without EFB alpha (RGB8, RGB565) destination alpha reads as 1.
    auto no_dst_a = [&](VkBlendFactor f) {
      if (efb_alpha) return f;
      return f == VK_BLEND_FACTOR_DST_ALPHA ? VK_BLEND_FACTOR_ONE
             : f == VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA ? VK_BLEND_FACTOR_ZERO : f;
    };
    cb.blendEnable = VK_TRUE;
    cb.srcColorBlendFactor = cb.srcAlphaBlendFactor = sub ? VK_BLEND_FACTOR_ONE : no_dst_a(src_factor((blend >> 8) & 7));
    cb.dstColorBlendFactor = cb.dstAlphaBlendFactor = sub ? VK_BLEND_FACTOR_ONE : no_dst_a(dst_factor((blend >> 5) & 7));
    cb.colorBlendOp = cb.alphaBlendOp = sub ? VK_BLEND_OP_REVERSE_SUBTRACT : VK_BLEND_OP_ADD;
    if (dst_alpha) {  // the colour blends with the TEV alpha (second source); the EFB alpha takes the constant
      auto src1 = [](VkBlendFactor f) {
        return f == VK_BLEND_FACTOR_SRC_ALPHA ? VK_BLEND_FACTOR_SRC1_ALPHA
               : f == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA ? VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA : f;
      };
      if (dual) cb.srcColorBlendFactor = src1(cb.srcColorBlendFactor), cb.dstColorBlendFactor = src1(cb.dstColorBlendFactor);
      cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
      cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
      cb.alphaBlendOp = VK_BLEND_OP_ADD;
    }
    // One / zero, the game's usual way to draw without blending: said so, the graphics card need not read the target.
    if (cb.srcColorBlendFactor == VK_BLEND_FACTOR_ONE && cb.dstColorBlendFactor == VK_BLEND_FACTOR_ZERO &&
        cb.srcAlphaBlendFactor == VK_BLEND_FACTOR_ONE && cb.dstAlphaBlendFactor == VK_BLEND_FACTOR_ZERO &&
        cb.colorBlendOp == VK_BLEND_OP_ADD)
      cb.blendEnable = VK_FALSE;
  } else if (logic_on && ((blend >> 12) & 15) != 3) {
    log_once(0x7E300000ull | ((blend >> 12) & 15), LogLevel::Warn, "renderer: logic op %u drawn as copy",
             (blend >> 12) & 15);
  }
  VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  // normals (and the shadows' share target): never blended, written by opaque draws only
  VkPipelineColorBlendAttachmentState cbn[4] = {cb, {}, {}, {}};
  if (normals)
    cbn[1].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
  if (normals && v.rt_share) cbn[2].colorWriteMask = cbn[1].colorWriteMask;
  if (normals && v.rt_mat) cbn[3].colorWriteMask = cbn[1].colorWriteMask;
  cbs.attachmentCount = gbuf ? (v.rt_mat ? 4 : 3) : 1;
  cbs.pAttachments = cbn;
  VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
                          VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                          VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                          VK_DYNAMIC_STATE_LINE_WIDTH};
  VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dy.dynamicStateCount = uint32_t(std::size(dyn)) - (v.line_width && topo == 1 ? 0 : 1);  // SHSM_LINE_WIDTH: lines
  dy.pDynamicStates = dyn;
  VkFormat cf[4] = {VK_FORMAT_R8G8B8A8_UNORM, rt::kNormalsFormat, rt::kShareFormat, rt::kMatFormat};
  VkPipelineRenderingCreateInfo pr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  pr.colorAttachmentCount = gbuf ? (v.rt_mat ? 4 : 3) : 1;
  pr.pColorAttachmentFormats = cf;
  pr.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
  VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  ci.pNext = &pr;
  ci.stageCount = 2;
  ci.pStages = st;
  ci.pVertexInputState = &vi;
  ci.pInputAssemblyState = &ia;
  ci.pViewportState = &vp;
  ci.pRasterizationState = &rs;
  ci.pMultisampleState = &ms;
  ci.pDepthStencilState = &ds;
  ci.pColorBlendState = &cbs;
  ci.pDynamicState = &dy;
  ci.layout = v.layout;
  VkPipeline p;
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  VKCHECK(vkCreateGraphicsPipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
  QueryPerformanceCounter(&t1);
  if (spec) {
    const uint64_t us = uint64_t(t1.QuadPart - t0.QuadPart) * 1000000 / uint64_t(g_qpf.QuadPart);
    g_spec_us += us;
    if (us > g_spec_max_us) g_spec_max_us = us;
  }
  return p;
}

VkPipeline pipeline(uint64_t key) {
  auto it = v.pipelines.find(key);
  if (it != v.pipelines.end()) return it->second;
  VkPipeline p = make_pipeline(key, nullptr);
  v.pipelines[key] = p;
  ++v.stats.pipelines;
  return p;
}

// ---- specialised pipelines (SHSM_SPEC: 1 in the background, sync at the first draw, 0 off) -------------
// One pipeline per set of register values that choose what the pixel shader does. Until a background thread has
// compiled it the draw uses the general shader, whose picture is the same. The sets a player's run used are kept
// in <user>/cache/shaders.bin (register values of this PC's run only) and compiled again at the next start.
struct SpecEntry {
  uint64_t key = 0;
  uint32_t words[kSpecWords] = {};
  std::atomic<VkPipeline> pipe{VK_NULL_HANDLE};
};
struct SpecState {
  int mode = 1;
  bool unit = false;   // coordinates whose third part is 1 are not divided by it: spec_init
  bool vertex = true;  // SHSM_SPEC_VERTEX=0: the general vertex shader (dev)
  std::unordered_map<uint64_t, std::unique_ptr<SpecEntry>> table;
  std::deque<SpecEntry*> queue;
  std::mutex mu;
  std::condition_variable cv;
  std::vector<std::thread> workers;
  bool stop = false;
  std::atomic<uint32_t> built{0};
  FILE* list = nullptr;
  uint64_t general = 0, special = 0;  // draws
} g_spec;
constexpr uint32_t kSpecMagic = 0x53500001u + kSpecWords * 256;

// 1 + the first stage whose texture is not of its coordinate's size (effects that give texels, HD textures), 0: none.
// scale: the coordinate's size / the texture's, worked out here once instead of at every pixel.
uint32_t scaled_stage(const uint32_t* bp, const uint32_t* tex, float* scale) {
  const uint32_t stages = ((bp[0] >> 10) & 15) + 1;
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), t = tex[ord & 7], c = ord >> 3 & 7;
    if (!(ord & 0x40) || (t & 0xFFFF) == 0xFFFF) continue;
    const auto& z = v.desc_size[t & 0xFFFF];
    const uint32_t sx = std::max(1u, t >> 16 & 0xFF), sy = t >> 24 ? t >> 24 : sx;
    const uint32_t w = z.w / sx, h = z.h / sy, cw = (bp[0x30 + 2 * c] & 0xFFFF) + 1, ch = (bp[0x31 + 2 * c] & 0xFFFF) + 1;
    if (!w || !h || (w == cw && h == ch)) continue;
    if (scale) scale[0] = float(cw) / float(w), scale[1] = float(ch) / float(h);
    return s + 1;
  }
  return 0;
}

void spec_words(const uint32_t* bp, const uint32_t* tex, uint32_t shadow, uint32_t* w) {
  std::memset(w, 0, kSpecWords * 4);
  const uint32_t stages = ((bp[0] >> 10) & 15) + 1, nind = std::min((bp[0] >> 16) & 7u, 4u);
  w[0] = 1;
  w[1] = bp[0] & 0x73C00;
  uint32_t maps = 0;
  for (uint32_t s = 0; s < stages; ++s) {
    w[2 + s] = bp[0x10 + s] & 0xFFFFFF;
    const uint32_t ord = (bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0)) & 0x3FF;
    w[21 + s / 2] |= ord << ((s & 1) ? 12 : 0);
    if (ord & 0x40) maps |= 1u << (ord & 7);
    w[29 + 2 * s] = bp[0xC0 + 2 * s] & 0xFFFFFF;
    w[30 + 2 * s] = bp[0xC1 + 2 * s] & 0xFFFFFF;
    w[61 + s / 2] |= bp[0xF6 + s / 2] & ((s & 1) ? 0xFFC000u : 0x3FF0u);
  }
  for (uint32_t i = 0; i < 8; ++i) w[61 + i] |= bp[0xF6 + i] & 15;  // the swap tables
  if (nind) {
    w[18] = bp[0x25] & 0xFFFF;
    w[19] = nind > 2 ? bp[0x26] & 0xFFFF : 0;
    w[20] = bp[0x27] & ((1u << (6 * nind)) - 1);
    for (uint32_t i = 0; i < nind; ++i) maps |= 1u << ((bp[0x27] >> (6 * i)) & 7);
  }
  if (((bp[0xF1] >> 21) & 7) >= 2) w[69] = bp[0xF1] & 0xF00000;
  w[70] = bp[0xF3] & 0xFF0000;
  if (bp[0xF5] & 0xC) w[71] = bp[0xF5] & 15;
  w[72] = (bp[0x43] & 7) | shadow << 8;
  for (uint32_t m = 0; m < 8; ++m)
    if ((maps >> m & 1) && (tex[m] & 0xFFFF) != 0xFFFF) w[73] |= 1u << m;
  // The coordinate's size (BP 0x30 / 0x31 + 2 * coord) against the texture's, as the shader would compare them: nearly
  // always the same, and asking for a texture's size costs about as much as reading it.
  auto same_size = [&](uint32_t m, uint32_t coord) {
    if (!(w[73] >> m & 1)) return false;
    const auto& z = v.desc_size[tex[m] & 0xFFFF];
    const uint32_t sx = std::max(1u, tex[m] >> 16 & 0xFF), sy = tex[m] >> 24 ? tex[m] >> 24 : sx;
    return z.w && z.w / sx == (bp[0x30 + 2 * coord] & 0xFFFF) + 1 && z.h / sy == (bp[0x31 + 2 * coord] & 0xFFFF) + 1;
  };
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
    if ((ord & 0x40) && same_size(ord & 7, ord >> 3 & 7)) w[74] |= 1u << s;
  }
  w[74] |= scaled_stage(bp, tex, nullptr) << 24;
  for (uint32_t i = 0; i < nind; ++i) {
    const uint32_t r = bp[0x27] >> (6 * i);
    if (same_size(r & 7, r >> 3 & 7)) w[74] |= 0x10000u << i;
  }
  static const uint32_t salt = [] {  // SHSM_SPEC_SALT=n: past the driver's own cache, to time first compiles
    const char* e = std::getenv("SHSM_SPEC_SALT");
    return e ? uint32_t(std::atoi(e)) << 8 : 0u;
  }();
  w[73] |= salt;
}

// The vertex shader's part, words 75-87 (gx_uber.vert VP_*). bp: which coordinates and colours the pixel shader reads.
// flags: load_vertices; mtx: the matrix indices of one of the draw's vertices (0xFF: not in the vertices).
void spec_vertex_words(const uint32_t* bp, const uint32_t* xf, uint32_t flags, const uint32_t* mtx, uint32_t* w) {
  std::memset(w, 0, kSpecVertex * 4);
  if (!g_spec.vertex) return;
  const uint32_t stages = ((bp[0] >> 10) & 15) + 1, nind = std::min((bp[0] >> 16) & 7u, 4u);
  uint32_t coords = 0, colours = 0;
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
    if ((ord & 0x40) || nind || (bp[0x10 + s] & 0xFFFFFF)) coords |= 1u << (ord >> 3 & 7);
    if ((ord >> 7 & 7) < 2) colours |= 1u << (ord >> 7 & 7);
  }
  for (uint32_t i = 0; i < nind; ++i) coords |= 1u << (bp[0x27] >> (6 * i + 3) & 7);
  const uint32_t ngen = std::min(xf[0x103F], 8u);
  coords &= (1u << ngen) - 1;
  const bool post = xf[0x1012] & 1;
  uint32_t slots = 1;  // whose matrix index matters: the position's, and the used coordinates'
  for (uint32_t i = 0; i < ngen; ++i) {
    if (!(coords >> i & 1)) continue;
    const uint32_t g = xf[0x1040 + i], type = g >> 4 & 7;
    w[5 + i] = (g & 0xFF6) | (post ? (xf[0x1050 + i] & 0x100) << 8 : 0);
    if (type == 2) colours |= 1;
    else if (type == 3) colours |= 2;
    else slots |= 2u << i;
    // Bit 17: the third component comes out as 1 (nearly always, though the game leaves the post matrices on).
    auto row = [&](uint32_t a) { return reinterpret_cast<const float*>(xf + a); };
    auto one = [](const float* r, bool z_is_one) { return r[0] == 0.0f && r[1] == 0.0f && r[2] + r[3] == 1.0f && (r[2] == 0.0f || (z_is_one && r[3] == 0.0f)); };
    const uint32_t src = g >> 7 & 31;
    const bool own = (mtx[(1 + i) / 4] >> (8 * ((1 + i) % 4)) & 0xFF) != 0xFF;
    const uint32_t mi = (i < 4 ? xf[0x1018] >> (6 * i + 6) : xf[0x1019] >> (6 * i - 24)) & 63;
    bool unit = type == 2 || type == 3 || !(g & 2) || (!own && one(row(mi * 4 + 8), src == 2 || src >= 5));
    if (post) unit = unit && !(xf[0x1050 + i] & 0x100) && one(row(0x500 + (xf[0x1050 + i] & 63) * 4 + 8), true);
    w[5 + i] |= uint32_t(unit && g_spec.unit) << 17;
  }
  uint32_t per_vertex = 0;
  for (uint32_t i = 0; i < 9; ++i)
    if ((slots >> i & 1) && (mtx[i / 4] >> (8 * (i % 4)) & 0xFF) != 0xFF) per_vertex |= 1u << i;
  if (colours & 1) w[1] = xf[0x100E] & 0x7FFF, w[3] = xf[0x1010] & 0x7FFF;
  if (colours & 2) w[2] = xf[0x100F] & 0x7FFF, w[4] = xf[0x1011] & 0x7FFF;
  w[0] = 1 | (xf[0x1026] ? 2 : 0) | (post ? 4 : 0) | (flags & 15) << 4 | coords << 8 | colours << 16 | per_vertex << 20;
}

uint64_t spec_hash(uint64_t key, const uint32_t* w) {
  uint64_t h = key * 0x9E3779B97F4A7C15ull ^ 0xD6E8FEB86659FD93ull;
  for (uint32_t i = 0; i < kSpecWords; i += 2) {
    h = (h ^ (uint64_t(w[i]) | uint64_t(i + 1 < kSpecWords ? w[i + 1] : 0) << 32)) * 0x9FB21C651E98DF25ull;
    h ^= h >> 32;
  }
  return h;
}

SpecEntry* spec_add(uint64_t h, uint64_t key, const uint32_t* w, bool remember) {
  auto e = std::make_unique<SpecEntry>();
  e->key = key;
  std::memcpy(e->words, w, sizeof e->words);
  SpecEntry* p = e.get();
  g_spec.table[h] = std::move(e);
  if (remember && g_spec.list) {
    std::fwrite(&key, 8, 1, g_spec.list);
    std::fwrite(w, 4, kSpecWords, g_spec.list);
    std::fflush(g_spec.list);
  }
  if (g_spec.mode == 2) {
    p->pipe = make_pipeline(key, p->words);
    ++g_spec.built;
  } else {
    std::lock_guard<std::mutex> lk(g_spec.mu);
    if (remember) g_spec.queue.push_front(p);  // needed now: before the ones from earlier runs
    else g_spec.queue.push_back(p);
    g_spec.cv.notify_one();
  }
  return p;
}

VkPipeline draw_pipeline(uint64_t key, const uint32_t* bp, const uint32_t* tex, uint32_t shadow, const uint32_t* vertex) {
  if (g_spec.mode) {
    uint32_t w[kSpecWords];
    spec_words(bp, tex, shadow, w);
    std::memcpy(w + kSpecPixel, vertex, kSpecVertex * 4);
    const uint64_t h = spec_hash(key, w);
    auto it = g_spec.table.find(h);
    SpecEntry* e = it != g_spec.table.end() ? it->second.get() : spec_add(h, key, w, true);
    if (VkPipeline p = e->pipe.load(std::memory_order_acquire)) {
      ++g_spec.special;
      return p;
    }
  }
  ++g_spec.general;
  return pipeline(key);
}

void spec_init() {
  if (const char* e = std::getenv("SHSM_SPEC")) g_spec.mode = !std::strcmp(e, "sync") ? 2 : std::atoi(e) != 0;
  if (const char* e = std::getenv("SHSM_SPEC_VERTEX")) g_spec.vertex = *e != '0';
  // On AMD's cards an interpolated 1 is exactly 1. NVIDIA's give a value next to it, and the division takes the same error
  // out of the other two parts: without it a few pixels of a picture change by a level.
  VkPhysicalDeviceProperties pp;
  vkGetPhysicalDeviceProperties(v.phys, &pp);
  g_spec.unit = pp.vendorID == 0x1002;
  if (!g_spec.mode) return;
  const char* dir = std::getenv("SHSM_SHADER_CACHE");  // the folder; the launcher of the game sets it
  if (g_spec.mode == 1 && dir && *dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::string path = std::string(dir) + "/shaders.bin";
    std::vector<uint8_t> d;
    if (FILE* f = std::fopen(path.c_str(), "rb")) {
      uint8_t b[4096];
      for (size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) d.insert(d.end(), b, b + n);
      std::fclose(f);
    }
    constexpr size_t kRec = 8 + kSpecWords * 4;
    uint32_t magic = 0;
    if (d.size() >= 4) std::memcpy(&magic, d.data(), 4);
    const bool keep = magic == kSpecMagic && (d.size() - 4) % kRec == 0;
    g_spec.list = std::fopen(path.c_str(), keep ? "ab" : "wb");
    if (g_spec.list && !keep) std::fwrite(&kSpecMagic, 4, 1, g_spec.list), std::fflush(g_spec.list);
    if (keep)
      for (size_t o = 4; o + kRec <= d.size() && g_spec.table.size() < 8192; o += kRec) {
        uint64_t key;
        uint32_t w[kSpecWords];
        std::memcpy(&key, d.data() + o, 8);
        std::memcpy(w, d.data() + o + 8, sizeof w);
        // only sets this run can use: no ray-tracing targets or second blend source that are off
        if ((key >> 22) || (key & 3) == 3 || (((key >> 19) & 1) && !v.fs_g) || (((key >> 21) & 1) && !v.fs_dual) || w[0] != 1) continue;
        const uint64_t h = spec_hash(key, w);
        if (!g_spec.table.count(h)) spec_add(h, key, w, false);
      }
    log_write(LogLevel::Info, "renderer: %zu specialised shaders known from earlier runs", g_spec.table.size());
  }
  if (g_spec.mode == 1) {
    const unsigned n = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
    for (unsigned i = 0; i < n; ++i)
      g_spec.workers.emplace_back([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        for (;;) {
          SpecEntry* e;
          {
            std::unique_lock<std::mutex> lk(g_spec.mu);
            g_spec.cv.wait(lk, [] { return g_spec.stop || !g_spec.queue.empty(); });
            if (g_spec.stop) return;
            e = g_spec.queue.front();
            g_spec.queue.pop_front();
          }
          e->pipe.store(make_pipeline(e->key, e->words), std::memory_order_release);
          ++g_spec.built;
        }
      });
  }
}

void spec_shutdown() {
  {
    std::lock_guard<std::mutex> lk(g_spec.mu);
    g_spec.stop = true;
  }
  g_spec.cv.notify_all();
  for (auto& t : g_spec.workers) t.join();
  g_spec.workers.clear();
  if (g_spec.list) std::fclose(g_spec.list);
  g_spec.list = nullptr;
}

// ---- draws -------------------------------------------------------------------------------------
// Writes the indices of a primitive to `o` (in order, up to two more words than it returns, never above 3 * n).
uint32_t put_indices(uint8_t prim, uint32_t base, uint32_t n, uint32_t* const start) {
  uint32_t* o = start;
  auto six = [&](uint32_t at, __m256i shape) {  // two triangles
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(o), _mm256_add_epi32(_mm256_set1_epi32(int32_t(at)), shape));
    o += 6;
  };
  auto put = [&](uint32_t a, uint32_t b, uint32_t c) { o[0] = a, o[1] = b, o[2] = c, o += 3; };
  switch (prim) {
    case 0x80: case 0x88:  // quads
      for (uint32_t i = 0; i + 3 < n; i += 4) six(base + i, _mm256_setr_epi32(0, 1, 2, 0, 2, 3, 0, 0));
      break;
    case 0x90:
      for (uint32_t i = 0; i + 2 < n; i += 3) put(base + i, base + i + 1, base + i + 2);
      break;
    case 0x98: {  // strip: keep the winding of the first triangle
      uint32_t i = 0;
      for (; i + 3 < n; i += 2) six(base + i, _mm256_setr_epi32(0, 1, 2, 2, 1, 3, 0, 0));
      if (i + 2 < n) put(base + i, base + i + 1, base + i + 2);
      break;
    }
    case 0xA0:
      for (uint32_t i = 1; i + 1 < n; ++i) put(base, base + i, base + i + 1);
      break;
    case 0xA8:
      for (uint32_t i = 0; i + 1 < n; i += 2) *o++ = base + i, *o++ = base + i + 1;
      break;
    case 0xB0:
      for (uint32_t i = 0; i + 1 < n; ++i) *o++ = base + i, *o++ = base + i + 1;
      break;
    default:
      for (uint32_t i = 0; i < n; ++i) *o++ = base + i;
      break;
  }
  return uint32_t(o - start);
}
uint32_t topology(uint8_t prim) { return prim < 0xA8 ? 0 : prim < 0xB8 ? 1 : 2; }

struct Push {
  uint32_t xf_base, flags, efb_w, efb_h;
  uint32_t tex[8];
  uint32_t rt_light;  // gx_common.glsl
  uint32_t rt_mat;    // gx_common.glsl
  uint32_t col[2];
  float su_scale[2];
};

// The registers as the pixel shader calculates with them (gx_common.glsl regf). GX register facts: YAGCD.
void reg_floats(const gx::GxState& g, float* o) {
  auto pair = [](uint32_t lo, uint32_t hi, int32_t* c) {  // R, G, B, A: signed 11 bits each
    const uint32_t f[4] = {lo, hi >> 12, hi, lo >> 12};
    for (int i = 0; i < 4; ++i) c[i] = int32_t(f[i] << 21) >> 21;
  };
  for (uint32_t r = 0; r < 4; ++r) {
    int32_t q[4], k[4];
    pair(g.bp[0xE0 + 2 * r], g.bp[0xE1 + 2 * r], q);
    pair(g.konst[2 * r], g.konst[2 * r + 1], k);
    for (uint32_t i = 0; i < 4; ++i) {
      const int32_t ql = q[i] & 255, kl = k[i] & 255;
      o[4 * r + i] = float(q[i]);
      o[16 + 4 * r + i] = float(ql);
      o[32 + 4 * r + i] = float(ql + (ql >> 7));
      o[48 + 4 * r + i] = float(kl);
      o[64 + 4 * r + i] = float(kl + (kl >> 7));
    }
  }
  const uint32_t fc = g.bp[0xF2], a = g.bp[0xEE] << 12, k = (g.bp[0xF1] & 0xFFFFF) << 12;
  o[80] = float(fc >> 16 & 255), o[81] = float(fc >> 8 & 255), o[82] = float(fc & 255), o[83] = 0.0f;
  std::memcpy(&o[84], &a, 4);
  o[84] *= 16777216.0f;
  std::memcpy(&o[85], &k, 4);
  o[86] = float(g.bp[0xEF] & 0xFFFFFF);
  o[87] = std::ldexp(1.0f, -int(g.bp[0xF0] & 31));
}

// A draw with one colour all over: colour channel ch without lighting, its material from the register, or (quad) from
// vertices that all have the same. Red in the low byte.
bool one_colour(const gx::GxState& g, uint32_t flags, uint32_t ch, const std::vector<HostVertex>& verts, bool quad, uint32_t* out, bool* from_vertices) {
  const uint32_t rgb = g.xf[0x100E + ch], a = g.xf[0x1010 + ch];
  if ((rgb | a) & 2) return false;
  uint32_t vc = 0xFFFFFFFFu;
  if (((rgb | a) & 1) && (flags & (ch ? kHasCol1 : kHasCol0))) {
    if (!quad) return false;
    vc = ch ? verts[0].col1 : verts[0].col0;
    for (const HostVertex& t : verts)
      if ((ch ? t.col1 : t.col0) != vc) return false;
    *from_vertices = true;
  }
  const uint32_t m = _byteswap_ulong(g.xf[0x100C + ch]);
  *out = ((rgb & 1 ? vc : m) & 0xFFFFFF) | ((a & 1 ? vc : m) & 0xFF000000);
  return true;
}

// A flat quad that covers a good part of the picture: these are drawn alone (no later draw joins them, extend_draw).
bool large_quad(const gx::GxState& g, const gx::Draw& d, const std::vector<HostVertex>& verts) {
  if ((d.primitive & 0xF8) != 0x80 || d.count != 4 || g.xf[0x1026] != 1 || (verts[0].mtx[0] & 0xFF) != 0xFF) return false;
  auto f = [&](uint32_t a) {
    float x;
    std::memcpy(&x, &g.xf[a], 4);
    return x;
  };
  const uint32_t m = (g.xf[0x1018] & 63) * 4;
  const float* p = verts[0].pos;
  const float* q = verts[2].pos;
  auto side = [&](uint32_t row) {
    return std::fabs(f(m + row) * (q[0] - p[0]) + f(m + row + 1) * (q[1] - p[1]) + f(m + row + 2) * (q[2] - p[2]));
  };
  return side(0) * std::fabs(f(0x1020) * f(0x101A)) * side(4) * std::fabs(f(0x1022) * f(0x101B)) >= 160.0f * 120.0f;
}

// ---- ray tracing: the world pass (gpu/rt.h) -----------------------------------------------------
// The world pass is over, or has reached its first blended draw: the scene is complete and every
// opaque pixel has its normal. The AO goes in here, before anything blended is drawn.
void world_end() {
  v.world = 2;
  if (!v.gbuf) return;
  end_rendering();
  v.gbuf = false;
  if (!v.world_opaque) return;
  // A frame in flight (Vk::defer) still reads the scene buffers its passes were recorded with:
  // it has to leave the GPU before this frame's first pass is copied into them.
  if (v.inflight) settle_frame();
  // More passes in a frame than ray tracing has scene buffers for (two): wait for the GPU.
  if (rt::pass_pending()) flush();
  begin_cmd();
  if (rt::record_ao(v.cmd, v.world_view)) v.native_ok = v.depth_ok = false;
}

// Follows the frame's structure, draw by draw. Returns what the draw is to ray tracing: 0 nothing,
// 1 it writes the normals target, 2 it also is an occluder (its triangles go into the scene).
//   - The world pass starts at the frame's first draw with a perspective projection and a viewport
//     of at least half the EFB (the 32-pixel environment cube faces and the orthographic passes
//     before it do not count), and lasts while projection and viewport stay the same. The
//     first-person weapon is its own pass (another projection, after a depth clear): not part of it.
//     A copy that clears the EFB may be followed by another world pass with the same camera
//     (some levels draw distant things first, copy them to a half-size texture, clear, and
//     then draw the scene): each such pass gets its own scene and trace.
//   - Opaque = triangles, depth write on, colour update on, blending off or blending that replaces
//     (source factor one, destination zero, not subtract: some engines draw their opaque world that way,
//     BP 0x41 = 0x11D). Those with an alpha test that can fail (cut-outs) get normals and AO but do
//     not occlude: the scene has no texture alpha.
//   - A viewport with z range 0 (every pixel at one depth: a sky at the far plane, drawn
//     first with the world's projection) does not start a world pass.
//   - The AO point is the first blended draw without depth write after the opaque ones (the sorted
//     transparent draws and particles follow them), or the end of the pass. "After the opaque
//     ones": at least 90 % of the opaque draws the pass had in the previous frame have been drawn.
//     A level may draw a blended layer after the first few draws (sky), then all the opaque ones.
// BP 0x41 blends: blending on and not the replacing ONE / ZERO add (which is the same as off).
bool blend_mixes(uint32_t b) {
  return (b & 1) && (((b >> 11) & 1) || ((b >> 8) & 7) != 1 || ((b >> 5) & 7) != 0);
}

int world_draw(const gx::GxState& g, bool tri) {
  const bool opaque_tri = tri && (g.bp[0x40] & 0x11) == 0x11 && !blend_mixes(g.bp[0x41]) && ((g.bp[0x41] >> 3) & 1);
  const uint32_t pass = std::min(v.world_pass_i, 4u) - 1;  // of the pass running or just done (unused before the first)
  if (v.world >= 2 && v.world_pass_i && opaque_tri && !std::memcmp(v.world_xf, &g.xf[0x101A], sizeof v.world_xf))
    ++v.world_n[pass];  // opaque draws after the AO point (cut-outs between the transparent ones) count too
  if (v.world == 2 || (v.world == 0 && !rt::enabled())) return 0;
  auto xf = [&](uint32_t a) {
    float x;
    std::memcpy(&x, &g.xf[a], 4);
    return x;
  };
  const bool persp = g.xf[0x1026] == 0;
  if (v.world == 0 || v.world == 3) {
    if (!persp || std::fabs(xf(0x101A)) * 4 < kEfbW || std::fabs(xf(0x101B)) * 4 < kEfbH || xf(0x101C) == 0.0f) return 0;
    // again after a copy that cleared the EFB: only with the same camera (the weapon pass has its own)
    if (v.world == 3 && (std::memcmp(v.world_xf, &g.xf[0x101A], sizeof v.world_xf) || !rt::enabled())) return 0;
    v.world = 1;
    v.world_opaque = false;
    ++v.world_pass_i;
    std::memcpy(v.world_xf, &g.xf[0x101A], sizeof v.world_xf);
    rt::View& w = v.world_view;
    for (int i = 0; i < 6; ++i) w.proj[i] = xf(0x1020 + i);
    const uint32_t so = g.bp[0x59], xoff = (so & 0x3FF) * 2, yoff = ((so >> 10) & 0x3FF) * 2;
    w.wd = xf(0x101A), w.ht = xf(0x101B), w.zr = xf(0x101C), w.fz = xf(0x101F);
    w.xo = xf(0x101D) - float(xoff), w.yo = xf(0x101E) - float(yoff);
    // scissor (as on_draw sets it) within the viewport
    const int32_t sx0 = int32_t((g.bp[0x20] >> 12) & 0x7FF) - int32_t(xoff), sy0 = int32_t(g.bp[0x20] & 0x7FF) - int32_t(yoff);
    const int32_t sx1 = int32_t((g.bp[0x21] >> 12) & 0x7FF) - int32_t(xoff) + 1, sy1 = int32_t(g.bp[0x21] & 0x7FF) - int32_t(yoff) + 1;
    w.rect[0] = std::max(sx0, int32_t(std::floor(w.xo - std::fabs(w.wd))));
    w.rect[1] = std::max(sy0, int32_t(std::floor(w.yo - std::fabs(w.ht))));
    w.rect[2] = std::min(sx1, int32_t(std::ceil(w.xo + std::fabs(w.wd))));
    w.rect[3] = std::min(sy1, int32_t(std::ceil(w.yo + std::fabs(w.ht))));
    rt::scene_begin();
    end_rendering();
    v.gbuf = true;
  } else if (std::memcmp(v.world_xf, &g.xf[0x101A], sizeof v.world_xf) || !persp) {
    world_end();
    return 0;
  }
  const uint32_t z = g.bp[0x40], at = g.bp[0xF3];
  const bool zwrite = (z & 0x11) == 0x11, blended = blend_mixes(g.bp[0x41]);
  const uint32_t cur = std::min(v.world_pass_i, 4u) - 1;
  if (!tri || !zwrite || blended || !((g.bp[0x41] >> 3) & 1)) {
    if (v.world_opaque && blended && !zwrite && v.world_n[cur] * 10 >= v.world_prev_n[cur] * 9) world_end();
    return 0;
  }
  v.world_opaque = true;
  ++v.world_n[cur];
  const uint32_t c0 = (at >> 16) & 7, c1 = (at >> 19) & 7, logic = (at >> 22) & 3;
  const bool always = logic == 0 ? (c0 == 7 && c1 == 7) : logic == 1 ? (c0 == 7 || c1 == 7) : false;
  return always ? 2 : 1;
}

// The draw's TEV stages on the CPU, in floats (gx_uber.frag is the reference; swap tables and the
// compare modes are left out), with one texel value per texture map and one channel colour: what
// the draw makes of its inputs. Reflections use it to shade what a ray hits (rt::Material gain).
void tev_eval(const gx::GxState& g, const float tx[8][4], float ras, float out[3]) {
  auto pair = [](uint32_t lo, uint32_t hi, float* o) {  // gx_uber.frag reg_pair: signed 11 bit
    auto s11 = [](uint32_t x) { return float(int32_t(x << 21) >> 21) * (1.0f / 255.0f); };
    o[0] = s11(lo & 0x7FF), o[3] = s11((lo >> 12) & 0x7FF), o[2] = s11(hi & 0x7FF), o[1] = s11((hi >> 12) & 0x7FF);
  };
  float r[4][4], k[4][4];
  for (uint32_t i = 0; i < 4; ++i) {
    pair(g.bp[0xE0 + 2 * i], g.bp[0xE1 + 2 * i], r[i]);
    pair(g.konst[2 * i], g.konst[2 * i + 1], k[i]);
    for (float& x : k[i]) x = std::clamp(x, 0.0f, 1.0f);
  }
  static const float kFrac[8] = {1.0f, 223 / 255.0f, 191 / 255.0f, 159 / 255.0f, 128 / 255.0f, 96 / 255.0f, 64 / 255.0f, 32 / 255.0f};
  auto op = [](float a, float b, float c, float d, uint32_t bias, bool sub, uint32_t scale, bool clamp) {
    if (bias == 3) return d;  // compare modes
    a = std::clamp(a, 0.0f, 1.0f), b = std::clamp(b, 0.0f, 1.0f), c = std::clamp(c, 0.0f, 1.0f);
    const float lerp = a * (1.0f - c) + b * c;
    float x = d + (sub ? -lerp : lerp) + (bias == 1 ? 0.5f : bias == 2 ? -0.5f : 0.0f);
    x *= scale == 1 ? 2.0f : scale == 2 ? 4.0f : scale == 3 ? 0.5f : 1.0f;
    return clamp ? std::clamp(x, 0.0f, 1.0f) : std::clamp(x, -4.0f, 4.0f);
  };
  const uint32_t stages = ((g.bp[0x00] >> 10) & 15) + 1;
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), map = ord & 7, chan = (ord >> 7) & 7;
    const uint32_t cc = g.bp[0xC0 + 2 * s] & 0xFFFFFF, ac = g.bp[0xC1 + 2 * s] & 0xFFFFFF;
    float tex[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    if (ord & 0x40) std::memcpy(tex, tx[map], sizeof tex);
    const float rasc = chan <= 1 ? ras : 0.0f, rasa = chan <= 1 ? 1.0f : 0.0f;
    const uint32_t ks = g.bp[0xF6 + s / 2];
    const uint32_t kcsel = (s & 1) ? (ks >> 14) & 31 : (ks >> 4) & 31, kasel = (s & 1) ? (ks >> 19) & 31 : (ks >> 9) & 31;
    auto kcomp = [&](uint32_t sel) { return k[(sel - 0x10) & 3][(sel - 0x10) >> 2]; };
    float kc[3] = {0.0f, 0.0f, 0.0f};
    for (int j = 0; j < 3; ++j) kc[j] = kcsel < 8 ? kFrac[kcsel] : kcsel >= 0x10 ? kcomp(kcsel) : kcsel >= 0x0C ? k[kcsel - 0x0C][j] : 0.0f;
    const float ka = kasel < 8 ? kFrac[kasel] : kasel >= 0x10 ? kcomp(kasel) : 0.0f;
    auto cin = [&](uint32_t sel, int j) {  // CPREV APREV C0 A0 C1 A1 C2 A2 TEXC TEXA RASC RASA ONE HALF KONST ZERO
      switch (sel) {
        case 0: case 2: case 4: case 6: return r[sel / 2][j];
        case 1: case 3: case 5: case 7: return r[sel / 2][3];
        case 8: return tex[j];
        case 9: return tex[3];
        case 10: return rasc;
        case 11: return rasa;
        case 12: return 1.0f;
        case 13: return 128.0f / 255.0f;
        case 14: return kc[j];
        default: return 0.0f;
      }
    };
    const float ai[8] = {r[0][3], r[1][3], r[2][3], r[3][3], tex[3], rasa, ka, 0.0f};  // APREV A0 A1 A2 TEXA RASA KONST ZERO
    float cres[3];
    for (int j = 0; j < 3; ++j)
      cres[j] = op(cin((cc >> 12) & 15, j), cin((cc >> 8) & 15, j), cin((cc >> 4) & 15, j), cin(cc & 15, j), (cc >> 16) & 3, (cc >> 18) & 1,
                   (cc >> 20) & 3, (cc >> 19) & 1);
    const float ares = op(ai[(ac >> 13) & 7], ai[(ac >> 10) & 7], ai[(ac >> 7) & 7], ai[(ac >> 4) & 7], (ac >> 16) & 3, (ac >> 18) & 1,
                          (ac >> 20) & 3, (ac >> 19) & 1);
    for (int j = 0; j < 3; ++j) r[(cc >> 22) & 3][j] = cres[j];
    r[(ac >> 22) & 3][3] = ares;
  }
  const uint32_t last = (g.bp[0xC0 + 2 * (stages - 1)] >> 22) & 3;  // the last stage's register is the pixel (gx_uber.frag)
  for (int j = 0; j < 3; ++j) out[j] = std::clamp(r[last][j], 0.0f, 1.0f);
}

// Reflections: what a ray that hits this draw sees (rt::Material): the light texture among the
// stages' maps and the gain of the stages over base x light.
void hit_material(const gx::GxState& g, const Push& pc, uint32_t stages, rt::Material& mat) {
  const uint32_t ord0 = g.bp[0x28], m0 = ord0 & 7;
  const bool have_base = mat.tex != 0xFFFF;
  float tx[8][4];
  for (auto& t : tx) t[0] = t[1] = t[2] = t[3] = 1.0f;
  int light_map = -1;
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), m = ord & 7;
    if (!(ord & 0x40)) continue;
    const Texture* t = v.map_tex[m];
    if (!t) {  // an EFB copy: the lit-sphere lookup, a dim blob
      if (pc.tex[m] != 0xFFFF) tx[m][0] = tx[m][1] = tx[m][2] = 0.03f;
      continue;
    }
    for (int j = 0; j < 3; ++j) tx[m][j] = t->st.mean[j];
    tx[m][3] = t->st.alpha_mean;
    if (s == 0 || m == m0 || light_map >= 0) continue;
    // A light texture: addressed by a texture coordinate that stays inside 0-1 on every vertex (an atlas).
    const uint32_t tg = (ord >> 3) & 7, gen = g.xf[0x1040 + tg], src = (gen >> 7) & 31;
    if (((gen >> 4) & 7) != 0 || src < 5 || src > 12) continue;
    bool inside = !v.verts.empty();
    for (const HostVertex& x : v.verts) {
      const float a = x.tc[2 * (src - 5)], b = x.tc[2 * (src - 5) + 1];
      if (!(a >= -0.02f && a <= 1.02f && b >= -0.02f && b <= 1.02f)) {
        inside = false;
        break;
      }
    }
    if (inside) {
      light_map = int(m);
      mat.tex2 = pc.tex[m];
      mat.texgen2 = int32_t(tg);
    }
  }
  float div = 1.0f;
  if (have_base) tx[m0][0] = tx[m0][1] = tx[m0][2] = 0.5f, div *= 0.5f;
  if (light_map >= 0) tx[light_map][0] = tx[light_map][1] = tx[light_map][2] = 0.5f, tx[light_map][3] = 1.0f, div *= 0.5f;
  tev_eval(g, tx, 0.0f, mat.gain0);
  tev_eval(g, tx, 1.0f, mat.gain1);
  for (int j = 0; j < 3; ++j) mat.gain0[j] /= div, mat.gain1[j] /= div;
  // The sky: a shell around the viewer (its matrix puts it at the camera: the translation is small
  // against the distance of its vertices). The game
  // always draws all of it, but only the part of the level in view, so a ray towards a wall that
  // was not drawn this frame ends on the sky instead. Off screen the sky therefore gives nothing; a sky hit that is on screen
  // still shows the frame's own colour there (rt_refl_trace.comp).
  if (!v.verts.empty()) {
    float m[12];
    std::memcpy(m, &g.xf[(g.xf[0x1018] & 63) * 4], sizeof m);
    const size_t step = std::max<size_t>(1, v.verts.size() / 16);
    float dist = 0.0f;
    uint32_t n = 0;
    for (size_t i = 0; i < v.verts.size(); i += step, ++n) {
      const float* p = v.verts[i].pos;
      dist += std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
    }
    dist /= float(n);
    const float shift = std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]);
    if (dist > 20.0f && shift < 0.2f * dist && (v.verts[0].mtx[0] & 0xFF) == 0xFF)
      for (int j = 0; j < 3; ++j) mat.gain0[j] = mat.gain1[j] = 0.0f;
  }
}

// Development (SHSM_MAT_SURVEY=1): what this opaque world draw tells about its base texture.
void survey_draw(const gx::GxState& g, const Push& pc, bool cutout, uint32_t nind, uint32_t stages, const mat::Material& material) {
  const uint32_t ord = g.bp[0x28], m0 = ord & 7;
  Texture* base = (ord & 0x40) ? v.map_tex[m0] : nullptr;
  if (!base || base->px0.empty()) return;
  mat::Use u;
  u.mat = material;
  u.cutout = cutout;
  u.bump = nind != 0;
  u.stages = stages;
  u.chan_ctrl = g.xf[0x100E];
  u.tev_sig = hash64(reinterpret_cast<const uint8_t*>(&g.bp[0xC0]), 0x20 * 4) ^ hash64(reinterpret_cast<const uint8_t*>(&g.bp[0x28]), 8 * 4);
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), m = r & 7;
    if (!(r & 0x40) || m == m0) continue;
    if (!v.map_tex[m]) u.litsphere |= pc.tex[m] != 0xFFFF;  // an EFB copy
    else if (!u.tex1) u.tex1 = v.map_tex[m]->mat_key;
  }
  if (nind) {
    const uint32_t m = g.bp[0x27] & 7;
    if (Texture* b = v.map_tex[m]) {
      u.bump_tex = b->mat_key;
      if (!b->px0.empty()) mat::survey_texture(b->mat_key, b->w, b->h, b->fmt, b->px0.data(), b->st, true);
    }
  }
  // view-space triangles: area, and how much of it faces up / down (the camera is level in survey runs)
  const uint32_t def = g.xf[0x1018] & 63;
  u.mtx = hash64(reinterpret_cast<const uint8_t*>(&g.xf[def * 4]), 48);
  for (const HostVertex& x : v.verts) u.skinned |= (x.mtx[0] & 0xFF) != 0xFF;
  auto vpos = [&](uint32_t i, float* o) {
    const HostVertex& x = v.verts[i];
    uint32_t pm = x.mtx[0] & 0xFF;
    pm = pm == 0xFF ? def : pm & 63;
    float mm[12];
    std::memcpy(mm, &g.xf[pm * 4], sizeof mm);
    for (int k = 0; k < 3; ++k) o[k] = mm[4 * k] * x.pos[0] + mm[4 * k + 1] * x.pos[1] + mm[4 * k + 2] * x.pos[2] + mm[4 * k + 3];
  };
  for (size_t i = 0; i + 2 < v.indices.size(); i += 3) {
    float a[3], b[3], c[3];
    vpos(v.indices[i], a), vpos(v.indices[i + 1], b), vpos(v.indices[i + 2], c);
    const float e1[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, e2[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    float n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
    const float len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (!(len > 1e-12f)) continue;
    const float facing = n[0] * a[0] + n[1] * a[1] + n[2] * a[2];  // visible faces look at the camera (the origin)
    const float ny = (facing > 0 ? -n[1] : n[1]) / len;
    u.area += 0.5f * len;
    if (ny > 0.7f) u.area_up += 0.5f * len;
    if (ny < -0.7f) u.area_down += 0.5f * len;
    ++u.tris;
  }
  mat::survey_texture(base->mat_key, base->w, base->h, base->fmt, base->px0.data(), base->st, false);
  mat::survey_draw(base->mat_key, u);
}

// SMAA (SHSM_SMAA=1): runs on the EFB pixels the world pass drew, once the pass is complete (the next draw that
// is not part of it, or an EFB copy), so bloom copies, the HUD and later passes see antialiased edges but are not
// antialiased themselves. A world draw: perspective projection, a viewport of at least half the EFB and a depth
// range of at least half of 2^24 (a world pass; a sky at the far plane has 0, a HUD
// 32,768).
void smaa_run() {
  v.aa_pending = false;
  const uint32_t S = v.scale;
  const int32_t x0 = std::max(v.aa_rect[0], 0), y0 = std::max(v.aa_rect[1], 0);
  const int32_t x1 = std::min(v.aa_rect[2], int32_t(kEfbW)), y1 = std::min(v.aa_rect[3], int32_t(kEfbH));
  if (x1 <= x0 || y1 <= y0) return;
  end_rendering();
  begin_cmd();
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  v.smaa_pass.record(v.cmd, v.efb_color.img, v.efb_color.view, kEfbW * S, kEfbH * S, x0 * int32_t(S), y0 * int32_t(S),
                     uint32_t(x1 - x0) * S, uint32_t(y1 - y0) * S);
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
  v.native_ok = false;
}

void smaa_note_draw(const gx::GxState& g) {
  auto xf = [&](uint32_t a) {
    float x;
    std::memcpy(&x, &g.xf[a], 4);
    return x;
  };
  const bool world = g.xf[0x1026] == 0 && std::fabs(xf(0x101A)) * 4 >= kEfbW && std::fabs(xf(0x101B)) * 4 >= kEfbH &&
                     xf(0x101C) >= 8388608.0f;
  if (!world) {
    if (v.aa_pending) smaa_run();
    return;
  }
  // the viewport within the scissor, in EFB pixels (as world_draw computes the RT pass's rectangle)
  const uint32_t so = g.bp[0x59], xoff = (so & 0x3FF) * 2, yoff = ((so >> 10) & 0x3FF) * 2;
  const float wd = std::fabs(xf(0x101A)), ht = std::fabs(xf(0x101B)), xo = xf(0x101D) - float(xoff), yo = xf(0x101E) - float(yoff);
  const int32_t sx0 = int32_t((g.bp[0x20] >> 12) & 0x7FF) - int32_t(xoff), sy0 = int32_t(g.bp[0x20] & 0x7FF) - int32_t(yoff);
  const int32_t sx1 = int32_t((g.bp[0x21] >> 12) & 0x7FF) - int32_t(xoff) + 1, sy1 = int32_t(g.bp[0x21] & 0x7FF) - int32_t(yoff) + 1;
  const int32_t r[4] = {std::max(sx0, int32_t(std::floor(xo - wd))), std::max(sy0, int32_t(std::floor(yo - ht))),
                        std::min(sx1, int32_t(std::ceil(xo + wd))), std::min(sy1, int32_t(std::ceil(yo + ht)))};
  if (!v.aa_pending) {
    std::memcpy(v.aa_rect, r, sizeof r);
    v.aa_pending = true;
  } else {
    v.aa_rect[0] = std::min(v.aa_rect[0], r[0]), v.aa_rect[1] = std::min(v.aa_rect[1], r[1]);
    v.aa_rect[2] = std::max(v.aa_rect[2], r[2]), v.aa_rect[3] = std::max(v.aa_rect[3], r[3]);
  }
}

// SHSM_SHADOW_DEPTH: the part a draw has in the game's shadow maps (bits 0-1: 0 none, 1 writes the map, 2 compares
// against it, 3 samples it for something else; 2-4 the ramp's texture map, 5-7 the shadow map's). The game writes a
// depth as the colour of a 256x1 RGBA8 ramp (red 255 - i) looked up with 1 - near / distance, draws the lamp's
// picture into green, copies the red and green bytes to an IA8 texture, and in the receiving draws compares its red with the ramp's red at the pixel (TEV compare R8, greater).
// Recognised by exactly that; anything else is drawn as before.
// The game fills the screen, and the ground of its shadow and height maps, with plain quads from pixel 0.5 to 640.5:
// at the original size that covers every pixel centre. Above it, the finer pixels before 0.5 stay as they were, a line
// of the previous picture at the top and left. In a shadow map that line is what everything outside the lamp's cone
// reads: strips of light and shadow that change with the picture. Such quads start at the first finer pixel's centre.
//
// The black bars of cutscenes are plain strips of four from pixel 0.5 on: the scene showed as a line at the top and left.
// Of a strip only the corners at the screen's edge move, so that its other sides stay where they are.
bool may_fill(const gx::GxState& g, const gx::Draw& d) {
  const uint32_t kind = d.primitive & 0xF8;
  return d.count == 4 && (kind == 0x80 || kind == 0x98) && !(g.bp[0x00] & 0xF) && g.xf[0x1026] == 1;
}

void fill_from_edge(const gx::GxState& g, const gx::Draw& d) {
  if (!may_fill(g, d)) return;
  const uint32_t m = (g.xf[0x1018] & 63) * 4;
  constexpr uint32_t kHalf = 0x3F000000, kOne = 0x3F800000;
  if (g.xf[m] != kOne || g.xf[m + 1] || g.xf[m + 2] || g.xf[m + 3] != kHalf || g.xf[m + 4] || g.xf[m + 5] != kOne ||
      g.xf[m + 6] || g.xf[m + 7] != kHalf)
    return;
  const float back = 0.5f - 0.5f / float(v.scale);
  const bool strip = (d.primitive & 0xF8) == 0x98;
  for (HostVertex& t : v.verts) {
    if (!strip || t.pos[0] == 0) t.pos[0] -= back;
    if (!strip || t.pos[1] == 0) t.pos[1] -= back;
  }
}

uint32_t tex_bits(uint32_t tfmt);
uint32_t block_row_bytes(uint32_t bits, uint32_t w);
// The glow's last step: the game copies its 160 x 120 picture into the corner of a 320 x 240 texture that still holds the
// scene, and stretches that corner over the screen. At the right and bottom edge the linear filter reads the texel after
// the corner: a line of the scene in dark places (by these numbers on the Wii too). A quad that ends exactly where the newest copy at
// its texture's address does is cut at the last texel's centre, and the strip after the cut shows that texel.
bool inside_corner(const gx::GxState& g, const gx::Draw& d, std::vector<HostVertex>& verts) {
  if (!v.corner_edge || d.count != 4 || (d.primitive & 0xF8) != 0x80 || g.xf[0x1026] != 1) return false;
  const uint32_t ord = g.bp[0x28], m = ord & 7;
  if ((g.bp[0x00] & 0xF) != 1 || ((g.bp[0x00] >> 16) & 7) || !(ord & 0x40) || ((ord >> 3) & 7)) return false;
  if (!((g.bp[tex_reg(m, 0x80)] >> 4) & 1)) return false;  // not filtered
  const auto it = v.last_copy.find((g.bp[tex_reg(m, 0x94)] & 0xFFFFFF) << 5);
  if (it == v.last_copy.end()) return false;
  const uint32_t img0 = g.bp[tex_reg(m, 0x88)], bits = tex_bits((img0 >> 20) & 0xF);
  const uint32_t size[2] = {(img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1}, part[2] = {it->second.w, it->second.h};
  if ((part[0] >= size[0] && part[1] >= size[1]) || !bits || it->second.stride != block_row_bytes(bits, size[0])) return false;
  constexpr uint32_t kOne = 0x3F800000;
  const uint32_t t = ((g.xf[0x1018] >> 6) & 63) * 4;  // the coordinates reach the texture unchanged
  if (g.xf[t] != kOne || g.xf[t + 1] || g.xf[t + 2] || g.xf[t + 3] || g.xf[t + 4] || g.xf[t + 5] != kOne || g.xf[t + 6] || g.xf[t + 7])
    return false;
  float lo[2], hi[2], cut[2];
  bool any = false;
  for (uint32_t a = 0; a < 2; ++a) {
    lo[a] = hi[a] = verts[0].tc[a];
    for (uint32_t i = 1; i < 4; ++i) lo[a] = std::min(lo[a], verts[i].tc[a]), hi[a] = std::max(hi[a], verts[i].tc[a]);
    const float su = float((g.bp[0x30 + a] & 0xFFFF) + 1);
    cut[a] = hi[a];
    // (a coordinate over the whole texture: its wrap mode clamps)
    if (part[a] < size[a] && std::fabs(hi[a] * su - float(part[a])) < 0.01f && lo[a] * su < float(part[a]) - 1.0f)
      cut[a] = (float(part[a]) - 0.5f) / su, any = true;
  }
  if (!any || lo[0] >= hi[0] || lo[1] >= hi[1]) return false;
  const HostVertex* at[4] = {};  // by corner: bit 0 the far s, bit 1 the far t
  uint32_t corner[4];
  for (uint32_t i = 0; i < 4; ++i) {
    const HostVertex& q = verts[i];
    if ((q.tc[0] != lo[0] && q.tc[0] != hi[0]) || (q.tc[1] != lo[1] && q.tc[1] != hi[1]) || q.col0 != verts[0].col0 || q.col1 != verts[0].col1)
      return false;
    corner[i] = uint32_t(q.tc[0] == hi[0]) | uint32_t(q.tc[1] == hi[1]) << 1;
    at[corner[i]] = &q;
  }
  if (!at[0] || !at[1] || !at[2] || !at[3]) return false;
  HostVertex out[16];
  uint32_t n = 0;
  for (uint32_t cell = 0; cell < 4; ++cell) {  // bit 0: the strip after the cut in s, bit 1: in t
    if (((cell & 1) && cut[0] == hi[0]) || ((cell & 2) && cut[1] == hi[1])) continue;
    for (uint32_t i = 0; i < 4; ++i) {
      HostVertex& o = out[n++] = verts[0];
      float f[2];
      for (uint32_t a = 0; a < 2; ++a) {
        const bool strip = (cell >> a) & 1, far_end = (corner[i] >> a) & 1;
        const float place = strip ? (far_end ? hi[a] : cut[a]) : (far_end ? cut[a] : lo[a]);
        f[a] = place == hi[a] ? 1.0f : (place - lo[a]) / (hi[a] - lo[a]);
        o.tc[a] = std::min(place, cut[a]);
      }
      for (uint32_t k = 0; k < 3; ++k)
        o.pos[k] = (at[0]->pos[k] * (1 - f[0]) + at[1]->pos[k] * f[0]) * (1 - f[1]) + (at[2]->pos[k] * (1 - f[0]) + at[3]->pos[k] * f[0]) * f[1];
    }
  }
  verts.assign(out, out + n);
  return true;
}

bool depth_ramp(uint32_t addr) {
  if (v.ramp_addr == addr && v.ramp_frame == v.frame) return v.ramp_ok;
  v.ramp_addr = addr;
  v.ramp_frame = v.frame;
  const uint8_t* p = gx::hooks().mem(addr);
  bool ok = true;
  for (uint32_t i = 0; i < 256 && ok; ++i) {  // 4x4 blocks: 16 AR pairs, then 16 GB pairs
    const uint8_t* b = p + i / 4 * 64 + (i & 3) * 2;
    ok = b[1] == 255 - i;
  }
  return v.ramp_ok = ok;
}

uint32_t shadow_role(const gx::GxState& g, uint32_t stages, const uint32_t* tex) {
  uint32_t other = 0;  // a map with low bytes, sampled by whatever draw
  auto low_byte = [&](uint32_t m) {
    const uint32_t img0 = g.bp[tex_reg(m, 0x88)], addr = (g.bp[tex_reg(m, 0x94)] & 0xFFFFFF) << 5;
    if (((img0 >> 20) & 15) != 3) return false;
    auto it = v.copytex.find(copy_key(addr, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1));
    return it != v.copytex.end() && it->second.low_byte && it->second.sampled_gen == it->second.gen;
  };
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
    if ((ord & 0x40) && (tex[ord & 7] & 0xFFFF) != 0xFFFF && low_byte(ord & 7)) other = 3 | (ord & 7) << 5;
  }
  for (uint32_t s = 0; s < stages; ++s) {
    const uint32_t ord = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0), m = ord & 7, cc = g.bp[0xC0 + 2 * s] & 0xFFFFFF;
    if (!(ord & 0x40) || (cc & 0x3FFFFF) != 0x08FFF8 || tex[m] == 0xFFFF) continue;  // the texture's colour alone
    if ((g.bp[tex_reg(m, 0x88)] & 0xFFFFFF) != 0x6000FF || !depth_ramp((g.bp[tex_reg(m, 0x94)] & 0xFFFFFF) << 5)) continue;
    const uint32_t reg = cc >> 22;
    if (s + 1 == stages) return !other && reg == 0 && (g.bp[0x43] & 7) == 0 ? 1 | m << 2 : other;
    if (!other) return 0;
    for (uint32_t n = s + 1; n < stages; ++n) {
      const uint32_t o = g.bp[0x28 + n / 2] >> ((n & 1) ? 12 : 0), sm = o & 7, c = g.bp[0xC0 + 2 * n];
      // texture > the ramp's register, red byte only (bits 16-17 = 3 compare, 18 = 0 greater, 20-21 = 0 R8)
      if (!(o & 0x40) || (c & 0x37FF00) != (0x038000u | (reg * 2) << 8)) continue;
      return sm == (other >> 5) ? 2 | m << 2 | sm << 5 : other;
    }
    return other;
  }
  return other;
}

// Adds the draw to the open one, when nothing but its vertices is new.
bool extend_draw(const gx::Draw& d) {
  if (v.state_new || !v.open.n || v.open.flat || !v.rendering || d.vat != v.open.vat || (d.primitive < 0xA8) != v.open.tri) return false;
  if (topology(d.primitive) != v.open.topo) return false;
  const VkDeviceSize vbytes = VkDeviceSize(d.count) * sizeof(HostVertex);
  // the ring's next bytes must follow the open draw's, with room for the most indices a primitive can make
  if (v.vtx.used != v.open.vend || v.idx.used != v.open.iend || v.open.vend + vbytes > v.vtx.hi ||
      v.open.iend + VkDeviceSize(d.count) * 12 > v.idx.hi)
    return false;
  {
    Scoped timer(kVertex);
    const bool moved = v.scale > 1 && v.fill_edge && may_fill(gx::render_state(), d);
    const bool corner = v.corner_edge && d.count == 4 && (d.primitive & 0xF8) == 0x80 && gx::render_state().xf[0x1026] == 1;
    if (moved || corner || !load_more_vertices(d, reinterpret_cast<HostVertex*>(v.vtx.map + v.open.vend))) {
      v.verts.clear();
      load_vertices(d, v.verts);
      if (moved) fill_from_edge(gx::render_state(), d);
      if (corner && inside_corner(gx::render_state(), d, v.verts)) return false;  // more vertices: a draw of its own
      std::memcpy(v.vtx.map + v.open.vend, v.verts.data(), vbytes);
    }
  }
  const uint32_t n = put_indices(d.primitive, v.open.verts, d.count, reinterpret_cast<uint32_t*>(v.idx.map + v.open.iend));
  v.vtx.used = v.open.vend += vbytes;
  v.idx.used = v.open.iend += VkDeviceSize(n) * 4;
  v.open.verts += d.count;
  v.open.n += n;
  ++v.stats.draws;
  v.stats.vertices += d.count;
  return true;
}

void on_draw(const gx::Draw& d) {
  if (extend_draw(d)) return;
  close_draw();
  if (v.draws_in_cmd >= Vk::kEarlyDraws && v.recording) {
    LARGE_INTEGER q;
    if (v.early_qpc) QueryPerformanceCounter(&q);
    if (!v.early_qpc || q.QuadPart - v.cmd_qpc >= v.early_qpc) submit_early();
  }
  const gx::GxState& g = gx::render_state();
  uint32_t gen = g.bp[0x00], cull = (gen >> 14) & 3;
  bool tri = d.primitive < 0xA8;
  if (tri && cull == 3) {
    ++v.stats.skipped_draws;
    return;
  }
  const int rt_kind = v.rt_on ? world_draw(g, tri) : 0;
  if (v.smaa && post::smaa_active()) smaa_note_draw(g);
  uint32_t nind = (gen >> 16) & 7;
  // Each note once per run; the flags spare the log's lock on every draw (log_once was ~3.6 % of
  // the CP thread in the opening cinematic, where fog is on in every draw).
  static bool bump_noted = false, fog_noted = false, ztex_noted = false;
  if (!bump_noted)
    for (uint32_t s = 0; s <= ((gen >> 10) & 0xF); ++s) {
      uint32_t cmd = g.bp[0x10 + s];
      if ((cmd >> 7) & 3) {
        bump_noted = true;
        log_once(0x7E400000ull, LogLevel::Warn, "renderer: indirect bump alpha in use (not drawn yet)");
      }
    }
  if (!fog_noted && (g.bp[0xF1] >> 21 & 7)) {
    fog_noted = true;
    log_once(0x7E410000ull, LogLevel::Info, "renderer: fog in use");
  }
  if (!ztex_noted && ((g.bp[0xF5] >> 2) & 3)) {
    ztex_noted = true;
    log_once(0x7E420000ull, LogLevel::Info, "renderer: Z textures in use (fog only, no depth write yet)");
  }

  // textures first: an upload may end rendering / flush
  Push pc{};
  for (uint32_t m = 0; m < 8; ++m) pc.tex[m] = 0xFFFF;
  uint32_t stages = ((gen >> 10) & 0xF) + 1;
  // The last draw's textures again while the registers, palettes, copies and the frame are the same. Not with an
  // EFB copy among them: those lookups have side effects and depend on the matrices (map_offset_tap).
  const bool same_tex = v.merge && !v.bp_new && v.same_tex.ok && v.same_tex.frame == v.frame && v.same_tex.epoch == v.tex_epoch;
  if (same_tex) {
    std::memcpy(pc.tex, v.same_tex.tex, sizeof pc.tex);
  } else {
    v.tex_copy = false;
    for (uint32_t s = 0; s < stages; ++s) {
      uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
      uint32_t m = r & 7;
      if ((r & 0x40) && pc.tex[m] == 0xFFFF) pc.tex[m] = texture_for_map(m);
    }
    for (uint32_t i = 0; i < nind && i < 4; ++i) {  // indirect texture maps (BP 0x27)
      uint32_t m = (g.bp[0x27] >> (6 * i)) & 7;
      if (pc.tex[m] == 0xFFFF) pc.tex[m] = texture_for_map(m);
    }
    v.same_tex.ok = !v.tex_copy && !v.soft_fx && !v.rt_on;
    std::memcpy(v.same_tex.tex, pc.tex, sizeof pc.tex);
    v.same_tex.frame = v.frame;
    v.same_tex.epoch = v.tex_epoch;
  }

  v.verts.clear();
  {
    Scoped timer(kVertex);
    pc.flags = load_vertices(d, v.verts);
  }
  if (v.scale > 1 && v.fill_edge) fill_from_edge(g, d);
  inside_corner(g, d, v.verts);
  const uint32_t nverts = uint32_t(v.verts.size());
  Scoped rec(kRecord);
  const uint32_t topo = topology(d.primitive);
  VkDeviceSize vbytes = v.verts.size() * sizeof(HostVertex);
  v.indices.resize(size_t(nverts) * 3);
  v.indices.resize(put_indices(d.primitive, 0, nverts, v.indices.data()));
  if (v.indices.empty()) return;
  if (rt_kind) pc.rt_light = rt::light_slot(g.xf);
  uint32_t mtx_slot = 255;  // reflections: the draw's position matrix slot (rt::scene_add)
  if (rt_kind == 2) {
    // The draw's base texture for rays that hit it: TEV stage 0's map, when it is a texture from
    // memory (not an EFB copy such as the environment map) at the native size.
    rt::Material mat;
    mat.vertex_flags = pc.flags;
    const uint32_t ord = g.bp[0x28];
    // bits 16+ set without a texture from memory: an EFB copy at the internal resolution
    if ((ord & 0x40) && (pc.tex[ord & 7] < 0xFFFF || (v.map_tex[ord & 7] && (pc.tex[ord & 7] & 0xFFFF) != 0xFFFF))) {
      const uint32_t m = ord & 7, img0 = g.bp[tex_reg(m, 0x88)], addr = (g.bp[tex_reg(m, 0x94)] & 0xFFFFFF) << 5;
      if (!v.copytex.count(copy_key(addr, (img0 & 0x3FF) + 1, ((img0 >> 10) & 0x3FF) + 1))) {
        mat.tex = pc.tex[m] & 0xFFFF;
        mat.texgen = int32_t((ord >> 3) & 7);
      }
    }
    if (v.rt_mat) hit_material(g, pc, stages, mat);
    mtx_slot = rt::scene_add(v.verts.data(), uint32_t(v.verts.size()), v.indices.data(), uint32_t(v.indices.size()), g.xf, mat);
  }
  // Reflections: the draw's material, from its base texture and whether the game gives it its
  // bump + specular stages (indirect stages, or a stage sampling an EFB copy: the lit-sphere lookup).
  mat::Material material;
  if (rt_kind && v.mat_on) {
    const uint32_t ord = g.bp[0x28];
    const Texture* base = (ord & 0x40) ? v.map_tex[ord & 7] : nullptr;
    bool shaded = nind != 0;
    for (uint32_t s = 0; s < stages && !shaded; ++s) {
      const uint32_t r = g.bp[0x28 + s / 2] >> ((s & 1) ? 12 : 0);
      shaded = (r & 0x40) && !v.map_tex[r & 7] && pc.tex[r & 7] != 0xFFFF;
    }
    const Texture* bump = nind ? v.map_tex[g.bp[0x27] & 7] : nullptr;
    if (base && rt_kind == 2) material = mat::classify(base->mat_key, base->st, shaded, bump ? bump->st.detail : 0.0f);  // cut-outs stay plain
    if (material.refl > 0.0f) rt::note_roughness(material.rough);
    pc.rt_mat = mat::pack(material) | mtx_slot << 24;
  }
  if (rt_kind && mat::survey_on()) survey_draw(g, pc, rt_kind == 1, nind, stages, material);
  // Reserve all ring space of this draw together: a flush inside a later reservation would reset
  // the rings under the earlier ones.
  if (!fits_stride(v.vtx, vbytes, sizeof(HostVertex)) || !fits(v.idx, v.indices.size() * 4, 4) ||
      !fits(v.xf, kXfWords * 4, 16) || !fits(v.bp, kBpWords * 4, kBpAlign)) {
    ++v.waits[kWaitRings];
    flush();
  }
  VkDeviceSize voff = ring_stride(v.vtx, vbytes, sizeof(HostVertex));
  VkDeviceSize ioff = ring(v.idx, v.indices.size() * 4, 4);
  if (v.xf_dirty) {
    VkDeviceSize o = ring(v.xf, kXfWords * 4, 16);
    uint8_t* to = v.xf.map + o;
    for (const auto& part : kXfParts) {
      std::memcpy(to, g.xf + part[0], part[1] * 4);
      to += part[1] * 4;
    }
    v.xf_base = uint32_t(o / 4);
    v.xf_dirty = false;
  }
  if (!v.have_bp || v.bp_new) {
    VkDeviceSize o = ring(v.bp, kBpWords * 4, kBpAlign);
    std::memcpy(v.bp.map + o, g.bp, 0x100 * 4);
    std::memcpy(v.bp.map + o + 0x100 * 4, g.konst, 8 * 4);
    float f[kBpWords - kBpRegs];
    reg_floats(g, f);
    std::memcpy(v.bp.map + o + kBpRegs * 4, f, sizeof f);
    v.bp_off = uint32_t(o);
    v.have_bp = true;
  }
  std::memcpy(v.vtx.map + voff, v.verts.data(), vbytes);
  std::memcpy(v.idx.map + ioff, v.indices.data(), v.indices.size() * 4);

  begin_rendering();
  const int32_t S = int32_t(v.scale);
  if (!v.dyn_valid) {  // once per rendering pass: state no draw changes, the rings bound at 0
    // The shader maps EFB pixels to clip space with the native size (pc.efb_w / h); the viewport is
    // the scaled EFB, so every EFB pixel covers scale x scale pixels.
    VkViewport vpt{0, 0, float(kEfbW * v.scale), float(kEfbH * v.scale), 0.0f, 1.0f};
    vkCmdSetViewport(v.cmd, 0, 1, &vpt);
    vkCmdSetFrontFace(v.cmd, VK_FRONT_FACE_CLOCKWISE);
    const VkDeviceSize zero = 0;
    vkCmdBindVertexBuffers(v.cmd, 0, 1, &v.vtx.buf, &zero);
    vkCmdBindIndexBuffer(v.cmd, v.idx.buf, 0, VK_INDEX_TYPE_UINT32);
    v.last_pipe = VK_NULL_HANDLE;
    v.last_sc = {{-1, -1}, {0, 0}};
    v.last_cull = v.last_z = v.last_bp_off = ~0u;
    v.dyn_valid = true;
  }
  const uint32_t shadow = !v.shadow_depth ? 0 : same_tex ? v.same_tex.shadow : shadow_role(g, stages, pc.tex);
  v.same_tex.shadow = shadow;
  pc.flags |= shadow << 12;  // gx_common.glsl kShadowShift
  const bool efb_alpha = (g.bp[0x43] & 7) == 1;
  bool dst_a = false;
  if (v.dst_alpha && efb_alpha && (g.bp[0x42] & 0x100) && ((g.bp[0x41] >> 4) & 1)) {
    // Dual-source blending allows one colour target: with the ray-tracing targets bound, a blend
    // that reads the source alpha keeps the old behaviour (counted).
    if ((v.gbuf || !v.dual_ok) && blend_reads_src_alpha(g.bp[0x41])) {
      ++v.n_dst_alpha_skipped;
    } else {
      dst_a = true;
      pc.flags |= 0x80000000u;  // gx_common.glsl kDstAlpha
      ++v.n_dst_alpha;
      v.n_dst_alpha_dual += blend_reads_src_alpha(g.bp[0x41]);
    }
  }
  if (soft_fx_draw(g)) {
    pc.flags |= 0x20000000u | std::min(v.scale, 15u) << 24;  // gx_common.glsl kSoftFx, the scale in bits 24-27
    ++v.n_soft_fx;
  }
  if ((shadow & 3) == 1 || (shadow & 3) == 2) {
    if ((shadow & 3) == 1) ++v.shadow_casters, ++v.n_shadow_cast;
    else ++v.n_shadow_recv;
    log_once(0x7EA00000ull | (shadow & 3), LogLevel::Info, "renderer: shadow maps %s 16-bit depth (SHSM_SHADOW_DEPTH=1)",
             (shadow & 3) == 1 ? "written with" : "compared at");
  }
  if (v.z_clamp) {
    float zr, fz;
    std::memcpy(&zr, &g.xf[0x101C], 4);
    std::memcpy(&fz, &g.xf[0x101F], 4);
    if (zr == 0.0f && fz > 16777215.0f) {
      pc.flags |= 0x40000000u;  // gx_common.glsl kZClamp
      ++v.n_z_clamp;
    }
  }
  // The alpha a draw makes, when neither blending nor an alpha test reads it and the EFB does not keep it.
  const bool no_alpha = !dst_a && !v.rt_on && !blend_reads_src_alpha(g.bp[0x41]) && !(efb_alpha && (g.bp[0x41] & 0x10)) &&
                        (g.bp[0xF3] & 0x3F0000) == 0x3F0000 && !(g.bp[0xF3] & 0x800000);
  const uint32_t pixel_key = shadow | (pc.flags & 0x20000000u ? 0x100u : 0u) | (pc.flags & 0x80000000u ? 0x200u : 0u) |
                             (no_alpha ? 0x400u : 0u);  // SP_FMT from bit 8
  const uint64_t pkey = pipeline_key(topo, g.bp[0x41], efb_alpha, v.gbuf, rt_kind != 0, dst_a);
  VkPipeline pipe = v.same_pipe.pipe;
  uint32_t vertex_words[kSpecVertex];
  static_assert(sizeof vertex_words == sizeof v.same_pipe.vertex);
  spec_vertex_words(g.bp, g.xf, pc.flags, v.verts[0].mtx, vertex_words);
  bool flat = false;  // its vertices' one colour is in the push constants
  if (vertex_words[0] && !v.rt_on)
    for (uint32_t c = 0; c < 2; ++c)
      if ((vertex_words[0] >> (16 + c) & 1) && one_colour(g, pc.flags, c, v.verts, large_quad(g, d, v.verts), &pc.col[c], &flat))
        vertex_words[0] |= 0x40000u << c;
  if (!v.merge || !pipe || v.bp_new || v.same_pipe.key != pkey || v.same_pipe.shadow != pixel_key || std::memcmp(v.same_pipe.tex, pc.tex, sizeof pc.tex) ||
      std::memcmp(v.same_pipe.vertex, vertex_words, sizeof vertex_words)) {
    const uint64_t general = g_spec.general;
    pipe = draw_pipeline(pkey, g.bp, pc.tex, pixel_key, vertex_words);
    std::memcpy(v.same_pipe.vertex, vertex_words, sizeof vertex_words);
    v.same_pipe.key = pkey;
    std::memcpy(v.same_pipe.tex, pc.tex, sizeof pc.tex);
    v.same_pipe.shadow = pixel_key;
    v.same_pipe.pipe = g_spec.general == general ? pipe : VK_NULL_HANDLE;  // not while its own is compiling
    scaled_stage(g.bp, pc.tex, v.same_pipe.su_scale);
  } else {
    ++g_spec.special;
  }
  std::memcpy(pc.su_scale, v.same_pipe.su_scale, sizeof pc.su_scale);
  if (pipe != v.last_pipe) {
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    v.last_pipe = pipe;
  }
  if (v.line_width && topo == 1) {  // GX line width (BP 0x22 bits 0-7, sixths of a pixel) at the internal scale
    const float lw = std::clamp(float(g.bp[0x22] & 0xFF) / 6.0f * float(v.scale), 1.0f, v.line_max);
    vkCmdSetLineWidth(v.cmd, lw);
  }
  uint32_t so = g.bp[0x59], xoff = (so & 0x3FF) * 2, yoff = ((so >> 10) & 0x3FF) * 2;
  int32_t x0 = int32_t((g.bp[0x20] >> 12) & 0x7FF) - int32_t(xoff), y0 = int32_t(g.bp[0x20] & 0x7FF) - int32_t(yoff);
  int32_t x1 = int32_t((g.bp[0x21] >> 12) & 0x7FF) - int32_t(xoff) + 1, y1 = int32_t(g.bp[0x21] & 0x7FF) - int32_t(yoff) + 1;
  x0 = std::clamp(x0, 0, int32_t(kEfbW));
  y0 = std::clamp(y0, 0, int32_t(kEfbH));
  x1 = std::clamp(x1, x0, int32_t(kEfbW));
  y1 = std::clamp(y1, y0, int32_t(kEfbH));
  VkRect2D sc{{x0 * S, y0 * S}, {uint32_t(x1 - x0) * v.scale, uint32_t(y1 - y0) * v.scale}};
  if (std::memcmp(&sc, &v.last_sc, sizeof sc)) {
    vkCmdSetScissor(v.cmd, 0, 1, &sc);
    v.last_sc = sc;
  }
  const uint32_t cull_mode = !tri || cull == 0 ? VK_CULL_MODE_NONE : cull == 1 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_FRONT_BIT;
  if (cull_mode != v.last_cull) {
    vkCmdSetCullMode(v.cmd, cull_mode);
    v.last_cull = cull_mode;
  }
  uint32_t z = g.bp[0x40];
  static const VkCompareOp zf[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_LESS, VK_COMPARE_OP_EQUAL,
                                    VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL,
                                    VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
  if ((z & 0x1F) != v.last_z) {  // bits 0 enable, 1-3 function, 4 update
    vkCmdSetDepthTestEnable(v.cmd, z & 1);
    vkCmdSetDepthWriteEnable(v.cmd, (z & 1) && ((z >> 4) & 1));
    vkCmdSetDepthCompareOp(v.cmd, zf[(z >> 1) & 7]);
    v.last_z = z & 0x1F;
  }
  pc.xf_base = v.xf_base;
  if (v.bp_off != v.last_bp_off) {
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.layout, 1, 1, &v.bset, 1, &v.bp_off);
    v.last_bp_off = v.bp_off;
  }
  pc.efb_w = kEfbW;
  pc.efb_h = kEfbH;
  vkCmdPushConstants(v.cmd, v.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
  v.open.n = uint32_t(v.indices.size());  // recorded by close_draw
  v.open.first = uint32_t(ioff / 4);
  v.open.base = int32_t(voff / sizeof(HostVertex));
  v.open.verts = nverts;
  v.open.topo = topo;
  v.open.vat = d.vat;
  v.open.tri = tri;
  v.open.flat = flat;
  v.open.vend = voff + vbytes;
  v.open.iend = ioff + v.indices.size() * 4;
  if (g_split.mode == 2) {
    char b[160];
    std::snprintf(b, sizeof b, "%u verts, %u stages, %u ind, alpha test %06X, blend %06X, z %02X, tex %d %d %d %d", d.count, stages, nind,
                  g.bp[0xF3], g.bp[0x41], g.bp[0x40] & 0x1F, int(int16_t(pc.tex[0])), int(int16_t(pc.tex[1])), int(int16_t(pc.tex[2])), int(int16_t(pc.tex[3])));
    g_split.note[g_split.copy << 16 | std::min(g_split.draw, 0xFFF0u)] = b;
  }
  v.bp_new = false;
  // (A lookup that answers with an EFB copy answers the same until a register, palette or copy changes.)
  v.state_new = !v.merge || v.rt_on;
  ++v.stats.draws;
  v.stats.vertices += d.count;
  v.native_ok = v.depth_ok = false;
}

// ---- EFB copies --------------------------------------------------------------------------------
inline uint8_t clamp8(int x) { return uint8_t(std::clamp(x, 0, 255)); }

void write_xfb(const uint32_t* px, uint32_t w, uint32_t h, uint32_t dest, uint32_t stride, uint32_t yscale) {
  uint32_t lines = yscale ? std::max(1u, h * 256 / yscale) : h;
  for (uint32_t y = 0; y < lines; ++y) {
    uint32_t sy = std::min(h - 1, y * yscale / 256);
    const uint32_t* row = px + size_t(sy) * w;
    uint8_t* o = gx::hooks().mem(dest + y * stride);
    uint32_t x = 0;
    // Eight pixels at a time, the same sums as below (they stay within 16 to 240: nothing to clamp).
    const __m256i low = _mm256_set1_epi32(255), half = _mm256_set1_epi32(128);
    auto weigh = [](__m256i r, __m256i g, __m256i b, __m256i kr, __m256i kg, __m256i kb) {
      return _mm256_add_epi32(_mm256_mullo_epi32(r, kr), _mm256_add_epi32(_mm256_mullo_epi32(g, kg), _mm256_mullo_epi32(b, kb)));
    };
    auto pair = [](__m256i c) { return _mm256_srli_epi32(_mm256_add_epi32(c, _mm256_shuffle_epi32(c, 0xB1)), 1); };
    for (; x + 8 <= w; x += 8) {
      const __m256i p = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
      const __m256i r = _mm256_and_si256(p, low), g = _mm256_and_si256(_mm256_srli_epi32(p, 8), low),
                    b = _mm256_and_si256(_mm256_srli_epi32(p, 16), low);
      const __m256i luma = _mm256_add_epi32(
          _mm256_srli_epi32(_mm256_add_epi32(weigh(r, g, b, _mm256_set1_epi32(66), _mm256_set1_epi32(129), _mm256_set1_epi32(25)), half), 8),
          _mm256_set1_epi32(16));
      // U in the even places, V in the odd ones, both from the pair's mean
      const __m256i uv = _mm256_add_epi32(
          _mm256_srai_epi32(_mm256_add_epi32(weigh(pair(r), pair(g), pair(b), _mm256_set1_epi64x(int64_t(112ull << 32 | uint32_t(-38))),
                                                   _mm256_set1_epi64x(int64_t(uint64_t(uint32_t(-94)) << 32 | uint32_t(-74))),
                                                   _mm256_set1_epi64x(int64_t(uint64_t(uint32_t(-18)) << 32 | 112u))), half), 8),
          half);
      const __m256i two = _mm256_or_si256(luma, _mm256_slli_epi32(uv, 8));
      const __m256i out = _mm256_permute4x64_epi64(_mm256_packus_epi32(two, two), 0x08);
      _mm_storeu_si128(reinterpret_cast<__m128i*>(o + 2 * x), _mm256_castsi256_si128(out));
    }
    for (; x < w; x += 2) {
      uint32_t a = row[x], b = row[std::min(x + 1, w - 1)];
      int r0 = a & 255, g0 = (a >> 8) & 255, b0 = (a >> 16) & 255;
      int r1 = b & 255, g1 = (b >> 8) & 255, b1 = (b >> 16) & 255;
      int y0 = ((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16;
      int y1 = ((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16;
      int r = (r0 + r1) / 2, gg = (g0 + g1) / 2, bb = (b0 + b1) / 2;
      int u = ((-38 * r - 74 * gg + 112 * bb + 128) >> 8) + 128;
      int vv = ((112 * r - 94 * gg - 18 * bb + 128) >> 8) + 128;
      o[2 * x] = clamp8(y0);
      o[2 * x + 1] = clamp8(u);
      o[2 * x + 2] = clamp8(y1);
      o[2 * x + 3] = clamp8(vv);
    }
  }
}

// EFB copy to a texture in guest memory, GX tiled layout (same block shapes as texture_decode).
// Depth copies (EFB pixel format Z24): px holds R = depth bits 23-16, G = 15-8, B = 7-0, A = 255,
// so Z4 / Z8 (high byte), Z8M (G), Z8L (B) and Z24X8 (as RGBA8) encode through the colour cases;
// Z16 (copy format 3) is high + middle byte and Z16L (0xC) middle + low byte, big-endian.
void write_texture_copy(const uint32_t* px, uint32_t w, uint32_t h, uint32_t fmt, bool intensity, uint32_t dest,
                        uint32_t stride, bool depth = false) {
  uint32_t bw = 4, bh = 4, bytes = 32;
  switch (fmt) {
    case 0x0: bw = 8; bh = 8; break;                      // I4 / R4
    case 0x1: case 0x2: case 0x7: case 0x8: case 0x9: case 0xA: bw = 8; bh = 4; break;  // 8-bit
    case 0x6: bytes = 64; break;                          // RGBA8
    case 0x3: case 0x4: case 0x5: case 0xB: case 0xC: break;  // 16-bit
    default:
      log_once(0x7E500000ull | fmt, LogLevel::Warn, "renderer: EFB copy to texture format 0x%X not encoded", fmt);
      return;
  }
  auto pix = [&](uint32_t x, uint32_t y, int& r, int& g, int& b, int& a) {
    uint32_t c = px[size_t(std::min(y, h - 1)) * w + std::min(x, w - 1)];
    r = c & 255; g = (c >> 8) & 255; b = (c >> 16) & 255; a = c >> 24;
    if (intensity) {
      int yy = std::clamp(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16, 0, 255);
      r = g = b = yy;
    }
  };
  uint32_t bx_n = (w + bw - 1) / bw, by_n = (h + bh - 1) / bh;
  for (uint32_t by = 0; by < by_n; ++by) {
    uint8_t* row = gx::hooks().mem(dest + by * stride);
    for (uint32_t bx = 0; bx < bx_n; ++bx) {
      uint8_t* o = row + bx * bytes;
      for (uint32_t y = 0; y < bh; ++y) {
        for (uint32_t x = 0; x < bw; ++x) {
          int r, g, b, a;
          pix(bx * bw + x, by * bh + y, r, g, b, a);
          uint32_t i = y * bw + x;
          switch (fmt) {
            case 0x0: {
              uint8_t n = uint8_t(r >> 4);
              o[i / 2] = (i & 1) ? uint8_t((o[i / 2] & 0xF0) | n) : uint8_t((o[i / 2] & 0x0F) | (n << 4));
              break;
            }
            case 0x1: case 0x8: o[i] = uint8_t(r); break;
            case 0x7: o[i] = uint8_t(a); break;
            case 0x9: o[i] = uint8_t(g); break;
            case 0xA: o[i] = uint8_t(b); break;
            case 0x2: o[i] = uint8_t((a >> 4) << 4 | (r >> 4)); break;
            case 0x3:
              if (depth) { o[2 * i] = uint8_t(r); o[2 * i + 1] = uint8_t(g); }
              else { o[2 * i] = uint8_t(a); o[2 * i + 1] = uint8_t(r); }
              break;
            case 0xB: o[2 * i] = uint8_t(g); o[2 * i + 1] = uint8_t(r); break;
            case 0xC:
              if (depth) { o[2 * i] = uint8_t(g); o[2 * i + 1] = uint8_t(b); }
              else { o[2 * i] = uint8_t(b); o[2 * i + 1] = uint8_t(g); }
              break;
            case 0x4: {
              uint16_t c = uint16_t((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3));
              o[2 * i] = uint8_t(c >> 8); o[2 * i + 1] = uint8_t(c);
              break;
            }
            case 0x5: {
              uint16_t c = a >= 224 ? uint16_t(0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3))
                                    : uint16_t((a >> 5) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | (b >> 4));
              o[2 * i] = uint8_t(c >> 8); o[2 * i + 1] = uint8_t(c);
              break;
            }
            case 0x6:
              o[2 * i] = uint8_t(a); o[2 * i + 1] = uint8_t(r);
              o[32 + 2 * i] = uint8_t(g); o[32 + 2 * i + 1] = uint8_t(b);
              break;
          }
        }
      }
    }
  }
}

// ---- EFB copies kept on the GPU (see CopyTex) ---------------------------------------------------
uint64_t g_last_xfb = 0, g_last_submits = 0;

uint32_t copy_bits(uint32_t cfmt) {
  switch (cfmt) {
    case 0x0: return 4;
    case 0x1: case 0x2: case 0x7: case 0x8: case 0x9: case 0xA: return 8;
    case 0x3: case 0x4: case 0x5: case 0xB: case 0xC: return 16;
    case 0x6: return 32;
    default: return 0;
  }
}
uint32_t tex_bits(uint32_t tfmt) {
  static const uint32_t b[7] = {4, 8, 8, 16, 16, 16, 32};  // I4 I8 IA4 IA8 RGB565 RGB5A3 RGBA8
  return tfmt < 7 ? b[tfmt] : 0;
}
// Bytes per row of blocks of a w-texel-wide texture with `bits` per texel.
uint32_t block_row_bytes(uint32_t bits, uint32_t w) {
  uint32_t bw = bits <= 8 ? 8 : 4;
  return (w + bw - 1) / bw * (bits == 32 ? 64 : 32);
}
uint32_t block_rows(uint32_t bits, uint32_t h) {
  uint32_t bh = bits == 4 ? 8 : 4;
  return (h + bh - 1) / bh;
}
uint64_t copy_key(uint32_t addr, uint32_t w, uint32_t h) { return uint64_t(addr) | uint64_t(w) << 32 | uint64_t(h) << 44; }

void set_storage_pair(VkDescriptorSet set, VkImageView a, VkImageView b) {
  VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, a, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, b, VK_IMAGE_LAYOUT_GENERAL}};
  VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
  for (int i = 0; i < 2; ++i) {
    w[i].dstSet = set;
    w[i].dstBinding = uint32_t(i);
    w[i].descriptorCount = 1;
    w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    w[i].pImageInfo = &ii[i];
  }
  vkUpdateDescriptorSets(v.dev, 2, w, 0, nullptr);
}

VkDescriptorSet alloc_compute_set() { return take_set(v.cpool, v.cdsl); }

// A new image in GENERAL layout (the transition is recorded; call outside rendering).
Image make_general_image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage) {
  Image im = make_image(w, h, 1, f, usage, VK_IMAGE_ASPECT_COLOR_BIT);
  barrier(im.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_NONE, 0,
          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  return im;
}

// The copy texture a texture lookup can use instead of guest memory (nullptr: use guest memory;
// pending copies the lookup overlaps are resolved first).
// patch: set, with no wait, when patched_texture can answer instead.
CopyTex* copy_for_texture(uint32_t addr, uint32_t w, uint32_t h, uint32_t fmt, uint32_t levels, bool pal, uint32_t bytes, bool* patch) {
  if (v.inflight && v.inflight->done.load(std::memory_order_acquire)) reap_done();  // no wait: it is served
  auto it = v.copytex.find(copy_key(addr, w, h));
  CopyTex* ct = it == v.copytex.end() ? nullptr : &it->second;
  // C4 / C8 read the copy's texels as indices (SHSM_EFB_PAL=1): 4 / 8 bits like I4 / I8
  const uint32_t tb = !pal ? tex_bits(fmt) : !v.pal_copies ? 0 : fmt == kC4 ? 4 : fmt == kC8 ? 8 : 0;
  bool compat = ct && levels == 1 && tb && tb == copy_bits(ct->cfmt) && ct->stride == block_row_bytes(tb, w) &&
                ct->bytes == bytes;
  if (compat && ct->pending && !ct->covered) return ct;
  if (v.patch && fmt == 6 && levels == 1 && v.gpu_tex == 1 && !v.rt_on && !v.mat_on &&
      (v.patch_tex.size() < 64 || v.patch_tex.count(copy_key(addr, w, h)))) {
    uint32_t n = 0;
    bool all = true;
    auto look = [&](const PendingCopy& p) {
      if (addr < p.dest + p.bytes && p.dest < addr + bytes) ++n, all &= p.tiled && !p.efb;
    };
    for (const PendingCopy& p : v.pending) look(p);
    for (const Batch* b : v.batches)
      for (const PendingCopy& p : b->copies) look(p);
    if (n && all) {
      *patch = true;
      return nullptr;
    }
  }
  auto why = [&](const PendingCopy& p) {  // SHSM_GPU_SPLIT: which lookups wait for the graphics card
    if (g_split.mode)
      log_once(0x7E980000ull ^ uint64_t(addr) << 20 ^ uint64_t(w) << 8 ^ h ^ uint64_t(fmt) << 52, LogLevel::Info,
               "gpu split: texture 0x%08X %ux%u format %u, %u levels%s waits for the copy 0x%08X %ux%u format %X, stride %u%s", addr, w, h,
               fmt, levels, pal ? ", palette" : "", p.dest, p.w, p.h, p.fmt, p.stride, p.half ? ", half" : "");
  };
  for (const PendingCopy& p : v.pending)
    if (addr < p.dest + p.bytes && p.dest < addr + bytes) {
      why(p);
      resolve_all(kWaitSample);
      break;
    }
  for (size_t bi = 0; bi < v.batches.size(); ++bi) {  // copies on their way to guest memory
    bool hit = false;
    for (const PendingCopy& p : v.batches[bi]->copies)
      if (addr < p.dest + p.bytes && p.dest < addr + bytes) why(p), hit = true;
    if (hit) {
      ++v.waits[kWaitSample];
      drain_completions();
      break;
    }
  }
  if (!compat || !ct->valid) return nullptr;
  if (ct->mem_checked != v.frame) {  // the CPU may have written something else there since
    ct->valid = hash64(gx::hooks().mem(addr), bytes) == ct->mem_hash;
    ct->mem_checked = v.frame;
  }
  return ct->valid ? ct : nullptr;
}

// SHSM_EFB_GPU_TEX=check: the decoded copy against what the CPU path uploads from guest memory.
void check_decoded(CopyTex& ct, DecodedTex& d, uint32_t tfmt, uint32_t addr, const uint8_t* tlut, uint32_t tlut_fmt) {
  resolve_all(kWaitSample);  // guest memory now holds the copy
  begin_cmd();
  end_rendering();
  mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
              VK_ACCESS_2_TRANSFER_READ_BIT);
  VkBufferImageCopy r{};
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageExtent = {ct.tw, ct.th, 1};
  vkCmdCopyImageToBuffer(v.cmd, d.im.img, VK_IMAGE_LAYOUT_GENERAL, v.check.buf, 1, &r);
  flush();
  std::vector<uint32_t> cpu(size_t(ct.tw) * ct.th, 0);
  decode_texture(tfmt, ct.tw, ct.th, gx::hooks().mem(addr), tlut, tlut_fmt, cpu.data());
  const uint32_t* gpu = reinterpret_cast<const uint32_t*>(v.check.map);
  size_t bad = 0, first = 0;
  for (size_t i = 0; i < cpu.size(); ++i)
    if (cpu[i] != gpu[i] && !bad++) first = i;
  if (bad) {
    ++v.check_bad;
    if (v.check_bad <= 20)
      log_write(LogLevel::Warn,
                "renderer check: EFB copy 0x%08X %ux%u format 0x%X read as 0x%X: %zu texels differ, first (%zu,%zu) GPU %08X CPU %08X",
                addr, ct.tw, ct.th, ct.cfmt, tfmt, bad, first % ct.tw, first / ct.tw, gpu[first], cpu[first]);
  } else {
    ++v.check_ok;
  }
}

uint32_t copy_texture_desc(CopyTex& ct, uint32_t tfmt, uint32_t mode0, uint32_t mode1, uint32_t addr,
                           const uint8_t* tlut, uint32_t tlut_fmt, uint64_t pal_hash) {
  // Above 1x the draws sample the copy at the internal resolution when this generation has it
  // (already written by the one-pass copy, or encoded in enc_hi); else at native size.
  ct.sampled_gen = ct.gen;
  ct.used = v.xfb_copies;
  // A paletted lookup has one decoded image per format, re-decoded when the palette changes. (One per
  // palette would fill the video memory: an animated palette makes ~40 MB images at 4K many times a second.)
  const uint64_t pkey = tlut ? kPalKey : 0;
  bool hi = false;
  if (v.scale > 1) {
    auto h = ct.dec.find(tfmt | kHiKey | pkey);
    hi = ct.enc_hi_gen == ct.gen || (h != ct.dec.end() && h->second.gen == ct.gen);
    if (!hi)  // the one-pass copy wrote another format's image for this generation
      for (auto& kv : ct.dec)
        if ((kv.first & kHiKey) && kv.second.gen == ct.gen) ct.force_enc = true;
  }
  v.last_copy_hi = hi;
  ct.low_byte = ct.shadow16 && (hi || v.scale == 1);
  DecodedTex& d = ct.dec[tfmt | (hi ? kHiKey : 0) | pkey];
  if (d.gen != ct.gen || (tlut && d.pal_hash != pal_hash)) {
    bool in_render = v.rendering;
    begin_cmd();
    end_rendering();
    const uint32_t dw = ct.tw * (hi ? v.scale : 1), dh = ct.th * (hi ? v.scale : 1);
    if (v.scale > 1) {
      ++(hi ? v.n_hi_dec : v.n_native_fallback);
      ++(hi ? ct.dbg_hidec : ct.dbg_native);
    }
    const bool fresh = !d.im.img;
    if (!d.im.img) {
      d.im = make_general_image(dw, dh, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
      if (tlut) {  // the palette (entries in RGBA8 as the CPU decoder gives them); a later one goes in below
        d.pal = true;
        d.pal_hash = pal_hash;
        ++v.n_pal_images;
        v.pal_image_bytes += uint64_t(dw) * dh * 4;
        d.palbuf = make_buffer(256 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        // 0..255 as an 8x32 C8 texture (8x4 blocks: texel (x, y) is byte y * 8 + x) through the texture decoder
        uint8_t idx[256];
        for (uint32_t i = 0; i < 256; ++i) idx[i] = uint8_t(i);
        decode_texture(kC8, 8, 32, idx, tlut, tlut_fmt, reinterpret_cast<uint32_t*>(d.palbuf.map));
        d.set = take_set(v.cpool, v.pdsl);
        VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, hi ? ct.enc_hi.view : ct.enc.view, VK_IMAGE_LAYOUT_GENERAL},
                                       {VK_NULL_HANDLE, d.im.view, VK_IMAGE_LAYOUT_GENERAL}};
        VkDescriptorBufferInfo bi{d.palbuf.buf, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w[3] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                                     {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (uint32_t i = 0; i < 3; ++i) {
          w[i].dstSet = d.set;
          w[i].dstBinding = i;
          w[i].descriptorCount = 1;
          w[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
          if (i < 2) w[i].pImageInfo = &ii[i];
          else w[i].pBufferInfo = &bi;
        }
        vkUpdateDescriptorSets(v.dev, 3, w, 0, nullptr);
      } else {
        d.set = alloc_compute_set();
        set_storage_pair(d.set, hi ? ct.enc_hi.view : ct.enc.view, d.im.view);
      }
    }
    if (d.pal && !fresh && d.pal_hash != pal_hash) {
      // A new palette for this image: into palbuf in stream order (earlier decodes of this command
      // buffer still read the old one), then the decode below.
      uint8_t idx[256];
      for (uint32_t i = 0; i < 256; ++i) idx[i] = uint8_t(i);
      uint32_t rgba[256];
      decode_texture(kC8, 8, 32, idx, tlut, tlut_fmt, rgba);
      mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
      vkCmdUpdateBuffer(v.cmd, d.palbuf.buf, 0, sizeof rgba, rgba);
      mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
      d.pal_hash = pal_hash;
      ++v.n_pal_updates;
    }
    // earlier draws of this command buffer may still sample the previous picture
    mem_barrier(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const VkPipelineLayout dl = d.pal ? v.playout : v.clayout;
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, d.pal ? v.pal_pipe : v.dec_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dl, 0, 1, &d.set, 0, nullptr);
    int32_t pc[8] = {int32_t(dw), int32_t(dh), int32_t(tfmt), ct.shadow16 && (hi || v.scale == 1), 0, 0, 0, 0};
    vkCmdPushConstants(v.cmd, dl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    v.n_pal_dec += d.pal;
    vkCmdDispatch(v.cmd, (dw + 7) / 8, (dh + 7) / 8, 1);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
    d.gen = ct.gen;
    ++v.stats.texture_uploads;
    if (v.gpu_tex == 2) {
      if (hi) log_once(0x7E800000ull, LogLevel::Warn, "renderer: SHSM_EFB_GPU_TEX=check compares decodes at 1x only");
      else check_decoded(ct, d, tfmt, addr, tlut, tlut_fmt);
    }
    if (in_render) begin_rendering();
  }
  // bits 16+: the scale of the image against the texture's guest size (indirect texturing
  // computes texel offsets in guest texels, gx_uber.frag)
  const uint32_t scale_bits = hi ? v.scale << 16 : 0;
  uint64_t skey = uint64_t(mode0 & 0xFFFFFF) | uint64_t(mode1 & 0xFFFFFF) << 24;
  auto it = d.desc.find(skey);
  if (it != d.desc.end()) return it->second | scale_bits;
  const uint32_t idx = alloc_desc();
  if (idx == 0xFFFF) return 0xFFFF;
  VkDescriptorImageInfo ii{sampler(mode0, mode1), d.im.view, VK_IMAGE_LAYOUT_GENERAL};
  set_desc(idx, ii, d.im);
  d.desc[skey] = idx;
  return idx | scale_bits;
}

// CPU half of a texture copy: box filter (half size), then the GX tiled encode into guest memory.
void write_copy(const uint32_t* px, uint32_t w, uint32_t h, uint32_t fmt, bool half, bool intensity, uint32_t dest,
                uint32_t stride, bool depth = false) {
  std::vector<uint32_t> tmp;
  uint32_t tw = w, th = h;
  const uint32_t* src = px;
  if (half) {
    tw = std::max(1u, w / 2);
    th = std::max(1u, h / 2);
    tmp.resize(size_t(tw) * th);
    for (uint32_t y = 0; y < th; ++y)
      for (uint32_t x = 0; x < tw; ++x) {
        uint32_t s[4] = {px[(2 * y) * w + 2 * x], px[(2 * y) * w + std::min(2 * x + 1, w - 1)],
                         px[std::min(2 * y + 1, h - 1) * w + 2 * x], px[std::min(2 * y + 1, h - 1) * w + std::min(2 * x + 1, w - 1)]};
        uint32_t o = 0;
        for (int k = 0; k < 4; ++k) {
          uint32_t sum = 0;
          for (int q = 0; q < 4; ++q) sum += (s[q] >> (8 * k)) & 255;
          o |= ((sum + 2) / 4) << (8 * k);
        }
        tmp[y * tw + x] = o;
      }
    src = tmp.data();
  }
  write_texture_copy(src, tw, th, fmt, intensity && !depth, dest, stride, depth);
}

// Waits for the GPU and writes every pending texture copy into guest memory, in order.
void flush_probed(int reason) {
  if (!g_probe_on || !gx::hooks().fifo_written) {
    flush();
    return;
  }
  const int kind = reason == kWaitXfb ? kPkXfb : reason == kWaitSample ? kPkSample : reason == kWaitFull ? kPkFull
                   : g_sync_token ? kPkToken : kPkDone;
  LARGE_INTEGER t0, t1;
  const uint64_t w0 = gx::hooks().fifo_written(), parsed = gx::stats().fifo_bytes;
  QueryPerformanceCounter(&t0);
  flush();
  QueryPerformanceCounter(&t1);
  const uint64_t w1 = gx::hooks().fifo_written();
  WaitProbe& p = g_probe[kind];
  const double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
  // the command that waits is not counted as parsed yet and bursts are 32 bytes: allow 64
  const uint64_t backlog = w0 > parsed + 64 ? w0 - parsed - 64 : 0;
  ++p.n;
  p.ms += ms;
  p.max_ms = std::max(p.max_ms, ms);
  if (backlog) ++p.with_backlog, p.backlog_bytes += backlog;
  if (w1 > w0) ++p.grew, p.grown_bytes += w1 - w0;
}

struct Landed {
  std::atomic<uint32_t> addr{0}, n{0};
} g_landed[8];

// Writes copies the GPU has finished from the readback buffer into guest memory, in order. Any
// thread: touches only the readback bytes of these copies, guest memory and the out values.
void copy_out_data(const std::vector<PendingCopy>& list, std::vector<uint64_t>& hashes, uint32_t& ok, uint32_t& bad) {
  static std::atomic<uint32_t> bad_logged{0};
  std::vector<uint8_t> gpu_bytes;
  hashes.clear();
  for (const PendingCopy& p : list) {
    if (p.depth && p.efb) {  // float depth (z / 2^24, as the vertex shader writes it) -> 24-bit Z as RGBA
      uint32_t* q = reinterpret_cast<uint32_t*>(v.readback.map + p.off);
      static const bool dbg = std::getenv("SHSM_DEPTH_DEBUG") != nullptr;  // dev: depth range per copy
      if (dbg) {
        float lo = 1e9f, hi = -1e9f;
        for (size_t i = 0, n = size_t(p.w) * p.h; i < n; ++i) {
          float d;
          std::memcpy(&d, &q[i], 4);
          lo = std::min(lo, d);
          hi = std::max(hi, d);
        }
        log_write(LogLevel::Info, "depth copy %ux%u fmt 0x%X -> 0x%08X: depth %.6f .. %.6f", p.w, p.h, p.fmt, p.dest, lo, hi);
      }
      for (size_t i = 0, n = size_t(p.w) * p.h; i < n; ++i) {
        float d;
        std::memcpy(&d, &q[i], 4);
        uint32_t z = uint32_t(std::clamp(std::lround(double(d) * 16777216.0), 0L, 0xFFFFFFL));
        q[i] = (z >> 16) | ((z >> 8) & 255) << 8 | (z & 255) << 16 | 0xFF000000u;
      }
    }
    if (p.opaque && p.efb) {
      uint32_t* q = reinterpret_cast<uint32_t*>(v.readback.map + p.off);
      for (size_t i = 0, n = size_t(p.w) * p.h; i < n; ++i) q[i] |= 0xFF000000u;
    }
    if (p.tiled) {
      const uint8_t* src = v.readback.map + p.tiled_off;
      if (p.row_bytes == p.stride) {
        std::memcpy(gx::hooks().mem(p.dest), src, size_t(p.row_bytes) * p.rows);
      } else {
        for (uint32_t r = 0; r < p.rows; ++r)
          std::memcpy(gx::hooks().mem(p.dest + r * p.stride), src + size_t(r) * p.row_bytes, p.row_bytes);
      }
    }
    if (p.efb && p.tiled) {  // check mode: the CPU encode must give the same bytes
      gpu_bytes.assign(gx::hooks().mem(p.dest), gx::hooks().mem(p.dest) + p.bytes);
      write_copy(reinterpret_cast<const uint32_t*>(v.readback.map + p.off), p.w, p.h, p.fmt, p.half, p.intensity, p.dest,
                 p.stride, p.depth);
      if (std::memcmp(gpu_bytes.data(), gx::hooks().mem(p.dest), p.bytes)) {
        ++bad;
        if (bad_logged.fetch_add(1) < 20) {
          size_t i = 0;
          const uint8_t* m = gx::hooks().mem(p.dest);
          while (i < p.bytes && gpu_bytes[i] == m[i]) ++i;
          log_write(LogLevel::Warn, "renderer check: tiled EFB copy 0x%08X %ux%u format 0x%X: byte %zu GPU %02X CPU %02X",
                    p.dest, p.w, p.h, p.fmt, i, gpu_bytes[i], m[i]);
        }
      } else {
        ++ok;
      }
    } else if (p.efb) {
      write_copy(reinterpret_cast<const uint32_t*>(v.readback.map + p.off), p.w, p.h, p.fmt, p.half, p.intensity, p.dest,
                 p.stride, p.depth);
    }
    hashes.push_back(p.ct ? hash64(gx::hooks().mem(p.dest), p.bytes) : 0);
    for (Landed& l : g_landed)
      if (l.addr.load(std::memory_order_relaxed) == p.dest) l.n.fetch_add(1, std::memory_order_release);
  }
}

// CP thread: the copy textures learn that guest memory holds their copies. `fresh`: nothing
// could have written there since the hashes were taken.
void copy_out_book(const std::vector<PendingCopy>& list, const std::vector<uint64_t>& hashes, bool fresh) {
  for (size_t i = 0; i < list.size(); ++i) {
    const PendingCopy& p = list[i];
    if (p.ct && p.ct->gen == p.gen) {
      p.ct->pending = false;
      p.ct->valid = true;
      p.ct->mem_hash = hashes[i];
      p.ct->mem_checked = fresh && !p.ct->covered ? v.frame + 1 : ~0ull;  // covered: the hash is from before the later copy
    }
  }
}

// ---- completion thread -------------------------------------------------------------------------
std::mutex g_cq_mu;
std::condition_variable g_cq_cv, g_cq_idle;
std::deque<Batch*> g_cq;
uint32_t g_cq_open = 0;  // queued or being served
void (*g_prev_tok)(uint16_t, bool) = nullptr;
std::atomic<uint64_t> g_frames_handed{0}, g_frames_written{0};  // Vk::defer: frames given to / written by the thread

// Reflections: the finished picture's average colour, for rays that see nothing. Called where the
// XFB pixels are at hand: the command processor's thread, or the completion thread for a frame
// handed over (SHSM_FRAME_DEFER; rt::set_ambient may be called from either).
void refl_ambient(const uint32_t* px, uint32_t w, uint32_t h) {
  if (!v.rt_mat || w <= 64 || h <= 64) return;
  uint64_t sum[3] = {}, n = 0;
  for (uint32_t y = h / 4; y < h * 3 / 4; y += 4)
    for (uint32_t x = w / 6; x < w * 5 / 6; x += 4, ++n) {
      const uint32_t c = px[size_t(y) * w + x];
      sum[0] += c & 255, sum[1] += (c >> 8) & 255, sum[2] += (c >> 16) & 255;
    }
  const float avg[3] = {float(double(sum[0]) / double(n) / 255.0), float(double(sum[1]) / double(n) / 255.0),
                        float(double(sum[2]) / double(n) / 255.0)};
  rt::set_ambient(avg);
}

// The end of a frame for the world-pass bookkeeping (command processor's thread, also for a frame
// handed over): this frame's opaque draw counts become the previous frame's.
void world_frame_end() {
  std::memcpy(v.world_prev_n, v.world_n, sizeof v.world_n);
  std::memset(v.world_n, 0, sizeof v.world_n);
  v.world_pass_i = 0;
  // Development, single-frame replays (no previous frame): SHSM_RT_WORLD_PREV=<n> stands in for the
  // previous frame's opaque draw count of every pass, so that an early blended draw does not end it.
  static const char* const prev_env = std::getenv("SHSM_RT_WORLD_PREV");
  if (prev_env)
    for (uint32_t& n : v.world_prev_n) n = uint32_t(std::atoi(prev_env));
  if (mat::survey_on()) mat::survey_frame(v.frame);
  if (v.rt_mat) rt::note_frame();
}

void log_xfb_hash(uint64_t n, const uint32_t* px, uint32_t w, uint32_t h) {
  log_write(LogLevel::Info, "renderer: XFB copy %llu, %ux%u, pixel hash %016llX", (unsigned long long)n, w, h,
            (unsigned long long)hash64(reinterpret_cast<const uint8_t*>(px), size_t(w) * h * 4));
}

void completion_thread() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  for (;;) {
    Batch* b;
    {
      std::unique_lock<std::mutex> lk(g_cq_mu);
      g_cq_cv.wait(lk, [] { return !g_cq.empty(); });
      b = g_cq.front();
      g_cq.pop_front();
    }
    if (b->fence) VKCHECK(vkWaitForFences(v.dev, 1, &b->fence, VK_TRUE, UINT64_MAX));
    copy_out_data(b->copies, b->hashes, b->tile_ok, b->tile_bad);
    if (b->frame) {  // a frame handed over at its XFB copy: the picture goes to guest memory
      const uint32_t* px = reinterpret_cast<const uint32_t*>(v.readback.map + b->xfb_off);
      if (v.xfb_hook) v.xfb_hook(px, b->xfb_w, b->xfb_h);
      refl_ambient(px, b->xfb_w, b->xfb_h);
      if (v.xfb_hash) log_xfb_hash(b->xfb_n, px, b->xfb_w, b->xfb_h);
      write_xfb(px, b->xfb_w, b->xfb_h, b->xfb_dest, b->xfb_stride, b->xfb_yscale);
    } else if (g_prev_tok) {
      uint16_t token;
      bool irq;
      {
        std::lock_guard<std::mutex> lk(g_cq_mu);
        b->closed = true;
        token = b->token;
        irq = b->irq;
      }
      g_prev_tok(token, irq);
    }
    LARGE_INTEGER t1;
    QueryPerformanceCounter(&t1);
    b->latency_ms = double(t1.QuadPart - b->t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
    {
      std::lock_guard<std::mutex> lk(g_cq_mu);
      --g_cq_open;
      if (b->frame) g_frames_written.fetch_add(1, std::memory_order_release);
      b->done.store(true, std::memory_order_release);
    }
    g_cq_idle.notify_all();
  }
}

// CP thread: takes over a batch the completion thread has served.
void reap(Batch* b) {
  copy_out_book(b->copies, b->hashes, false);
  v.tile_ok += b->tile_ok;
  v.tile_bad += b->tile_bad;
  if (b->frame) {
    add_gpu_time(b->set * Vk::kCmds, b->ncmds);
    if (v.rt_on) rt::collect();  // its passes are done: the scene buffers are free again
    if (v.inflight == b) v.inflight = nullptr;
  } else {
    v.tok_ms += b->latency_ms;
    v.tok_ms_max = std::max(v.tok_ms_max, b->latency_ms);
  }
  if (b->fence) v.free_fences.push_back(b->fence);
  delete b;
}

// Waits until every deferred token has been delivered (and a frame in flight written to guest
// memory) and takes over the results.
void drain_completions() {
  if (v.batches.empty()) return;
  {
    std::unique_lock<std::mutex> lk(g_cq_mu);
    g_cq_idle.wait(lk, [] { return g_cq_open == 0; });
  }
  for (Batch* b : v.batches) reap(b);
  v.batches.clear();
  ++v.frame;  // guest memory changed: texture contents are checked again
}

// Takes over the batches already served, oldest first, without waiting. (No ++v.frame: a texture
// lookup over one of these copies before this point has drained them, and one after it has not
// been checked in this frame yet.)
void reap_done() {
  size_t n = 0;
  while (n < v.batches.size() && v.batches[n]->done.load(std::memory_order_acquire)) reap(v.batches[n++]);
  v.batches.erase(v.batches.begin(), v.batches.begin() + n);
}

// The frame in flight has left the GPU and is in guest memory (waits if not), and is taken over.
void settle_frame() {
  Batch* b = v.inflight;
  if (!b) return;
  if (!b->done.load(std::memory_order_acquire)) {
    Scoped timer(kFlush);
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    {
      std::unique_lock<std::mutex> lk(g_cq_mu);
      g_cq_idle.wait(lk, [b] { return b->done.load(std::memory_order_acquire); });
    }
    QueryPerformanceCounter(&t1);
    ++v.n_settle_waits;
    v.settle_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
  }
  reap_done();
}

// Vk::defer, at the frame's XFB copy (its commands are recorded): everything recorded goes to the
// GPU with a fence and to the completion thread, and the next frame records into the other half
// of the rings. False: no fence left, the caller waits as usual.
bool frame_handover(VkDeviceSize off, uint32_t w, uint32_t h, uint32_t dest, uint32_t stride, uint32_t yscale) {
  settle_frame();  // the other half is the frame before's
  if (v.free_fences.empty()) return false;
  VkFence fence = v.free_fences.back();
  v.free_fences.pop_back();
  VKCHECK(vkResetFences(v.dev, 1, &fence));
  begin_cmd();
  end_rendering();
  vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
  VKCHECK(vkEndCommandBuffer(v.cmd));
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &v.cmd;
  texpool::finish();  // texture workers: every queued upload is in the ring
  {
    Scoped ts(kSubmit);
    std::lock_guard<std::mutex> lk(queue_mutex());
    VKCHECK(vkQueueSubmit(v.queue, 1, &si, fence));
  }
  Batch* b = new Batch;
  b->frame = true;
  b->fence = fence;
  b->copies.swap(v.pending);
  b->xfb_off = off;
  b->xfb_w = w, b->xfb_h = h, b->xfb_dest = dest, b->xfb_stride = stride, b->xfb_yscale = yscale;
  b->xfb_n = v.xfb_copies;
  b->set = v.fset;
  b->ncmds = v.cmd_i + 1;
  QueryPerformanceCounter(&b->t0);
  v.batches.push_back(b);
  v.inflight = b;
  g_frames_handed.fetch_add(1, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(g_cq_mu);
    g_cq.push_back(b);
    ++g_cq_open;
  }
  g_cq_cv.notify_one();
  // the next frame: the other half
  v.fset ^= 1;
  v.cmd_base = v.fset * Vk::kCmds;
  v.cmd_i = 0;
  v.recording = false;
  for (Buffer* r : {&v.vtx, &v.idx, &v.xf, &v.bp, &v.upload, &v.readback}) {
    r->lo = v.fset ? r->size / 2 : 0;
    r->hi = r->lo + r->size / 2;
    r->used = r->lo;
  }
  v.rb_used = v.readback.lo;
  v.xf_dirty = v.state_new = true;
  v.have_bp = false;
  ++v.n_handed;
  return true;
}

// A token: its pending copies and the token itself go to the completion thread. False: the caller
// takes the waiting path.
bool defer_token(uint16_t token, bool irq) {
  if (!v.completion || !g_prev_tok) return false;
  // Served batches go now, not at the next frame: every texture lookup walks those still listed, and with
  // thousands of tokens a frame that walk was 40 % of this thread.
  reap_done();
  if (v.inflight) {  // a frame already written does not hold the token back
    // Only the frame handed over is in flight and the token has no copies of its own: answered
    // now, like the frame-end draw done before it (the game's first token of a frame must not
    // arrive late, see the draw-done hook).
    if (v.pending.empty() && v.batches.size() == 1 && v.batches[0] == v.inflight) {
      g_prev_tok(token, irq);
      return true;
    }
  }
  if (v.pending.empty() && v.batches.empty()) return false;  // nothing to wait for: deliver now
  // A token right behind one still waiting for the GPU takes its place, as in the hardware: the PE has one
  // token register and one interrupt bit, so a token passed before the CPU answered the last one replaces
  // it. The game sends one with every piece of dynamic geometry (~4,900 per frame in the first street); a
  // batch and a thread switch for each held it at 15-25 frames per second.
  if (v.pending.empty() && !v.batches.back()->frame) {
    std::lock_guard<std::mutex> lk(g_cq_mu);
    Batch* last = v.batches.back();
    if (!last->closed) {
      last->token = token;
      last->irq |= irq;
      ++v.n_tok_merged;
      return true;
    }
  }
  VkFence fence = VK_NULL_HANDLE;
  if (!v.pending.empty()) {
    if (v.free_fences.empty() || v.cmd_i + 2 >= Vk::kCmds) return false;
    fence = v.free_fences.back();
    v.free_fences.pop_back();
    VKCHECK(vkResetFences(v.dev, 1, &fence));
    begin_cmd();  // nothing open: an empty buffer carries the fence
    end_rendering();
    vkCmdWriteTimestamp2(v.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, v.ts_pool, 2 * (v.cmd_base + v.cmd_i) + 1);
    VKCHECK(vkEndCommandBuffer(v.cmd));
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &v.cmd;
    texpool::finish();  // texture workers: every queued upload is in the ring
    {
      Scoped ts(kSubmit);
      std::lock_guard<std::mutex> lk(queue_mutex());
      VKCHECK(vkQueueSubmit(v.queue, 1, &si, fence));
    }
    v.recording = false;
    ++v.cmd_i;
  }
  Batch* b = new Batch;
  b->fence = fence;
  b->copies.swap(v.pending);
  b->token = token;
  b->irq = irq;
  QueryPerformanceCounter(&b->t0);
  v.batches.push_back(b);
  {
    std::lock_guard<std::mutex> lk(g_cq_mu);
    g_cq.push_back(b);
    ++g_cq_open;
  }
  g_cq_cv.notify_one();
  ++v.n_tok_deferred;
  return true;
}

void resolve_all(int reason) {
  if (v.pending.empty()) return;
  ++v.waits[reason];
  flush_probed(reason);
  Scoped out(kCopyOut);
  std::vector<uint64_t> hashes;
  uint32_t ok = 0, bad = 0;
  copy_out_data(v.pending, hashes, ok, bad);
  v.tile_ok += ok;
  v.tile_bad += bad;
  copy_out_book(v.pending, hashes, true);
  v.pending.clear();
  v.rb_used = v.readback.lo;
  ++v.frame;  // guest memory changed: texture contents are checked again
}

VkDeviceSize rb_reserve(VkDeviceSize n) {
  VkDeviceSize off = (v.rb_used + 255) & ~VkDeviceSize(255);
  if (off + n > v.readback.hi) {
    if (!v.batches.empty()) ++v.waits[kWaitFull];
    drain_completions();  // batches in flight still read the ring
    resolve_all(kWaitFull);
    off = v.readback.lo;
  }
  v.rb_used = off + n;
  return off;
}

// The clear part of an EFB copy (BP 0x52 bit 11): colour / alpha when their updates are on (BP 0x41),
// Z when Z updates are on (BP 0x40), over the copy's source rectangle, with BP 0x4F-0x51.
void efb_clear(const gx::GxState& g, uint32_t sx, uint32_t sy, uint32_t w, uint32_t h) {
  const uint32_t S = v.scale;
  begin_rendering();
  uint32_t blend = g.bp[0x41], z = g.bp[0x40];
  VkClearAttachment ca[2]{};
  uint32_t n = 0;
  const uint32_t ar = g.bp[0x4F], gb = g.bp[0x50];
  const float rgba[4] = {(ar & 255) / 255.0f, ((gb >> 8) & 255) / 255.0f, (gb & 255) / 255.0f, ((ar >> 8) & 255) / 255.0f};
  // One of colour / alpha masked on an RGBA6 EFB, SHSM_MASKED_CLEAR=1: a draw that keeps the other channel.
  const bool one_masked = ((blend >> 3) & 1) != ((blend >> 4) & 1) && (g.bp[0x43] & 7) == 1;
  const bool draw_masked = one_masked && v.masked_clear && !v.gbuf;
  if (draw_masked) {
    if (!v.dyn_valid) {  // as on_draw: the viewport is the scaled EFB, set once per rendering pass
      VkViewport vpt{0, 0, float(kEfbW * S), float(kEfbH * S), 0.0f, 1.0f};
      vkCmdSetViewport(v.cmd, 0, 1, &vpt);
    }
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v.clear_pipe[(blend >> 4) & 1]);
    VkRect2D sc{{int32_t(sx * S), int32_t(sy * S)}, {w * S, h * S}};
    vkCmdSetScissor(v.cmd, 0, 1, &sc);
    vkCmdPushConstants(v.cmd, v.clear_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof rgba, rgba);
    vkCmdDraw(v.cmd, 3, 1, 0, 0);
    // the draw path sets its pipeline, scissor and depth / cull state again (its viewport stays)
    v.last_pipe = VK_NULL_HANDLE;
    v.last_sc = {{-1, -1}, {0, 0}};
    v.last_cull = v.last_z = v.last_bp_off = ~0u;
    ++v.n_masked_drawn;
  } else if ((blend >> 3) & 1 || (blend >> 4) & 1) {
    ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ca[n].colorAttachment = 0;
    ca[n].clearValue.color = {{rgba[0], rgba[1], rgba[2], rgba[3]}};
    ++n;
  }
  if ((z >> 4) & 1) {
    ca[n].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    ca[n].clearValue.depthStencil.depth = float(g.bp[0x51] & 0xFFFFFF) / 16777216.0f;
    ++n;
  }
  VkClearRect cr{{{int32_t(sx * S), int32_t(sy * S)}, {w * S, h * S}}, 0, 1};
  if (n) vkCmdClearAttachments(v.cmd, n, ca, 1, &cr);
  v.native_ok = v.depth_ok = false;
  if ((blend >> 3 & 1) != (blend >> 4 & 1)) {
    const bool has_alpha = (g.bp[0x43] & 7) == 1;  // without EFB alpha there is nothing to keep
    v.n_masked_clears += has_alpha;
    static uint64_t total = 0;  // one rendering thread
    if (has_alpha && ++total <= 6)  // where they are, for a capture of the frame
      log_write(LogLevel::Info, "renderer: masked clear %llu at XFB copy %llu: %ux%u at (%u,%u), blend %06X, colour %06X %06X",
                (unsigned long long)total,(unsigned long long)gx::stats().xfb_copies, w, h, sx, sy, blend,
                g.bp[0x4F] & 0xFFFFFF, g.bp[0x50] & 0xFFFFFF);
    log_once(0x7E700000ull | has_alpha, LogLevel::Info, "renderer: EFB clear with only %s update (EFB format %u, %s)",
             (blend >> 3) & 1 ? "colour" : "alpha", g.bp[0x43] & 7,
             !has_alpha ? "no alpha: the same" : draw_masked ? "RGBA6: the other channel kept" : "RGBA6: both cleared");
  }
}

// The copy shaders (efb_encode.comp, efb_copy_hi.comp; efb_tile.comp: format = bits per texel) for one format and one set of
// flags. The game uses a handful, and each is a few instructions a pixel where the shader for all of them was some hundred.
VkPipeline copy_pipeline(VkShaderModule module, int32_t format, int32_t flags) {
  const uint64_t key = uint64_t(module == v.copy_hi_mod ? 1 : module == v.tile_mod ? 2 : 0) << 62 | uint64_t(uint32_t(format)) << 32 | uint32_t(flags);
  VkPipeline& p = v.copy_pipes[key];
  if (p) return p;
  const int32_t data[2] = {format, flags};
  const VkSpecializationMapEntry me[2] = {{0, 0, 4}, {1, 4, 4}};
  const VkSpecializationInfo si{2, me, sizeof data, data};
  VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
  ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  ci.stage.module = module;
  ci.stage.pName = "main";
  ci.stage.pSpecializationInfo = &si;
  ci.layout = module == v.tile_mod ? v.tlayout : v.clayout;
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
  QueryPerformanceCounter(&t1);
  log_write(LogLevel::Info, "renderer: copy shader for format %X flags %X in %.1f ms", uint32_t(format), uint32_t(flags),
            double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart));
  return p;
}

void on_efb_copy(uint32_t c) {
  if (v.prev_efb_copy) v.prev_efb_copy(c);
  const gx::GxState& g = gx::render_state();
  ++v.stats.efb_copies;
  v.state_new = true;
  ++v.tex_epoch;  // a copy can change what a texture lookup at its address answers
  if (v.world == 1) world_end();  // a copy ends the world pass: the AO belongs in what it copies
  const bool shadow_pass = v.shadow_casters != 0 && !((c >> 14) & 1);  // SHSM_SHADOW_DEPTH: what was drawn is depth
  v.shadow_casters = 0;
  if (shadow_pass) v.aa_pending = false;  // numbers, not a picture: smoothing them would invent depths
  if (v.aa_pending) smaa_run();   // and SMAA in what it copies (after the AO)
  uint32_t sx = g.bp[0x49] & 0x3FF, sy = (g.bp[0x49] >> 10) & 0x3FF;
  uint32_t w = (g.bp[0x4A] & 0x3FF) + 1, h = ((g.bp[0x4A] >> 10) & 0x3FF) + 1;
  sx = std::min(sx, kEfbW - 1);
  sy = std::min(sy, kEfbH - 1);
  w = std::min(w, kEfbW - sx);
  h = std::min(h, kEfbH - sy);
  uint32_t dest = (g.bp[0x4B] & 0xFFFFFF) << 5, stride = (g.bp[0x4D] & 0x3FF) * 32;
  bool to_xfb = (c >> 14) & 1, clear = (c >> 11) & 1;
  if (clear && !to_xfb && v.world == 2) v.world = 3;  // the scene may be drawn (again) after this: see world_draw
  uint32_t tpf = (c >> 3) & 15, fmt = tpf / 2 + (tpf & 1) * 8;
  bool half = (c >> 9) & 1, intensity = (c >> 15) & 1;
  uint32_t tw = half ? std::max(1u, w / 2) : w, th = half ? std::max(1u, h / 2) : h;
  bool depth = (g.bp[0x43] & 7) == 3 && !to_xfb;  // EFB in Z24 mode: the copy reads the depth buffer
  // Only RGBA6 has alpha; copies from the other formats read it as 255. (The phone's viewfinder is a copy of a second
  // view of the scene, drawn with its alpha: with what draws had left in the channel it was invisible.)
  const bool opaque = !to_xfb && !depth && (g.bp[0x43] & 7) != 1;
  if (depth)
    log_once(0x7E600000ull, LogLevel::Info, "renderer: depth (Z24) EFB copies in use (%s)",
             v.depth_gpu && v.gpu_tex ? "on the GPU" : "through guest memory");

  if (!to_xfb) v.last_copy[dest] = {tw, th, stride};
  uint32_t cbits = copy_bits(fmt);
  bool gpu_path = !to_xfb && v.gpu_tex && cbits && (!depth || v.depth_gpu);
  bool need_efb = !gpu_path || v.gpu_tex == 2;  // pixels for the CPU path (XFB, other formats, check)
  uint32_t row_bytes = gpu_path ? block_row_bytes(cbits, tw) : 0, rows = gpu_path ? block_rows(cbits, th) : 0;
  VkDeviceSize esz = need_efb ? VkDeviceSize(w) * h * 4 : 0, tsz = VkDeviceSize(row_bytes) * rows;
  VkDeviceSize off = rb_reserve(((esz + 255) & ~VkDeviceSize(255)) + tsz);  // one reservation: may resolve first
  VkDeviceSize toff = off + ((esz + 255) & ~VkDeviceSize(255));
  begin_cmd();
  end_rendering();
  split_mark(g_split.copy << 16 | kSplitDraws);
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  const uint32_t S = v.scale;
  if (S > 1)  // the previous copy's encode / readback may still read efb_native / depth_native
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
  auto inside = [&](const uint32_t* r) { return sx >= r[0] && sy >= r[1] && sx + w <= r[2] && sy + h <= r[3]; };
  const bool have_native = v.hi_opt && (depth ? v.depth_ok && inside(v.depth_rect) : v.native_ok && inside(v.native_rect));
  if (S > 1 && (!depth || need_efb)) {
    ++(have_native ? v.n_down_skip : v.n_down);
    if (!have_native) {
      uint32_t* r = depth ? v.depth_rect : v.native_rect;
      r[0] = sx, r[1] = sy, r[2] = sx + w, r[3] = sy + h;
      (depth ? v.depth_ok : v.native_ok) = true;
    }
  }
  if (S > 1 && !depth && !have_native) {  // the native-size pixels every CPU-visible result is made from
    const VkPipelineLayout dl = v.down_lin ? v.zlayout : v.clayout;
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.down_lin ? v.down_lin_pipe : v.down_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dl, 0, 1, v.down_lin ? &v.down_lin_set : &v.down_set, 0,
                            nullptr);
    int32_t dp[8] = {int32_t(sx), int32_t(sy), int32_t(w), int32_t(h), int32_t(S), 0, 0, 0};
    vkCmdPushConstants(v.cmd, dl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dp, dp);
    vkCmdDispatch(v.cmd, (w + 7) / 8, (h + 7) / 8, 1);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
  }
  VkBufferImageCopy r{};
  r.bufferOffset = off;
  r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  r.imageOffset = {int32_t(sx), int32_t(sy), 0};
  r.imageExtent = {w, h, 1};
  if (need_efb && !depth) vkCmdCopyImageToBuffer(v.cmd, v.efb_src->img, VK_IMAGE_LAYOUT_GENERAL, v.readback.buf, 1, &r);
  if (depth && need_efb && S > 1 && have_native) {
    vkCmdCopyImageToBuffer(v.cmd, v.depth_native.img, VK_IMAGE_LAYOUT_GENERAL, v.readback.buf, 1, &r);
    mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
  } else if (depth && need_efb && S > 1) {  // centre sample of each scaled block -> native float depth -> readback
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.downz_pipe);
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.zlayout, 0, 1, &v.downz_set, 0, nullptr);
    int32_t dp[8] = {int32_t(sx), int32_t(sy), int32_t(w), int32_t(h), int32_t(S), 0, 0, 0};
    vkCmdPushConstants(v.cmd, v.zlayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof dp, dp);
    vkCmdDispatch(v.cmd, (w + 7) / 8, (h + 7) / 8, 1);
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyImageToBuffer(v.cmd, v.depth_native.img, VK_IMAGE_LAYOUT_GENERAL, v.readback.buf, 1, &r);
    mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
  } else if (depth && need_efb) {
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy rd = r;
    rd.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    vkCmdCopyImageToBuffer(v.cmd, v.efb_depth.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v.readback.buf, 1, &rd);
    barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    mem_barrier(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
  }
  CopyTex* ct = nullptr;
  if (!to_xfb) {  // the blur copies a small picture into the corner of a larger copy, then draws from the larger
    const uint32_t end = dest + block_rows(cbits ? cbits : 16, th) * stride;
    for (auto& kv : v.copytex)
      if (kv.second.gen && dest < kv.second.addr + kv.second.bytes && kv.second.addr < end) kv.second.covered = true;
  }
  if (gpu_path) {
    CopyTex& t = v.copytex[copy_key(dest, tw, th)];
    t.used = v.xfb_copies;
    if (!t.enc.img) {
      t.tw = tw;
      t.th = th;
      t.enc = make_general_image(tw, th, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
      t.enc_set = alloc_compute_set();
      set_storage_pair(t.enc_set, v.efb_src->view, t.enc.view);
      if (S > 1) {
        t.enc_hi = make_general_image(tw * S, th * S, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT);
        t.enc_hi_set = alloc_compute_set();
        set_storage_pair(t.enc_hi_set, v.efb_color.view, t.enc_hi.view);
      }
      t.tile_set = take_set(v.cpool, v.tdsl);
      VkDescriptorImageInfo ii{VK_NULL_HANDLE, t.enc.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo bi{v.readback.buf, 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet wd[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
      wd[0].dstSet = wd[1].dstSet = t.tile_set;
      wd[0].dstBinding = 0;
      wd[1].dstBinding = 1;
      wd[0].descriptorCount = wd[1].descriptorCount = 1;
      wd[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
      wd[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      wd[0].pImageInfo = &ii;
      wd[1].pBufferInfo = &bi;
      vkUpdateDescriptorSets(v.dev, 2, wd, 0, nullptr);
    }
    // Will a draw sample this copy? Most copies are not drawn from (one scratch address gets ~7
    // full-screen copies a frame and one of them is sampled), and frames repeat: a copy is
    // identified by its format, flags, source rectangle and its position among this frame's copies
    // to the address, and does what the copy with that signature did the last two times. A new
    // signature: yes.
    if (t.gen) {
      uint8_t& hh = t.sampled_by_sig[t.sig];
      hh = uint8_t(hh << 1 | (t.sampled_gen == t.gen ? 1 : 0));
      t.sampled_hist = uint8_t(t.sampled_hist << 1 | (t.sampled_gen == t.gen ? 1 : 0));
    }
    if (t.frame != v.xfb_copies) {
      t.frame = v.xfb_copies;
      t.ordinal = 0;
    }
    t.sig = hash64(reinterpret_cast<const uint8_t*>(std::array<uint32_t, 8>{fmt, uint32_t(half), uint32_t(intensity), sx, sy, w, h,
                                                                           t.ordinal++}.data()), 32);
    bool prev_sampled = true;
    if (auto it = t.sampled_by_sig.find(t.sig); it != t.sampled_by_sig.end()) prev_sampled = (it->second & 3) != 0;
    if (!v.hi_opt || shadow_pass) prev_sampled = true;
    if (depth) prev_sampled = false;  // depth copies are sampled at native size (Z textures)
    if (v.filter_native && !depth && S > 1 && t.tapped_frame != ~0ull && v.xfb_copies - t.tapped_frame <= 2) {
      prev_sampled = false;  // a filter's work buffer (tapped in this frame or the two before): native size
      ++v.n_filter_native;
    }
    t.cfmt = fmt;
    t.shadow16 = shadow_pass && fmt == 0xB && !half && !intensity;
    t.stride = stride;
    t.bytes = block_rows(cbits, th) * stride;
    ++t.gen;
    t.addr = dest;
    t.pending = true;
    t.covered = false;
    t.valid = false;
    // decodes of the previous copy may still be reading the encoded image
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    int32_t pc[8] = {int32_t(sx), int32_t(sy), int32_t(w), int32_t(h), int32_t(tw), int32_t(th), int32_t(fmt),
                     (half ? 1 : 0) | (intensity ? 2 : 0) | (t.shadow16 && S == 1 ? 4 : 0) | (opaque ? 8 : 0)};
    if (depth) {  // from the depth buffer (efb_encode_z.comp)
      if (!t.encz_set) {
        t.encz_set = take_set(v.ezpool, v.ezdsl);
        VkDescriptorImageInfo zi[2] = {{v.ezsampler, v.efb_depth.view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                                       {VK_NULL_HANDLE, t.enc.view, VK_IMAGE_LAYOUT_GENERAL}};
        VkWriteDescriptorSet zw[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
        for (int i = 0; i < 2; ++i) {
          zw[i].dstSet = t.encz_set;
          zw[i].dstBinding = uint32_t(i);
          zw[i].descriptorCount = 1;
          zw[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
          zw[i].pImageInfo = &zi[i];
        }
        vkUpdateDescriptorSets(v.dev, 2, zw, 0, nullptr);
      }
      barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
              VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
              VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
      pc[7] = (half ? 1 : 0) | int32_t(S << 8);
      vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.encz_pipe);
      vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.ezlayout, 0, 1, &t.encz_set, 0, nullptr);
      vkCmdPushConstants(v.cmd, v.ezlayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
      vkCmdDispatch(v.cmd, (tw + 7) / 8, (th + 7) / 8, 1);
      barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL,
              VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
              VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
      ++v.n_depth_gpu;
    } else {
      vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, copy_pipeline(v.enc_mod, pc[6], pc[7]));
      vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.clayout, 0, 1, &t.enc_set, 0, nullptr);
      vkCmdPushConstants(v.cmd, v.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
      vkCmdDispatch(v.cmd, (tw + 7) / 8, (th + 7) / 8, 1);
    }
    if (S > 1 && !prev_sampled && !depth) ++v.n_hi_skip;
    t.dbg_route <<= 2;
    if (S > 1 && prev_sampled) {  // from the scaled EFB: what draws sample (copy_texture_desc)
      DecodedTex* only = nullptr;
      uint32_t only_fmt = 0, nhi = 0;
      bool any_pal = false;  // efb_copy_hi.comp has no palette: such copies take the encoded route
      for (auto& kv : t.dec)
        if ((kv.first & kHiKey) && kv.second.im.img) {
          ++nhi;
          only = &kv.second;
          only_fmt = kv.first & 0xFF;
          any_pal |= kv.second.pal;
        }
      int32_t ph[8] = {int32_t(sx * S), int32_t(sy * S), int32_t(w * S), int32_t(h * S), int32_t(tw * S), int32_t(th * S),
                       int32_t(fmt), (half ? 1 : 0) | (intensity ? 2 : 0) | (t.shadow16 ? 4 : 0) | (opaque ? 8 : 0)};
      if (v.hi_opt && nhi == 1 && !t.force_enc && !any_pal) {  // one texture format reads it: straight into its decoded image
        if (!only->fused_set) {
          only->fused_set = alloc_compute_set();
          set_storage_pair(only->fused_set, v.efb_color.view, only->im.view);
        }
        // earlier draws of this command buffer may still sample the previous picture
        mem_barrier(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        ph[7] |= int32_t(only_fmt << 8);
        vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, copy_pipeline(v.copy_hi_mod, ph[6], ph[7]));
        vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.clayout, 0, 1, &only->fused_set, 0, nullptr);
        vkCmdPushConstants(v.cmd, v.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ph, ph);
        vkCmdDispatch(v.cmd, (tw * S + 7) / 8, (th * S + 7) / 8, 1);
        mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
        only->gen = t.gen;
        t.dbg_route |= 1;
        ++v.n_hi_fused;
        ++v.stats.texture_uploads;
      } else {  // format not known yet, or several: the encoded image, decoded when sampled
        vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, copy_pipeline(v.enc_mod, ph[6], ph[7]));
        vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.clayout, 0, 1, &t.enc_hi_set, 0, nullptr);
        vkCmdPushConstants(v.cmd, v.clayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ph, ph);
        vkCmdDispatch(v.cmd, (tw * S + 7) / 8, (th * S + 7) / 8, 1);
        t.enc_hi_gen = t.gen;
        t.dbg_route |= 2;
        ++v.n_hi_enc;
      }
    }
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    // the guest bytes, tiled, into the readback ring
    vkCmdBindPipeline(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, copy_pipeline(v.tile_mod, int32_t(cbits), 0));
    vkCmdBindDescriptorSets(v.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, v.tlayout, 0, 1, &t.tile_set, 0, nullptr);
    uint32_t words = row_bytes / 4 * rows;
    int32_t tp[8] = {int32_t(tw), int32_t(th), int32_t(cbits), int32_t(row_bytes / 4), int32_t(rows), int32_t(toff / 4), 0, 0};
    vkCmdPushConstants(v.cmd, v.tlayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof tp, tp);
    vkCmdDispatch(v.cmd, (words + 63) / 64, 1, 1);
    mem_barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                VK_ACCESS_2_HOST_READ_BIT);
    ct = &t;
  }
  // The picture at the internal resolution: to the presenter's next slot (swapchain window) and,
  // for SHSM_SHOT_HIRES, to a PNG. Guest memory still gets the native XFB below.
  int slot = -1;
  bool hires_shot = false;
  if (to_xfb) {
    VkImageCopy ic{};
    ic.srcSubresource = ic.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    ic.srcOffset = {int32_t(sx * S), int32_t(sy * S), 0};
    ic.extent = {w * S, h * S, 1};
    if (VkImage si = presenter_slot_acquire(&slot)) {
      mem_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
      vkCmdCopyImage(v.cmd, v.efb_color.img, VK_IMAGE_LAYOUT_GENERAL, si, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    }
    hires_shot = v.shot_every && (v.xfb_copies + 1) % v.shot_every == 0;
    if (hires_shot) {
      VkDeviceSize need = VkDeviceSize(w) * h * S * S * 4;
      if (v.shot.size < need) {
        if (v.shot.buf) {
          vkDestroyBuffer(v.dev, v.shot.buf, nullptr);
          vkFreeMemory(v.dev, v.shot.mem, nullptr);
        }
        v.shot = make_buffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
      }
      VkBufferImageCopy rs{};
      rs.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      rs.imageOffset = ic.srcOffset;
      rs.imageExtent = ic.extent;
      vkCmdCopyImageToBuffer(v.cmd, v.efb_color.img, VK_IMAGE_LAYOUT_GENERAL, v.shot.buf, 1, &rs);
      if (post::present_filter_on()) {
        // the presenter's letterbox: the 16:9 picture as large as the screen allows
        uint32_t dw = v.screen_w, dh = uint32_t(double(v.screen_w) * 9.0 / 16.0);
        if (dh > v.screen_h) dh = v.screen_h, dw = uint32_t(double(v.screen_h) * 16.0 / 9.0);
        if (!v.shot_scaler.ready()) v.shot_scaler.init(v.dev, v.memprops);
        if (v.shot_screen.size < VkDeviceSize(dw) * dh * 4) {
          if (v.shot_screen.buf) {
            vkDestroyBuffer(v.dev, v.shot_screen.buf, nullptr);
            vkFreeMemory(v.dev, v.shot_screen.mem, nullptr);
          }
          v.shot_screen = make_buffer(VkDeviceSize(dw) * dh * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
        }
        mem_barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        VkImage scaled = v.shot_scaler.record(v.cmd, v.efb_color.view, ic.srcOffset.x, ic.srcOffset.y, w * S, h * S, dw, dh);
        VkBufferImageCopy ss{};
        ss.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        ss.imageExtent = {dw, dh, 1};
        vkCmdCopyImageToBuffer(v.cmd, scaled, VK_IMAGE_LAYOUT_GENERAL, v.shot_screen.buf, 1, &ss);
        v.shot_dw = dw, v.shot_dh = dh;
      }
    }
  }
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
          VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
  if (g_split.mode) {
    char b[96];
    std::snprintf(b, sizeof b, "%ux%u at %u,%u fmt %X%s%s, %s", w, h, sx, sy, fmt, half ? " half" : "", depth ? " depth" : "",
                  to_xfb ? "picture" : v.copytex.empty() ? "" : "texture");
    split_mark(g_split.copy << 16 | kSplitCopy);
    g_split.note[g_split.copy << 16 | kSplitCopy] = b;
  }
  if (clear) {
    efb_clear(g, sx, sy, w, h);
    if (g_split.mode) end_rendering(), split_mark(g_split.copy << 16 | kSplitClear);
  }
  ++g_split.copy;
  g_split.draw = 0;

  if (!to_xfb) {
    v.pending.push_back({off, toff, w, h, fmt, dest, stride, block_rows(cbits ? cbits : 16, th) * stride, row_bytes, rows,
                         half, intensity, ct != nullptr, need_efb, opaque, depth, ct, ct ? ct->gen : 0});
    if (!v.gpu_tex) resolve_all(kWaitSample);  // the old path: one wait per copy
    else submit_early();  // the copy's passes start on the GPU now
    return;
  }
  ++v.xfb_copies;
  texpool::frame_end();
  // Vk::defer: no wait here. (A frame with a full-resolution screenshot or the brightness hook
  // takes the waiting path: both read the picture on this thread.)
  const bool handed = v.defer && !hires_shot && !v.bright_hook && frame_handover(off, w, h, dest, stride, g.bp[0x4E] & 0x1FF);
  if (handed) {
  } else if (v.pending.empty()) {
    ++v.waits[kWaitXfb];
    flush_probed(kWaitXfb);
  } else {
    resolve_all(kWaitXfb);
  }
  split_frame();
  evict_textures();
  evict_copies();
  hd_frame();
  log_once(0x7E900000ull | (dest >> 8), LogLevel::Info, "renderer: XFB copy %ux%u at (%u,%u) to 0x%08X", w, h, sx, sy, dest);
  if (slot >= 0) presenter_slot_publish(slot, w * S, h * S, dest);
  if (hires_shot) {
    std::filesystem::path dir = std::filesystem::path(run_dir()) / "shots";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char name[64];
    std::snprintf(name, sizeof name, "hires_%06llu.png", (unsigned long long)v.xfb_copies);
    std::string path = (dir / name).string();
    // Opaque, as the XFB is: the EFB's alpha is the game's data (some keep object IDs and
    // bloom masks there), and viewers showed it as white in the shots (replay cockpit7200 at 2x).
    uint32_t* shot_px = reinterpret_cast<uint32_t*>(v.shot.map);
    for (size_t i = 0, n = size_t(w) * S * h * S; i < n; ++i) shot_px[i] |= 0xFF000000u;
    if (write_png_rgba(path.c_str(), w * S, h * S, shot_px))
      log_write(LogLevel::Info, "screenshot %s (%ux%u, internal resolution %ux)", path.c_str(), w * S, h * S, S);
    if (v.shot_dw) {
      std::snprintf(name, sizeof name, "screen_%06llu.png", (unsigned long long)v.xfb_copies);
      path = (dir / name).string();
      if (write_png_rgba(path.c_str(), v.shot_dw, v.shot_dh, reinterpret_cast<const uint32_t*>(v.shot_screen.map)))
        log_write(LogLevel::Info, "screenshot %s (%ux%u: the presenter filter's output)", path.c_str(), v.shot_dw, v.shot_dh);
      v.shot_dw = 0;
    }
  }
  Scoped out(kCopyOut);
  const uint32_t* px = reinterpret_cast<const uint32_t*>(v.readback.map + off);
  static LARGE_INTEGER last{};
  static uint64_t last_frames = 0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (!last.QuadPart) last = now;
  double el = double(now.QuadPart - last.QuadPart) / double(g_qpf.QuadPart);
  if (el >= 5.0) {
    uint64_t n = v.stats.efb_copies - last_frames;
    char buf[3000];
    int k = std::snprintf(buf, sizeof buf, "renderer: %.1f frames/s (XFB copies), %.1f EFB copies/s (XFB + texture), per copy:",
                          double(v.xfb_copies - g_last_xfb) / el, n / el);
    for (int i = 0; i < kTimers; ++i) {
      k += std::snprintf(buf + k, sizeof buf - k, " %s %.2f ms", kTimerName[i], n ? tsc_seconds(double(g_time[i])) * 1000.0 / n : 0.0);
      g_time[i] = 0;
    }
    k += std::snprintf(buf + k, sizeof buf - k, " | GPU %.2f ms, %.0f draws per copy (%.0f recorded, %llu submits, %llu early)",
                       n ? v.gpu_ms / n : 0.0, n ? double(v.stats.draws - v.draws_logged) / n : 0.0, n ? double(v.n_vk_draws) / n : 0.0,
                       (unsigned long long)v.stats.submits, (unsigned long long)v.early_submits);
    uint64_t frames = v.xfb_copies - g_last_xfb;
    if (frames) auto_scale_note(double(frames) / el, v.gpu_ms / double(frames), double(v.stats.draws - v.draws_logged) / double(frames));
    k += std::snprintf(buf + k, sizeof buf - k, " | GPU waits per XFB copy %.2f (",
                       frames ? double(v.stats.submits - g_last_submits) / frames : 0.0);
    for (int i = 0; i < kWaitReasons; ++i) {
      k += std::snprintf(buf + k, sizeof buf - k, "%s%s %llu", i ? ", " : "", kWaitName[i], (unsigned long long)v.waits[i]);
      v.waits[i] = 0;
    }
    k += std::snprintf(buf + k, sizeof buf - k, ")");
    k += std::snprintf(buf + k, sizeof buf - k,
                       " | textures per frame: %.0f hashed (%.2f MB, %.2f ms), %.2f uploaded (%.3f MB, %.2f ms)",
                       frames ? double(v.tex_hashes) / frames : 0.0, frames ? v.tex_hash_bytes / 1048576.0 / frames : 0.0,
                       frames ? tsc_seconds(v.tex_hash_s) * 1000.0 / frames : 0.0, frames ? double(v.tex_uploads) / frames : 0.0,
                       frames ? v.tex_upload_bytes / 1048576.0 / frames : 0.0, frames ? tsc_seconds(v.tex_upload_s) * 1000.0 / frames : 0.0);
    k += std::snprintf(buf + k, sizeof buf - k, ", lookups %.0f memo / %.0f full",
                       frames ? double(v.tex_memo_hits) / frames : 0.0, frames ? double(v.tex_memo_misses) / frames : 0.0);
    v.tex_memo_hits = v.tex_memo_misses = 0;
    v.tex_hash_s = v.tex_upload_s = 0;
    v.tex_hash_bytes = v.tex_hashes = v.tex_uploads = v.tex_upload_bytes = 0;
    if (v.scale > 1) {
      k += std::snprintf(buf + k, sizeof buf - k,
                         " | scaled copies: downsampled %llu (reused %llu), one pass %llu, encoded %llu (decoded %llu), none %llu, sampled native %llu",
                         (unsigned long long)v.n_down, (unsigned long long)v.n_down_skip, (unsigned long long)v.n_hi_fused,
                         (unsigned long long)v.n_hi_enc, (unsigned long long)v.n_hi_dec, (unsigned long long)v.n_hi_skip,
                         (unsigned long long)v.n_native_fallback);
      v.n_down = v.n_down_skip = v.n_hi_fused = v.n_hi_enc = v.n_hi_dec = v.n_hi_skip = v.n_native_fallback = 0;
    }
    k += std::snprintf(buf + k, sizeof buf - k, " | texture slots %u of %u (%zu textures, %.0f MB, %llu dropped)", descs_used(),
                       v.desc_limit, v.textures.size(), double(v.tex_bytes) / 1048576.0, (unsigned long long)v.n_evicted);
    k += std::snprintf(buf + k, sizeof buf - k, " | copy textures %zu (%.0f MB, %llu dropped)", v.copytex.size(),
                       double(v.copy_bytes) / 1048576.0, (unsigned long long)v.n_copies_dropped);
    if (v.hd_on)
      k += std::snprintf(buf + k, sizeof buf - k, " | HD textures %llu loaded, %.0f MB held, %llu dropped", (unsigned long long)v.n_hd_loaded,
                         double(v.hd_bytes) / 1048576.0, (unsigned long long)v.n_hd_dropped);
    if (v.n_depth_gpu) {
      k += std::snprintf(buf + k, sizeof buf - k, " | depth copies on the GPU %llu", (unsigned long long)v.n_depth_gpu);
      v.n_depth_gpu = 0;
    }
    if (g_spec.mode) {
      k += std::snprintf(buf + k, sizeof buf - k, " | specialised shaders %u of %zu ready (compile %.0f ms each, max %.0f), %.1f %% of draws",
                         g_spec.built.load(), g_spec.table.size(), double(g_spec_us) / 1000.0 / std::max(1u, g_spec.built.load()),
                         double(g_spec_max_us) / 1000.0,
                         g_spec.special ? 100.0 * double(g_spec.special) / double(g_spec.special + g_spec.general) : 0.0);
      g_spec.special = g_spec.general = 0;
    }
    if (v.rt_on) k += rt::stats_line(buf + k, sizeof buf - k);
    if (gx::hooks().cp_times && frames) {  // who waits for whom: the CP for commands, the game for FIFO space
      static double last_idle = 0, last_stall = 0;
      double idle = 0, stall = 0;
      gx::hooks().cp_times(&idle, &stall);
      k += std::snprintf(buf + k, sizeof buf - k, " | per frame: CP thread without commands %.2f ms, game waiting for FIFO space %.2f ms",
                         (idle - last_idle) / frames, (stall - last_stall) / frames);
      last_idle = idle;
      last_stall = stall;
    }
    k += gpu_thread_stats(buf + k, sizeof buf - k, frames);  // SHSM_GPU_THREAD=1
    if (v.defer) {
      k += std::snprintf(buf + k, sizeof buf - k,
                         " | frames in flight: %llu handed over, %llu frame-end draw dones answered early (after %.2f ms per frame for the frame's tokens), waited for the frame before %llu times (%.2f ms per frame)",
                         (unsigned long long)v.n_handed, (unsigned long long)v.n_early_done, frames ? v.token_wait_ms / frames : 0.0,
                         (unsigned long long)v.n_settle_waits, frames ? v.settle_ms / frames : 0.0);
      v.n_handed = v.n_early_done = v.n_settle_waits = 0;
      v.settle_ms = v.token_wait_ms = 0;
    }
    if (v.n_tok_deferred) {
      k += std::snprintf(buf + k, sizeof buf - k, " | tokens without a CP wait %llu (interrupt after %.2f ms, max %.1f)",
                         (unsigned long long)v.n_tok_deferred, v.tok_ms / double(v.n_tok_deferred), v.tok_ms_max);
      v.n_tok_deferred = 0;
      v.tok_ms = v.tok_ms_max = 0;
    }
    if (v.n_masked_clears) {
      k += std::snprintf(buf + k, sizeof buf - k, " | RGBA6 clears with one of colour / alpha masked %llu (%llu kept the other)",
                         (unsigned long long)v.n_masked_clears, (unsigned long long)v.n_masked_drawn);
      v.n_masked_clears = v.n_masked_drawn = 0;
    }
    if (v.n_pal_dec) {
      k += std::snprintf(buf + k, sizeof buf - k, " | paletted copy decodes on the GPU %llu, %llu with a new palette (%llu images, %.0f MB)",
                         (unsigned long long)v.n_pal_dec, (unsigned long long)v.n_pal_updates, (unsigned long long)v.n_pal_images,
                         double(v.pal_image_bytes) / 1048576.0);
      v.n_pal_updates = 0;
      v.n_pal_dec = 0;
    }
    if (v.z_clamp) {
      k += std::snprintf(buf + k, sizeof buf - k, " | far-clamped draws %llu", (unsigned long long)v.n_z_clamp);
      v.n_z_clamp = 0;
    }
    if (v.dst_alpha) {
      k += std::snprintf(buf + k, sizeof buf - k, " | destination alpha draws %llu (%llu dual-source, %llu left as TEV alpha)",
                         (unsigned long long)v.n_dst_alpha, (unsigned long long)v.n_dst_alpha_dual,
                         (unsigned long long)v.n_dst_alpha_skipped);
      v.n_dst_alpha = v.n_dst_alpha_dual = v.n_dst_alpha_skipped = 0;
    }
    if (g_probe_on) {
      char pb[900];
      int j = std::snprintf(pb, sizeof pb, "renderer waits per frame (%llu frames):", (unsigned long long)frames);
      for (int i = 0; i < kPkKinds; ++i) {
        WaitProbe& p = g_probe[i];
        if (p.n && frames)
          j += std::snprintf(pb + j, sizeof pb - j,
                             " | %s %.2f x, %.2f ms (max %.1f), CP backlog at %llu of %llu (avg %llu bytes), game wrote during %llu (avg %llu bytes)",
                             kPkName[i], double(p.n) / frames, p.ms / frames, p.max_ms, (unsigned long long)p.with_backlog,
                             (unsigned long long)p.n, (unsigned long long)(p.with_backlog ? p.backlog_bytes / p.with_backlog : 0),
                             (unsigned long long)p.grew, (unsigned long long)(p.grew ? p.grown_bytes / p.grew : 0));
        p = WaitProbe{};
      }
      log_write(LogLevel::Info, "%s", pb);
    }
    static const bool copy_dbg = std::getenv("SHSM_RES_COPY_DEBUG") != nullptr;  // dev: per copy address
    if (copy_dbg && v.scale > 1)
      for (auto& kv : v.copytex) {
        CopyTex& t = kv.second;
        std::string var;
        for (auto& d : t.dec) {
          char b[40];
          std::snprintf(b, sizeof b, " %s%X%s", (d.first & kHiKey) ? "hi" : "nat", uint32_t(d.first & 0xFF), d.second.gen == t.gen ? "*" : "");
          var += b;
        }
        log_write(LogLevel::Info, "  copy 0x%08X %ux%u cfmt %X gen %llu sampled-hist %02X routes %04X force_enc %d native %u hidec %u |%s",
                  uint32_t(kv.first), t.tw, t.th, t.cfmt, (unsigned long long)t.gen, t.sampled_hist, t.dbg_route & 0xFFFF,
                  t.force_enc, t.dbg_native, t.dbg_hidec, var.c_str());
        t.dbg_native = t.dbg_hidec = 0;
      }
    if (v.gpu_tex == 2)
      k += std::snprintf(buf + k, sizeof buf - k, " check ok %llu bad %llu, tiled ok %llu bad %llu",
                         (unsigned long long)v.check_ok, (unsigned long long)v.check_bad,
                         (unsigned long long)v.tile_ok, (unsigned long long)v.tile_bad);
    g_last_xfb = v.xfb_copies;
    g_last_submits = v.stats.submits;
    v.gpu_ms = 0;
    v.draws_logged = v.stats.draws;
    v.n_vk_draws = 0;
    log_write(LogLevel::Info, "%s", buf);
    last = now;
    last_frames = v.stats.efb_copies;
  }
  if (handed) {  // the completion thread does the rest once the GPU has the picture
    v.world = 0;
    world_frame_end();
    ++v.frame;
    return;
  }
  if (v.xfb_hook) v.xfb_hook(px, w, h);
  refl_ambient(px, w, h);
  if (v.xfb_hash) log_xfb_hash(v.xfb_copies, px, w, h);
  if (v.bright_hook && w > 64 && h > 64) {  // middle of the picture, away from the HUD
    uint64_t sum = 0, n = 0;
    for (uint32_t y = h / 4; y < h * 3 / 4; y += 4)
      for (uint32_t x = w / 6; x < w * 5 / 6; x += 4) {
        uint32_t c = px[size_t(y) * w + x];
        sum += (c & 255) + ((c >> 8) & 255) + ((c >> 16) & 255);
        n += 3;
      }
    v.bright_hook(uint32_t(sum / n));
  }
  write_xfb(px, w, h, dest, stride, g.bp[0x4E] & 0x1FF);
  v.world = 0;  // the next frame's world pass is looked for again
  world_frame_end();
  v.rb_used = v.readback.lo;
  ++v.frame;  // texture content is checked again once per frame
}

VkShaderModule shader(const uint32_t* code, size_t bytes) {
  VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
  ci.codeSize = bytes;
  ci.pCode = code;
  VkShaderModule m;
  VKCHECK(vkCreateShaderModule(v.dev, &ci, nullptr, &m));
  return m;
}
}  // namespace

void set_xfb_rgba_hook(void (*fn)(const uint32_t*, uint32_t, uint32_t)) { v.xfb_hook = fn; }
void set_xfb_brightness_hook(void (*fn)(uint32_t)) { v.bright_hook = fn; }
const RendererStats& renderer_stats() { return v.stats; }
uint32_t renderer_scale() { return v.scale; }

void renderer_replay_resolve_copies() {
  gpu_thread_call([] {
    drain_completions();
    resolve_all(kWaitSync);
  });
}

void renderer_replay_start_clear() {
  gpu_thread_call([] {
    const gx::GxState& g = gx::render_state();
    if (!((g.bp[0x52] >> 11) & 1)) return;
    uint32_t sx = std::min(g.bp[0x49] & 0x3FF, kEfbW - 1), sy = std::min((g.bp[0x49] >> 10) & 0x3FF, kEfbH - 1);
    uint32_t w = std::min((g.bp[0x4A] & 0x3FF) + 1, kEfbW - sx), h = std::min(((g.bp[0x4A] >> 10) & 0x3FF) + 1, kEfbH - sy);
    efb_clear(g, sx, sy, w, h);
    log_write(LogLevel::Info, "renderer: replay starts from the clear of the frame's previous copy (%ux%u at %u,%u, Z %s, colour %s)", w, h,
              sx, sy, (g.bp[0x40] >> 4) & 1 ? "on" : "off", (g.bp[0x41] >> 3) & 3 ? "on" : "off");
  });
}
void rt_ao_toggle() { rt::toggle(); }
void rt_gi_toggle() { rt::toggle_gi(); }
void rt_shadows_toggle() { rt::toggle_shadows(); }
void rt_refl_toggle() { rt::toggle_refl(); }
void rt_refl_debug() { rt::cycle_refl_debug(); }

bool renderer_init(std::string* err) {
  QueryPerformanceFrequency(&g_qpf);
  QueryPerformanceCounter(&g_qpc0);
  g_tsc0 = __rdtsc();
  VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
  app.pApplicationName = "shsm";
  app.apiVersion = VK_API_VERSION_1_3;
  VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &app;
  // Surface extensions for the swapchain presenter (swapchain.cpp), when the loader has them.
  std::vector<const char*> iexts;
  {
    uint32_t ne = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> ep(ne);
    vkEnumerateInstanceExtensionProperties(nullptr, &ne, ep.data());
    bool surf = false, win = false, space = false;
    for (auto& e : ep) {
      surf |= std::strcmp(e.extensionName, VK_KHR_SURFACE_EXTENSION_NAME) == 0;
      win |= std::strcmp(e.extensionName, "VK_KHR_win32_surface") == 0;
      space |= std::strcmp(e.extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0;
    }
    if (surf && win) iexts = {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_win32_surface"};
    if (surf && win && space && hdr_wanted()) iexts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
  }
  ici.enabledExtensionCount = uint32_t(iexts.size());
  ici.ppEnabledExtensionNames = iexts.data();
  const char* layers[] = {"VK_LAYER_KHRONOS_validation"};
  const char* val = std::getenv("SHSM_VK_VALIDATION");
  if (val && *val == '1') {
    ici.enabledLayerCount = 1;
    ici.ppEnabledLayerNames = layers;
  }
  if (vkCreateInstance(&ici, nullptr, &v.inst) != VK_SUCCESS) {
    *err = "vkCreateInstance failed (Vulkan 1.3 driver?)";
    return false;
  }
  uint32_t n = 0;
  vkEnumeratePhysicalDevices(v.inst, &n, nullptr);
  std::vector<VkPhysicalDevice> devs(n);
  vkEnumeratePhysicalDevices(v.inst, &n, devs.data());
  const char* const wanted = std::getenv("SHSM_GPU");  // dev: a part of the card's name, to measure on another one
  for (auto d : devs) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(d, &p);
    if (p.apiVersion < VK_API_VERSION_1_3 || (wanted && *wanted && !std::strstr(p.deviceName, wanted))) continue;
    if (!v.phys || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) v.phys = d;
  }
  if (!v.phys) {
    *err = "no Vulkan 1.3 GPU";
    return false;
  }
  VkPhysicalDeviceProperties props;
  vkGetPhysicalDeviceProperties(v.phys, &props);
  vkGetPhysicalDeviceMemoryProperties(v.phys, &v.memprops);
  vkGetPhysicalDeviceQueueFamilyProperties(v.phys, &n, nullptr);
  std::vector<VkQueueFamilyProperties> qf(n);
  vkGetPhysicalDeviceQueueFamilyProperties(v.phys, &n, qf.data());
  for (uint32_t i = 0; i < n; ++i)
    if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
      v.qfam = i;
      break;
    }
  float prio = 1.0f;
  VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
  qci.queueFamilyIndex = v.qfam;
  qci.queueCount = 1;
  qci.pQueuePriorities = &prio;
  VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  f13.dynamicRendering = VK_TRUE;
  f13.synchronization2 = VK_TRUE;
  f13.shaderDemoteToHelperInvocation = VK_TRUE;  // `discard` (alpha test) in SPIR-V 1.6
  VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
  f12.pNext = &f13;
  f12.descriptorIndexing = VK_TRUE;
  f12.runtimeDescriptorArray = VK_TRUE;
  f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
  f12.descriptorBindingPartiallyBound = VK_TRUE;
  f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
  f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
  f12.scalarBlockLayout = VK_TRUE;
  VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  f2.features.shaderSampledImageArrayDynamicIndexing = VK_TRUE;  // the texture table, by push constants
  f2.pNext = &f12;
  VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
  dci.pNext = &f2;
  dci.queueCreateInfoCount = 1;
  dci.pQueueCreateInfos = &qci;
  std::vector<const char*> dexts;
  bool have_swapchain = false;
  if (!iexts.empty()) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(v.phys, nullptr, &ne, nullptr);
    std::vector<VkExtensionProperties> ep(ne);
    vkEnumerateDeviceExtensionProperties(v.phys, nullptr, &ne, ep.data());
    for (auto& e : ep) have_swapchain |= std::strcmp(e.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0;
  }
  if (have_swapchain) dexts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
  // Ray tracing (SHSM_RT_AO=1): ray queries + acceleration structures, only when asked for.
  if (rt::requested() && rt::device_support(v.phys)) {
    v.rt_on = true;
    v.rt_share = rt::shadows_requested();
    v.rt_mat = rt::refl_requested();
    v.mat_on = v.rt_mat || mat::survey_on();
    if (v.mat_on) mat::load_tables();
    if (const char* e = std::getenv("SHSM_RT_WORLD_PREV"))  // see the XFB copy: the first frame has no previous one
      for (uint32_t& n : v.world_prev_n) n = uint32_t(std::atoi(e));
    f12.bufferDeviceAddress = VK_TRUE;
    f2.features.independentBlend = VK_TRUE;  // the normals target is never blended
    rt::device_enable(dexts, &f13.pNext);
  }
  if (const char* e = std::getenv("SHSM_Z_CLAMP")) v.z_clamp = std::atoi(e) != 0;
  if (const char* e = std::getenv("SHSM_SHADOW_DEPTH")) v.shadow_depth = std::atoi(e) != 0;
  if (v.z_clamp) log_write(LogLevel::Info, "renderer: far depth clamped to 24 bits (SHSM_Z_CLAMP=1)");
  if (const char* e = std::getenv("SHSM_DST_ALPHA")) v.dst_alpha = std::atoi(e) != 0;
  if (v.dst_alpha) {
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(v.phys, &have);
    v.dual_ok = have.dualSrcBlend == VK_TRUE;
    f2.features.dualSrcBlend = have.dualSrcBlend;
    log_write(LogLevel::Info, "renderer: destination alpha on (SHSM_DST_ALPHA=1; dual-source blending %s)",
              v.dual_ok ? "available" : "missing: blends that read the source alpha keep the TEV alpha");
  }
  if (hdtex::init()) {  // SHSM_HD_TEXTURES: the pack is BC1 and BC3
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(v.phys, &have);
    v.hd_on = have.textureCompressionBC == VK_TRUE;
    f2.features.textureCompressionBC = have.textureCompressionBC;
    if (!v.hd_on) log_write(LogLevel::Warn, "hd textures: the GPU cannot read BC textures: off");
  }
  if (const char* e = std::getenv("SHSM_ANISO")) v.aniso = float(std::atoi(e));
  const char* soft_env = std::getenv("SHSM_SOFT_FX");
  if (soft_env && *soft_env == '1') {  // SHSM_SOFT_FX's samplers filter anisotropically (16x where the GPU has it)
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(v.phys, &have);
    if (have.samplerAnisotropy) {
      f2.features.samplerAnisotropy = VK_TRUE;
      v.soft_aniso = std::min(16.0f, props.limits.maxSamplerAnisotropy);
    }
  }
  if (v.aniso > 1.0f) {
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(v.phys, &have);
    if (have.samplerAnisotropy) {
      f2.features.samplerAnisotropy = VK_TRUE;
      v.aniso = std::min(v.aniso, props.limits.maxSamplerAnisotropy);
      log_write(LogLevel::Info, "renderer: %.0fx anisotropic filtering of the game's mipmapped textures (SHSM_ANISO)", v.aniso);
    } else {
      v.aniso = 0.0f;
      log_write(LogLevel::Warn, "renderer: SHSM_ANISO set but the GPU has no anisotropic filtering: off");
    }
  } else {
    v.aniso = 0.0f;
  }
  if (const char* e = std::getenv("SHSM_LINE_WIDTH")) v.line_width = std::atoi(e) != 0;
  if (v.line_width) {
    VkPhysicalDeviceFeatures have{};
    vkGetPhysicalDeviceFeatures(v.phys, &have);
    if (have.wideLines) {
      f2.features.wideLines = VK_TRUE;
      v.line_max = props.limits.lineWidthRange[1];
      log_write(LogLevel::Info, "renderer: GX line widths on (SHSM_LINE_WIDTH=1; BP 0x22 x internal scale, up to %.0f px, %s)",
                v.line_max, props.limits.strictLines ? "strict lines" : "non-strict lines");
    } else {
      v.line_width = false;
      log_write(LogLevel::Warn, "renderer: SHSM_LINE_WIDTH=1 but the GPU has no wide lines: lines stay 1 px");
    }
  }
  dci.enabledExtensionCount = uint32_t(dexts.size());
  dci.ppEnabledExtensionNames = dexts.data();
  if (vkCreateDevice(v.phys, &dci, nullptr, &v.dev) != VK_SUCCESS) {
    *err = "vkCreateDevice failed (needs dynamic rendering, descriptor indexing, scalar layout)";
    return false;
  }
  vkGetDeviceQueue(v.dev, v.qfam, 0, &v.queue);
  g_core = {v.inst, v.phys, v.dev, v.queue, v.qfam, v.memprops, have_swapchain};
  // SHSM_RES_SCALE: internal resolution, n x the 640 x 528 EFB (1-8), or a 16:9 display the picture
  // should fill natively: 720p 2x, 1080p 3x, 1440p 4x, 4k / 2160p 6x, auto = the primary monitor.
  // The picture is anamorphic (SYSCONF IPL.AR = 1): 640 EFB
  // pixels span the 16:9 width but 448 (cinematic) / 480 (cockpit XFB) lines its height, so the
  // width decides: n = ceil(picture width / 640) = ceil(height / 360). 4K needs 6x (3840 = 6 x 640;
  // 2688 / 2880 lines, shown on 2160); 5x gave 3200 columns stretched to 3840 ("Native 4K").
  if (const char* e = std::getenv("SHSM_RES_SCALE")) {
    std::string sv = e;
    for (auto& ch : sv) ch = char(std::tolower(uint8_t(ch)));
    uint32_t sc = 1;
    if (sv == "auto") {  // the 16:9 picture on the primary monitor in real pixels
      DEVMODEW dm{};
      dm.dmSize = sizeof(dm);
      const bool ok = EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) != 0;
      const uint32_t w = ok ? dm.dmPelsWidth : 1920, h = ok ? dm.dmPelsHeight : 1080;
      const uint32_t pw = std::min(w, h * 16 / 9);  // the presenter letterboxes 16:9 into the screen
      sc = (pw + 639) / 640;
      log_write(LogLevel::Info, "renderer: SHSM_RES_SCALE=auto: display %ux%u, 16:9 picture %u wide -> %ux", w, h, pw,
                std::clamp(sc, 1u, 8u));
      VkPhysicalDeviceProperties pp;
      vkGetPhysicalDeviceProperties(v.phys, &pp);
      sc = auto_scale_init(std::clamp(sc, 1u, 8u), uint64_t(pp.vendorID) << 32 | pp.deviceID, std::getenv("SHSM_SHADER_CACHE"));
    } else if (sv == "4k" || sv == "2160p" || sv == "2160") sc = 6;
    else if (sv.size() > 1 && sv.back() == 'p') sc = (uint32_t(std::atoi(sv.c_str())) + 359) / 360;
    else sc = uint32_t(std::atoi(sv.c_str()));
    v.scale = std::clamp(sc, 1u, 8u);
  }

  VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = v.qfam;
  VKCHECK(vkCreateCommandPool(v.dev, &pci, nullptr, &v.pool));
  // SHSM_FRAME_DEFER=1 (Vk::defer): needs the completion thread and the plain GPU copy path.
  if (const char* e = std::getenv("SHSM_FRAME_DEFER"); e && *e == '1') {
    const char* c = std::getenv("SHSM_COMPLETION");
    const char* t = std::getenv("SHSM_EFB_GPU_TEX");
    v.defer = !(c && *c == '0') && !(t && (*t == '0' || !std::strcmp(t, "check")));
    if (!v.defer) log_write(LogLevel::Warn, "renderer: SHSM_FRAME_DEFER=1 ignored (it needs SHSM_COMPLETION and SHSM_EFB_GPU_TEX at their defaults)");
  }
  if (const char* e = std::getenv("SHSM_XFB_HASH")) v.xfb_hash = *e == '1';
  const uint32_t halves = v.defer ? 2 : 1;  // rings and command buffers: one half per frame in flight
  VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = v.pool;
  cai.commandBufferCount = halves * Vk::kCmds;
  VKCHECK(vkAllocateCommandBuffers(v.dev, &cai, v.cmds));
  v.cmd = v.cmds[0];
  if (const char* e = std::getenv("SHSM_EARLY_SUBMIT")) v.early = *e != '0';
  {
    double us = 200;
    if (const char* e = std::getenv("SHSM_EARLY_US")) us = std::atof(e);
    v.early_qpc = int64_t(us * 1e-6 * double(g_qpf.QuadPart));
  }
  texpool::init();  // SHSM_TEX_THREADS: texture workers (gpu/texture_pool.h)
  VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VKCHECK(vkCreateFence(v.dev, &fci, nullptr, &v.fence));
  {
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 2 * halves * Vk::kCmds;
    VKCHECK(vkCreateQueryPool(v.dev, &qi, nullptr, &v.ts_pool));
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(v.phys, &pp);
    v.ts_period_ns = pp.limits.timestampPeriod;
  }

  // descriptors: XF ring, BP ring, bindless textures
  VkDescriptorSetLayoutBinding b[2]{};
  b[0] = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
  // compute: ray-traced effects shade what rays hit from the same table (gpu/rt.cpp)
  b[1] = {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures, VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
          nullptr};
  VkDescriptorBindingFlags bf[2] = {0,
                                    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                        VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT};
  VkDescriptorSetLayoutBindingFlagsCreateInfo bfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
  bfi.bindingCount = 2;
  bfi.pBindingFlags = bf;
  VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  dli.pNext = &bfi;
  dli.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
  dli.bindingCount = 2;
  dli.pBindings = b;
  VKCHECK(vkCreateDescriptorSetLayout(v.dev, &dli, nullptr, &v.dsl));
  VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxTextures}};
  VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  dpi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
  dpi.maxSets = 1;
  dpi.poolSizeCount = 2;
  dpi.pPoolSizes = ps;
  VKCHECK(vkCreateDescriptorPool(v.dev, &dpi, nullptr, &v.dpool));
  VkDescriptorSetAllocateInfo dsa{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  dsa.descriptorPool = v.dpool;
  dsa.descriptorSetCount = 1;
  dsa.pSetLayouts = &v.dsl;
  VKCHECK(vkAllocateDescriptorSets(v.dev, &dsa, &v.set));
  {  // the draw's registers, bound at their place in the ring
    const VkDescriptorSetLayoutBinding ub{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo uli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    uli.bindingCount = 1;
    uli.pBindings = &ub;
    VKCHECK(vkCreateDescriptorSetLayout(v.dev, &uli, nullptr, &v.bdsl));
    const VkDescriptorPoolSize us{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1};
    VkDescriptorPoolCreateInfo upi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    upi.maxSets = 1;
    upi.poolSizeCount = 1;
    upi.pPoolSizes = &us;
    VkDescriptorPool upool;
    VKCHECK(vkCreateDescriptorPool(v.dev, &upi, nullptr, &upool));
    VkDescriptorSetAllocateInfo ua{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ua.descriptorPool = upool;
    ua.descriptorSetCount = 1;
    ua.pSetLayouts = &v.bdsl;
    VKCHECK(vkAllocateDescriptorSets(v.dev, &ua, &v.bset));
  }
  const VkDescriptorSetLayout sets[2] = {v.dsl, v.bdsl};
  VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
  VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  pli.setLayoutCount = 2;
  pli.pSetLayouts = sets;
  pli.pushConstantRangeCount = 1;
  pli.pPushConstantRanges = &pcr;
  VKCHECK(vkCreatePipelineLayout(v.dev, &pli, nullptr, &v.layout));
  v.vs = shader(gx_uber_vert, sizeof gx_uber_vert);
  v.fs = shader(gx_uber_frag, sizeof gx_uber_frag);
  if (v.dst_alpha) v.fs_dual = shader(gx_uber_d_frag, sizeof gx_uber_d_frag);
  if (const char* e = std::getenv("SHSM_FILL_EDGE")) v.fill_edge = std::atoi(e) != 0;
  if (const char* e = std::getenv("SHSM_CORNER_EDGE")) v.corner_edge = std::atoi(e) != 0;
  if (const char* e = std::getenv("SHSM_MASKED_CLEAR")) v.masked_clear = std::atoi(e) != 0;
  if (v.masked_clear) {  // the masked EFB clear (efb_clear): no vertex input, no depth, colour mask per pipeline
    VkPushConstantRange cpr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16};
    VkPipelineLayoutCreateInfo cli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    cli.pushConstantRangeCount = 1;
    cli.pPushConstantRanges = &cpr;
    VKCHECK(vkCreatePipelineLayout(v.dev, &cli, nullptr, &v.clear_layout));
    VkShaderModule cvs = shader(efb_clear_vert, sizeof efb_clear_vert), cfs = shader(efb_clear_frag, sizeof efb_clear_frag);
    VkPipelineShaderStageCreateInfo st[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                             {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = cvs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = cfs;
    st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dyn;
    VkFormat cf = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo pr{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pr.colorAttachmentCount = 1;
    pr.pColorAttachmentFormats = &cf;
    pr.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
    for (int i = 0; i < 2; ++i) {
      VkPipelineColorBlendAttachmentState cb{};
      cb.colorWriteMask = i == 0 ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT
                                 : VK_COLOR_COMPONENT_A_BIT;
      VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      cbs.attachmentCount = 1;
      cbs.pAttachments = &cb;
      VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      ci.pNext = &pr;
      ci.stageCount = 2;
      ci.pStages = st;
      ci.pVertexInputState = &vi;
      ci.pInputAssemblyState = &ia;
      ci.pViewportState = &vp;
      ci.pRasterizationState = &rs;
      ci.pMultisampleState = &ms;
      ci.pDepthStencilState = &ds;
      ci.pColorBlendState = &cbs;
      ci.pDynamicState = &dy;
      ci.layout = v.clear_layout;
      VKCHECK(vkCreateGraphicsPipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &v.clear_pipe[i]));
    }
    vkDestroyShaderModule(v.dev, cvs, nullptr);
    vkDestroyShaderModule(v.dev, cfs, nullptr);
    log_write(LogLevel::Info, "renderer: masked EFB clears on (SHSM_MASKED_CLEAR=1: a clear with only colour or only "
                              "alpha updated keeps the other channel)");
  }

  if (const char* e = std::getenv("SHSM_NEAR_RINGS")) v.near_rings = *e != '0';
  v.vtx = make_buffer(halves * kVertexRing, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, false, true);
  v.idx = make_buffer(halves * kIndexRing, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, false, true);
  v.xf = make_buffer(halves * kXfRing, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, true);
  v.bp = make_buffer(halves * kBpRing, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, false, true);
  v.upload = make_buffer(halves * kUploadRing, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
  if (const char* e = std::getenv("SHSM_COPY_PATCH")) v.patch = *e != '0', v.patch_check = *e == 'c';
  // readback ring: every texture copy of a frame until the next resolve (16 MB = 11 full-EFB copies)
  v.readback = make_buffer(halves * (16u << 20), VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
  if (v.defer)  // each frame gets one half, of the usual size
    for (Buffer* r : {&v.vtx, &v.idx, &v.xf, &v.bp, &v.upload, &v.readback}) r->hi = r->size / 2;
  v.check = make_buffer(VkDeviceSize(kEfbW) * kEfbH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
  if (const char* e = std::getenv("SHSM_EFB_GPU_TEX")) v.gpu_tex = std::strcmp(e, "check") == 0 ? 2 : (*e == '0' ? 0 : 1);
  if (v.gpu_tex != 1) v.shadow_depth = false;  // the low byte only travels in the copies the GPU keeps
  if (const char* e = std::getenv("SHSM_TEX_MEMO")) v.tex_memo_on = *e != '0';
  if (const char* e = std::getenv("SHSM_TEX_EVICT")) v.evict = *e != '0';
  if (const char* e = std::getenv("SHSM_TEX_IDLE")) v.evict_idle = std::strtoull(e, nullptr, 10);
  if (const char* e = std::getenv("SHSM_COPY_TEX")) v.copy_limit = uint32_t(std::strtoul(e, nullptr, 10));
  if (const char* e = std::getenv("SHSM_TEX_SLOTS")) v.desc_limit = std::clamp<uint32_t>(uint32_t(std::atoi(e)), 16, kMaxTextures);
  v.prompts_on = prompts::on();
  {
    VkDescriptorSetLayoutBinding cb[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo cli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    cli.bindingCount = 2;
    cli.pBindings = cb;
    VKCHECK(vkCreateDescriptorSetLayout(v.dev, &cli, nullptr, &v.cdsl));
    VkDescriptorPoolSize cps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * 4096}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096}};
    VkDescriptorPoolCreateInfo cpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    cpi.maxSets = 3 * 4096;
    cpi.poolSizeCount = 2;
    cpi.pPoolSizes = cps;
    VKCHECK(vkCreateDescriptorPool(v.dev, &cpi, nullptr, &v.cpool));
    VkPushConstantRange cpr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo cpl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    cpl.setLayoutCount = 1;
    cpl.pSetLayouts = &v.cdsl;
    cpl.pushConstantRangeCount = 1;
    cpl.pPushConstantRanges = &cpr;
    VKCHECK(vkCreatePipelineLayout(v.dev, &cpl, nullptr, &v.clayout));
    auto comp = [](const uint32_t* code, size_t bytes) {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(code, bytes);
      ci.stage.pName = "main";
      ci.layout = v.clayout;
      VkPipeline pl;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pl));
      return pl;
    };
    v.enc_mod = shader(efb_encode_comp, sizeof efb_encode_comp);
    v.copy_hi_mod = shader(efb_copy_hi_comp, sizeof efb_copy_hi_comp);
    {  // depth copies: sampled depth buffer -> encoded image
      VkDescriptorSetLayoutBinding zb[2] = {
          {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
      VkDescriptorSetLayoutCreateInfo zli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      zli.bindingCount = 2;
      zli.pBindings = zb;
      VKCHECK(vkCreateDescriptorSetLayout(v.dev, &zli, nullptr, &v.ezdsl));
      VkPipelineLayoutCreateInfo zpl = cpl;
      zpl.pSetLayouts = &v.ezdsl;
      VKCHECK(vkCreatePipelineLayout(v.dev, &zpl, nullptr, &v.ezlayout));
      VkDescriptorPoolSize zps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2048}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048}};
      VkDescriptorPoolCreateInfo zpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      zpi.maxSets = 2048;
      zpi.poolSizeCount = 2;
      zpi.pPoolSizes = zps;
      VKCHECK(vkCreateDescriptorPool(v.dev, &zpi, nullptr, &v.ezpool));
      VkSamplerCreateInfo zs{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      zs.magFilter = zs.minFilter = VK_FILTER_NEAREST;
      zs.addressModeU = zs.addressModeV = zs.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
      VKCHECK(vkCreateSampler(v.dev, &zs, nullptr, &v.ezsampler));
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(efb_encode_z_comp, sizeof efb_encode_z_comp);
      ci.stage.pName = "main";
      ci.layout = v.ezlayout;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &v.encz_pipe));
      if (const char* e = std::getenv("SHSM_DEPTH_GPU")) v.depth_gpu = *e != '0';
    }
    if (const char* e = std::getenv("SHSM_RES_COPY_OPT")) v.hi_opt = *e != '0';
    if (const char* e = std::getenv("SHSM_FILTER_NATIVE"); e && *e == '1' && v.scale > 1) {
      v.filter_native = true;
      log_write(LogLevel::Info,
                "renderer: screen copies filtered with offset taps (glow, blur, outlines) are made at native size "
                "(SHSM_FILTER_NATIVE=1)");
    }
    if (const char* e = std::getenv("SHSM_SOFT_FX"); e && *e == '1' && v.scale > 1) {
      v.soft_fx = true;
      log_write(LogLevel::Info,
                "renderer: effects with squeezed textures sample the 1x footprint along the squeeze (SHSM_SOFT_FX=1, %.0fx anisotropic)",
                v.soft_aniso);
    }
    VkDescriptorSetLayoutBinding tb[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo tli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    tli.bindingCount = 2;
    tli.pBindings = tb;
    VKCHECK(vkCreateDescriptorSetLayout(v.dev, &tli, nullptr, &v.tdsl));
    VkPipelineLayoutCreateInfo tpl = cpl;
    tpl.pSetLayouts = &v.tdsl;
    VKCHECK(vkCreatePipelineLayout(v.dev, &tpl, nullptr, &v.tlayout));
    {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(efb_tile_comp, sizeof efb_tile_comp);
      ci.stage.pName = "main";
      ci.layout = v.tlayout;
      v.tile_mod = ci.stage.module;
      ci.stage.module = shader(efb_untile_comp, sizeof efb_untile_comp);
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &v.untile_pipe));
    }
    v.dec_pipe = comp(efb_decode_comp, sizeof efb_decode_comp);
    if (const char* e = std::getenv("SHSM_EFB_PAL")) v.pal_copies = std::atoi(e) != 0;
    if (v.pal_copies) {  // the decoder with a palette buffer (binding 2)
      VkDescriptorSetLayoutBinding pb[3] = {
          {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
          {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
      VkDescriptorSetLayoutCreateInfo pli2{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      pli2.bindingCount = 3;
      pli2.pBindings = pb;
      VKCHECK(vkCreateDescriptorSetLayout(v.dev, &pli2, nullptr, &v.pdsl));
      VkPipelineLayoutCreateInfo ppl = cpl;
      ppl.pSetLayouts = &v.pdsl;
      VKCHECK(vkCreatePipelineLayout(v.dev, &ppl, nullptr, &v.playout));
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(efb_decode_p_comp, sizeof efb_decode_p_comp);
      ci.stage.pName = "main";
      ci.layout = v.playout;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &v.pal_pipe));
      log_write(LogLevel::Info, "renderer: paletted lookups of EFB copies on the GPU (SHSM_EFB_PAL=1)%s",
                v.gpu_tex ? "" : ", but SHSM_EFB_GPU_TEX=0 keeps every copy lookup in guest memory");
    }
  }
  VkDescriptorBufferInfo xi{v.xf.buf, 0, VK_WHOLE_SIZE}, bi{v.bp.buf, 0, kBpWords * 4};
  VkWriteDescriptorSet wd[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
  wd[0].dstSet = v.set;
  wd[1].dstSet = v.bset;
  wd[0].descriptorCount = wd[1].descriptorCount = 1;
  wd[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  wd[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
  wd[0].pBufferInfo = &xi;
  wd[1].pBufferInfo = &bi;
  vkUpdateDescriptorSets(v.dev, 2, wd, 0, nullptr);

  v.efb_color = make_image(kEfbW * v.scale, kEfbH * v.scale, 1, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT);
  v.efb_depth = make_image(kEfbW * v.scale, kEfbH * v.scale, 1, VK_FORMAT_D32_SFLOAT,
                           VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                               VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_ASPECT_DEPTH_BIT);
  v.efb_src = &v.efb_color;
  begin_cmd();
  if (v.scale > 1) {
    v.efb_native = make_general_image(kEfbW, kEfbH, VK_FORMAT_R8G8B8A8_UNORM,
                                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    v.depth_native = make_general_image(kEfbW, kEfbH, VK_FORMAT_R32_SFLOAT,
                                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    v.efb_src = &v.efb_native;
    v.down_set = alloc_compute_set();
    set_storage_pair(v.down_set, v.efb_color.view, v.efb_native.view);
    VkSamplerCreateInfo zs{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    zs.magFilter = zs.minFilter = VK_FILTER_NEAREST;
    zs.addressModeU = zs.addressModeV = zs.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VKCHECK(vkCreateSampler(v.dev, &zs, nullptr, &v.zsampler));
    VkDescriptorSetLayoutBinding zb[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo zli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    zli.bindingCount = 2;
    zli.pBindings = zb;
    VKCHECK(vkCreateDescriptorSetLayout(v.dev, &zli, nullptr, &v.zdsl));
    VkPushConstantRange zpr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo zpl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    zpl.setLayoutCount = 1;
    zpl.pSetLayouts = &v.zdsl;
    zpl.pushConstantRangeCount = 1;
    zpl.pPushConstantRanges = &zpr;
    VKCHECK(vkCreatePipelineLayout(v.dev, &zpl, nullptr, &v.zlayout));
    VkDescriptorPoolSize zps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2}};
    VkDescriptorPoolCreateInfo zpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    zpi.maxSets = 2;
    zpi.poolSizeCount = 2;
    zpi.pPoolSizes = zps;
    VkDescriptorPool zpool;
    VKCHECK(vkCreateDescriptorPool(v.dev, &zpi, nullptr, &zpool));
    VkDescriptorSetAllocateInfo za{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    za.descriptorPool = zpool;
    za.descriptorSetCount = 1;
    za.pSetLayouts = &v.zdsl;
    VKCHECK(vkAllocateDescriptorSets(v.dev, &za, &v.downz_set));
    VkDescriptorImageInfo zi[2] = {{v.zsampler, v.efb_depth.view, VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL},
                                   {VK_NULL_HANDLE, v.depth_native.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet zw[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
    for (int i = 0; i < 2; ++i) {
      zw[i].dstSet = v.downz_set;
      zw[i].dstBinding = uint32_t(i);
      zw[i].descriptorCount = 1;
      zw[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      zw[i].pImageInfo = &zi[i];
    }
    vkUpdateDescriptorSets(v.dev, 2, zw, 0, nullptr);
    // the same layout for the linear colour downsample: scaled EFB colour (GENERAL) -> efb_native
    VkSamplerCreateInfo ls = zs;
    ls.magFilter = ls.minFilter = VK_FILTER_LINEAR;
    VKCHECK(vkCreateSampler(v.dev, &ls, nullptr, &v.lin_sampler));
    VKCHECK(vkAllocateDescriptorSets(v.dev, &za, &v.down_lin_set));
    zi[0] = {v.lin_sampler, v.efb_color.view, VK_IMAGE_LAYOUT_GENERAL};
    zi[1] = {VK_NULL_HANDLE, v.efb_native.view, VK_IMAGE_LAYOUT_GENERAL};
    zw[0].dstSet = zw[1].dstSet = v.down_lin_set;
    vkUpdateDescriptorSets(v.dev, 2, zw, 0, nullptr);
    if (const char* e = std::getenv("SHSM_RES_DOWN")) v.down_lin = std::strcmp(e, "exact") != 0;
    const VkSpecializationMapEntry se{0, 0, 4};
    const VkSpecializationInfo ss{1, &se, 4, &v.scale};  // efb_down_lin.comp SCALE
    auto compz = [](const uint32_t* code, size_t bytes, VkPipelineLayout layout, const VkSpecializationInfo* spec = nullptr) {
      VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
      ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
      ci.stage.module = shader(code, bytes);
      ci.stage.pName = "main";
      ci.stage.pSpecializationInfo = spec;
      ci.layout = layout;
      VkPipeline pl;
      VKCHECK(vkCreateComputePipelines(v.dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pl));
      return pl;
    };
    v.down_pipe = compz(efb_down_comp, sizeof efb_down_comp, v.clayout);
    v.downz_pipe = compz(efb_down_z_comp, sizeof efb_down_z_comp, v.zlayout);
    v.down_lin_pipe = compz(efb_down_lin_comp, sizeof efb_down_lin_comp, v.zlayout, &ss);
  }
  if (const char* e = std::getenv("SHSM_SHOT_HIRES")) v.shot_every = std::strtoull(e, nullptr, 10);
  if (const char* e = std::getenv("SHSM_SHOT_SCREEN")) std::sscanf(e, "%ux%u", &v.screen_w, &v.screen_h);
  v.smaa = post::smaa_on();
  if (v.smaa) {
    v.smaa_pass.init(v.dev, v.memprops, v.ts_period_ns);
    log_write(LogLevel::Info, "renderer: SMAA 1x on the world pass (SHSM_SMAA=1)");
  }
  if (v.rt_on) {
    v.vs_g = shader(gx_uber_g_vert, sizeof gx_uber_g_vert);
    v.fs_g = v.rt_mat ? shader(gx_uber_m_frag, sizeof gx_uber_m_frag) : shader(gx_uber_g_frag, sizeof gx_uber_g_frag);
    rt::init({v.phys, v.dev, v.scale, kEfbW, kEfbH, v.efb_color.img, v.efb_depth.img, v.efb_color.view, v.efb_depth.view, v.dsl,
              v.set},
             v.cmd);
  }
  spec_init();
  barrier(v.efb_color.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
          VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
  barrier(v.efb_depth.img, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
          VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
          VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
  flush();

  gx::Hooks& h = gx::hooks();
  v.prev_efb_copy = h.efb_copy;
  h.efb_copy = &on_efb_copy;
  h.draw = &on_draw;
  static void (*prev_tmem)(uint32_t, uint32_t) = nullptr;
  prev_tmem = h.tmem_changed;
  h.tmem_changed = [](uint32_t off, uint32_t size) {  // TLUT / TMEM loads: palettes the memo keyed on
    v.state_new = true;
    ++v.tex_epoch;
    ++v.tmem_gen;  // palette_hash
    if (prev_tmem) prev_tmem(off, size);
  };
  // The CPU may read copies after a draw-done or token interrupt: write pending copies first.
  static void (*prev_dd)() = nullptr;
  prev_dd = h.draw_done;
  g_prev_tok = h.token;
  if (const char* e = std::getenv("SHSM_COMPLETION")) v.completion = *e != '0';
  if (!v.gpu_tex) v.completion = false;  // the old copy path waits per copy anyway
  if (v.defer)
    log_write(LogLevel::Info, "renderer: frames in flight (SHSM_FRAME_DEFER=1): no GPU wait at the XFB copy, the frame-end draw done is answered at once");
  if (v.completion) {
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (int i = 0; i < (v.defer ? 64 : 32); ++i) {
      VkFence f;
      VKCHECK(vkCreateFence(v.dev, &fi, nullptr, &f));
      v.free_fences.push_back(f);
    }
    std::thread(completion_thread).detach();
  }
  h.draw_done = [] {
    // Vk::defer: the draw done that ends the frame (the game sends it right after the XFB copy and
    // sleeps until it is answered; nothing was recorded since the hand-over and no token is
    // queued behind the frame) is answered now, while the GPU still works on the frame's last
    // part. Its trailing texture copies and the XFB reach guest memory a few ms later; a later
    // draw done, and a later token with copies of its own, still wait for them.
    // The frame's own tokens are answered first, in order: a game may number its tokens from 0
    // in every frame and compare them by value, so a token of this frame arriving after the game has
    // started the next one could release memory still in use.
    if (v.inflight && !v.recording && v.cmd_i == 0 && v.pending.empty() && v.batches.back() == v.inflight) {
      if (v.batches.size() > 1) {
        Batch* last_token = v.batches[v.batches.size() - 2];
        if (!last_token->done.load(std::memory_order_acquire)) {
          Scoped timer(kFlush);
          LARGE_INTEGER t0, t1;
          QueryPerformanceCounter(&t0);
          {
            std::unique_lock<std::mutex> lk(g_cq_mu);
            g_cq_idle.wait(lk, [last_token] { return last_token->done.load(std::memory_order_acquire); });
          }
          QueryPerformanceCounter(&t1);
          v.token_wait_ms += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(g_qpf.QuadPart);
        }
      }
      ++v.n_early_done;
      if (prev_dd) prev_dd();
      return;
    }
    drain_completions();  // earlier tokens are delivered first
    resolve_all(kWaitSync);
    if (prev_dd) prev_dd();
  };
  g_probe_on = std::getenv("SHSM_WAIT_PROBE") != nullptr;
  h.token = [](uint16_t t, bool irq) {
    if (defer_token(t, irq)) return;
    drain_completions();
    g_sync_token = true;
    resolve_all(kWaitSync);
    g_sync_token = false;
    if (g_prev_tok) g_prev_tok(t, irq);
  };
  h.xf_changed = [] { v.xf_dirty = v.state_new = true; };
  h.cp_stored = [](uint32_t) { v.state_new = true; };
  h.bp_stored = [](uint32_t r, bool konst) {
    // not what only commands read: draw done, tokens, the copy's registers, TMEM loads, the write mask
    if (!konst && ((r >= 0x45 && r <= 0x58) || (r >= 0x60 && r <= 0x67) || r == 0xFE)) return;
    v.bp_new = v.state_new = true;
  };
  if (const char* e = std::getenv("SHSM_MERGE")) v.merge = *e != '0';
  if (const char* e = std::getenv("SHSM_GPU_SPLIT")) g_split.mode = std::atoi(e);
  if (v.gpu_tex != 1)
    log_write(LogLevel::Info, "renderer: EFB copies to textures %s (SHSM_EFB_GPU_TEX)",
              v.gpu_tex ? "on the GPU, checked against the CPU path" : "through guest memory, one GPU wait each");
  log_write(LogLevel::Info, "renderer: Vulkan on %s (API %u.%u.%u), EFB %ux%u, internal resolution %ux (%ux%u)%s",
            props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
            VK_API_VERSION_PATCH(props.apiVersion), kEfbW, kEfbH, v.scale, kEfbW * v.scale, kEfbH * v.scale,
            have_swapchain ? "" : ", no swapchain support");
  return true;
}

void renderer_shutdown() {
  if (!v.dev) return;
  mat::survey_write();
  resolve_all(kWaitSync);
  flush();
  spec_shutdown();
  if (v.defer) drain_completions();  // a frame in flight with nothing recorded after it
  vkDeviceWaitIdle(v.dev);
}

// Any thread: returns once every frame handed over so far (SHSM_FRAME_DEFER) is in guest memory.
// For readers of the guest-memory XFB (VI scanout to screenshots / the GDI window).
uint32_t renderer_copies_landed(uint32_t phys) {
  static std::atomic<uint32_t> next{0};
  for (Landed& l : g_landed)
    if (l.addr.load(std::memory_order_relaxed) == phys) return l.n.load(std::memory_order_acquire);
  Landed& l = g_landed[next++ % 8];  // the oldest one makes room
  l.addr.store(0);
  l.n.store(0);
  l.addr.store(phys);
  return 0;
}

void renderer_xfb_settle() {
  const uint64_t want = g_frames_handed.load(std::memory_order_acquire);
  if (g_frames_written.load(std::memory_order_acquire) >= want) return;
  std::unique_lock<std::mutex> lk(g_cq_mu);
  g_cq_idle.wait(lk, [want] { return g_frames_written.load(std::memory_order_acquire) >= want; });
}

}  // namespace shsm::gpu
