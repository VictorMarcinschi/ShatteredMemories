// Time base (60.75 MHz) and decrementer, with a host clock thread that wakes the guest thread
// when a deadline passes (docs/RUNTIME.md).
#pragma once
#include <cstdint>

namespace shsm::hw {

constexpr uint64_t kTimebaseHz = 60750000;  // Wii bus 243 MHz / 4 (WiiBrew "Hardware")

uint64_t tb_now();
// Slow motion for work that stops the picture (a frame capture takes seconds): the guest's clock, and with it its
// sound, retraces and alarms, runs at 1/32 until tb_slow(false). Not stopped: the guest may wait for a tick before it
// sends what the work waits for.
void tb_slow(bool on);
void tb_write(bool upper, uint32_t v);  // mtspr TBL / TBU: moves the offset

void dec_write(uint32_t v);
uint32_t dec_read();
// True once the decrementer has passed zero since the last acknowledgement; ack re-arms it.
bool dec_expired();
void dec_ack();

// Clock thread: sets shsm::g_irq_pending and signals the guest event at deadlines.
void clock_start();
// Wait on the guest event (idle loop) at most until the next deadline or `max_ms`.
void guest_wait(uint32_t max_ms);
// Wake the guest thread (devices call this after raising an interrupt).
void guest_wake();
// Arm an absolute time-base deadline for a device (e.g. VI retrace); returns at once.
void clock_arm(uint64_t tb_deadline);

}  // namespace shsm::hw
