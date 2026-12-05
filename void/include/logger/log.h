#pragma once
// Logger public API (docs/design/logger.md). M2: LOG_* stores raw arguments in a per-thread ring; the
// logger thread formats and writes them.
// This header is a leaf dependency (arena.h, fixed_queue.h, vallocator.h): keep it free of <windows.h>
// and of every engine header except utils.h.
#include "utils.h"

#include <atomic>
#include <cstring>
#include <tuple>

#if defined(__clang__)
#define DEBUG_BREAK() __builtin_debugtrap()
#elif defined(_MSC_VER)
#define DEBUG_BREAK() __debugbreak()
#elif defined(__GNUC__)
#define DEBUG_BREAK() __builtin_trap()
#else
#define DEBUG_BREAK() ((void)0)
#endif

namespace Logger // outside VoidEngine so the macros and call sites stay unchanged
{

// D11: TRACE < DEBUG < INFO < WARN < ERROR < FATAL
enum class LogSeverity : uint8_t
{
    TRACE_LEVEL,
    DEBUG_LEVEL,
    INFO_LEVEL,
    WARN_LEVEL,
    ERROR_LEVEL,
    FATAL_LEVEL,
};

#ifdef VOID_DEBUG
constexpr LogSeverity DEFAULT_MIN_SEVERITY = LogSeverity::TRACE_LEVEL; // D16
#else
constexpr LogSeverity DEFAULT_MIN_SEVERITY = LogSeverity::INFO_LEVEL; // D16
#endif

// Only accepts string literals, so a LogSite can keep a pointer instead of a copy.
struct Literal
{
    const char *p;
    template <size_t N>
    consteval Literal(const char (&s)[N]) : p(s)
    {
    }
};

struct LogSite
{
    const char *fmt;
    const char *file;
    const char *channel;
    uint32_t line;
    LogSeverity severity;
};

struct LoggerDesc
{
    const char *file_path = "log/void-engine.log"; // UTF-8, relative to cwd (D14)
    uint32_t ring_size = VoidEngine::kib(256);     // per thread, rounded up to a power of 2
    uint32_t flush_interval_ms = 10;               // how often the logger thread wakes up
    uint32_t keep_previous_runs = 3;               // .1 .. .N
    LogSeverity min_severity = DEFAULT_MIN_SEVERITY;
    LogSeverity console_min = DEFAULT_MIN_SEVERITY;
    LogSeverity debugger_min = LogSeverity::WARN_LEVEL;
};

bool startup(const LoggerDesc &desc);   // first line of main(); false if the file could not be opened
void shutdown();                        // after `delete app`
void set_thread_name(const char *name); // call before the thread's first log line
void unregister_thread();               // last call of a thread that exits: frees its ring
void flush(); // blocking: returns once everything logged before the call is written
void set_min_severity(LogSeverity s);
void set_window_handle(const void *hwnd);

[[noreturn]] void panic(const LogSite &site, const char *cond, const char *formatted_msg);
[[noreturn]] void show_fatal_mbox(const char *caption, const char *content);

// printf format checking only; never called (the macros wrap it in `if (false)`).
[[gnu::format(printf, 1, 2)]] inline void check_format(const char *, ...)
{
}

namespace detail
{
extern std::atomic<uint8_t> g_min_severity;

template <typename>
inline constexpr bool DEPENDENT_FALSE = false;

// ---- Immediate formatting (LOG_FATAL, ENGINE_ASSERT, PRINT): passed straight to vsnprintf --------

// Scalars, enums, C strings, raw pointers. Engine strings until M5.
template <typename T>
inline auto to_vararg(const T &v)
{
    using D = std::decay_t<T>;
    if constexpr (std::is_enum_v<D>)
        return SCAST(std::underlying_type_t<D>, v);
    else if constexpr (std::is_same_v<D, std::nullptr_t>)
        return SCAST(const void *, nullptr);
    else if constexpr (std::is_same_v<D, float>)
        return SCAST(double, v);
    else if constexpr (std::is_arithmetic_v<D>)
        return SCAST(D, v);
    else if constexpr (std::is_pointer_v<D>) // also char[N]
        return SCAST(const std::remove_pointer_t<D> *, v);
    else
        static_assert(DEPENDENT_FALSE<T>, "Logger: unsupported argument type. Pass a C string "
                                          "(RCAST(const char *, s.data())) or a scalar (until M5).");
}

void write_sync(const LogSite *site, ...);
[[noreturn, gnu::cold, gnu::noinline]] void fail_v(const LogSite *site, const char *cond, ...);
void print_v(const char *fmt, ...);

// ---- Deferred formatting (LOG_TRACE .. LOG_ERROR) --------------------------------------------------
// A record is a RecordHeader followed by one slot per argument. Every slot is a multiple of 8 bytes:
//   scalar  8 bytes, the value memcpy'd to the front
//   string  uint32_t length + bytes + '\0', padded to 8 (length NULL_STRING: the pointer was null)

constexpr uint32_t SLOT_SIZE = 8;
constexpr uint32_t MAX_RECORD_SIZE = VoidEngine::kib(4);
constexpr uint32_t MAX_LOG_ARGS = 64;
constexpr uint32_t NULL_STRING = UINT32_MAX;

enum class RecordKind : uint32_t
{
    RECORD,
    PAD,  // only `size` and `kind` are written
    DROP, // header (site/decode null) + one slot: how many records were dropped just before this point
};

using DecodeFn = int (*)(const LogSite &site, const uint8_t *args, char *out, uint32_t cap);

struct RecordHeader
{
    uint32_t size; // header + slots; for PAD: bytes to the end of the buffer
    RecordKind kind;
    uint64_t ts; // QPC ticks
    const LogSite *site;
    DecodeFn decode;
};
static_assert(sizeof(RecordHeader) == 32 && alignof(RecordHeader) == SLOT_SIZE);

struct LogRing;

struct RecordWriter
{
    LogRing *ring;
    uint8_t *args;     // where the first slot goes
    uint64_t new_tail; // published by commit_record
    uint64_t busy_end; // even value that closes the ordering window
    LogSeverity severity;
};

enum class BeginResult : uint8_t
{
    OK,
    DROPPED,  // ring full, counted
    FALLBACK, // logger not running or no free ring: format now
};

BeginResult begin_record(RecordWriter &out, const LogSite &site, DecodeFn decode, uint32_t size);
void commit_record(const RecordWriter &writer);
int format_args(char *out, uint32_t cap, const char *fmt, ...);

struct ArgInfo
{
    uint32_t len = 0; // strings only
    bool is_string = false;
    bool cut = false; // shortened to fit the record: ends in "..."
};

// Shortens the longest strings until the record fits. Returns the new record size.
uint32_t fit_strings(ArgInfo *infos, uint32_t count, uint32_t size);

constexpr uint32_t string_slot_size(uint32_t len)
{
    return SCAST(uint32_t, VoidEngine::align_up(sizeof(uint32_t) + len + 1, SLOT_SIZE));
}

// The arguments are read later, on another thread, so nothing that points at caller memory may be
// stored except as a bare address (%p).
template <typename T>
inline auto capture(const T &v)
{
    using D = std::decay_t<T>;
    if constexpr (std::is_enum_v<D>)
        return SCAST(std::underlying_type_t<D>, v);
    else if constexpr (std::is_same_v<D, std::nullptr_t>)
        return SCAST(const void *, nullptr);
    else if constexpr (std::is_same_v<D, float>)
        return SCAST(double, v);
    else if constexpr (std::is_arithmetic_v<D>)
        return SCAST(D, v);
    else if constexpr (std::is_pointer_v<D>)
    {
        using P = std::remove_cv_t<std::remove_pointer_t<D>>;
        if constexpr (std::is_same_v<P, char> || std::is_same_v<P, char8_t>)
            return RCAST(const char *, SCAST(const P *, v)); // bytes are copied; must end in '\0'
        else if constexpr (std::is_same_v<P, wchar_t> || std::is_same_v<P, char16_t> ||
                           std::is_same_v<P, char32_t> || std::is_same_v<P, unsigned char> ||
                           std::is_same_v<P, signed char>)
            static_assert(DEPENDENT_FALSE<T>,
                          "Logger: ambiguous pointer. Cast to const char * to copy a "
                          "string, or to const void * to log the address.");
        else
            return RCAST(const void *, RCAST(uintptr_t, v));
    }
    else
        static_assert(DEPENDENT_FALSE<T>, "Logger: unsupported argument type. Pass a C string "
                                          "(RCAST(const char *, s.data())) or a scalar (until M5).");
}

template <typename T>
inline uint32_t measure_slot(T v, ArgInfo &info)
{
    if constexpr (std::is_same_v<T, const char *>)
    {
        if (!v)
        {
            return SLOT_SIZE;
        }
        info.is_string = true;
        info.len = SCAST(uint32_t, strnlen(v, MAX_RECORD_SIZE));
        return string_slot_size(info.len);
    }
    else
    {
        static_assert(sizeof(T) <= SLOT_SIZE);
        return SLOT_SIZE;
    }
}

template <typename T>
inline uint8_t *write_slot(uint8_t *dst, T v, const ArgInfo &info)
{
    if constexpr (std::is_same_v<T, const char *>)
    {
        const uint32_t len = v ? info.len : NULL_STRING;
        std::memcpy(dst, &len, sizeof(len));
        if (!v)
        {
            return dst + SLOT_SIZE;
        }
        uint8_t *bytes = dst + sizeof(len);
        std::memcpy(bytes, v, len);
        bytes[len] = '\0';
        if (info.cut)
        {
            std::memcpy(bytes + len - 3, "...", 3);
        }
        return dst + string_slot_size(len);
    }
    else
    {
        std::memcpy(dst, &v, sizeof(v));
        return dst + SLOT_SIZE;
    }
}

template <typename T>
inline T read_slot(const uint8_t *&p)
{
    if constexpr (std::is_same_v<T, const char *>)
    {
        uint32_t len;
        std::memcpy(&len, p, sizeof(len));
        if (len == NULL_STRING)
        {
            p += SLOT_SIZE;
            return "(null)";
        }
        const char *s = RCAST(const char *, p + sizeof(len)); // the ring keeps it alive until formatted
        p += string_slot_size(len);
        return s;
    }
    else
    {
        T v;
        std::memcpy(&v, p, sizeof(v));
        p += SLOT_SIZE;
        return v;
    }
}

// One instantiation per argument-type list, so the ring needs no type tags.
template <typename... A>
int decode(const LogSite &site, [[maybe_unused]] const uint8_t *args, char *out, uint32_t cap)
{
    std::tuple<A...> values{read_slot<A>(args)...}; // braces: left to right
    return std::apply([&](const A &...v) { return format_args(out, cap, site.fmt, v...); }, values);
}

template <typename... A>
inline void write_record(const LogSite &site, A... args)
{
    static_assert(sizeof...(A) <= MAX_LOG_ARGS, "Logger: too many arguments");
    ArgInfo infos[sizeof...(A) + 1];
    [[maybe_unused]] uint32_t idx = 0;
    uint32_t size = sizeof(RecordHeader);
    ((size += measure_slot(args, infos[idx++])), ...);
    if (size > MAX_RECORD_SIZE) [[unlikely]]
    {
        size = fit_strings(infos, sizeof...(A), size);
    }

    RecordWriter writer;
    const BeginResult result = begin_record(writer, site, &decode<A...>, size);
    if (result == BeginResult::OK) [[likely]]
    {
        [[maybe_unused]] uint8_t *dst = writer.args;
        idx = 0;
        ((dst = write_slot(dst, args, infos[idx++])), ...);
        commit_record(writer);
    }
    else if (result == BeginResult::FALLBACK)
    {
        write_sync(&site, args...);
    }
}

// Rejects what is only safe while the caller is still running: %n (writes through a pointer) and
// %.Ns / %.*s (the string may not end in '\0', but capture copies up to the '\0').
consteval bool is_deferrable_format(const char *f)
{
    for (; *f; ++f)
    {
        if (*f != '%')
        {
            continue;
        }
        ++f;
        bool has_precision = false;
        while (*f == '-' || *f == '+' || *f == ' ' || *f == '#' || *f == '.' || *f == '*' || *f == 'h' ||
               *f == 'l' || *f == 'L' || *f == 'q' || *f == 'j' || *f == 'z' || *f == 't' || *f == 'w' ||
               *f == 'I' || (*f >= '0' && *f <= '9'))
        {
            has_precision = has_precision || *f == '.';
            ++f;
        }
        if (*f == 'n' || (*f == 's' && has_precision))
        {
            return false;
        }
        if (*f == '\0')
        {
            break;
        }
    }
    return true;
}
} // namespace detail

inline bool is_enabled(LogSeverity s)
{
    return SCAST(uint8_t, s) >= detail::g_min_severity.load(std::memory_order_relaxed);
}

template <typename... Args>
void write_log(const LogSite &site, const Args &...args)
{
    detail::write_record(site, detail::capture(args)...);
}
// Formats immediately (on the caller's stack) and panics. Used by LOG_FATAL and ENGINE_ASSERT.
template <typename... Args>
[[noreturn, gnu::cold]] void fail(const LogSite &site, const char *cond, const Args &...args)
{
    detail::fail_v(&site, cond, detail::to_vararg(args)...);
}

// Used by PRINT. Up to 4 KiB per call, longer output is truncated.
template <typename... Args>
void print(const char *fmt, const Args &...args)
{
    detail::print_v(fmt, detail::to_vararg(args)...);
}

} // namespace Logger

