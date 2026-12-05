// Logger backend, M2 (docs/design/logger.md, logger-techniques.md): each thread writes raw arguments
// into its own SPSC ring; the logger thread merges the rings by timestamp, formats, and writes.
// Locks: g_sink_mtx (one pass, every sink, head of every ring), g_registry_mtx (slot hand-out),
// g_pass_mtx (flush waiters). None is taken on the hot path.
#include "logger/log.h"
#include "logger/log_platform.h"
#include "virtual_mem.h"

#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <exception>
#include <mutex>

namespace Logger
{

namespace detail
{
std::atomic<uint8_t> g_min_severity{SCAST(uint8_t, DEFAULT_MIN_SEVERITY)};

constexpr uint32_t CACHE_LINE = 64;
constexpr uint32_t MAX_THREAD_NAME = 32;

enum class RingState : uint32_t
{
    FREE,
    ACTIVE,
    RETIRED, // owner is gone; the logger thread drains it, then frees it
};

// Single producer (the owning thread), single consumer (whoever holds g_sink_mtx).
// head/tail are monotonic byte counters; the buffer offset is `pos & mask`.
struct alignas(CACHE_LINE) LogRing
{
    // producer
    alignas(CACHE_LINE) std::atomic<uint64_t> tail{0};
    std::atomic<uint64_t> busy{0}; // odd while inside a log call (ordering window, techniques 5)
    uint64_t cached_head = 0;
    uint32_t pending_drops = 0;              // dropped since the last DROP record; producer only
    std::atomic<uint32_t> dropped{0};        // total ever; written by the producer only
    std::atomic<bool> wake_requested{false}; // set by the producer, cleared by each pass
    // consumer
    alignas(CACHE_LINE) std::atomic<uint64_t> head{0};
    uint64_t last_idle_t0 = 0;     // last pass start at which this ring had no call in progress
    uint32_t reported_drops = 0;   // total ever reported in the file
    uint32_t drops_at_startup = 0; // the footer counts this run only
    uint64_t high_water = 0;
    // rarely written
    alignas(CACHE_LINE) std::atomic<RingState> state{RingState::FREE};
    uint8_t *buf = nullptr;
    char name[MAX_THREAD_NAME] = {}; // written before ACTIVE, afterwards under g_sink_mtx
};
} // namespace detail

namespace
{
using detail::LogRing;
using detail::RecordHeader;
using detail::RecordKind;
using detail::RingState;
using namespace VoidEngine;

constexpr uint32_t MAX_LINE_SIZE = kib(4); // including the suffix, "...", and "\n\0"
constexpr uint32_t STAGING_SIZE = kib(64); // per sink
constexpr uint32_t MAX_MSG_SIZE = kib(2);  // fatal/assert message formatted on the caller's stack
constexpr uint32_t MAX_RINGS = 64;         // A2
constexpr uint32_t PANIC_LOCK_TIMEOUT_MS = 250;
constexpr uint32_t FLUSH_TIMEOUT_MS = 1000;
constexpr uint32_t FLUSH_RETRY_MS = 100;
constexpr uint64_t WATERMARK_ALL = UINT64_MAX;
constexpr uint32_t DROP_RECORD_SIZE = sizeof(RecordHeader) + detail::SLOT_SIZE;
constexpr uint64_t BUSY_SPIN_NS = 1000; // how long a pass waits for a log call in progress
// A thread stuck inside a log call (suspended, or preempted for this long) stops holding back the other
// threads' lines. Its record is then written late and out of order.
constexpr uint64_t STALL_LIMIT_MS = 100;

enum class State : uint32_t
{
    OFF,      // before startup / after shutdown
    ON,       // LOG_* goes to the rings
    STOPPING, // LOG_* falls back to a direct write
};

std::atomic<State> g_state{State::OFF};

// ---- guarded by g_sink_mtx
std::mutex g_sink_mtx;
std::atomic<uint32_t> g_sink_owner{0}; // thread id while held, so a crash inside a pass can tell
bool g_sinks_on = false;               // file/console/debugger; otherwise stderr + debugger
bool g_file_open = false;
LoggerDesc g_desc;

struct Staging
{
    char data[STAGING_SIZE];
    uint32_t len = 0;
};
Staging g_file_staging;
Staging g_console_staging;

// ---- guarded by g_registry_mtx
std::mutex g_registry_mtx;
LogRing g_rings[MAX_RINGS];
void *g_ring_base = nullptr;
uint64_t g_ring_size = 0; // fixed while any ring is in use

// ---- flush
std::mutex g_pass_mtx;
std::condition_variable g_pass_cv;
uint64_t g_published_watermark = 0; // guarded by g_pass_mtx

// A pointer, not an object: std::exit without Logger::shutdown must not destroy a joinable std::thread.
std::thread *g_thread = nullptr;

std::atomic<uint64_t> g_start_ts{0};
std::atomic<const void *> g_hwnd{nullptr};
std::atomic<uint32_t> g_panic_owner{0};

thread_local LogRing *t_ring = nullptr;
thread_local bool t_no_ring = false; // the registry was full: this thread writes directly
thread_local bool t_is_logger_thread = false;
thread_local char t_thread_name[detail::MAX_THREAD_NAME];

// g_sink_mtx plus its owner, so a panic or crash on a thread that already holds it does not deadlock.
struct SinkLock
{
    SinkLock()
    {
        g_sink_mtx.lock();
        g_sink_owner.store(Platform::current_thread_id(), std::memory_order_relaxed);
    }
    ~SinkLock()
    {
        g_sink_owner.store(0, std::memory_order_relaxed);
        g_sink_mtx.unlock();
    }
    NO_COPY_CTOR(SinkLock);
    NO_COPY_ASSIGNMENT(SinkLock);
};

const char *severity_string(LogSeverity s)
{
    switch (s)
    {
    case LogSeverity::TRACE_LEVEL:
        return "TRACE";
    case LogSeverity::DEBUG_LEVEL:
        return "DEBUG";
    case LogSeverity::INFO_LEVEL:
        return "INFO ";
    case LogSeverity::WARN_LEVEL:
        return "WARN ";
    case LogSeverity::ERROR_LEVEL:
        return "ERROR";
    case LogSeverity::FATAL_LEVEL:
        return "FATAL";
    }
    return "?????";
}

const char *thread_name()
{
    if (t_thread_name[0] == '\0')
    {
        std::snprintf(t_thread_name, sizeof(t_thread_name), "T%u", Platform::current_thread_id());
    }
    return t_thread_name;
}

const char *base_name(const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; ++p)
    {
        if (*p == '/' || *p == '\\')
        {
            base = p + 1;
        }
    }
    return base;
}

// Lines logged before startup measure from the first log call instead.
uint64_t start_ts()
{
    uint64_t ts = g_start_ts.load(std::memory_order_relaxed);
    if (ts == 0)
    {
        uint64_t expected = 0;
        uint64_t now = Platform::qpc_now();
        ts = g_start_ts.compare_exchange_strong(expected, now, std::memory_order_relaxed) ? now
                                                                                          : expected;
    }
    return ts;
}

// ---- Lines ------------------------------------------------------------------------------------------

struct LineBuffer
{
    static constexpr uint32_t SUFFIX_RESERVE = 256; // a cut message still gets its "...  (file:line)\n"

