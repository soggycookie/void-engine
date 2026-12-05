// Win32 services for the logger (logger/log_platform.h) and ENGINE_ASSERT_WIN32.
// Uses Win32 directly, not FS:: (logger.md D6): the logger starts before FS and stops after it.
#include "logger/log_platform.h"
#include "logger/log_win32.h"

#include <cstdio>
#include <cwchar>

namespace Logger
{

namespace Platform
{

namespace
{
constexpr uint32_t MAX_WIDE_PATH = 1024;

HANDLE g_file = INVALID_HANDLE_VALUE;
HANDLE g_wake_event = nullptr;

bool is_valid(HANDLE h)
{
    return h != nullptr && h != INVALID_HANDLE_VALUE;
}

void write_all(HANDLE h, const char *data, uint32_t size)
{
    while (size > 0)
    {
        DWORD written = 0;
        if (!WriteFile(h, data, size, &written, nullptr) || written == 0)
        {
            return;
        }
        data += written;
        size -= written;
    }
}

// Creates every missing directory on the way to the file `wpath`.
void create_parent_dirs(const wchar_t *wpath)
{
    wchar_t dir[MAX_WIDE_PATH];
    const size_t len = wcsnlen(wpath, MAX_WIDE_PATH - 1);
    for (size_t i = 0; i < len; ++i)
    {
        const wchar_t c = wpath[i];
        if ((c == L'/' || c == L'\\') && i > 0 && wpath[i - 1] != L':')
        {
            dir[i] = L'\0';
            CreateDirectoryW(dir, nullptr); // fails harmlessly when it exists
        }
        dir[i] = c;
    }
}
} // namespace

uint64_t qpc_now()
{
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return SCAST(uint64_t, v.QuadPart);
}

uint64_t qpc_frequency()
{
    static const uint64_t freq = []
    {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return SCAST(uint64_t, f.QuadPart);
    }();
    return freq;
}

uint32_t current_thread_id()
{
    return SCAST(uint32_t, GetCurrentThreadId());
}

uint32_t process_id()
{
    return SCAST(uint32_t, GetCurrentProcessId());
}

void sleep_ms(uint32_t ms)
{
    Sleep(ms);
}

void cpu_relax()
{
    YieldProcessor();
}

void set_thread_low_priority()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
}

bool wake_create()
{
    if (!g_wake_event)
    {
        g_wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    return g_wake_event != nullptr;
}

void wake_signal()
{
    if (g_wake_event)
    {
        SetEvent(g_wake_event);
    }
}

void wake_wait(uint32_t timeout_ms)
{
    if (g_wake_event)
    {
        WaitForSingleObject(g_wake_event, timeout_ms);
    }
    else
    {
        Sleep(timeout_ms); // no event: early wakes are lost, the interval still works
    }
}

void sleep_forever()
{
    for (;;)
    {
        Sleep(INFINITE);
    }
}

void terminate_process(uint32_t exit_code)
{
    TerminateProcess(GetCurrentProcess(), exit_code);
    sleep_forever();
}

void wall_clock_string(char *out, uint32_t cap)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    SYSTEMTIME st;
    FileTimeToSystemTime(&ft, &st);
    std::snprintf(out, cap, "%04u-%02u-%02u %02u:%02u:%02u.%03u UTC", unsigned(st.wYear),
                  unsigned(st.wMonth), unsigned(st.wDay), unsigned(st.wHour), unsigned(st.wMinute),
                  unsigned(st.wSecond), unsigned(st.wMilliseconds));
}

bool open_log_file(const char *utf8_path, uint32_t keep_previous_runs)
{
    wchar_t wpath[MAX_WIDE_PATH];
    if (!utf8_path || MultiByteToWideChar(CP_UTF8, 0, utf8_path, -1, wpath, MAX_WIDE_PATH) == 0)
    {
        return false;
    }

    create_parent_dirs(wpath);

    // Rotation (D14): .N-1 -> .N, ..., .1 -> .2, log -> .1. Missing files just fail the move.
    wchar_t src[MAX_WIDE_PATH + 16];
    wchar_t dst[MAX_WIDE_PATH + 16];
    for (uint32_t i = keep_previous_runs; i >= 1; --i)
    {
        if (i == 1)
        {
            std::swprintf(src, MAX_WIDE_PATH + 16, L"%ls", wpath);
        }
        else
        {
            std::swprintf(src, MAX_WIDE_PATH + 16, L"%ls.%u", wpath, i - 1);
        }
        std::swprintf(dst, MAX_WIDE_PATH + 16, L"%ls.%u", wpath, i);
        MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING);
    }

