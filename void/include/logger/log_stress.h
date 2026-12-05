#pragma once
// Debug stress mode for the logger (docs/design/logger.md M3). Run with `void-engine.exe --log-stress`.
#include <cstdint>

namespace Logger
{
#ifdef VOID_DEBUG
// Logs `records_per_thread` numbered lines with random-length strings from `thread_count` threads
// (every other one at low priority, to get preempted inside log calls), flushes, then checks the log
// file at `log_path`: timestamps never go backwards, every thread's sequence is complete once its
// drop notices are counted, and no line is corrupt. Returns 0 on success.
int run_stress_test(const char *log_path, uint32_t thread_count, uint32_t records_per_thread);
#endif
} // namespace Logger
