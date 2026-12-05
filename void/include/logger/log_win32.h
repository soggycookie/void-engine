#pragma once
// Win32-only logging helpers. Include from Win32 translation units only (it pulls in <windows.h>).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "logger/log.h"

namespace Logger
{
// Formats `error` with FormatMessageA into a stack buffer (no heap) and panics.
[[noreturn, gnu::cold, gnu::noinline]] void fail_win32(const LogSite &site, const char *cond,
                                                       uint32_t error);
} // namespace Logger

// GetLastError is read right after `cond` is evaluated, before anything else can overwrite it.
#define ENGINE_ASSERT_WIN32(cond)                                                                       \
    do                                                                                                  \
    {                                                                                                   \
        if (cond) [[likely]]                                                                            \
            break;                                                                                      \
        const uint32_t void_log_error_ = static_cast<uint32_t>(GetLastError());                         \
        Logger::fail_win32(                                                                             \
            Logger::LogSite{"%s", __FILE__, "WIN32", __LINE__, Logger::LogSeverity::FATAL_LEVEL},       \
            #cond, void_log_error_);                                                                    \
    } while (0)