    // FILE_SHARE_READ | FILE_SHARE_DELETE: the file can be tailed while the engine runs.
    g_file = CreateFileW(wpath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                         CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    return is_valid(g_file);
}

void write_log_file(const char *data, uint32_t size)
{
    if (is_valid(g_file))
    {
        write_all(g_file, data, size);
    }
}

void flush_log_file()
{
    if (is_valid(g_file))
    {
        FlushFileBuffers(g_file);
    }
}

void close_log_file()
{
    if (is_valid(g_file))
    {
        CloseHandle(g_file);
    }
    g_file = INVALID_HANDLE_VALUE;
}

void write_stdout(const char *data, uint32_t size)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (is_valid(h))
    {
        write_all(h, data, size);
    }
}

void write_stderr(const char *data, uint32_t size)
{
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (is_valid(h))
    {
        write_all(h, data, size);
    }
}

bool debugger_present()
{
    return IsDebuggerPresent() != 0;
}

void write_debugger(const char *zstr)
{
    OutputDebugStringA(zstr); // lines are capped at 4 KiB
}

void show_message_box(const void *hwnd, const char *caption, const char *content)
{
    MessageBoxExA(SCAST(HWND, const_cast<void *>(hwnd)), content, caption, MB_OK | MB_ICONERROR, 0);
}

// ---- Crash handlers (logger M4) -------------------------------------------------------------------

namespace
{
constexpr ULONG CRASH_STACK_GUARANTEE = 32 * 1024; // what the filter may use after a stack overflow
constexpr DWORD CRASH_HELPER_TIMEOUT_MS = 10000;
constexpr DWORD CPP_EXCEPTION_CODE = 0xE06D7363; // MSVC C++ throw ('msc' | 0xE0000000)

CrashThreadNameFn g_crash_thread_name = nullptr;
CrashReportFn g_crash_report = nullptr;
FatalFn g_crash_fatal = nullptr;
LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;
_invalid_parameter_handler g_prev_invalid_parameter = nullptr;
_purecall_handler g_prev_purecall = nullptr;
std::atomic<bool> g_filter_entered{false};

// Static, not on the stack: after a stack overflow there is very little of it left.
struct CrashJob
{
    char text[768];
    char thread[32];
};
CrashJob g_crash_job;

const char *exception_name(DWORD code)
{
    switch (code)
    {
    case EXCEPTION_ACCESS_VIOLATION:
        return "access violation";
    case EXCEPTION_STACK_OVERFLOW:
        return "stack overflow";
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
        return "integer divide by zero";
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION:
        return "privileged instruction";
    case EXCEPTION_IN_PAGE_ERROR:
        return "in-page error";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
        return "array bounds exceeded";
    case EXCEPTION_DATATYPE_MISALIGNMENT:
        return "misaligned data";
    case EXCEPTION_BREAKPOINT:
        return "breakpoint";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_UNDERFLOW:
        return "floating-point exception";
    case CPP_EXCEPTION_CODE:
        return "C++ exception";
    default:
        return "exception";
    }
}

// "void-engine.exe+0x1a2b3": enough to find the line with the PDB.
void describe_address(const void *addr, char *out, size_t cap)
{
    HMODULE module = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           SCAST(LPCSTR, addr), &module))
    {
        GetModuleFileNameA(module, path, MAX_PATH);
    }
    const char *base = path;
    for (const char *p = path; *p; ++p)
    {
        base = (*p == '\\' || *p == '/') ? p + 1 : base;
    }
    std::snprintf(out, cap, "%s+0x%llx", base,
                  SCAST(unsigned long long, RCAST(uintptr_t, addr) - RCAST(uintptr_t, module)));
}

DWORD WINAPI crash_helper_main(void *)
{
    g_crash_report(g_crash_job.text, g_crash_job.thread);
    return 0;
}

