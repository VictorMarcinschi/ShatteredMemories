#pragma once
// Logging. Rule from static-recomp: unknown things log once per reason, with the guest PC.
#include <cstdint>

namespace shsm {

enum class LogLevel { Trace, Info, Warn, Error };

void log_init(const char* path);  // nullptr: stderr only
// Folder of the log file (run folder for captures / screenshots); "." without a log file.
const char* run_dir();
void log_write(LogLevel lvl, const char* fmt, ...);
// Logs only the first time `key` is seen (e.g. a hardware register address, an unknown ioctl).
bool log_once(uint64_t key, LogLevel lvl, const char* fmt, ...);
[[noreturn]] void fatal(const char* fmt, ...);
// Called by fatal() before exiting (thread dump etc.); also by the crash handler.
void set_fatal_hook(void (*hook)());
void run_fatal_hook();

}  // namespace shsm

#define SHSM_INFO(...) ::shsm::log_write(::shsm::LogLevel::Info, __VA_ARGS__)
#define SHSM_WARN(...) ::shsm::log_write(::shsm::LogLevel::Warn, __VA_ARGS__)
#define SHSM_ERROR(...) ::shsm::log_write(::shsm::LogLevel::Error, __VA_ARGS__)
