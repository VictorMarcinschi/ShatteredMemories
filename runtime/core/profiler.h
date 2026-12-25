// Sampling profiler for the game thread (all guest threads are fibers on it): SHSM_PROFILE=<start
// seconds>:<seconds> samples the thread every ~1 ms during that window and writes a report of
// exclusive and inclusive samples per host function (recompiled guest functions are f_XXXXXXXX)
// to <out_path>. Dev tool; symbols come from the executable's PDB.
#pragma once

namespace shsm {

// Call on the thread to sample. Does nothing without SHSM_PROFILE.
void profiler_start(const char* out_path);
// SHSM_PROFILE_THREAD=<name> samples another thread instead of the game thread: that thread calls
// this with its name ("cp": the GX command processor, which records the renderer's draws).
void profiler_start_thread(const char* name);

// Samples every thread that called one of the above for some seconds, starting now (live command "profile").
void profiler_now(const char* dir, double seconds);

}  // namespace shsm