LONG WINAPI crash_filter(EXCEPTION_POINTERS *info)
{
    // An uncaught C++ exception: the CRT filter (installed before main, chained as g_prev_filter) calls
    // terminate(), and on_terminate reports it with what(). Reporting here first would claim the panic,
    // so on_terminate would hit the reentrant path and lose the message.
    if (info->ExceptionRecord->ExceptionCode == CPP_EXCEPTION_CODE && g_prev_filter)
    {
        return g_prev_filter(info);
    }

    // One report per process; a second crashing thread waits for the first to finish dying.
    if (g_filter_entered.exchange(true))
    {
        sleep_forever();
    }

    const EXCEPTION_RECORD &rec = *info->ExceptionRecord;
    char where[MAX_PATH + 32];
    describe_address(rec.ExceptionAddress, where, sizeof(where));
    int len = std::snprintf(g_crash_job.text, sizeof(g_crash_job.text),
                            "Unhandled exception 0x%08lX (%s) at %p (%s)", rec.ExceptionCode,
                            exception_name(rec.ExceptionCode), rec.ExceptionAddress, where);
    if (rec.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec.NumberParameters >= 2 && len > 0)
    {
        const ULONG_PTR op = rec.ExceptionInformation[0];
        std::snprintf(g_crash_job.text + len, sizeof(g_crash_job.text) - len, ", %s address %p",
                      op == 0 ? "reading" : (op == 1 ? "writing" : "executing"),
                      RCAST(void *, rec.ExceptionInformation[1]));
    }
    std::snprintf(g_crash_job.thread, sizeof(g_crash_job.thread), "%s", g_crash_thread_name());

    if (rec.ExceptionCode == EXCEPTION_STACK_OVERFLOW)
    {
        // The report formats lines and drains rings: give it a fresh stack.
        HANDLE helper = CreateThread(nullptr, 256 * 1024, crash_helper_main, nullptr, 0, nullptr);
        if (helper)
        {
            WaitForSingleObject(helper, CRASH_HELPER_TIMEOUT_MS);
            CloseHandle(helper);
        }
    }
    else
    {
        g_crash_report(g_crash_job.text, g_crash_job.thread);
    }
    // Keep the normal path: the previous filter, then WER and minidumps.
    return g_prev_filter ? g_prev_filter(info) : EXCEPTION_CONTINUE_SEARCH;
}

void __cdecl on_invalid_parameter(const wchar_t *expr, const wchar_t *func, const wchar_t *file,
                                  unsigned line, uintptr_t)
{
    // Release CRTs pass nulls here.
    char text[768];
    std::snprintf(text, sizeof(text), "CRT invalid parameter: %ls in %ls (%ls:%u)", expr ? expr : L"?",
                  func ? func : L"?", file ? file : L"?", line);
    g_crash_fatal(text);
}

void __cdecl on_purecall()
{
    g_crash_fatal("pure virtual function call");
}
} // namespace

void install_crash_handlers(CrashThreadNameFn thread_name, CrashReportFn report, FatalFn fatal)
{
    g_crash_thread_name = thread_name;
    g_crash_report = report;
    g_crash_fatal = fatal;
    g_filter_entered.store(false);
    g_prev_filter = SetUnhandledExceptionFilter(crash_filter);
    g_prev_invalid_parameter = _set_invalid_parameter_handler(on_invalid_parameter);
    g_prev_purecall = _set_purecall_handler(on_purecall);
}

void remove_crash_handlers()
{
    SetUnhandledExceptionFilter(g_prev_filter);
    _set_invalid_parameter_handler(g_prev_invalid_parameter);
    _set_purecall_handler(g_prev_purecall);
}

void reserve_crash_stack()
{
    ULONG size = CRASH_STACK_GUARANTEE;
    SetThreadStackGuarantee(&size);
}

} // namespace Platform

void fail_win32(const LogSite &site, const char *cond, uint32_t error)
{
    // L3: no FORMAT_MESSAGE_ALLOCATE_BUFFER (it needs `(LPSTR)&buf` and the heap); a stack buffer is
    // enough.
    char sys[512];
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error,
                             0, sys, sizeof(sys), nullptr);
    while (n > 0 && (sys[n - 1] == '\n' || sys[n - 1] == '\r' || sys[n - 1] == ' '))
    {
        --n;
    }
    sys[n] = '\0';

    char msg[768];
    std::snprintf(msg, sizeof(msg), "Win32 error %u: %s", error, n > 0 ? sys : "(no system message)");
    panic(site, cond, msg);
}

} // namespace Logger
