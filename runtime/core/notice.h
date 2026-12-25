// Small on-screen notices over the game's picture.
// Any thread posts a text for a few seconds; the presenters draw it in the picture's bottom-right
// corner as light text with a dark outline, no box: the Vulkan presenter (gpu/notice_vk.cpp) from
// the mask below, the GDI window (launcher/window.cpp) with GDI text. Headless runs draw nothing.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace shsm {

void notice_show(const std::string& text, double seconds = 2.0);
// The text to show now ("" when none).
std::string notice_text();

// The text rasterized for a picture pic_h pixels high (text about 3 % of it): 0 = nothing,
// 1 = outline, 2 = text. Built with Windows' Segoe UI Semibold, cached per (text, size).
struct NoticeMask {
  std::string text;
  int pic_h = 0, w = 0, h = 0;
  std::vector<uint8_t> px;  // w * h, rows top-down
};
const NoticeMask& notice_mask(const std::string& text, int pic_h);
// Text height and margin from the picture's corner for a picture pic_h pixels high.
int notice_text_px(int pic_h);
int notice_margin_px(int pic_h);

// --selftest notice: the mask composed over a test picture at 1080 and 2160 lines, as PNGs.
int selftest_notice(const std::string& dir);

}  // namespace shsm
