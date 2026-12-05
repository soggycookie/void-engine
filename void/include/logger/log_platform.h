#pragma once
// Internal: the OS services the logger needs. Implemented per platform (platform/win32/win32_log.cpp).
// Only logger code includes this. Every function here must work without the engine (no Vallocator, no
// FS).
#include <cstdint>

namespace Logger::Platform
{
uint64_t qpc_now();
uint64_t qpc_frequency();
uint32_t current_thread_id();
uint32_t process_id();
void sleep_ms(uint32_t ms);
void cpu_relax();               // spin-wait hint
void set_thread_low_priority(); // stress test only

// Unhandled SEH exceptions, CRT invalid-parameter and pure-call errors. `thread_name` runs on the
// crashing thread; `report` may run on a helper thread (stack overflow) and must not rely on TLS.
using CrashThreadNameFn = const char *(*)();
using CrashReportFn = void (*)(const char *text, const char *thread_name);
using FatalFn = void (*)(const char *text); // must not return
void install_crash_handlers(CrashThreadNameFn thread_name, CrashReportFn report, FatalFn fatal);
void remove_crash_handlers();
void reserve_crash_stack(); // per thread: room to report a stack overflow

// Auto-reset event that wakes the logger thread. Created once, kept until process exit, so a late
// wake_signal never touches a closed handle.
bool wake_create();
void wake_signal();
void wake_wait(uint32_t timeout_ms);

[[noreturn]] void sleep_forever();
[[noreturn]] void terminate_process(uint32_t exit_code);

// Wall-clock time as "YYYY-MM-DD HH:MM:SS.mmm UTC".
void wall_clock_string(char *out, uint32_t cap);

// Log file: rotates `path` -> `path.1` .. `path.<keep>`, then truncates and opens `path` (UTF-8).
bool open_log_file(const char *utf8_path, uint32_t keep_previous_runs);
void write_log_file(const char *data, uint32_t size);
void flush_log_file(); // FlushFileBuffers
void close_log_file();

void write_stdout(const char *data, uint32_t size); // no-op without a console
void write_stderr(const char *data, uint32_t size);
bool debugger_present();
void write_debugger(const char *zstr); // OutputDebugStringA, null-terminated

void show_message_box(const void *hwnd, const char *caption, const char *content);
} // namespace Logger::Platform
