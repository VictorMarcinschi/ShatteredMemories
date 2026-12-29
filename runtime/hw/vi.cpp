// Video interface (0xCC002000). Registers are kept as written; the retrace clock, the display
// interrupts and the beam position follow the programmed timing (register facts: YAGCD "VI"):
//  - VTR 0x00: bits 0-3 EQU (equalisation pulses, in half lines), bits 4-13 ACV (active lines per
//    field); DCR 0x02: bit 0 ENB, bit 2 NIN (non-interlaced), bits 8-9 FMT (0 NTSC, 1 PAL, 2 MPAL);
//  - HTR0 0x04 (32-bit): bits 0-8 HLW, half-line width in samples (429 NTSC, 432 PAL);
//  - VTO 0x0C / VTE 0x10 (32-bit): bits 0-9 PSB and 16-25 PRB, post- / pre-blanking of the odd and
//    even field in half lines; VICLK 0x6C bit 0: 54 MHz sample clock (progressive) instead of 27;
//  - DI0-DI3 0x30-0x3C (32-bit): bits 0-9 HCT, 16-25 VCT (the position), bit 28 ENB, bit 31 INT;
//  - VCOUNT 0x2C / HCOUNT 0x2E: the beam, line 1.. of the frame (both fields) and sample.
// A field is 3 EQU + PRB + 2 ACV + PSB half lines of HLW samples at half the sample clock:
// 525 x 429 / 13.5 MHz = 16.683 ms (59.94 Hz) for NTSC and EuRGB60, 625 x 432 / 13.5 MHz = 20 ms
// (50 Hz) for PAL; progressive 1050 x 429 / 27 MHz = 16.683 ms. A frame is always two fields (VTO
// then VTE), progressive too: there each field is a whole 525-line picture, VCOUNT runs 1..1050 and
// the SDK puts its second display interrupt at line 526 (DI0 0x120E0001), as it does at line 263 in
// interlaced modes, so VIGetNextField alternates in both. Until the game enables the display the clock runs at 59.94 Hz with 525 lines.
// Why the position matters: this SDK's VIFlush only
// copies the registers into a second shadow; the retrace handler writes them to the hardware, after
// a mode change (VIConfigure) only when VCOUNT / HCOUNT put the beam in the first field
// (2 (VCOUNT - 1) + (HCOUNT - 1) / HLW < half lines per frame / 2), otherwise at every field. The
// interrupts sit at lines 1 and nhlines / 2 + 1 (263 for NTSC, 526 in 480p), so the hardware
// passes that test at the first one when the handler runs promptly. Here each display interrupt
// fires at its own line and the position reads as that line for the next millisecond (the host
// delivery latency the hardware does not have), then follows the frame clock again.
#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "hw/display_sync.h"
#include "hw/mmio.h"
#include "hw/timebase.h"
#include "hw/vi.h"
#include "os/interrupts.h"

