// On-screen notices: see notice.h.
#include "core/notice.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <mutex>

#include "core/log.h"
#include "core/png.h"

namespace shsm {
namespace {
std::mutex g_mu;
std::string g_text;
std::chrono::steady_clock::time_point g_until{};
NoticeMask g_mask;  // the last mask built (one notice at a time)

std::wstring widen(const std::string& s) {
  std::wstring w(s.size(), L'\0');
  const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), int(w.size()));
  w.resize(n > 0 ? size_t(n) : 0);
  return w;
}

void build(NoticeMask& m, const std::string& text, int pic_h) {
  m = {};
  m.text = text;
  m.pic_h = pic_h;
  const int th = notice_text_px(pic_h);
  const int r = std::max(1, int(std::lround(th / 20.0)));  // outline radius
  const std::wstring wt = widen(text);
  HDC dc = CreateCompatibleDC(nullptr);
  HFONT font = CreateFontW(-th, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI Semibold");
  HGDIOBJ old_font = SelectObject(dc, font);
  SIZE sz{};
  GetTextExtentPoint32W(dc, wt.c_str(), int(wt.size()), &sz);
  const int tw = std::max<int>(1, sz.cx), tl = std::max<int>(1, sz.cy);
  m.w = tw + 2 * r + 2;
  m.h = tl + 2 * r + 2;
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof bi.bmiHeader;
  bi.bmiHeader.biWidth = m.w;
  bi.bmiHeader.biHeight = -m.h;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp || !bits) {
    SelectObject(dc, old_font);
    DeleteObject(font);
    DeleteDC(dc);
    m.w = m.h = 0;
    return;
  }
  HGDIOBJ old_bmp = SelectObject(dc, bmp);
  std::memset(bits, 0, size_t(m.w) * m.h * 4);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, RGB(255, 255, 255));
  TextOutW(dc, r + 1, r + 1, wt.c_str(), int(wt.size()));
  GdiFlush();
  const uint32_t* px = static_cast<const uint32_t*>(bits);
  std::vector<uint8_t> on(size_t(m.w) * m.h);
  for (size_t i = 0; i < on.size(); ++i) on[i] = ((px[i] >> 8) & 0xFF) >= 110;  // green channel, threshold
  m.px.assign(on.size(), 0);
  for (int y = 0; y < m.h; ++y)
    for (int x = 0; x < m.w; ++x) {
      const size_t i = size_t(y) * m.w + x;
      if (on[i]) {
        m.px[i] = 2;
        continue;
      }
      bool edge = false;  // within the outline radius of a text pixel
      for (int dy = -r; dy <= r && !edge; ++dy)
        for (int dx = -r; dx <= r && !edge; ++dx) {
          const int xx = x + dx, yy = y + dy;
          if (dx * dx + dy * dy <= r * r + r && xx >= 0 && yy >= 0 && xx < m.w && yy < m.h && on[size_t(yy) * m.w + xx])
            edge = true;
        }
      if (edge) m.px[i] = 1;
    }
  SelectObject(dc, old_bmp);
  DeleteObject(bmp);
  SelectObject(dc, old_font);
  DeleteObject(font);
  DeleteDC(dc);
}
}  // namespace

int notice_text_px(int pic_h) { return std::max(14, int(std::lround(pic_h * 0.03))); }
int notice_margin_px(int pic_h) { return std::max(8, int(std::lround(pic_h * 0.035))); }

void notice_show(const std::string& text, double seconds) {
  std::lock_guard<std::mutex> lk(g_mu);
  g_text = text;
  g_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(int64_t(seconds * 1000));
}

std::string notice_text() {
  std::lock_guard<std::mutex> lk(g_mu);
  if (g_text.empty() || std::chrono::steady_clock::now() >= g_until) return {};
  return g_text;
}

const NoticeMask& notice_mask(const std::string& text, int pic_h) {
  // Called from one presenter thread at a time.
  if (g_mask.text != text || g_mask.pic_h != pic_h) build(g_mask, text, pic_h);
  return g_mask;
}

int selftest_notice(const std::string& dir) {
  std::filesystem::create_directories(dir);
  int fails = 0;
  for (int ph : {1080, 2160}) {
    const int pw = ph * 16 / 9;
    std::vector<uint32_t> img(size_t(pw) * ph);
    for (int y = 0; y < ph; ++y)  // a test picture: dark left, bright right, so both edges show
      for (int x = 0; x < pw; ++x) {
        const uint32_t v = uint32_t(255.0 * x / pw);
        img[size_t(y) * pw + x] = 0xFF000000u | v << 16 | (v / 2 + 40) << 8 | (255 - v);
      }
    const NoticeMask& m = notice_mask("Saved", ph);
    if (m.w <= 0 || m.h <= 0) {
      log_write(LogLevel::Error, "notice: no mask at %d lines", ph);
      ++fails;
      continue;
    }
    const int mg = notice_margin_px(ph), x0 = pw - mg - m.w, y0 = ph - mg - m.h;
    size_t text = 0, outline = 0;
    for (int y = 0; y < m.h; ++y)
      for (int x = 0; x < m.w; ++x) {
        const uint8_t v = m.px[size_t(y) * m.w + x];
        if (!v) continue;
        (v == 2 ? text : outline)++;
        img[size_t(y0 + y) * pw + x0 + x] = v == 2 ? 0xFFEBEBEBu : 0xFF0A0A0Au;
      }
    const std::string path = dir + "/notice_" + std::to_string(ph) + ".png";
    write_png_rgba(path.c_str(), uint32_t(pw), uint32_t(ph), img.data());
    log_write(LogLevel::Info, "notice: %d lines: mask %d x %d (%zu text, %zu outline pixels) at (%d, %d) -> %s", ph, m.w, m.h,
              text, outline, x0, y0, path.c_str());
    if (text == 0 || outline == 0) ++fails;
  }
  log_write(fails ? LogLevel::Error : LogLevel::Info, "notice self-test: %s", fails ? "FAIL" : "PASS");
  return fails ? 1 : 0;
}

}  // namespace shsm
