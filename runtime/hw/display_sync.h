// Keeps the field clock (hw/vi.cpp) in step with the monitor (docs/PERFORMANCE.md "In step with the monitor").
//
// The game shows one picture per field. Its clock ran by itself at 59.94 Hz while a monitor refreshes at 60.0-something:
// the pictures drifted through the monitor's refresh, and each time they crossed its edge (every 10 to 17 s) the
// small unevenness of both made some pictures show twice and others not at all, for about a second.
#pragma once

namespace shsm::hw {

// The monitor's refreshes as a steady grid, from wake-ups that come a little late and sometimes not at all.
// Times are seconds of one host clock.
class RefreshGrid {
 public:
  void reset() { *this = RefreshGrid{}; }
  void observe(double t);
  bool steady() const { return n_ >= 240; }
  double period() const { return period_; }
  double phase() const { return phase_; }  // time of a recent refresh
  double last() const { return last_; }    // when the last one was seen

 private:
  double period_ = 0, phase_ = 0, last_ = 0, first_ = 0;
  int n_ = 0, odd_ = 0;
};

struct FieldStep {
  bool locked = false;
  double period = 0;  // what the next field should last
  double error = 0;   // how far pictures are ready from the middle between two refreshes (of a field where those are shorter)
};
// The next field's length: `field` started at time t and lasts `nominal` by itself; its picture is ready `delay` later.
// Locked only where the two rates are within 0.5 % of a whole ratio (60 on 60, 60 on 120, 120 on 60).
FieldStep follow_display(const RefreshGrid& g, double t, double nominal, double delay);

// SHSM_DISPLAY_SYNC=1 (on in play): watch the monitor the window is on. `window` gives its HWND (null: none yet),
// `delay` the seconds from a field's start until its picture is ready. =test: the main monitor, without a window.
void display_sync_init(void* (*window)(), double (*delay)());
// Guest thread, once per field: seconds to add to the field that started `late` seconds ago (0: not in step).
double display_sync_correction(double late, double nominal);

int selftest_display_sync();
}  // namespace shsm::hw