// Deferred pipeline only: blocks until everything logged before the call is in the file. Not a
// per-frame call; shutdown and panic already drain everything.
#define FLUSH_LOG() Logger::flush()

#define VOID_LOG(sev, channel, fmt, ...)                                                                \
    do                                                                                                  \
    {                                                                                                   \
        if (false)                                                                                      \
            Logger::check_format(fmt, ##__VA_ARGS__);                                                   \
        static_assert(Logger::detail::is_deferrable_format(fmt),                                        \
                      "Logger: %n and %.Ns cannot be deferred; copy into a char buffer first");         \
        if (Logger::is_enabled(sev))                                                                    \
        {                                                                                               \
            static constexpr Logger::LogSite void_log_site_{Logger::Literal(fmt).p, __FILE__,           \
                                                            Logger::Literal(channel).p, __LINE__, sev}; \
            Logger::write_log(void_log_site_, ##__VA_ARGS__);                                           \
        }                                                                                               \
    } while (0)

// Compiled-out level: checks the format, never evaluates the arguments.
#define VOID_LOG_DISABLED(channel, fmt, ...)                                                            \
    do                                                                                                  \
    {                                                                                                   \
        if (false)                                                                                      \
            Logger::check_format(fmt, ##__VA_ARGS__);                                                   \
        static_assert(Logger::detail::is_deferrable_format(fmt),                                        \
                      "Logger: %n and %.Ns cannot be deferred; copy into a char buffer first");         \
    } while (0)

#ifdef VOID_DEBUG
#define LOG_TRACE(channel, fmt, ...)                                                                    \
    VOID_LOG(Logger::LogSeverity::TRACE_LEVEL, channel, fmt, ##__VA_ARGS__)
#else
#define LOG_TRACE(channel, fmt, ...) VOID_LOG_DISABLED(channel, fmt, ##__VA_ARGS__) // D16
#endif
#define LOG_DEBUG(channel, fmt, ...)                                                                    \
    VOID_LOG(Logger::LogSeverity::DEBUG_LEVEL, channel, fmt, ##__VA_ARGS__)
#define LOG_INFO(channel, fmt, ...)                                                                     \
    VOID_LOG(Logger::LogSeverity::INFO_LEVEL, channel, fmt, ##__VA_ARGS__)
#define LOG_WARN(channel, fmt, ...)                                                                     \
    VOID_LOG(Logger::LogSeverity::WARN_LEVEL, channel, fmt, ##__VA_ARGS__)
#define LOG_ERROR(channel, fmt, ...)                                                                    \
    VOID_LOG(Logger::LogSeverity::ERROR_LEVEL, channel, fmt, ##__VA_ARGS__)

// LOG_FATAL and ENGINE_ASSERT build the site as a temporary (no static), so they also work inside
// constexpr functions. The success path of ENGINE_ASSERT is one branch.
#define LOG_FATAL(channel, fmt, ...)                                                                    \
    do                                                                                                  \
    {                                                                                                   \
        if (false)                                                                                      \
            Logger::check_format(fmt, ##__VA_ARGS__);                                                   \
        Logger::fail(Logger::LogSite{Logger::Literal(fmt).p, __FILE__, Logger::Literal(channel).p,      \
                                     __LINE__, Logger::LogSeverity::FATAL_LEVEL},                       \
                     nullptr, ##__VA_ARGS__);                                                           \
    } while (0)

// `file` and `line` come from the caller (e.g. std::source_location), so they need not be literals.
#define LOG_FATAL_EX(channel, file, line, fmt, ...)                                                     \
    do                                                                                                  \
    {                                                                                                   \
        if (false)                                                                                      \
            Logger::check_format(fmt, ##__VA_ARGS__);                                                   \
        Logger::fail(Logger::LogSite{Logger::Literal(fmt).p, (file), Logger::Literal(channel).p,        \
                                     SCAST(uint32_t, line), Logger::LogSeverity::FATAL_LEVEL},          \
                     nullptr, ##__VA_ARGS__);                                                           \
    } while (0)

#define ENGINE_ASSERT(cond, msg, ...)                                                                   \
    do                                                                                                  \
    {                                                                                                   \
        if (cond) [[likely]]                                                                            \
            break;                                                                                      \
        if (false)                                                                                      \
            Logger::check_format(msg, ##__VA_ARGS__);                                                   \
        Logger::fail(Logger::LogSite{Logger::Literal(msg).p, __FILE__, "ASSERT", __LINE__,              \
                                     Logger::LogSeverity::FATAL_LEVEL},                                 \
                     #cond, ##__VA_ARGS__);                                                             \
    } while (0)

// Immediate console output: printf semantics (no prefix, no newline added), written to stdout before
// it returns. Bypasses the logger, so it is not in the log file and works before startup / after
// shutdown. Debug prints only; use LOG_* for anything worth keeping.
#define PRINT(fmt, ...)                                                                                 \
    do                                                                                                  \
    {                                                                                                   \
        if (false)                                                                                      \
            Logger::check_format(fmt, ##__VA_ARGS__);                                                   \
        Logger::print(fmt, ##__VA_ARGS__);                                                              \
    } while (0)
