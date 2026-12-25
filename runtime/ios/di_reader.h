// /dev/di reads: statistics (always) and the optional reader thread (SHSM_DISC_THREAD=1).
// docs/PERFORMANCE.md "Disc reads on their own thread", docs/RUNTIME.md "/dev/di reads".
#pragma once
#include <cstdint>
#include <string>

#include "cpu/guest.h"

namespace shsm::ios {

// Who asked for a DI read, from the guest stack at submit.
enum class DiCaller : uint8_t { kCallback, kOther, kCount };
DiCaller di_classify(CPU& c, uint32_t* first_lr);

// One DI read finished on the guest thread: bytes and the guest thread's host time for it (QPC ticks).
void di_note_read(DiCaller who, uint32_t len, uint64_t guest_qpc, uint64_t io_qpc);
uint64_t di_qpc_now();
double di_us(uint64_t qpc);
const char* di_caller_name(DiCaller who);
bool di_trace();
// Test only (SHSM_DISC_SLOW=<MB/s>): after each host read, wait as long as a medium of that speed
// would take, on whichever thread did the read (stands in for a cold cache / slow disk in A/B runs).
void di_media_delay(uint32_t len);  // SHSM_DI_TRACE=1: one line per DI read (caller class, size, time)
std::string di_debug_state();  // heartbeat line

// Guest thread: copy host bytes into guest memory (one memcpy when the range is plain RAM).
void di_copy_to_guest(CPU& c, uint32_t dst, const uint8_t* src, uint32_t n);

// ---- Reader thread (SHSM_DISC_THREAD=1, opt-in) ---------------------------------------------
// The host read runs on the reader thread into a staging buffer; the guest thread copies it into
// guest memory and posts the IOS reply (ios::complete, with the usual reply latency) in request
// order, so neither the guest nor the GPU's texture hashing can see a half-filled buffer that a
// direct write from another thread would expose.
bool di_thread_on();
// Guest thread: queue a read already checked (length, range); returns kPending for the handle.
int32_t di_queue_read(CPU& c, uint32_t req_phys, uint64_t off, uint32_t len, uint32_t dst, DiCaller who, uint64_t q_start);
// Guest thread: DI requests submitted and not yet answered by the reader path.
bool di_busy();
// Guest thread: a DI request that completed at once while reads are queued: IOS's DI module is
// serial, so its reply follows theirs. Returns kPending.
int32_t di_queue_result(uint32_t req_phys, int32_t result);

}  // namespace shsm::ios