    char data[MAX_LINE_SIZE];
    uint32_t len = 0;
    bool truncated = false;

    uint32_t available() const
    {
        return MAX_LINE_SIZE - SUFFIX_RESERVE - len;
    }

    // `n` is a vsnprintf result for a write of at most `avail` bytes at data + len.
    void advance(int n, uint32_t avail)
    {
        if (n < 0)
        {
            return;
        }
        if (SCAST(uint32_t, n) >= avail)
        {
            len += avail - 1;
            truncated = true;
            return;
        }
        len += SCAST(uint32_t, n);
    }

    void vappend(const char *fmt, va_list args)
    {
        if (truncated)
        {
            return;
        }
        const uint32_t avail = available();
        advance(std::vsnprintf(data + len, avail, fmt, args), avail);
    }

    [[gnu::format(printf, 2, 3)]] void append(const char *fmt, ...)
    {
        va_list args;
        va_start(args, fmt);
        vappend(fmt, args);
        va_end(args);
    }

    void begin(LogSeverity sev, const char *channel, const char *thread, uint64_t ts)
    {
        const uint64_t freq = Platform::qpc_frequency();
        const uint64_t start = start_ts();
        const uint64_t d = ts > start ? ts - start : 0;
        append("[%5llu.%06llu] [%s] [%s] [%s] ", to_ull(d / freq), to_ull((d % freq) * 1'000'000 / freq),
               severity_string(sev), thread, channel ? channel : "");
    }

