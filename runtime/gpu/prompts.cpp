// PC button prompts: see prompts.h and docs/PROMPTS.md.
#include "gpu/prompts.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>

#include "core/log.h"
#include "core/png.h"
#include "input/bindings.h"
#include "input/pads.h"

namespace shsm::gpu::prompts {
namespace {

// The game draws every button in its texts from one picture: a 256 x 64 atlas (GX format 9, C8) with the
// Wii Remote, the Nunchuk stick, the D-pad and the buttons, in silver for the game's texts and in blue for its
// menus. It is recognised by the renderer's content hash; the replacement has the same cells, so the game's own
// font metrics still fit.
// The hint for an obstacle that can be pulled down is a figure and an arrow, the way to swing both hands: away from the
// obstacle. Here a button does it, so the figure becomes the button for its side and the arrow points at the obstacle.
// The game draws both mirrored when the obstacle is on the left: that button is drawn mirrored to come out right. The hint
// is two poses that fade into each other, arm at the chest (a 64 x 128 figure, 48 x 83 on the screen) and arm out (128 x 128,
// 70 x 83), both about the same middle: the button is in both at the same place.
enum Kind { kButtons, kPullLeft, kPullRight, kPullLeftNear, kPullRightNear, kPullArrow, kKinds };
constexpr uint64_t kFigureHash = 0x94CC737D8A8CFDDBull, kArrowHash = 0x258B41865708FFFBull;
constexpr uint64_t kNearFigureHash = 0x8DD85D6579333317ull, kNearArrowHash = 0x7BD417687A1F3BFFull;
constexpr uint32_t kAtlasW = 256, kAtlasH = 64;
constexpr uint64_t kAtlasHash = 0x029A645BB89793FEull;

enum Cell { kcRemote, kcStickSides, kcStickUp, kcDpadDown, kcDpad, kcDpadUp, kcDpadSides, kcC, kcA, kcZ, kcTwo, kcB, kcOne,
            kcPlus, kcMinus, kcMenuA, kcMenuMinus, kcMenuTwo, kCells };
struct Box {
  float x0, y0, x1, y1;
};
constexpr Box kCell[kCells] = {
    {0, 0, 37, 42},     {38, 0, 76, 24},   {77, 0, 101, 29},  {102, 0, 126, 24}, {127, 0, 151, 24}, {152, 0, 176, 24},
    {177, 0, 201, 24},  {202, 0, 230, 20}, {231, 0, 253, 22}, {202, 21, 229, 41}, {230, 23, 252, 45}, {38, 25, 65, 43},
    {102, 25, 124, 47}, {125, 25, 145, 45}, {146, 25, 166, 45}, {66, 30, 85, 49}, {167, 25, 186, 44}, {187, 42, 206, 61},
};

constexpr int kScale = int(kIconScale);

// ---- drawing: signed distances in canvas pixels (negative inside), 1-pixel antialiasing ----------
struct Rgb {
  float r, g, b;
};
constexpr Rgb kSilverTop{0.93f, 0.94f, 0.97f}, kSilverBottom{0.64f, 0.66f, 0.73f}, kEdge{0.33f, 0.35f, 0.42f},
    kLip{0.24f, 0.25f, 0.31f}, kLabel{0.15f, 0.16f, 0.21f}, kOrange{0.97f, 0.48f, 0.02f}, kDark{0.12f, 0.12f, 0.15f},
    kGreen{0.42f, 0.78f, 0.27f}, kRed{0.90f, 0.27f, 0.23f}, kBlue{0.25f, 0.56f, 0.90f}, kWhite{0.96f, 0.96f, 0.98f},
    kPanel{0.05f, 0.06f, 0.09f}, kPanelEdge{0.36f, 0.60f, 0.92f};

struct Canvas {
  int w = 0, h = 0;
  std::vector<float> c;  // premultiplied r, g, b, a
  Canvas(int w_, int h_) : w(w_), h(h_), c(size_t(w_) * h_ * 4, 0.0f) {}
  void over(int x, int y, Rgb col, float a) {
    if (a <= 0.0f || x < 0 || y < 0 || x >= w || y >= h) return;
    float* p = &c[(size_t(y) * w + x) * 4];
    const float k = 1.0f - a;
    p[0] = col.r * a + p[0] * k;
    p[1] = col.g * a + p[1] * k;
    p[2] = col.b * a + p[2] * k;
    p[3] = a + p[3] * k;
  }
};

// Unit space: the picture's own pixels (0..32 for a 32 x 32 icon); a context maps it to the canvas.
struct Ctx {
  Canvas& cv;
  float ox = 0, oy = 0, s = kScale;  // canvas = o + unit * s
  float X(float u) const { return ox + u * s; }
  float Y(float u) const { return oy + u * s; }
};

float sd_round_rect(float px, float py, float x0, float y0, float x1, float y1, float r) {
  const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f, hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
  r = std::min(r, std::min(hw, hh));
  const float qx = std::fabs(px - cx) - (hw - r), qy = std::fabs(py - cy) - (hh - r);
  const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
  return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}
float sd_circle(float px, float py, float cx, float cy, float r) { return std::hypot(px - cx, py - cy) - r; }
// Convex polygon (vertices clockwise in screen space, y down): the largest distance outside an edge.
float sd_convex(float px, float py, const float* xy, int n) {
  float d = -1e9f;
  for (int i = 0; i < n; ++i) {
    const float ax = xy[2 * i], ay = xy[2 * i + 1], bx = xy[2 * ((i + 1) % n)], by = xy[2 * ((i + 1) % n) + 1];
    const float ex = bx - ax, ey = by - ay, len = std::max(1e-6f, std::hypot(ex, ey));
    d = std::max(d, ((px - ax) * ey - (py - ay) * ex) / len);  // > 0 to the right of the edge = outside
  }
  return d;
}

// Fills the shape sd(x, y) (canvas pixels) with col(y) over its unit-space box [x0, x1] x [y0, y1].
template <class Sd, class Col>
void fill(Ctx& k, float x0, float y0, float x1, float y1, Sd sd, Col col) {
  const int ix0 = std::max(0, int(std::floor(k.X(x0))) - 2), ix1 = std::min(k.cv.w - 1, int(std::ceil(k.X(x1))) + 2);
  const int iy0 = std::max(0, int(std::floor(k.Y(y0))) - 2), iy1 = std::min(k.cv.h - 1, int(std::ceil(k.Y(y1))) + 2);
  for (int y = iy0; y <= iy1; ++y)
    for (int x = ix0; x <= ix1; ++x) {
      const float d = sd(x + 0.5f, y + 0.5f);
      const float a = std::clamp(0.5f - d, 0.0f, 1.0f);
      if (a > 0.0f) k.cv.over(x, y, col(float(y)), a);
    }
}
auto solid(Rgb c) {
  return [c](float) { return c; };
}
auto gradient(const Ctx& k, float y0, float y1, Rgb top, Rgb bottom) {
  const float a = k.Y(y0), b = k.Y(y1);
  return [=](float y) {
    const float t = std::clamp((y - a) / std::max(1.0f, b - a), 0.0f, 1.0f);
    return Rgb{top.r + (bottom.r - top.r) * t, top.g + (bottom.g - top.g) * t, top.b + (bottom.b - top.b) * t};
  };
}
void round_rect(Ctx& k, float x0, float y0, float x1, float y1, float r, Rgb top, Rgb bottom) {
  const float X0 = k.X(x0), Y0 = k.Y(y0), X1 = k.X(x1), Y1 = k.Y(y1), R = r * k.s;
  fill(k, x0, y0, x1, y1, [=](float x, float y) { return sd_round_rect(x, y, X0, Y0, X1, Y1, R); },
       gradient(k, y0, y1, top, bottom));
}
void circle(Ctx& k, float cx, float cy, float r, Rgb top, Rgb bottom) {
  const float X = k.X(cx), Y = k.Y(cy), R = r * k.s;
  fill(k, cx - r, cy - r, cx + r, cy + r, [=](float x, float y) { return sd_circle(x, y, X, Y, R); },
       gradient(k, cy - r, cy + r, top, bottom));
}
void polygon(Ctx& k, std::initializer_list<float> pts, Rgb col) {
  std::vector<float> xy(pts);
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  for (size_t i = 0; i < xy.size(); i += 2) {
    x0 = std::min(x0, xy[i]);
    x1 = std::max(x1, xy[i]);
    y0 = std::min(y0, xy[i + 1]);
    y1 = std::max(y1, xy[i + 1]);
    xy[i] = k.X(xy[i]);
    xy[i + 1] = k.Y(xy[i + 1]);
  }
  const int n = int(xy.size() / 2);
  float area = 0;  // sd_convex wants the vertices clockwise on screen: turn the other winding round
  for (int i = 0; i < n; ++i)
    area += xy[2 * i] * xy[2 * ((i + 1) % n) + 1] - xy[2 * ((i + 1) % n)] * xy[2 * i + 1];
  if (area < 0)
    for (int i = 0, j = n - 1; i < j; ++i, --j) {
      std::swap(xy[2 * i], xy[2 * j]);
      std::swap(xy[2 * i + 1], xy[2 * j + 1]);
    }
  fill(k, x0, y0, x1, y1, [&](float x, float y) { return sd_convex(x, y, xy.data(), n); }, solid(col));
}

// Text: Windows' Bahnschrift SemiBold (Segoe UI Semibold where it is missing), grey antialiasing, as large
// as fits the unit-space box, its inked pixels centred there.
void text(Ctx& k, const wchar_t* s, float x0, float y0, float x1, float y1, Rgb col, bool bold = true) {
  const int bw = std::max(4, int(k.X(x1) - k.X(x0))), bh = std::max(4, int(k.Y(y1) - k.Y(y0)));
  const int cw = bw * 2, ch = bh * 2;  // room for the glyphs' side bearings
  HDC dc = CreateCompatibleDC(nullptr);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = cw;
  bi.bmiHeader.biHeight = -ch;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp || !bits) {
    DeleteDC(dc);
    return;
  }
  HGDIOBJ old_bmp = SelectObject(dc, bmp);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  const uint32_t* px = static_cast<const uint32_t*>(bits);
  int mx0 = 0, my0 = 0, mx1 = -1, my1 = -1;
  for (int size = bh; size >= 4; size = size * 9 / 10) {  // shrink until the ink fits the box
    HFONT font = CreateFontW(-size, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                             OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Bahnschrift");
    HGDIOBJ old_font = SelectObject(dc, font);
    std::memset(bits, 0, size_t(cw) * ch * 4);
    TextOutW(dc, bw / 2, bh / 2, s, int(wcslen(s)));
    GdiFlush();
    SelectObject(dc, old_font);
    DeleteObject(font);
    mx0 = cw, my0 = ch, mx1 = -1, my1 = -1;
    for (int y = 0; y < ch; ++y)
      for (int x = 0; x < cw; ++x)
        if ((px[size_t(y) * cw + x] >> 8) & 0xFF) {
          mx0 = std::min(mx0, x);
          mx1 = std::max(mx1, x);
          my0 = std::min(my0, y);
          my1 = std::max(my1, y);
        }
    if (mx1 < 0) break;
    if (mx1 - mx0 + 1 <= bw && my1 - my0 + 1 <= bh) break;
  }
  if (mx1 >= 0) {
    const int dx = int(std::lround(k.X(x0) + (bw - (mx1 - mx0 + 1)) * 0.5f)) - mx0;
    const int dy = int(std::lround(k.Y(y0) + (bh - (my1 - my0 + 1)) * 0.5f)) - my0;
    for (int y = my0; y <= my1; ++y)
      for (int x = mx0; x <= mx1; ++x) {
        const float a = float((px[size_t(y) * cw + x] >> 8) & 0xFF) / 255.0f;
        k.cv.over(x + dx, y + dy, col, a);
      }
  }
  SelectObject(dc, old_bmp);
  DeleteObject(bmp);
  DeleteDC(dc);
}

// ---- the icons, in the atlas's own pixels ---------------------------------------------------------------
struct Style {
  bool menu = false;  // the menus' flat blue icons instead of silver ones
};
constexpr Rgb kMenuBlue{0.04f, 0.22f, 0.58f}, kCyan{0.0f, 0.80f, 0.90f};

// A keyboard key filling the box.
void keycap(Ctx& k, Box b, const wchar_t* label, Style st, bool lit = false) {
  const float h = b.y1 - b.y0, r = h * 0.2f, t = std::max(0.6f, h * 0.05f);
  if (st.menu) {
    round_rect(k, b.x0, b.y0, b.x1, b.y1, r, kMenuBlue, kMenuBlue);
    text(k, label, b.x0 + h * 0.12f, b.y0 + h * 0.24f, b.x1 - h * 0.12f, b.y1 - h * 0.24f, kWhite);
    return;
  }
  round_rect(k, b.x0, b.y0, b.x1, b.y1, r, kEdge, kLip);
  round_rect(k, b.x0 + t, b.y0 + t, b.x1 - t, b.y1 - t * 2.6f, r * 0.8f, lit ? kCyan : kSilverTop, lit ? kCyan : kSilverBottom);
  const float fy0 = b.y0 + t, fy1 = b.y1 - t * 2.6f, pad = (fy1 - fy0) * 0.2f;
  text(k, label, b.x0 + t + pad * 0.6f, fy0 + pad, b.x1 - t - pad * 0.6f, fy1 - pad, kLabel);
}

Box fit(Box b, float aspect) {  // the largest box of w / h = aspect in the middle of b
  const float w = b.x1 - b.x0, h = b.y1 - b.y0, nw = std::min(w, h * aspect), nh = nw / aspect;
  const float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
  return {cx - nw * 0.5f, cy - nh * 0.5f, cx + nw * 0.5f, cy + nh * 0.5f};
}

// A mouse with one button marked: 0 left, 1 right, 2 the wheel, -1 none.
void mouse(Ctx& k, Box box, int button, Style st) {
  box = fit(box, 0.68f);
  const float u = (box.y1 - box.y0) / 28.0f, x0 = box.x0, y0 = box.y0, x1 = box.x1, y1 = box.y1;
  const float mid = (x0 + x1) * 0.5f, split = y0 + 12.0f * u, r = (x1 - x0) * 0.5f, e = 1.3f * u;
  const Rgb line = st.menu ? kMenuBlue : kEdge, mark = st.menu ? kMenuBlue : kCyan;
  round_rect(k, x0, y0, x1, y1, r, line, st.menu ? kMenuBlue : kLip);
  round_rect(k, x0 + e, y0 + e, x1 - e, y1 - e, r - e, st.menu ? kWhite : kSilverTop, st.menu ? kWhite : kSilverBottom);
  if (button == 0 || button == 1) {
    const float X0 = k.X(x0 + e), Y0 = k.Y(y0 + e), X1 = k.X(x1 - e), Y1 = k.Y(y1 - e), R = (r - e) * k.s;
    const float M = k.X(mid), S = k.Y(split);
    fill(k, x0, y0, x1, split, [=](float x, float y) {
      const float body = sd_round_rect(x, y, X0, Y0, X1, Y1, R), side = button ? M - x : x - M;
      return std::max(std::max(body, side), y - S);
    }, solid(mark));
  }
  const float g = 0.55f * u;
  round_rect(k, mid - g, y0 + e, mid + g, split, 0.2f * u, line, line);
  round_rect(k, x0 + e, split - g, x1 - e, split + g, 0.2f * u, line, line);
  round_rect(k, mid - 1.6f * u, y0 + 3.6f * u, mid + 1.6f * u, y0 + 9.0f * u, 1.5f * u, button == 2 ? mark : line, line);
}

void arrow(Ctx& k, float cx, float cy, int dir, float s, Rgb col) {  // 1 left, 2 right, 3 up, 4 down; tip at (cx, cy)
  switch (dir) {
    case 1: polygon(k, {cx + s, cy - s, cx + s, cy + s, cx, cy}, col); break;
    case 2: polygon(k, {cx - s, cy + s, cx - s, cy - s, cx, cy}, col); break;
    case 3: polygon(k, {cx + s, cy + s, cx - s, cy + s, cx, cy}, col); break;
    case 4: polygon(k, {cx - s, cy - s, cx + s, cy - s, cx, cy}, col); break;
    default: break;
  }
}

// A thumbstick from above, its name on the cap.
void stick(Ctx& k, float cx, float cy, float r, const wchar_t* label, Style st) {
  if (st.menu) {
    circle(k, cx, cy, r, kMenuBlue, kMenuBlue);
    text(k, label, cx - r * 0.6f, cy - r * 0.45f, cx + r * 0.6f, cy + r * 0.45f, kWhite);
    return;
  }
  circle(k, cx, cy, r, kEdge, kLip);
  circle(k, cx, cy, r * 0.90f, Rgb{0.22f, 0.23f, 0.28f}, kDark);
  circle(k, cx, cy, r * 0.74f, kSilverTop, kSilverBottom);
  text(k, label, cx - r * 0.48f, cy - r * 0.36f, cx + r * 0.48f, cy + r * 0.36f, kLabel);
}

// The controller's D-pad; lit: bits 1 left, 2 right, 4 up, 8 down.
void dpad(Ctx& k, Box b, int lit, Style st) {
  b = fit(b, 1.0f);
  const float u = (b.x1 - b.x0) / 32.0f, cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
  const float a = 5.4f * u, h = 15.6f * u, t = 1.3f * u;
  const Rgb rim = st.menu ? kMenuBlue : kEdge, top = st.menu ? kWhite : kSilverTop, bot = st.menu ? kWhite : kSilverBottom;
  round_rect(k, cx - a, cy - h, cx + a, cy + h, 2 * u, rim, rim);
  round_rect(k, cx - h, cy - a, cx + h, cy + a, 2 * u, rim, rim);
  round_rect(k, cx - a + t, cy - h + t, cx + a - t, cy + h - t, 1.2f * u, top, bot);
  round_rect(k, cx - h + t, cy - a + t, cx + h - t, cy + a - t, 1.2f * u, top, bot);
  const Rgb m = st.menu ? kMenuBlue : kCyan;
  if (lit & 1) round_rect(k, cx - h + t, cy - a + t, cx - a + t, cy + a - t, 1.2f * u, m, m);
  if (lit & 2) round_rect(k, cx + a - t, cy - a + t, cx + h - t, cy + a - t, 1.2f * u, m, m);
  if (lit & 4) round_rect(k, cx - a + t, cy - h + t, cx + a - t, cy - a + t, 1.2f * u, m, m);
  if (lit & 8) round_rect(k, cx - a + t, cy + a - t, cx + a - t, cy + h - t, 1.2f * u, m, m);
}

// A controller button filling the box, by its PadButton bit.
void pad_button(Ctx& k, Box b, uint32_t bit, bool ps, Style st) {
  using namespace shsm::input;
  const float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f, r = std::min(b.x1 - b.x0, b.y1 - b.y0) * 0.5f;
  if (bit & (kPadUp | kPadDown | kPadLeft | kPadRight)) {
    dpad(k, b, (bit & kPadLeft ? 1 : 0) | (bit & kPadRight ? 2 : 0) | (bit & kPadUp ? 4 : 0) | (bit & kPadDown ? 8 : 0), st);
    return;
  }
  if (bit & (kPadLS | kPadRS)) {
    stick(k, cx, cy, r, bit == kPadLS ? (ps ? L"L3" : L"LS") : (ps ? L"R3" : L"RS"), st);
    return;
  }
  if (bit & (kPadA | kPadB | kPadX | kPadY)) {
    static const Rgb xb[4] = {kGreen, kRed, kBlue, {0.95f, 0.76f, 0.15f}};
    static const Rgb pc[4] = {{0.55f, 0.70f, 0.95f}, {0.95f, 0.42f, 0.42f}, {0.90f, 0.55f, 0.80f}, {0.35f, 0.85f, 0.70f}};
    const int i = bit == kPadA ? 0 : bit == kPadB ? 1 : bit == kPadX ? 2 : 3;
    if (st.menu) circle(k, cx, cy, r, kMenuBlue, kMenuBlue);
    else {
      circle(k, cx, cy, r, kSilverTop, kSilverBottom);
      circle(k, cx, cy, r * 0.86f, Rgb{0.20f, 0.20f, 0.24f}, kDark);
    }
    const Rgb col = st.menu ? kWhite : ps ? pc[i] : xb[i];
    if (!ps) {
      static const wchar_t* const letter[4] = {L"A", L"B", L"X", L"Y"};
      text(k, letter[i], cx - r * 0.5f, cy - r * 0.54f, cx + r * 0.5f, cy + r * 0.54f, col);
      return;
    }
    const float s = r * 0.44f, w = r * 0.075f, X = k.X(cx), Y = k.Y(cy), S = s * k.s, W = w * k.s;
    auto seg = [](float x, float y, float ax, float ay, float bx, float by) {
      const float ex = bx - ax, ey = by - ay, t = std::clamp(((x - ax) * ex + (y - ay) * ey) / (ex * ex + ey * ey), 0.0f, 1.0f);
      return std::hypot(x - ax - ex * t, y - ay - ey * t);
    };
    fill(k, cx - r, cy - r, cx + r, cy + r, [=](float x, float y) {
      const float px = x - X, py = y - Y;
      switch (i) {
        case 0: return std::min(seg(px, py, -S, -S, S, S), seg(px, py, -S, S, S, -S)) - W;
        case 1: return std::fabs(std::hypot(px, py) - S * 1.1f) - W;
        case 2: return std::fabs(std::max(std::fabs(px), std::fabs(py)) - S * 0.95f) - W;
        default: {
          const float h = S * 1.15f, lx = S * 1.15f;
          return std::min({seg(px, py, 0, -h, lx, h * 0.72f), seg(px, py, lx, h * 0.72f, -lx, h * 0.72f), seg(px, py, -lx, h * 0.72f, 0, -h)}) - W;
        }
      }
    }, solid(col));
    return;
  }
  if (bit & (kPadStart | kPadBack)) {
    const Rgb ink = st.menu ? kWhite : kLabel;
    circle(k, cx, cy, r, st.menu ? kMenuBlue : kEdge, st.menu ? kMenuBlue : kLip);
    if (!st.menu) circle(k, cx, cy, r * 0.88f, kSilverTop, kSilverBottom);
    if (bit == kPadStart) {
      for (int i = -1; i <= 1; ++i)
        round_rect(k, cx - r * 0.45f, cy + i * r * 0.32f - r * 0.08f, cx + r * 0.45f, cy + i * r * 0.32f + r * 0.08f, r * 0.07f, ink, ink);
    } else if (ps) {  // Create / Share: three rays
      const float X = k.X(cx), Y = k.Y(cy), R = r * k.s;
      fill(k, cx - r, cy - r, cx + r, cy + r, [=](float x, float y) {
        float d = 1e9f;
        for (int i = -1; i <= 1; ++i) {
          const float ax = float(i) * 0.6f, dx = std::sin(ax), dy = -std::cos(ax), px = x - X, py = y - Y - R * 0.45f;
          const float t = std::clamp(px * dx + py * dy, R * 0.35f, R * 0.95f);
          d = std::min(d, std::hypot(px - dx * t, py - dy * t));
        }
        return d - R * 0.08f;
      }, solid(ink));
    } else {  // View: two windows
      auto frame = [&](float x0, float y0, float x1, float y1) {
        const float X0 = k.X(x0), Y0 = k.Y(y0), X1 = k.X(x1), Y1 = k.Y(y1), T = r * 0.07f * k.s;
        fill(k, x0, y0, x1, y1, [=](float x, float y) { return std::fabs(sd_round_rect(x, y, X0, Y0, X1, Y1, T)) - T; }, solid(ink));
      };
      frame(cx - r * 0.5f, cy - r * 0.42f, cx + r * 0.2f, cy + r * 0.15f);
      frame(cx - r * 0.2f, cy - r * 0.15f, cx + r * 0.5f, cy + r * 0.42f);
    }
    return;
  }
  // shoulders and triggers: a wide key with its name
  const std::string n = pad_name(bit, ps);
  const std::wstring w(n.begin(), n.end());
  const bool trig = bit & (kPadLT | kPadRT);
  Box c = fit(b, trig ? 1.12f : 1.5f);
  const float h = c.y1 - c.y0, e = h * 0.06f, rr = h * (trig ? 0.36f : 0.28f);
  round_rect(k, c.x0, c.y0, c.x1, c.y1, rr, st.menu ? kMenuBlue : kEdge, st.menu ? kMenuBlue : kLip);
  if (!st.menu) round_rect(k, c.x0 + e, c.y0 + e, c.x1 - e, c.y1 - e * 1.6f, rr - e, kSilverTop, kSilverBottom);
  text(k, w.c_str(), c.x0 + h * 0.2f, c.y0 + h * 0.26f, c.x1 - h * 0.2f, c.y1 - h * 0.26f, st.menu ? kWhite : kLabel);
}

// The label of a key small enough for a prompt.
std::wstring short_key(uint32_t code) {
  std::string n = shsm::input::key_name(code);
  if (n == "Backspace") n = "Bksp";
  else if (n == "Delete") n = "Del";
  else if (n == "Insert") n = "Ins";
  else if (n == "PageUp") n = "PgUp";
  else if (n == "PageDown") n = "PgDn";
  else if (n == "CapsLock") n = "Caps";
  else if (n == "Mouse4" || n == "Mouse5") n = n == "Mouse4" ? "M4" : "M5";
  if (n == "LeftArrow") return L"\u2190";
  if (n == "RightArrow") return L"\u2192";
  if (n == "UpArrow") return L"\u2191";
  if (n == "DownArrow") return L"\u2193";
  return std::wstring(n.begin(), n.end());
}

// What an action is bound to on a device, drawn into the box.
void action_icon(Ctx& k, Box b, int action, int dev, Style st, bool lit = false) {
  const shsm::input::Binding& bd = shsm::input::binding(action);
  if (dev != kKeyboard) {
    if (bd.pad[0]) pad_button(k, b, bd.pad[0], dev == kPlayStation, st);
    return;
  }
  const uint32_t c = bd.key[0];
  if (c >= shsm::input::kMouseBase && c <= shsm::input::kMouseBase + 2) mouse(k, b, int(c - shsm::input::kMouseBase), st);
  else if (c) {
    const std::wstring w = short_key(c);
    keycap(k, fit(b, w.size() <= 1 ? 1.0f : std::max(1.0f, (b.x1 - b.x0) / (b.y1 - b.y0))), w.c_str(), st, lit);
  }
}

void draw_cell(Ctx& k, int cell, int dev) {
  using namespace shsm::input;
  Box b = kCell[cell];
  b.x0 += 0.5f, b.y0 += 0.5f, b.x1 -= 0.5f, b.y1 -= 0.5f;  // keep clear of the neighbours when filtered
  const bool kb = dev == kKeyboard, ps = dev == kPlayStation;
  const float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
  const Style silver, menu{true};
  const wchar_t* const ls = ps ? L"L" : L"LS";
  auto two_keys = [&](int left, int right) {
    const float s = std::min(b.y1 - b.y0, (b.x1 - b.x0 - 1.0f) * 0.5f);
    action_icon(k, {cx - 0.5f - s, cy - s * 0.5f, cx - 0.5f, cy + s * 0.5f}, left, dev, silver);
    action_icon(k, {cx + 0.5f, cy - s * 0.5f, cx + 0.5f + s, cy + s * 0.5f}, right, dev, silver);
  };
  switch (cell) {
    case kcRemote:  // "point the Wii Remote"
      if (kb) mouse(k, b, -1, silver);
      else stick(k, cx, cy, 15.0f, ps ? L"R" : L"RS", silver);
      break;
    case kcStickSides:
      // "Move what you hold": hint_texts.cpp puts it into the game's hints.
      if (kb) mouse(k, b, -1, silver);
      else stick(k, cx, cy, 11.4f, ls, silver);
      break;
    case kcStickUp:
      if (kb) action_icon(k, {b.x0, b.y0 + 4, b.x1, b.y1 - 1}, kActForward, dev, silver);
      else {
        stick(k, cx, b.y1 - 11.0f, 10.8f, ls, silver);
        arrow(k, cx, b.y0, 3, 5.0f, kCyan);
      }
      break;
    case kcDpadDown: action_icon(k, b, kActGlance, dev, silver); break;
    case kcDpadUp: action_icon(k, b, kActDial, dev, silver); break;
    case kcDpad:
      if (kb) {
        const float s = std::min((b.x1 - b.x0) / 3.1f, (b.y1 - b.y0) / 2.1f);  // two rows of caps
        // The arrow keys stand in for it while the phone is out (input_poll).
        auto cap = [&](float x, float y, const wchar_t* w) { keycap(k, {x - s / 2, y - s / 2, x + s / 2, y + s / 2}, w, silver, false); };
        cap(cx, cy - s * 0.55f, L"\u2191");
        cap(cx - s * 1.05f, cy + s * 0.55f, L"\u2190");
        cap(cx, cy + s * 0.55f, L"\u2193");
        cap(cx + s * 1.05f, cy + s * 0.55f, L"\u2192");
      } else dpad(k, b, 0, silver);
      break;
    case kcDpadSides:
      if (!kb && binding(kActGps).pad[0] == kPadLeft && binding(kActCamera).pad[0] == kPadRight) dpad(k, b, 3, silver);
      else two_keys(kActGps, kActCamera);
      break;
    case kcC: action_icon(k, b, kActFlare, dev, silver); break;
    case kcA: action_icon(k, b, kActAction, dev, silver); break;
    case kcZ: action_icon(k, b, kActRun, dev, silver); break;
    case kcTwo: action_icon(k, b, kActButton2, dev, silver); break;
    case kcB: action_icon(k, b, kActZoom, dev, silver); break;
    case kcOne: action_icon(k, b, kActPause, dev, silver); break;
    case kcPlus: action_icon(k, b, kActFlashlight, dev, silver); break;
    case kcMinus: action_icon(k, b, kActPhone, dev, silver); break;
    case kcMenuA: action_icon(k, b, kActAction, dev, menu); break;
    case kcMenuMinus: action_icon(k, b, kActPhone, dev, menu); break;
    case kcMenuTwo: action_icon(k, b, kActButton2, dev, menu); break;
    default: break;
  }
}

const Icon& icon_locked(int kind, int dev);
Icon render(int kind, int dev) {
  if (kind == kPullLeftNear || kind == kPullRightNear) {
    const Icon& wide = icon_locked(kind - kPullLeftNear + kPullLeft, dev);
    Icon ic;
    ic.w = 64 * kScale;
    ic.h = 128 * kScale;
    ic.px.resize(size_t(ic.w) * ic.h);
    for (uint32_t y = 0; y < ic.h; ++y)
      for (uint32_t x = 0; x < ic.w; ++x) {
        const float from = float(wide.w) * 0.5f + (float(x) + 0.5f - float(ic.w) * 0.5f) * (48.0f / 64.0f) / (70.5f / 128.0f);
        if (from >= 0 && from < float(wide.w)) ic.px[size_t(y) * ic.w + x] = wide.px[size_t(y) * wide.w + uint32_t(from)];
      }
    return ic;
  }
  const uint32_t w = kind == kButtons ? kAtlasW : 128, h = kind == kButtons ? kAtlasH : kind == kPullArrow ? 32 : 128;
  Canvas cv(int(w) * kScale, int(h) * kScale);
  Ctx k{cv};
  if (kind == kButtons) {
    for (int c = 0; c < kCells; ++c) draw_cell(k, c, dev);
  } else if (kind == kPullArrow) {  // the game's own points to the left edge
    round_rect(k, 14, 12, 104, 20, 1.5f, kWhite, kWhite);
    arrow(k, 116, 16, 2, 13.0f, kWhite);
  } else {
    const int a = kind == kPullLeft ? shsm::input::kActPullLeft : shsm::input::kActPullRight;
    const Box b = dev == kKeyboard ? Box{32, 46, 96, 110} : Box{23, 48, 105, 108};
    action_icon(k, b, a, dev, Style{});
    if (kind == kPullLeft)
      for (int y = 0; y < cv.h; ++y)
        for (int x = 0; x < cv.w / 2; ++x)
          std::swap_ranges(&cv.c[(size_t(y) * cv.w + x) * 4], &cv.c[(size_t(y) * cv.w + x) * 4] + 4, &cv.c[(size_t(y) * cv.w + cv.w - 1 - x) * 4]);
  }
  Icon ic;
  ic.w = uint32_t(cv.w);
  ic.h = uint32_t(cv.h);
  ic.px.resize(size_t(cv.w) * cv.h);
  for (size_t i = 0; i < ic.px.size(); ++i) {
    const float* p = &cv.c[i * 4];
    const float a = p[3], d = a > 0.0f ? 1.0f / a : 0.0f;
    auto q = [](float v) { return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    ic.px[i] = q(p[0] * d) | q(p[1] * d) << 8 | q(p[2] * d) << 16 | q(a) << 24;
  }
  return ic;
}

std::mutex g_mutex;
std::map<int, Icon> g_icons;
const Icon& icon_locked(int kind, int dev) {
  const int key = kind * kDevices + dev;
  const auto it = g_icons.find(key);
  if (it != g_icons.end()) return it->second;
  Icon ic = render(kind, dev);
  return g_icons[key] = std::move(ic);
}
std::atomic<int (*)()> g_source{nullptr}, g_pull_source{nullptr};
const char* const kDeviceName[kDevices] = {"keyboard", "xbox", "playstation"};

constexpr int kFlip = 100;
int env_device() {
  static const int d = [] {
    const char* e = std::getenv("SHSM_PROMPTS_DEVICE");
    if (!e) return -1;
    for (int i = 0; i < kDevices; ++i)
      if (!_stricmp(e, kDeviceName[i])) return i;
    if (!_stricmp(e, "flip")) return kFlip;  // test aid: every set by turns, 5 s each
    return -1;
  }();
  return d;
}
}  // namespace

bool on() {
  static const bool v = [] {
    const char* e = std::getenv("SHSM_PROMPTS");
    const bool o = !e || *e != '0';
    if (o)
      log_write(LogLevel::Info, "prompts: button pictures for %s",
                env_device() == kFlip ? "every device by turns (5 s each)" : env_device() >= 0 ? kDeviceName[env_device()] : "the last device used");
    return o;
  }();
  return v;
}

int kind_of(uint64_t hash, uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels) {
  if (levels == 1 && fmt == 8 && ((w == 128 && (h == 128 || h == 32)) || (w == 64 && h == 128))) {
    const int kind = hash == kFigureHash ? kPullLeft : hash == kNearFigureHash ? kPullLeftNear : hash == kArrowHash || hash == kNearArrowHash ? kPullArrow : -1;
    if (kind < 0) log_once(0x7E920000ull ^ hash, LogLevel::Info, "prompts: a %ux%u hint of another kind (hash %016llX)", w, h, (unsigned long long)hash);
    return kind;
  }
  if (levels != 1 || fmt != 9 || w != kAtlasW || h != kAtlasH) return -1;
  if (hash == kAtlasHash) return kButtons;
  log_once(0x7E910000ull ^ hash, LogLevel::Info, "prompts: a %ux%u picture of format %u that is not the button atlas (hash %016llX)", w, h, fmt,
           (unsigned long long)hash);
  return -1;
}

int device() {
  const int e = env_device();
  if (e == kFlip) return int(GetTickCount64() / 5000 % kDevices);
  if (e >= 0) return e;
  if (auto fn = g_source.load(std::memory_order_relaxed)) return std::clamp(fn(), 0, kDevices - 1);
  return kKeyboard;
}

void set_device_source(int (*fn)()) { g_source.store(fn); }
void set_pull_source(int (*fn)()) { g_pull_source.store(fn); }
int pull_side() {
  const auto fn = g_pull_source.load(std::memory_order_relaxed);
  return fn ? fn() : 0;
}
int now(int kind, int dev, int side) {
  if (kind < kPullLeft) return kind;
  const auto& b = shsm::input::binding(side == 1 ? shsm::input::kActPullLeft : shsm::input::kActPullRight);
  if (!side || !(dev == kKeyboard ? b.key[0] : b.pad[0])) return -1;
  return kind == kPullArrow ? kind : kind + (side == 1 ? 0 : 1);
}

const char* kind_name(int kind) { return kind == kButtons ? "buttons" : kind == kPullArrow ? "arrow" : "obstacle"; }
const char* device_name(int dev) { return dev >= 0 && dev < kDevices ? kDeviceName[dev] : "?"; }

const Icon& icon(int kind, int dev) {
  std::lock_guard<std::mutex> lk(g_mutex);
  return icon_locked(kind, dev);
}

int selftest(const char* dir) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  int bad = 0;
  for (int dev = 0; dev < kDevices; ++dev) {
    const Icon& ic = icon(kButtons, dev);
    // over the menus' light bar (top half of the check) and dark game (bottom): one picture each
    std::vector<uint32_t> out(ic.px.size());
    for (size_t i = 0; i < out.size(); ++i) {
      const uint32_t s = ic.px[i], a = s >> 24, bg = (i % ic.w / 64 + i / ic.w / 64) % 2 ? 60 : 90;
      uint32_t o = 0xFF000000u;
      for (int c = 0; c < 24; c += 8) o |= ((s >> c & 0xFF) * a + bg * (255 - a)) / 255 << c;
      out[i] = o;
    }
    bad += !write_png_rgba((std::string(dir) + "/buttons_" + kDeviceName[dev] + ".png").c_str(), ic.w, ic.h, out.data());
    for (const Box& b : kCell) {  // every cell has ink, and nothing is drawn between the cells
      size_t ink = 0;
      for (int y = int(b.y0) * kScale; y < int(b.y1) * kScale; ++y)
        for (int x = int(b.x0) * kScale; x < int(b.x1) * kScale; ++x) ink += (ic.px[size_t(y) * ic.w + x] >> 24) > 128;
      if (ink < size_t((b.x1 - b.x0) * (b.y1 - b.y0)) * kScale * kScale / 5) ++bad;
    }
    size_t outside = 0;
    for (uint32_t y = 0; y < ic.h; ++y)
      for (uint32_t x = 0; x < ic.w; ++x) {
        if (!(ic.px[size_t(y) * ic.w + x] >> 24)) continue;
        const float u = float(x) / kScale, w = float(y) / kScale;
        bool in = false;
        for (const Box& b : kCell) in |= u >= b.x0 && u < b.x1 && w >= b.y0 && w < b.y1;
        outside += !in;
      }
    bad += outside != 0;
    log_write(LogLevel::Info, "prompts: %s atlas %ux%u, %zu pixels outside the cells", kDeviceName[dev], ic.w, ic.h, outside);
  }
  for (int dev = 0; dev < kDevices; ++dev)
    for (int kind = kPullLeft; kind < kKinds; ++kind) {
      const Icon& ic = icon(kind, dev);
      size_t ink = 0;
      for (uint32_t p : ic.px) ink += p >> 24 > 128;
      bad += ink < ic.px.size() / 12;
      const std::string n = kind == kPullLeft ? "left" : kind == kPullRight ? "right" : kind == kPullLeftNear ? "left_near" : kind == kPullRightNear ? "right_near" : "arrow";
      bad += !write_png_rgba((std::string(dir) + "/pull_" + n + "_" + kDeviceName[dev] + ".png").c_str(), ic.w, ic.h, ic.px.data());
    }
  log_write(bad ? LogLevel::Error : LogLevel::Info, "prompts self-test: %s -> %s", bad ? "FAIL" : "PASS", dir);
  return bad ? 1 : 0;
}

}  // namespace shsm::gpu::prompts