namespace shsm::hw {
namespace {
uint8_t g_regs[0x100];
uint64_t g_frames = 0;  // fields started since boot (the "retraces")
uint64_t g_fired = 0;   // ticks that raised the VI interrupt
void (*g_retrace_hook)(uint64_t) = nullptr;
bool g_trace = false;  // SHSM_VI_TRACE=1: every register write with the writer's address
bool g_component = false;  // SHSM_VI_COMPONENT=1: DTV status reports a component cable (480p offer)

struct Timing {
  uint64_t frame_tb = kTimebaseHz * 1001 / 30000;  // both fields: 1 / 29.97 s
  uint32_t frame_hl = 1050;                         // half lines per frame (VCOUNT 1..frame_hl / 2)
  uint32_t field2_hl = 525;                         // half line where the second field starts (VTO's length)
  uint32_t hlw = 429;                               // samples per half line
  uint32_t acv = 0;                                 // active lines per field
  uint32_t fmt = 0;                                 // DCR FMT
  bool progressive = false;                         // NIN: both fields are whole pictures (logged only)
  bool programmed = false;                         // derived from the registers
  bool operator==(const Timing&) const = default;
};
Timing g_t;
uint64_t g_frame_start = 0;     // time base at half line 0 of the current frame
uint64_t g_hold_until = 0;      // the position reads as g_hold_hl until then
uint32_t g_hold_hl = 0;
uint32_t g_event_hl = 0;        // the event the last tick served (half line in the frame)
constexpr uint64_t kHoldTb = kTimebaseHz / 1000;  // 1 ms

uint32_t get(uint32_t off, uint32_t size) {
  uint32_t v = 0;
  for (uint32_t i = 0; i < size; ++i) v = (v << 8) | g_regs[off + i];
  return v;
}
void set(uint32_t off, uint32_t size, uint32_t v) {
  for (uint32_t i = 0; i < size; ++i) g_regs[off + size - 1 - i] = uint8_t(v >> (8 * i));
}
bool any_di_pending() {
  for (uint32_t r = 0x30; r <= 0x3C; r += 4)
    if (g_regs[r] & 0x80) return true;
  return false;
}

uint32_t g_field_hz = 0;  // SHSM_FPS: fields per second instead of the mode's own (0: the mode's)

Timing mode_timing() {
  Timing t;
  uint32_t vtr = get(0x00, 2), dcr = get(0x02, 2), htr0 = get(0x04, 4), vto = get(0x0C, 4), vte = get(0x10, 4);
  uint32_t equ = vtr & 0xF, acv = (vtr >> 4) & 0x3FF, hlw = htr0 & 0x1FF;
  uint32_t odd = 3 * equ + ((vto >> 16) & 0x3FF) + 2 * acv + (vto & 0x3FF);
  uint32_t even = 3 * equ + ((vte >> 16) & 0x3FF) + 2 * acv + (vte & 0x3FF);
  // Display off or half-programmed (no blanking written yet): the default. ACV 0 is a programmed
  // state: VISetBlack stretches the blanking around zero active lines (games boot that way). The field length is checked as a whole: 525 half lines for NTSC /
  // EuRGB60, 625 for PAL (an earlier bound of 2 ACV + 200 rejected every unblanked mode, so the
  // clock silently stayed on its 59.94 Hz default once the picture came on).
  if (!(dcr & 1) || !hlw || !(vto & 0x03FF03FF) || !(vte & 0x03FF03FF) || odd < 200 || odd > 4000) return t;
  t.programmed = true;
  t.progressive = dcr & 4;
  t.fmt = (dcr >> 8) & 3;
  t.acv = acv;
  t.hlw = hlw;
  // Two fields per frame in every mode. Progressive used to be one field of `odd` half lines: VCOUNT
  // then never passed 525, DI0 at line 526 never fired and VIGetNextField always said field 0, so
  // a movie player held every THP frame one extra tick to land it on field 1 (20 frames/s).
  t.frame_hl = odd + even;
  t.field2_hl = odd;
  uint64_t sample_hz = (get(0x6C, 2) & 1) ? 27000000 : 13500000;
  t.frame_tb = uint64_t(t.frame_hl) * hlw * kTimebaseHz / sample_hz;
  return t;
}

// The game draws one picture per field and measures the time each took (os/unlock.cpp), so a faster beam is
// a higher frame rate, not a faster game.
Timing timing_from_regs() {
  Timing t = mode_timing();
  if (g_field_hz) t.frame_tb = 2 * kTimebaseHz / g_field_hz;
  return t;
}

uint64_t hl_to_tb(uint32_t hl) { return uint64_t(hl) * g_t.frame_tb / g_t.frame_hl; }

// Beam position in half lines of the frame.
uint32_t position_hl(uint64_t now) {
  if (now < g_hold_until) return g_hold_hl;
  uint64_t in = (now - g_frame_start) % g_t.frame_tb;
  return uint32_t(in * g_t.frame_hl / g_t.frame_tb);
}

uint32_t vi_read(CPU&, uint32_t off, uint32_t size) {
  if ((off & ~3u) == 0x2C) {  // VCOUNT / HCOUNT
    uint32_t hl = position_hl(tb_now());
    set(0x2C, 2, hl / 2 + 1);
    set(0x2E, 2, (hl & 1) ? g_t.hlw + 1 : 1);
  } else if (off == 0x6E && size == 2) {
    set(0x6E, 2, g_component ? 1 : 0);  // DTV status: bit 0 component cable (YAGCD)
  }
  return get(off, size);
}

void vi_write(CPU& c, uint32_t off, uint32_t size, uint32_t v) {
  if (g_trace)
    log_write(LogLevel::Info, "VI write%u 0x%02X = 0x%0*X (function 0x%08X, VCOUNT %u)", size * 8, off, int(size * 2), v,
              c.pc, position_hl(tb_now()) / 2 + 1);
  set(off, size, v);
  if (off >= 0x30 && off < 0x40 && !any_di_pending()) os::clear_irq(os::kPiVi);
}

// Half line of a display interrupt register (the handler's own formula). A position beyond the
// frame never comes. In progressive mode the SDK's DI0 at line 526 is the second field's start
// (half line 1050 of a 2100-half-line frame), not a parked interrupt.
constexpr uint32_t kNever = UINT32_MAX;
uint32_t di_hl(uint32_t reg) {
  uint32_t vct = (reg >> 16) & 0x3FF, hct = reg & 0x3FF;
  uint32_t hl = (vct ? 2 * (vct - 1) : 0) + (hct > g_t.hlw ? 1 : 0);
  return hl < g_t.frame_hl ? hl : kNever;
}

// The events of a frame: the field starts (retraces for the runtime) and the enabled display
// interrupts. Returns the first event strictly after `after` in frame order, or the first of the
// next frame (wrapped = true).
uint32_t next_event(uint32_t after, bool* wrapped) {
  uint32_t best = UINT32_MAX;
  auto consider = [&](uint32_t hl) {
    if (hl != kNever && hl > after && hl < best) best = hl;
  };
  consider(0);
  consider(g_t.field2_hl);
  for (uint32_t r = 0x30; r <= 0x3C; r += 4) {
    uint32_t reg = get(r, 4);
    if (reg & 0x10000000) consider(di_hl(reg));
  }
  *wrapped = best == UINT32_MAX;
  return *wrapped ? 0 : best;
}

uint32_t fb_addr(uint32_t v) {
  uint32_t a = v & 0x00FFFFFF;
  return (v & 0x10000000) ? a << 5 : a;
}

const char* fmt_name(uint32_t fmt) {
  static const char* n[] = {"NTSC timing (NTSC / EuRGB60)", "PAL", "MPAL", "debug"};
  return n[fmt & 3];
}

void vi_tick(CPU&) {
  uint64_t now = tb_now();
  Timing t = timing_from_regs();
  if (!(t == g_t)) {
    g_t = t;
    if (t.programmed)
      log_write(LogLevel::Info, "VI: %s, %s, %u active lines per field%s, %u half lines x %u samples per frame: %.3f Hz fields",
                fmt_name(t.fmt), t.progressive ? "progressive" : "interlaced", t.acv, t.acv ? "" : " (blanked, VISetBlack)",
                t.frame_hl, t.hlw, double(kTimebaseHz) * 2 / double(t.frame_tb));
    else
      log_write(LogLevel::Info, "VI: display off, retraces at 59.94 Hz until it is programmed");
  }
  // The event this tick serves: the one scheduled, unless the tick is a field late (a stall: snap
  // the frame clock to now, no burst of missed events).
  if (now >= g_frame_start + g_t.frame_tb + g_t.frame_tb / 2) g_frame_start = now - hl_to_tb(g_event_hl);
  while (now >= g_frame_start + g_t.frame_tb) g_frame_start += g_t.frame_tb;
  uint32_t hl = g_event_hl;
  g_hold_hl = hl;
  g_hold_until = now + kHoldTb;

  bool field_start = hl == 0 || hl == g_t.field2_hl;
  bool fire = false;
  for (uint32_t r = 0x30; r <= 0x3C; r += 4) {
    uint32_t reg = get(r, 4);
    if ((reg & 0x10000000) && di_hl(reg) == hl) {
      g_regs[r] |= 0x80;  // INT status
      fire = true;
    }
  }
  if (fire) {
    ++g_fired;
    os::raise_irq(os::kPiVi);
  }
  if (field_start) {
    ++g_frames;
    if (!fire && g_frames == 120 && !g_fired)
      log_write(LogLevel::Warn, "VI: no display interrupt enabled after 120 retraces (DI0 %08X DI1 %08X DI2 %08X DI3 %08X)",
                get(0x30, 4), get(0x34, 4), get(0x38, 4), get(0x3C, 4));
    if (g_retrace_hook) g_retrace_hook(g_frames);
    // In step with the monitor (hw/display_sync.h): the frame clock moves by a fraction of a percent. Only at the
    // second field, where the frame's start is far enough back to stay in the past.
    if (hl && now >= g_frame_start + hl_to_tb(hl)) {
      const double late = double(now - g_frame_start - hl_to_tb(hl)) / double(kTimebaseHz);
      const double nominal = double(g_t.frame_tb) / 2 / double(kTimebaseHz);
      g_frame_start += int64_t(2 * display_sync_correction(late, nominal) * double(kTimebaseHz));
    }
  }
  // Schedule the next event from the steady frame clock.
  bool wrapped;
  uint32_t next = next_event(hl, &wrapped);
  uint64_t due = g_frame_start + hl_to_tb(next) + (wrapped ? g_t.frame_tb : 0);
  if (due <= now) due = now + 1;
  g_event_hl = next;
  os::tick_at(&vi_tick, due);
}
}  // namespace

void vi_init() {
  std::memset(g_regs, 0, sizeof g_regs);
  if (const char* t = std::getenv("SHSM_VI_TRACE")) g_trace = *t == '1';
  if (const char* t = std::getenv("SHSM_VI_COMPONENT")) g_component = *t == '1';
  if (g_component) log_write(LogLevel::Info, "VI: DTV status reports a component cable (SHSM_VI_COMPONENT=1)");
  register_block({"VI", 0xCC002000, 0x100, &vi_read, &vi_write});
  g_t = timing_from_regs();
  g_frame_start = tb_now();
  g_event_hl = 0;
  os::register_tick(0, &vi_tick);  // runs when asked: every event is scheduled from the frame clock
  os::tick_at(&vi_tick, g_frame_start + g_t.frame_tb / 2);
}

void vi_set_field_rate(uint32_t hz) { g_field_hz = hz; }
uint32_t vi_field_rate() { return g_field_hz; }

uint64_t vi_frames() { return g_frames; }
uint64_t vi_interrupts() { return g_fired; }

void vi_set_retrace_hook(void (*fn)(uint64_t)) { g_retrace_hook = fn; }

Scanout vi_scanout() {
  Scanout s;
  uint32_t dcr = get(0x02, 2), vtr = get(0x00, 2), hsw = get(0x48, 2);
  s.enabled = dcr & 1;
  s.interlaced = !(dcr & 4);
  // POFF (bit 28, "address >> 5") is set in TFBL only and applies to both fields: the game's
  // BFBL 0x00080DD6 is 0x0101BAC0, one line after TFBL 0x0101B5C0 (boot shot1).
  uint32_t tfbl = get(0x1C, 4), bfbl = get(0x24, 4);
  s.top = fb_addr(tfbl);
  s.bottom = (tfbl & 0x10000000) ? (bfbl & 0x00FFFFFF) << 5 : (bfbl & 0x00FFFFFF);
  s.width = ((hsw >> 8) & 0x7F) * 16;
  s.stride = (hsw & 0xFF) * 32;
  s.field_lines = (vtr >> 4) & 0x3FF;  // VTR ACV (YAGCD): bits 0-3 are EQU
  return s;
}

}  // namespace shsm::hw