    void end(const LogSite &site)
    {
        if (truncated)
        {
            std::memcpy(data + len, "...", 3);
            len += 3;
        }
        if (site.file && site.file[0] != '\0')
        {
            // %.200s keeps the suffix inside SUFFIX_RESERVE
            const int n = std::snprintf(data + len, MAX_LINE_SIZE - len, "  (%.200s:%u)",
                                        base_name(site.file), site.line);
            len += n > 0 ? SCAST(uint32_t, n) : 0;
        }
        data[len++] = '\n';
        data[len] = '\0';
    }
};

// ---- Sinks. The caller holds g_sink_mtx (panic may have given up on it) ----------------------------

void flush_staging()
{
    if (g_file_staging.len > 0)
    {
        Platform::write_log_file(g_file_staging.data, g_file_staging.len);
        g_file_staging.len = 0;
    }
    if (g_console_staging.len > 0)
    {
        Platform::write_stdout(g_console_staging.data, g_console_staging.len);
        g_console_staging.len = 0;
    }
}

bool staging_has_room()
{
    return STAGING_SIZE - g_file_staging.len >= MAX_LINE_SIZE &&
           STAGING_SIZE - g_console_staging.len >= MAX_LINE_SIZE;
}

void stage_bytes(Staging &staging, const LineBuffer &line)
{
    std::memcpy(staging.data + staging.len, line.data, line.len);
    staging.len += line.len;
}

void stage_line(LogSeverity sev, const LineBuffer &line)
{
    if (!g_sinks_on)
    {
        Platform::write_stderr(line.data, line.len);
        if (Platform::debugger_present())
        {
            Platform::write_debugger(line.data);
        }
        return;
    }
    if (!staging_has_room())
    {
        flush_staging();
    }
    if (g_file_open)
    {
        stage_bytes(g_file_staging, line);
    }
    if (sev >= g_desc.console_min)
    {
        stage_bytes(g_console_staging, line);
    }
    if (sev >= g_desc.debugger_min && Platform::debugger_present())
    {
        Platform::write_debugger(line.data);
    }
}

// The logger's own lines.
[[gnu::format(printf, 3, 4)]] void stage_internal(LogSeverity sev, uint64_t ts, const char *fmt, ...)
{
    LineBuffer line;
    line.begin(sev, "LOGGER", thread_name(), ts);
    va_list args;
    va_start(args, fmt);
    line.vappend(fmt, args);
    va_end(args);
    line.end(LogSite{"", nullptr, "LOGGER", 0, sev});
    stage_line(sev, line);
}

void write_header()
{
    char wall[64];
    Platform::wall_clock_string(wall, sizeof(wall));
    LineBuffer header;
    header.append("# void-engine log\n"
                  "# started: %s\n"
                  "# pid: %u\n"
                  "# qpc frequency: %llu Hz\n"
                  "# build: %s\n"
                  "# timestamps are seconds since startup\n\n",
                  wall, Platform::process_id(), to_ull(Platform::qpc_frequency()),
#ifdef VOID_DEBUG
                  "Debug"
#else
                  "Release"
#endif
    );
    Platform::write_log_file(header.data, header.len);
}

// ---- Merge ------------------------------------------------------------------------------------------

struct RingCursor
{
    LogRing *ring;
    uint64_t pos;
    uint64_t end; // tail snapshot
    bool retired;
};

const RecordHeader *header_at(const LogRing &ring, uint64_t pos)
{
    return RCAST(const RecordHeader *, ring.buf + (pos & (g_ring_size - 1)));
}

// The thread column shows the ring's owner, so the notice reads like that thread's own line.
void stage_drop_notice(const LogRing &ring, uint64_t ts, uint32_t count, const char *when)
{
    LineBuffer line;
    line.begin(LogSeverity::WARN_LEVEL, "LOGGER", ring.name, ts);
    line.append("dropped %u records%s (ring full)", count, when);
    line.end(LogSite{"", nullptr, "LOGGER", 0, LogSeverity::WARN_LEVEL});
    stage_line(LogSeverity::WARN_LEVEL, line);
}

void stage_record(LogRing &ring, const RecordHeader &header)
{
    if (header.kind == RecordKind::DROP)
    {
        uint64_t count;
        std::memcpy(&count, &header + 1, sizeof(count));
        stage_drop_notice(ring, header.ts, SCAST(uint32_t, count), "");
        ring.reported_drops += SCAST(uint32_t, count);
        return;
    }
    const LogSite &site = *header.site;
    LineBuffer line;
    line.begin(site.severity, site.channel, ring.name, header.ts);
    if (!line.truncated)
    {
        const uint32_t avail = line.available();
        const uint8_t *args = RCAST(const uint8_t *, &header) + sizeof(RecordHeader);
        line.advance(header.decode(site, args, line.data + line.len, avail), avail);
    }
    line.end(site);
    stage_line(site.severity, line);
}

// Techniques 5: no record of `ring` that is still to be committed can be older than the value returned.
uint64_t ring_bound(LogRing &ring, uint64_t t0)
{
    const uint64_t busy = ring.busy.load(std::memory_order_seq_cst);
    if ((busy & 1) == 0)
    {
        // Idle: the next call's xchg comes after this load, so its timestamp is >= t0.
        ring.last_idle_t0 = t0;
        return t0;
    }
    const uint64_t freq = Platform::qpc_frequency();
    const uint64_t deadline =
        Platform::qpc_now() + std::max<uint64_t>(1, freq * BUSY_SPIN_NS / 1'000'000'000);
    while (ring.busy.load(std::memory_order_seq_cst) == busy)
    {
        if (Platform::qpc_now() >= deadline)
        {
            // Preempted inside a call: its timestamp is no older than the last pass that saw it idle.
            if (t0 - ring.last_idle_t0 > freq * STALL_LIMIT_MS / 1000)
            {
                return t0; // stuck too long: stop holding everyone back
            }
            return ring.last_idle_t0;
        }
        Platform::cpu_relax();
    }
    // The call that was running at t0 has finished, so it is committed and in the tail snapshot.
    ring.last_idle_t0 = t0;
    return t0;
}

// Writes every committed record older than the watermark, in (timestamp, slot) order, and returns the
// watermark. `drain_all` ignores it (panic, shutdown). The caller holds g_sink_mtx.
uint64_t run_pass(bool drain_all)
{
    for (LogRing &ring : g_rings)
    {
        ring.wake_requested.store(false, std::memory_order_release); // one early wake per ring per pass
    }
    const uint64_t now = Platform::qpc_now();
    // -1: two QPC reads one tick apart are unordered across cores
    const uint64_t t0 = drain_all ? WATERMARK_ALL : now - 1;
    uint64_t watermark = t0;
    std::atomic_thread_fence(std::memory_order_seq_cst); // clock first, busy counters and tails second

    RingCursor cursors[MAX_RINGS];
    uint32_t count = 0;
    for (LogRing &ring : g_rings)
    {
        const RingState state = ring.state.load(std::memory_order_acquire);
        if (state == RingState::FREE)
        {
            continue;
        }
        if (!drain_all)
        {
            watermark = std::min(watermark, ring_bound(ring, t0)); // before the tail snapshot
        }
        const uint64_t head = ring.head.load(std::memory_order_relaxed);
        const uint64_t tail = ring.tail.load(std::memory_order_acquire);
        ring.high_water = std::max(ring.high_water, tail - head);
        cursors[count++] = {&ring, head, tail, state == RingState::RETIRED};
    }

    const auto release_consumed = [&]
    {
        for (uint32_t idx = 0; idx < count; ++idx)
        {
            cursors[idx].ring->head.store(cursors[idx].pos, std::memory_order_release);
        }
    };

    for (;;)
    {
        RingCursor *best = nullptr;
        const RecordHeader *best_header = nullptr;
        for (uint32_t idx = 0; idx < count; ++idx)
        {
            RingCursor &cursor = cursors[idx];
            while (cursor.pos < cursor.end)
            {
                const RecordHeader *header = header_at(*cursor.ring, cursor.pos);
                if (header->kind == RecordKind::PAD)
                {
                    cursor.pos += header->size;
                    continue;
                }
                if (header->ts < watermark && (!best || header->ts < best_header->ts))
                {
                    best = &cursor;
                    best_header = header;
                }
                break;
            }
        }
        if (!best)
        {
            break;
        }

        if (!staging_has_room())
        {
            flush_staging();
            release_consumed(); // frees ring space early when there is a backlog
        }
        const uint32_t size = best_header->size;
        stage_record(*best->ring, *best_header);
        best->pos += size;
    }

    // RETIRED was seen before the tail snapshot, so `end` is final. Drops that no later record carried
    // in-band are reported now. (Active rings report them with their next record.)
    const uint64_t notice_ts = drain_all ? now : watermark; // later records are not older than this
    for (uint32_t idx = 0; idx < count; ++idx)
    {
        RingCursor &cursor = cursors[idx];
        if (!cursor.retired || cursor.pos != cursor.end)
        {
            continue;
        }
        const uint32_t unreported =
            cursor.ring->dropped.load(std::memory_order_relaxed) - cursor.ring->reported_drops;
        if (unreported > 0)
        {
            stage_drop_notice(*cursor.ring, notice_ts, unreported, " before the thread exited");
            cursor.ring->reported_drops += unreported;
        }
    }
    flush_staging();
    release_consumed();

    for (uint32_t idx = 0; idx < count; ++idx)
    {
        if (cursors[idx].retired && cursors[idx].pos == cursors[idx].end)
        {
            cursors[idx].ring->state.store(RingState::FREE, std::memory_order_release);
        }
    }
    return watermark;
}

void publish_watermark(uint64_t watermark)
{
    {
        std::lock_guard lock(g_pass_mtx);
        g_published_watermark = watermark;
    }
    g_pass_cv.notify_all();
}

void logger_main(uint32_t interval_ms)
{
    t_is_logger_thread = true;
    set_thread_name("logger");
    while (g_state.load(std::memory_order_acquire) == State::ON)
    {
        Platform::wake_wait(interval_ms);
        if (g_panic_owner.load(std::memory_order_acquire) != 0)
        {
            continue; // the failing thread drains; do not compete with it for the lock
        }
        uint64_t watermark;
        {
            SinkLock lock;
            watermark = run_pass(false);
        }
        publish_watermark(watermark);
    }
}

// ---- Registry ---------------------------------------------------------------------------------------

void install_thread_crash_hooks(); // crash hooks section

LogRing *register_thread()
{
    {
        std::lock_guard lock(g_registry_mtx);
        if (g_state.load(std::memory_order_acquire) != State::ON)
        {
            return nullptr;
        }
        for (uint32_t idx = 0; g_ring_base && idx < MAX_RINGS; ++idx)
        {
            LogRing &ring = g_rings[idx];
            if (ring.state.load(std::memory_order_acquire) != RingState::FREE)
            {
                continue;
            }
            if (!ring.buf)
            {
                void *pages = OFFSET_ADDR(g_ring_base, idx * g_ring_size);
                if (!VirtualMemory::commit(pages, g_ring_size))
                {
                    break;
                }
                ring.buf = SCAST(uint8_t *, pages);
            }
            // head == tail here: a slot is only freed once it is drained
            ring.cached_head = ring.head.load(std::memory_order_acquire);
            ring.pending_drops = 0;
            ring.last_idle_t0 = Platform::qpc_now(); // no call of this thread can be older
            ring.wake_requested.store(false, std::memory_order_relaxed);
            std::snprintf(ring.name, sizeof(ring.name), "%s", thread_name());
            install_thread_crash_hooks();
            ring.state.store(RingState::ACTIVE, std::memory_order_release);
            t_ring = &ring;
            return &ring;
        }
    }

    t_no_ring = true;
    SinkLock lock;
    stage_internal(LogSeverity::WARN_LEVEL, Platform::qpc_now(),
                   "No free log ring for this thread: it logs synchronously from now on");
    flush_staging();
    return nullptr;
}

// The caller holds g_registry_mtx.
void init_rings_locked(uint32_t wanted_size)
{
    if (g_ring_base)
    {
        // Kept from an earlier run because a thread still owned a ring. Forget its leftovers.
        for (LogRing &ring : g_rings)
        {
            ring.head.store(ring.tail.load(std::memory_order_acquire), std::memory_order_release);
        }
        return;
    }
    // room for two of the largest reservation (DROP + record), whole pages
    const uint64_t min_size = std::max<uint64_t>((detail::MAX_RECORD_SIZE + DROP_RECORD_SIZE) * 2,
                                                 VirtualMemory::get_page_size());
    // a power of 2 after the clamp: offsets are `pos & (size - 1)`
    g_ring_size = next_power_of_2(std::max(min_size, SCAST(uint64_t, wanted_size)));
    g_ring_base = VirtualMemory::reserve(g_ring_size * MAX_RINGS);
}

// Releases the rings unless a thread still owns one (a late writer must not touch freed pages).
void release_rings()
{
    std::lock_guard lock(g_registry_mtx);
    for (LogRing &ring : g_rings)
    {
        if (ring.state.load(std::memory_order_acquire) != RingState::FREE)
        {
            return;
        }
    }
    if (g_ring_base)
    {
        VirtualMemory::release(g_ring_base);
        g_ring_base = nullptr;
    }
    for (LogRing &ring : g_rings)
    {
        ring.buf = nullptr;
        ring.head.store(0, std::memory_order_relaxed);
        ring.tail.store(0, std::memory_order_relaxed);
    }
}

// ---- Panic ------------------------------------------------------------------------------------------

enum class PanicClaim : uint8_t
{
    FIRST,     // this thread reports
    REENTRANT, // this thread failed while reporting
    OTHER,     // another thread is reporting and will end the process
};

PanicClaim claim_panic()
{
    const uint32_t me = Platform::current_thread_id();
    uint32_t expected = 0;
    if (g_panic_owner.compare_exchange_strong(expected, me))
    {
        return PanicClaim::FIRST;
    }
    return expected == me ? PanicClaim::REENTRANT : PanicClaim::OTHER;
}

void write_raw(const char *prefix, const char *text)
{
    Platform::write_stderr(prefix, SCAST(uint32_t, std::strlen(prefix)));
    Platform::write_stderr(text, SCAST(uint32_t, std::strlen(text)));
    Platform::write_stderr("\n", 1);
}

// Drains every ring (everything logged before the failure), writes `line` to every sink, and forces the
// file to disk. Shared by panic (asserts, LOG_FATAL, CRT errors) and the crash handlers.
void write_fatal_report(const LineBuffer &line)
{
    // A thread that already holds the lock (a crash inside a pass) must not wait for itself.
    bool locked = false;
    const bool own_lock = g_sink_owner.load(std::memory_order_relaxed) == Platform::current_thread_id();
    // Timed on the clock: Sleep(1) can last a whole 15.6 ms timer tick. The logger thread stops starting
    // passes once a panic is claimed, so this normally waits for one pass at most.
    const uint64_t deadline =
        Platform::qpc_now() + Platform::qpc_frequency() * PANIC_LOCK_TIMEOUT_MS / 1000;
    while (!own_lock && Platform::qpc_now() < deadline)
    {
        if (g_sink_mtx.try_lock())
        {
            g_sink_owner.store(Platform::current_thread_id(), std::memory_order_relaxed);
            locked = true;
            break;
        }
        Platform::sleep_ms(0); // yield
    }

    if (locked)
    {
        if (g_sinks_on)
        {
            run_pass(true);
        }
        stage_line(LogSeverity::FATAL_LEVEL, line); // FATAL passes every sink filter
        flush_staging();
    }
    else
    {
        // A pass is stuck or half done: the rings and the staging buffers are not ours to touch.
        Platform::write_log_file(line.data, line.len);
        Platform::write_stderr(line.data, line.len);
        if (Platform::debugger_present())
        {
            Platform::write_debugger(line.data);
        }
    }
    Platform::flush_log_file();

    if (locked)
    {
        g_sink_owner.store(0, std::memory_order_relaxed);
        g_sink_mtx.unlock();
    }
}

[[noreturn]] void panic_impl(const LogSite &site, const char *cond, const char *msg,
                             const char *mbox_caption)
{
    switch (claim_panic())
    {
    case PanicClaim::FIRST:
        break;
    case PanicClaim::REENTRANT:
        write_raw("[FATAL] panic while reporting a panic: ", msg);
        Platform::terminate_process(3);
    case PanicClaim::OTHER:
        Platform::sleep_forever(); // the other thread ends the process
    }

    LineBuffer line;
    line.begin(LogSeverity::FATAL_LEVEL, site.channel, thread_name(), Platform::qpc_now());
    if (cond)
    {
        line.append("Assertion failed: %s: ", cond);
    }
    line.append("%s", msg);
    line.end(site);
    write_fatal_report(line);

    if (Platform::debugger_present())
    {
        DEBUG_BREAK();
    }
    else if (mbox_caption)
    {
        Platform::show_message_box(g_hwnd.load(std::memory_order_relaxed), mbox_caption, msg);
    }
    std::abort();
}

// ---- Crash hooks (M4) -------------------------------------------------------------------------------

using SignalHandler = void (*)(int);

bool g_crash_hooks_installed = false;
std::terminate_handler g_prev_terminate = nullptr;
SignalHandler g_prev_abort_handler = SIG_DFL;

const char *crash_thread_name()
{
    return thread_name();
}

// Unhandled SEH exception or abort(): log what is known and return, so the process keeps dying the
// normal way (WER, minidumps, debugger). May run on a helper thread, so `thread` comes from the caller.
void report_crash(const char *text, const char *thread)
{
    switch (claim_panic())
    {
    case PanicClaim::FIRST:
        break;
    case PanicClaim::REENTRANT:
        write_raw("[FATAL] crash while reporting a failure: ", text);
        return;
    case PanicClaim::OTHER:
        Platform::sleep_forever(); // the reporting thread ends the process
    }

    LineBuffer line;
    line.begin(LogSeverity::FATAL_LEVEL, "CRASH", thread, Platform::qpc_now());
    line.append("%s", text);
    line.end(LogSite{"", nullptr, "CRASH", 0, LogSeverity::FATAL_LEVEL});
    write_fatal_report(line);
}

// CRT errors that would otherwise end the process without a trace: same path as an assert.
[[noreturn]] void crash_fatal(const char *text)
{
    panic_impl(LogSite{"%s", nullptr, "CRASH", 0, LogSeverity::FATAL_LEVEL}, nullptr, text, nullptr);
}

[[noreturn]] void on_terminate()
{
    char text[MAX_MSG_SIZE] = "std::terminate called";
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
    // Rethrow the in-flight exception only to read what(); crash_fatal runs either way.
    if (std::exception_ptr current = std::current_exception())
    {
        try
        {
            std::rethrow_exception(current);
        }
        catch (const std::exception &e)
        {
            std::snprintf(text, sizeof(text), "std::terminate called: uncaught exception: %s", e.what());
        }
        catch (...)
        {
            std::snprintf(text, sizeof(text),
                          "std::terminate called: uncaught exception of unknown type");
        }
    }
#endif
    crash_fatal(text);
}

void on_abort_signal(int)
{
    // panic itself ends in abort() after it has reported, so only a foreign abort() is reported here
    // (assert() in a library, a CRT check).
    if (g_panic_owner.load(std::memory_order_relaxed) == 0)
    {
        report_crash("abort() was called", thread_name());
    }
}

void install_crash_hooks()
{
    if (g_crash_hooks_installed)
    {
        return;
    }
    Platform::install_crash_handlers(crash_thread_name, report_crash, crash_fatal);
    g_prev_terminate = std::set_terminate(on_terminate); // this (main) thread; see below
    g_prev_abort_handler = std::signal(SIGABRT, on_abort_signal);
    Platform::reserve_crash_stack();
    g_crash_hooks_installed = true;
}

// Per-thread parts, done when a thread gets its ring. With the Microsoft CRT the terminate handler is
// per thread: without this, an uncaught exception on a worker shows up only as "abort() was called".
// A thread that never logs keeps the default handler; its abort() is still reported.
void install_thread_crash_hooks()
{
    std::set_terminate(on_terminate);
    Platform::reserve_crash_stack(); // room to report this thread's own stack overflow
}

void remove_crash_hooks()
{
    if (!g_crash_hooks_installed)
    {
        return;
    }
    Platform::remove_crash_handlers();
    std::set_terminate(g_prev_terminate);
    std::signal(SIGABRT, g_prev_abort_handler == SIG_ERR ? SIG_DFL : g_prev_abort_handler);
    g_crash_hooks_installed = false;
}

} // namespace

// ---- Public API -------------------------------------------------------------------------------------

bool startup(const LoggerDesc &desc)
{
    if (g_state.load(std::memory_order_acquire) != State::OFF)
    {
        return g_file_open;
    }

    g_start_ts.store(Platform::qpc_now(), std::memory_order_relaxed);
    detail::g_min_severity.store(SCAST(uint8_t, desc.min_severity), std::memory_order_relaxed);
    set_thread_name("main"); // startup runs on the main thread

    {
        SinkLock lock;
        g_desc = desc;
        g_file_open = Platform::open_log_file(desc.file_path, desc.keep_previous_runs);
        g_sinks_on = true;
        for (LogRing &ring : g_rings)
        {
            ring.high_water = 0;
            ring.drops_at_startup = ring.dropped.load(std::memory_order_relaxed);
        }
        if (g_file_open)
        {
            write_header();
            stage_internal(LogSeverity::INFO_LEVEL, Platform::qpc_now(), "Logger started, file '%s'",
                           desc.file_path);
        }
        else
        {
            stage_internal(LogSeverity::WARN_LEVEL, Platform::qpc_now(),
                           "Could not open log file '%s', console only", desc.file_path);
        }
        flush_staging();
    }
    {
        std::lock_guard lock(g_registry_mtx);
        init_rings_locked(desc.ring_size);
    }
    {
        std::lock_guard lock(g_pass_mtx);
        g_published_watermark = 0;
    }

    Platform::wake_create();
    g_state.store(State::ON, std::memory_order_release);
    g_thread = new std::thread(logger_main, std::max(desc.flush_interval_ms, 1u));
    install_crash_hooks();
    return g_file_open;
}

void shutdown()
{
    State expected = State::ON;
    if (!g_state.compare_exchange_strong(expected, State::STOPPING))
    {
        return;
    }
    Platform::wake_signal();
    g_thread->join();
    delete g_thread;
    g_thread = nullptr;

    {
        // Nobody is inside register_thread after this, and later calls see STOPPING.
        std::lock_guard lock(g_registry_mtx);
    }
    unregister_thread();

    {
        SinkLock lock;
        run_pass(true);
        const uint64_t now = Platform::qpc_now();
        for (const LogRing &ring : g_rings)
        {
            if (ring.high_water > 0)
            {
                const uint32_t dropped = ring.dropped.load(std::memory_order_relaxed);
                stage_internal(LogSeverity::INFO_LEVEL, now,
                               "Ring %s: peak %llu of %llu bytes, %u dropped (%u not placed in time)",
                               ring.name, to_ull(ring.high_water), to_ull(g_ring_size),
                               dropped - ring.drops_at_startup, dropped - ring.reported_drops);
            }
        }
        stage_internal(LogSeverity::INFO_LEVEL, now, "Logger shut down");
        flush_staging();
        if (g_file_open)
        {
            Platform::flush_log_file();
            Platform::close_log_file();
            g_file_open = false;
        }
        g_sinks_on = false;
    }
    publish_watermark(WATERMARK_ALL); // releases any flush() still waiting
    release_rings();
    remove_crash_hooks();
    g_state.store(State::OFF, std::memory_order_release);
}

void set_thread_name(const char *name)
{
    std::snprintf(t_thread_name, sizeof(t_thread_name), "%s", name ? name : "");
    if (t_ring)
    {
        SinkLock lock; // the logger thread reads the name during a pass
        std::snprintf(t_ring->name, sizeof(t_ring->name), "%s", thread_name());
    }
}

void unregister_thread()
{
    if (t_ring)
    {
        t_ring->state.store(RingState::RETIRED, std::memory_order_release);
        t_ring = nullptr;
    }
    t_no_ring = false;
}

void flush()
{
    if (t_is_logger_thread || g_state.load(std::memory_order_acquire) != State::ON)
    {
        return; // nothing is queued, or this thread is the one that writes
    }
    const uint64_t request = Platform::qpc_now();
    Platform::wake_signal();

    std::unique_lock lock(g_pass_mtx);
    for (uint32_t waited = 0; waited < FLUSH_TIMEOUT_MS; waited += FLUSH_RETRY_MS)
    {
        if (g_pass_cv.wait_for(lock, std::chrono::milliseconds(FLUSH_RETRY_MS),
                               [&] { return g_published_watermark > request; }))
        {
            return;
        }
        Platform::wake_signal();
    }
    lock.unlock();
    LOG_WARN("LOGGER", "flush() gave up after %u ms", FLUSH_TIMEOUT_MS);
}

void set_min_severity(LogSeverity s)
{
    detail::g_min_severity.store(SCAST(uint8_t, s), std::memory_order_relaxed);
}

void set_window_handle(const void *hwnd)
{
    g_hwnd.store(hwnd, std::memory_order_relaxed);
}

void panic(const LogSite &site, const char *cond, const char *formatted_msg)
{
    panic_impl(site, cond, formatted_msg, nullptr);
}

void show_fatal_mbox(const char *caption, const char *content)
{
    panic_impl(LogSite{"%s", nullptr, caption, 0, LogSeverity::FATAL_LEVEL}, nullptr, content, caption);
}

namespace detail
{

// ---- Hot path ---------------------------------------------------------------------------------------

BeginResult begin_record(RecordWriter &out, const LogSite &site, DecodeFn decode, uint32_t size)
{
    if (g_state.load(std::memory_order_acquire) != State::ON || t_no_ring)
    {
        return BeginResult::FALLBACK;
    }
    LogRing *ring = t_ring ? t_ring : register_thread();
    if (!ring)
    {
        return BeginResult::FALLBACK;
    }

    // Open the ordering window before reading the clock (techniques 5). xchg: a full barrier.
    const uint64_t busy = ring->busy.load(std::memory_order_relaxed);
    ring->busy.exchange(busy + 1, std::memory_order_seq_cst);
    const uint64_t ts = Platform::qpc_now();

    // Earlier drops travel in front of this record, so the notice lands where the gap is.
    const uint32_t drop_size = ring->pending_drops > 0 ? DROP_RECORD_SIZE : 0;
    const uint64_t total = drop_size + size; // contiguous: DROP then RECORD
    uint64_t tail = ring->tail.load(std::memory_order_relaxed);
    const uint64_t offset = tail & (g_ring_size - 1);
    const uint64_t room = g_ring_size - offset; // bytes before the physical end
    const uint64_t need = total <= room ? total : room + total;
    if (tail + need - ring->cached_head > g_ring_size)
    {
        ring->cached_head = ring->head.load(std::memory_order_acquire);
        if (tail + need - ring->cached_head > g_ring_size)
        {
            ++ring->pending_drops;
            ring->dropped.store(ring->dropped.load(std::memory_order_relaxed) + 1,
                                std::memory_order_relaxed);
            ring->busy.store(busy + 2, std::memory_order_release);
            return BeginResult::DROPPED;
        }
    }

    out.ring = ring;
    out.new_tail = tail + need; // one publish covers the PAD, the DROP and the record
    out.busy_end = busy + 2;
    out.severity = site.severity;
    if (total > room)
    {
        RecordHeader *pad = RCAST(RecordHeader *, ring->buf + offset); // `room` may be only 8 bytes
        pad->size = SCAST(uint32_t, room);
        pad->kind = RecordKind::PAD;
        tail += room;
    }
    uint8_t *dst = ring->buf + (tail & (g_ring_size - 1));
    if (drop_size > 0)
    {
        RecordHeader *drop = RCAST(RecordHeader *, dst);
        drop->size = drop_size;
        drop->kind = RecordKind::DROP;
        drop->ts = ts;
        drop->site = nullptr;
        drop->decode = nullptr;
        const uint64_t count = ring->pending_drops;
        std::memcpy(drop + 1, &count, sizeof(count));
        ring->pending_drops = 0;
        dst += drop_size;
    }
    RecordHeader *header = RCAST(RecordHeader *, dst);
    header->size = size;
    header->kind = RecordKind::RECORD;
    header->ts = ts;
    header->site = &site;
    header->decode = decode;
    out.args = RCAST(uint8_t *, header) + sizeof(RecordHeader);
    return BeginResult::OK;
}

void commit_record(const RecordWriter &writer)
{
    LogRing &ring = *writer.ring;
    ring.tail.store(writer.new_tail, std::memory_order_release);
    ring.busy.store(writer.busy_end, std::memory_order_release); // after the tail: section 5

    // Early wake: more than half full, or an error that should reach the file soon.
    bool wake = writer.severity >= LogSeverity::ERROR_LEVEL;
    if (!wake && writer.new_tail - ring.cached_head > g_ring_size / 2)
    {
        ring.cached_head = ring.head.load(std::memory_order_acquire); // the cached value may be stale
        wake = writer.new_tail - ring.cached_head > g_ring_size / 2;
    }
    if (wake && !ring.wake_requested.exchange(true, std::memory_order_acq_rel))
    {
        Platform::wake_signal();
    }
}

uint32_t fit_strings(ArgInfo *infos, uint32_t count, uint32_t size)
{
    constexpr uint32_t MIN_CUT_LEN = 3; // "..."
    while (size > MAX_RECORD_SIZE)
    {
        ArgInfo *longest = nullptr;
        for (uint32_t idx = 0; idx < count; ++idx)
        {
            if (infos[idx].is_string && (!longest || infos[idx].len > longest->len))
            {
                longest = &infos[idx];
            }
        }
        // Cannot run out: MAX_LOG_ARGS slots of minimum size fit in a record.
        const uint32_t excess = size - MAX_RECORD_SIZE + SLOT_SIZE; // + padding
        const uint32_t old_slot = string_slot_size(longest->len);
        longest->len = longest->len > excess + MIN_CUT_LEN ? longest->len - excess : MIN_CUT_LEN;
        longest->cut = true;
        size -= old_slot - string_slot_size(longest->len);
    }
    return size;
}

int format_args(char *out, uint32_t cap, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(out, cap, fmt, args);
    va_end(args);
    return n;
}

// ---- Immediate formatting -----------------------------------------------------------------------

void write_sync(const LogSite *site, ...)
{
    SinkLock lock;
    LineBuffer line;
    line.begin(site->severity, site->channel, thread_name(), Platform::qpc_now());
    va_list args;
    va_start(args, site);
    line.vappend(site->fmt, args);
    va_end(args);
    line.end(*site);
    stage_line(site->severity, line);
    flush_staging();
}

void fail_v(const LogSite *site, const char *cond, ...)
{
    char msg[MAX_MSG_SIZE];
    va_list args;
    va_start(args, cond);
    const int n = std::vsnprintf(msg, sizeof(msg), site->fmt, args);
    va_end(args);
    if (n < 0)
    {
        std::snprintf(msg, sizeof(msg), "%s", site->fmt);
    }
    panic(*site, cond, msg);
}

void print_v(const char *fmt, ...)
{
    char buf[MAX_LINE_SIZE];
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    if (n <= 0)
    {
        return;
    }
    // one write per call, so concurrent PRINTs do not tear
    Platform::write_stdout(buf, std::min(SCAST(uint32_t, n), SCAST(uint32_t, sizeof(buf) - 1)));
}

} // namespace detail

} // namespace Logger
