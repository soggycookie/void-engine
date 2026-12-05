#ifdef VOID_WIN32
#include "file_system.h"
#include "job_system.h"

#define NOMINMAX
#include <windows.h>

#include "logger/log_win32.h"

// Async reads: docs/design/file-system.md.
// Threads: async_read/cancel/is_pending/close run on main. One FS-owned IO thread sleeps in
// GetQueuedCompletionStatusEx and turns each completion into a job; the job runs the user callback
// on a worker, then releases the request slot. Nothing in the IO thread or the dispatch job touches
// a Vallocator. Both may log.

namespace VoidEngine::FS
{

enum FileEntryFlag : uint32_t
{
    FILE_ENTRY_ASYNC = 0x01U,
};

// `handle` and `next_free` are separate fields (not a union), so a stale File never reads a
// free-list pointer as a HANDLE.
struct File_T
{
    HANDLE handle;
    uint32_t flags;
    File_T *next_free;
};

enum class SlotState : uint8_t
{
    FREE,
    IN_FLIGHT, // ReadFile issued, completion not yet taken by the IO thread
    COMPLETED, // dispatch job scheduled, callback not yet returned
};

struct IORequestSlot
{
    OVERLAPPED ov; // FIRST member: the LPOVERLAPPED from a completion casts straight back to the slot
    HANDLE os_file;
    File file;
    void *buffer;
    uint64_t size;
    uint64_t offset;
    uint64_t transferred; // written by the IO thread
    Vallocator *owner;
    IOCallback callback;
    void *user_data;
    JobCounter *counter;
    JobPriority priority;
    uint32_t os_error;    // written by the IO thread
    uint32_t generation;  // guarded by slot_mtx_; bumped on release, skips 0
    uint32_t next_free;   // free-list link (index), guarded by slot_mtx_
    std::atomic<SlotState> state;
    IOStatus status;      // written by the IO thread before schedule (schedule's mutex publishes it)
};

constexpr uint32_t NO_FREE_SLOT = UINT32_MAX;
constexpr ULONG_PTR SHUTDOWN_KEY = 0xDEAD;
constexpr uint32_t IO_BATCH = 64;
constexpr uint64_t DRAIN_TIMEOUT_MS = 5000;

struct IOContext
{
    HANDLE iocp_;                  // NULL when not started
    std::thread io_thread_;
    std::mutex slot_mtx_;          // slot free list, generations, cancel
    IORequestSlot slots_[MAX_INFLIGHT_IO];
    uint32_t free_slot_head_;
    std::atomic<uint32_t> inflight_; // issued and callback not yet returned
    std::atomic<bool> accepting_;
    std::mutex file_mtx_;          // file table
    File_T files_[MAX_OPENED_FILE];
    File_T *free_file_;
    uint32_t file_count_;
    bool files_ready_;             // file table built (lazily, so sync FS works before startup)
};

const File INVALID_FILE = nullptr;

static IOContext g_ctx;

// always return wchar with null terminator
wchar_t *utf8_to_utf16(Arena *arena, const char8_t *utf8, uint32_t path_len)
{
    ENGINE_ASSERT(utf8 && path_len > 0, "Utf8 string is null!");
    int32_t wide_char_count =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, RCAST(const char *, utf8), path_len, NULL, 0);
    ENGINE_ASSERT(wide_char_count > 0, "");
    wchar_t *buf = SCAST(
        wchar_t *, arena->push(sizeof(wchar_t) * (wide_char_count + 1), alignof(wchar_t), nullptr));
    ENGINE_ASSERT(buf, "Failed to allocate!");
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, RCAST(const char *, utf8), path_len,
                                      buf, wide_char_count);
    ENGINE_ASSERT(written > 0, "Failed to write!");
    buf[written] = L'\0';
    return buf;
}

// always assume wchar has null terminator
// return char8_t with null terminator
// out_len exclude null terminator
char8_t *utf16_to_utf8(Arena &arena, const wchar_t *utf16, int32_t *out_len)
{
    ENGINE_ASSERT(utf16, "Wide string is null!");
    int32_t char_bytes = WideCharToMultiByte(CP_UTF8, 0, utf16, -1, NULL, 0, NULL, NULL);
    ENGINE_ASSERT(char_bytes > 0, "");
    char *buf = arena_push_array<char>(arena, char_bytes);
    ENGINE_ASSERT(buf, "Failed to allocate!");
    int32_t written = WideCharToMultiByte(CP_UTF8, 0, utf16, -1, buf, char_bytes, NULL, NULL);
    ENGINE_ASSERT(written == char_bytes, "Failed to write!");
    if (out_len)
    {
        *out_len = char_bytes - 1;
    }
    return RCAST(char8_t *, buf);
}

// ---- File table ---------------------------------------------------------------------------------

// Caller holds file_mtx_.
static void init_file_table_locked()
{
    if (g_ctx.files_ready_)
    {
        return;
    }
    g_ctx.free_file_ = nullptr;
    for (uint32_t idx = MAX_OPENED_FILE; idx > 0;)
    {
        File_T &entry = g_ctx.files_[--idx];
        entry.handle = INVALID_HANDLE_VALUE;
        entry.flags = 0;
        entry.next_free = g_ctx.free_file_;
        g_ctx.free_file_ = &entry;
    }
    g_ctx.file_count_ = 0;
    g_ctx.files_ready_ = true;
}

static File_T *acquire_file_entry()
{
    std::lock_guard lock(g_ctx.file_mtx_);
    init_file_table_locked();
    File_T *entry = g_ctx.free_file_;
    if (!entry)
    {
        return nullptr;
    }
    g_ctx.free_file_ = entry->next_free;
    entry->next_free = nullptr;
    ++g_ctx.file_count_;
    return entry;
}

static void release_file_entry(File_T *entry)
{
    std::lock_guard lock(g_ctx.file_mtx_);
    ENGINE_ASSERT(g_ctx.file_count_ > 0, "File table underflow!");
    entry->handle = INVALID_HANDLE_VALUE;
    entry->flags = 0;
    entry->next_free = g_ctx.free_file_;
    g_ctx.free_file_ = entry;
    --g_ctx.file_count_;
}

static bool is_async(File file)
{
    return (file->flags & FILE_ENTRY_ASYNC) != 0;
}

// ---- Request slots --------------------------------------------------------------------------------

// Caller holds slot_mtx_.
static IORequestSlot *pop_free_slot_locked()
{
    if (g_ctx.free_slot_head_ == NO_FREE_SLOT)
    {
        return nullptr;
    }
    IORequestSlot *slot = &g_ctx.slots_[g_ctx.free_slot_head_];
    g_ctx.free_slot_head_ = slot->next_free;
    slot->next_free = NO_FREE_SLOT;
    return slot;
}

// Caller holds slot_mtx_.
static void push_free_slot_locked(IORequestSlot *slot)
{
    ++slot->generation;
    if (slot->generation == 0)
    {
        slot->generation = 1;
    }
    slot->state.store(SlotState::FREE, std::memory_order_release);
    slot->next_free = SCAST(uint32_t, slot - g_ctx.slots_);
    std::swap(slot->next_free, g_ctx.free_slot_head_);
}

static void io_dispatch_job(void *, void *ex_data)
{
    IORequestSlot *slot = SCAST(IORequestSlot *, ex_data);

    IOResult result;
    result.file = slot->file;
    result.buffer = slot->buffer;
    result.buffer_size = slot->size;
    result.offset = slot->offset;
    result.transferred = slot->transferred;
    result.owner = slot->owner;
    result.user_data = slot->user_data;
    result.os_error = slot->os_error;
    result.status = slot->status;

    slot->callback(result);

    {
        std::lock_guard lock(g_ctx.slot_mtx_);
        push_free_slot_locked(slot);
    }
    g_ctx.inflight_.fetch_sub(1, std::memory_order_release);
}

static void complete_request(const OVERLAPPED_ENTRY &entry)
{
    IORequestSlot *slot = RCAST(IORequestSlot *, entry.lpOverlapped);
    ENGINE_ASSERT(slot >= g_ctx.slots_ && slot < g_ctx.slots_ + MAX_INFLIGHT_IO,
                  "Completion for an unknown OVERLAPPED!");
    ENGINE_ASSERT(slot->state.load(std::memory_order_acquire) == SlotState::IN_FLIGHT,
                  "Completion for a slot that is not in flight!");

    // close() waits for IN_FLIGHT -> COMPLETED before CloseHandle, so os_file is still open here.
    DWORD transferred = 0;
    if (GetOverlappedResult(slot->os_file, &slot->ov, &transferred, FALSE))
    {
        slot->os_error = 0;
        slot->status = transferred < slot->size ? IOStatus::END_OF_FILE : IOStatus::SUCCESS;
    }
    else
    {
        DWORD error = GetLastError();
        slot->os_error = error;
        switch (error)
        {
        case ERROR_HANDLE_EOF:
            slot->status = IOStatus::END_OF_FILE;
            slot->os_error = 0;
            break;
        case ERROR_OPERATION_ABORTED:
            slot->status = IOStatus::CANCELLED;
            break;
        default:
            slot->status = IOStatus::FAILED;
            break;
        }
    }
    slot->transferred = transferred;
    slot->state.store(SlotState::COMPLETED, std::memory_order_release);

    Job job;
    job.fn_ = io_dispatch_job;
    job.context_ = &g_ctx;
    job.ex_data_ = slot;
    job.counter_ = slot->counter;
    JobSystem::get().schedule(job, slot->priority);
}

// Runs until the shutdown packet arrives or the port fails.
static void run_io_loop()
{
    for (;;)
    {
        OVERLAPPED_ENTRY entries[IO_BATCH];
        ULONG count = 0;
        // Sleeps in the kernel until a completion or the shutdown packet arrives.
        if (!GetQueuedCompletionStatusEx(g_ctx.iocp_, entries, IO_BATCH, &count, INFINITE, FALSE))
        {
            // Port closed or invalid: exit rather than spin.
            LOG_ERROR("FS", "IO thread stopped, the completion port failed (error %lu)!", GetLastError());
            return;
        }

        bool shutdown_requested = false;
        for (ULONG idx = 0; idx < count; ++idx)
        {
            if (entries[idx].lpCompletionKey == SHUTDOWN_KEY && !entries[idx].lpOverlapped)
            {
                shutdown_requested = true;
                continue;
            }
            complete_request(entries[idx]);
        }
        if (shutdown_requested)
        {
            return;
        }
    }
}

static void io_thread_main()
{
    Logger::set_thread_name("fs-io");
    run_io_loop();
    Logger::unregister_thread();
}

// Waits until no slot reading `handle` is IN_FLIGHT, i.e. the IO thread has taken every completion
// for it. Used before CloseHandle so GetOverlappedResult never sees a closed handle.
static void wait_for_file_completions(HANDLE handle)
{
    uint64_t start = GetTickCount64();
    for (;;)
    {
        bool in_flight = false;
        {
            std::lock_guard lock(g_ctx.slot_mtx_);
            for (uint32_t idx = 0; idx < MAX_INFLIGHT_IO; ++idx)
            {
                IORequestSlot &slot = g_ctx.slots_[idx];
                if (slot.os_file == handle &&
                    slot.state.load(std::memory_order_acquire) == SlotState::IN_FLIGHT)
                {
                    in_flight = true;
                    break;
                }
            }
        }
        if (!in_flight)
        {
            return;
        }
        if (GetTickCount64() - start > DRAIN_TIMEOUT_MS)
        {
            LOG_ERROR("FS", "Timed out waiting for cancelled reads before closing a file!");
            return;
        }
        SwitchToThread();
    }
}

// ---- Lifetime ---------------------------------------------------------------------------------

void startup()
{
    ENGINE_ASSERT(g_ctx.iocp_ == NULL, "File system is already started!");
    ENGINE_ASSERT(JobSystem::is_main_thread(), "FS::startup must run on the main thread!");

    // concurrency 1: only the IO thread ever waits on the port
    HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1);
    ENGINE_ASSERT_WIN32(iocp != NULL);
    g_ctx.iocp_ = iocp;

    {
        std::lock_guard lock(g_ctx.file_mtx_);
        init_file_table_locked();
    }

    {
        std::lock_guard lock(g_ctx.slot_mtx_);
        g_ctx.free_slot_head_ = NO_FREE_SLOT;
        for (uint32_t idx = MAX_INFLIGHT_IO; idx > 0;)
        {
            IORequestSlot &slot = g_ctx.slots_[--idx];
            std::memset(&slot.ov, 0, sizeof(slot.ov));
            slot.os_file = INVALID_HANDLE_VALUE;
            slot.generation = 1;
            slot.state.store(SlotState::FREE, std::memory_order_relaxed);
            slot.next_free = g_ctx.free_slot_head_;
            g_ctx.free_slot_head_ = idx;
        }
    }

    g_ctx.inflight_.store(0, std::memory_order_relaxed);
    g_ctx.accepting_.store(true, std::memory_order_release);
    g_ctx.io_thread_ = std::thread(io_thread_main);
}

void shutdown()
{
    if (g_ctx.iocp_ == NULL)
    {
        return;
    }
    g_ctx.accepting_.store(false, std::memory_order_release);

    {
        std::lock_guard lock(g_ctx.slot_mtx_);
        for (uint32_t idx = 0; idx < MAX_INFLIGHT_IO; ++idx)
        {
            IORequestSlot &slot = g_ctx.slots_[idx];
            if (slot.state.load(std::memory_order_acquire) == SlotState::IN_FLIGHT)
            {
                CancelIoEx(slot.os_file, &slot.ov);
            }
        }
    }

    // Workers are still alive, so the callbacks of cancelled/finishing reads run.
    uint64_t start = GetTickCount64();
    while (g_ctx.inflight_.load(std::memory_order_acquire) != 0)
    {
        if (GetTickCount64() - start > DRAIN_TIMEOUT_MS)
        {
            LOG_ERROR("FS", "Timed out draining %u async reads at shutdown!",
                      g_ctx.inflight_.load(std::memory_order_relaxed));
            break;
        }
        Sleep(1);
    }

    PostQueuedCompletionStatus(g_ctx.iocp_, 0, SHUTDOWN_KEY, nullptr);
    if (g_ctx.io_thread_.joinable())
    {
        g_ctx.io_thread_.join();
    }
    CloseHandle(g_ctx.iocp_);
    g_ctx.iocp_ = NULL;

    uint32_t open_files = 0;
    {
        std::lock_guard lock(g_ctx.file_mtx_);
        open_files = g_ctx.file_count_;
    }
    if (open_files > 0)
    {
        LOG_WARN("FS", "%u files still open at FS shutdown!", open_files);
    }
}

// ---- Async reads --------------------------------------------------------------------------------

IOHandle async_read(const ReadDesc &desc)
{
    ENGINE_ASSERT(JobSystem::is_main_thread(), "async_read is main thread only!");
    ENGINE_ASSERT(g_ctx.accepting_.load(std::memory_order_acquire), "FS is not accepting reads!");
    ENGINE_ASSERT(desc.callback, "Async read callback must not be null!");
    ENGINE_ASSERT((desc.dst != nullptr) != (desc.alloc != nullptr), "Set exactly one of dst / alloc!");
    ENGINE_ASSERT(desc.file != INVALID_FILE && is_async(desc.file), "File must be opened with ASYNC_FLAG!");
    ENGINE_ASSERT(desc.size > 0 && desc.size <= MAX_IO_READ_SIZE, "Async read size out of range!");

    void *buffer = desc.dst;
    if (desc.alloc)
    {
        buffer = desc.alloc->valloc(desc.size, DEFAULT_ALIGNMENT);
        if (!buffer)
        {
            LOG_WARN("FS", "Failed to allocate %llu bytes for an async read!", desc.size);
            return INVALID_IO_HANDLE;
        }
    }

    IORequestSlot *slot = nullptr;
    {
        std::lock_guard lock(g_ctx.slot_mtx_);
        slot = pop_free_slot_locked();
    }
    if (!slot)
    {
        if (desc.alloc)
        {
            desc.alloc->vfree(desc.size, buffer);
        }
        LOG_WARN("FS", "Too many async reads in flight (%u)!", MAX_INFLIGHT_IO);
        return INVALID_IO_HANDLE;
    }

    std::memset(&slot->ov, 0, sizeof(slot->ov));
    slot->ov.Offset = low_32bit(desc.offset);
    slot->ov.OffsetHigh = high_32bit(desc.offset);
    slot->os_file = desc.file->handle;
    slot->file = desc.file;
    slot->buffer = buffer;
    slot->size = desc.size;
    slot->offset = desc.offset;
    slot->transferred = 0;
    slot->owner = desc.alloc;
    slot->callback = desc.callback;
    slot->user_data = desc.user_data;
    slot->counter = desc.counter;
    slot->priority = desc.priority;
    slot->os_error = 0;
    slot->status = IOStatus::FAILED;
    // Read before ReadFile: the completion can release (and bump) the slot before ReadFile returns.
    IOHandle handle{SCAST(uint32_t, slot - g_ctx.slots_), slot->generation};
    slot->state.store(SlotState::IN_FLIGHT, std::memory_order_release);

    g_ctx.inflight_.fetch_add(1, std::memory_order_acq_rel);
    if (desc.counter)
    {
        desc.counter->dependency_count.fetch_add(1, std::memory_order_acq_rel);
    }

    // TRUE (sync completion) still queues a packet: FILE_SKIP_COMPLETION_PORT_ON_SUCCESS is never set.
    if (ReadFile(slot->os_file, buffer, SCAST(DWORD, desc.size), nullptr, &slot->ov) ||
        GetLastError() == ERROR_IO_PENDING)
    {
        return handle;
    }

    DWORD error = GetLastError();
    {
        std::lock_guard lock(g_ctx.slot_mtx_);
        push_free_slot_locked(slot);
    }
    g_ctx.inflight_.fetch_sub(1, std::memory_order_acq_rel);
    if (desc.counter)
    {
        JobSystem::get().signal(desc.counter);
    }
    if (desc.alloc)
    {
        desc.alloc->vfree(desc.size, buffer);
    }
    LOG_WARN("FS", "ReadFile failed to start an async read (error %lu)!", error);
    return INVALID_IO_HANDLE;
}

IOHandle async_read(Vallocator &alloc, File file, uint64_t offset, uint64_t size, IOCallback callback,
                    void *user_data)
{
    ReadDesc desc;
    desc.file = file;
    desc.offset = offset;
    desc.size = size;
    desc.alloc = &alloc;
    desc.callback = callback;
    desc.user_data = user_data;
    return async_read(desc);
}

// false if the handle is stale or the operation was already completed
bool cancel(IOHandle h)
{
    ENGINE_ASSERT(JobSystem::is_main_thread(), "cancel is main thread only!");
    if (!is_valid(h) || h.index >= MAX_INFLIGHT_IO)
    {
        return false;
    }
    // Held across CancelIoEx so the slot cannot be released and reused underneath.
    std::lock_guard lock(g_ctx.slot_mtx_);
    IORequestSlot &slot = g_ctx.slots_[h.index];
    if (slot.generation != h.generation ||
        slot.state.load(std::memory_order_acquire) != SlotState::IN_FLIGHT)
    {
        return false;
    }
    // FALSE + ERROR_NOT_FOUND: the IO already finished, its normal completion is on the way.
    return CancelIoEx(slot.os_file, &slot.ov) != 0;
}

bool is_pending(IOHandle h)
{
    ENGINE_ASSERT(JobSystem::is_main_thread(), "is_pending is main thread only!");
    if (!is_valid(h) || h.index >= MAX_INFLIGHT_IO)
    {
        return false;
    }
    std::lock_guard lock(g_ctx.slot_mtx_);
    IORequestSlot &slot = g_ctx.slots_[h.index];
    return slot.generation == h.generation &&
           slot.state.load(std::memory_order_acquire) != SlotState::FREE;
}

void free_read_buffer(const IOResult &result)
{
    if (!result.owner || !result.buffer)
    {
        return;
    }
    ENGINE_ASSERT(JobSystem::is_main_thread(), "FS read buffers are freed on the main thread!");
    result.owner->vfree(result.buffer_size, result.buffer);
}

// ---- Sync API ---------------------------------------------------------------------------------

DirectoryType get_directory_type(StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    wchar_t *utf16 = utf8_to_utf16(scratch, path.data(), path.get_length());
    DWORD attr = GetFileAttributesW(utf16);
    temp.end_scratch();

    if (attr == INVALID_FILE_ATTRIBUTES)
    {
        return UNKNOWN_TYPE;
    }

    DirectoryType type = (attr & FILE_ATTRIBUTE_DIRECTORY) > 0 ? DIRECTORY_TYPE : FILE_TYPE;

    return type;
}

FileMeta extract_metadata(DWORD file_size_low, DWORD file_size_high, FILETIME file_modified_time,
                          FILETIME file_creation_time)
{
    using namespace std::chrono;
    FileMeta meta;
    meta.size = (SCAST(uint64_t, file_size_high) << 32) | SCAST(uint64_t, file_size_low);

    ULARGE_INTEGER creation_time;
    creation_time.LowPart = file_creation_time.dwLowDateTime;
    creation_time.HighPart = file_creation_time.dwHighDateTime;

    ULARGE_INTEGER last_modified_time;
    last_modified_time.LowPart = file_modified_time.dwLowDateTime;
    last_modified_time.HighPart = file_modified_time.dwHighDateTime;

    // quadPart is 100ns ticks since 1601-01-01
    int64_t ct_ticks_since_1601 = SCAST(int64_t, creation_time.QuadPart);
    int64_t lmt_ticks_since_1601 = SCAST(int64_t, last_modified_time.QuadPart);

    // Shift to Unix epoch (1970-01-01)
    constexpr int64_t FILETIME_EPOCH_DIFF = 116444736000000000LL; // 100ns ticks
    int64_t ct_ticks_since_1970 = ct_ticks_since_1601 - FILETIME_EPOCH_DIFF;
    int64_t lmt_ticks_since_1970 = lmt_ticks_since_1601 - FILETIME_EPOCH_DIFF;

    // 100ns duration type
    using FiletimeDuration = duration<int64_t, std::ratio<1, 10000000>>;

    meta.creation_time = time_point<system_clock>(
        duration_cast<system_clock::duration>(FiletimeDuration(ct_ticks_since_1970)));

    meta.last_modified_time = time_point<system_clock>(
        duration_cast<system_clock::duration>(FiletimeDuration(lmt_ticks_since_1970)));

    return meta;
}

FileMeta get_metadata(StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    wchar_t *utf16 = utf8_to_utf16(scratch, path.data(), path.get_length());
    WIN32_FILE_ATTRIBUTE_DATA fileAttr;
    BOOL result = GetFileAttributesExW(utf16, GetFileExInfoStandard, &fileAttr);
    temp.end_scratch();
    if (!result)
    {
        // TODO: Log this, should not be an assert

        return InvalidFileMeta;
    }

    return extract_metadata(fileAttr.nFileSizeLow, fileAttr.nFileSizeHigh, fileAttr.ftLastWriteTime,
                            fileAttr.ftCreationTime);
}

bool is_existing(StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    wchar_t *utf16 = utf8_to_utf16(scratch, path.data(), path.get_length());
    DWORD attr = GetFileAttributesW(utf16);
    temp.end_scratch();
    return attr != INVALID_FILE_ATTRIBUTES;
}

File open(StringView path, FileOptionFlags flags)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    wchar_t *utf16 = utf8_to_utf16(scratch, path.data(), path.get_length());
    DWORD desired_access = 0;
    DWORD creation_disposition = 0;
    DWORD flags_and_attrs = FILE_ATTRIBUTE_NORMAL;

    bool read_access = (flags & SCAST(uint32_t, FileOptionFlag::READ_ACCESS_FLAG)) > 0;
    bool write_access = (flags & SCAST(uint32_t, FileOptionFlag::WRITE_ACCESS_FLAG)) > 0;
    bool truncate = (flags & SCAST(uint32_t, FileOptionFlag::TRUNCATE_FLAG)) > 0;
    bool create_if_not_exist = (flags & SCAST(uint32_t, FileOptionFlag::CREATE_IF_NOT_EXIST_FLAG)) > 0;
    bool async = (flags & SCAST(uint32_t, FileOptionFlag::ASYNC_FLAG)) > 0;
    bool append = (flags & SCAST(uint32_t, FileOptionFlag::WRITE_APPEND)) > 0;

    if (read_access)
    {
        desired_access |= GENERIC_READ;
    }
    if (write_access && !append)
    {
        desired_access |= GENERIC_WRITE;
    }
    else if (write_access && append)
    {
        desired_access |= FILE_APPEND_DATA;
    }

    if (async)
    {
        flags_and_attrs |= FILE_FLAG_OVERLAPPED;
    }

    if (truncate && !create_if_not_exist)
    {
        creation_disposition = TRUNCATE_EXISTING;
    }
    else if (truncate && create_if_not_exist)
    {
        creation_disposition = CREATE_ALWAYS;
    }
    else if (!truncate && create_if_not_exist)
    {
        creation_disposition = OPEN_ALWAYS;
    }
    else
    {
        creation_disposition = OPEN_EXISTING;
    }

    HANDLE handle = CreateFileW(utf16, desired_access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                creation_disposition, flags_and_attrs, NULL);
    temp.end_scratch();
    if (handle == INVALID_HANDLE_VALUE)
    {
        return INVALID_FILE;
    }

    if (async)
    {
        // A file that is not associated with the port never completes its reads: fail the open.
        if (g_ctx.iocp_ == NULL || CreateIoCompletionPort(handle, g_ctx.iocp_, 0, 0) != g_ctx.iocp_)
        {
            CloseHandle(handle);
            return INVALID_FILE;
        }
    }

    File_T *entry = acquire_file_entry();
    if (!entry)
    {
        // Async: no read was issued on the handle yet, so closing it here is safe.
        CloseHandle(handle);
        LOG_ERROR("FS", "Exceeded the maximum number of open files (%u)!", MAX_OPENED_FILE);
        return INVALID_FILE;
    }
    entry->handle = handle;
    entry->flags = async ? FILE_ENTRY_ASYNC : 0;
    return entry;
}

bool close(File file)
{
    if (file == INVALID_FILE)
    {
        return false;
    }
    ENGINE_ASSERT(file->handle != INVALID_HANDLE_VALUE, "Double close on a file handle!");

    if (is_async(file))
    {
        // Cancelled reads still complete through the port, with CANCELLED.
        CancelIoEx(file->handle, nullptr);
        wait_for_file_completions(file->handle);
    }

    BOOL result = CloseHandle(file->handle);
    // the entry goes back even if CloseHandle failed: the handle is unusable either way
    release_file_entry(file);
    return result != 0;
}

uint64_t get_file_size(File file)
{
    LARGE_INTEGER size;
    BOOL result = GetFileSizeEx(file->handle, &size);
    if (!result)
    {
        return 0;
    }
    return size.QuadPart;
}

void *read(Vallocator &vallocator, File file, uint64_t *out_size)
{
    ENGINE_ASSERT(file != INVALID_FILE && file->handle != INVALID_HANDLE_VALUE, "Invalid file!");
    ENGINE_ASSERT(!is_async(file), "Sync read on a file opened with ASYNC_FLAG!");
    if (out_size)
    {
        *out_size = 0;
    }
    uint64_t size = get_file_size(file);
    if (size == 0)
    {
        return nullptr;
    }

    // whole file: start at 0 whatever the current file pointer is
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(file->handle, zero, nullptr, FILE_BEGIN))
    {
        return nullptr;
    }

    void *buffer = vallocator.valloc(size, DEFAULT_ALIGNMENT);
    if (!buffer)
    {
        return nullptr;
    }

    // ReadFile takes a DWORD and may return fewer bytes than asked: loop in chunks
    uint64_t total = 0;
    while (total < size)
    {
        DWORD chunk = SCAST(DWORD, std::min<uint64_t>(size - total, MAX_IO_READ_SIZE));
        DWORD read_bytes = 0;
        if (!ReadFile(file->handle, OFFSET_ADDR(buffer, total), chunk, &read_bytes, NULL) || read_bytes == 0)
        {
            break;
        }
        total += read_bytes;
    }
    if (total != size)
    {
        vallocator.vfree(size, buffer);
        return nullptr;
    }
    if (out_size)
    {
        *out_size = size;
    }
    return buffer;
}

bool write(File file, const void *data, uint64_t num_bytes_to_write)
{
    ENGINE_ASSERT(file != INVALID_FILE && file->handle != INVALID_HANDLE_VALUE, "Invalid file!");
    ENGINE_ASSERT(!is_async(file), "Sync write on a file opened with ASYNC_FLAG!");

    uint64_t total = 0;
    while (total < num_bytes_to_write)
    {
        DWORD chunk = SCAST(DWORD, std::min<uint64_t>(num_bytes_to_write - total, MAX_IO_READ_SIZE));
        DWORD written = 0;
        if (!WriteFile(file->handle, OFFSET_ADDR(data, total), chunk, &written, NULL) || written == 0)
        {
            return false;
        }
        total += written;
    }
    return true;
}

bool flush(File file)
{
    ENGINE_ASSERT(file != INVALID_FILE, "Invalid file!");
    return FlushFileBuffers(file->handle) != 0;
}

bool seek(File file, int64_t offset, FileAnchor anchor)
{
    ENGINE_ASSERT(file != INVALID_FILE, "Invalid file!");
    ENGINE_ASSERT(!is_async(file), "seek is meaningless on a file opened with ASYNC_FLAG!");
    DWORD move_method = 0;
    switch (anchor)
    {
    case FileAnchor::ANCHOR_BEGIN:
    {
        move_method = FILE_BEGIN;
        break;
    }
    case FileAnchor::ANCHOR_END:
    {
        move_method = FILE_END;
        break;
    }
    case FileAnchor::ANCHOR_CURRENT:
    {
        move_method = FILE_CURRENT;
        break;
    }
    default:
    {
        ENGINE_ASSERT(0, "Unknown file anchor type");
    }
    }

    LARGE_INTEGER dist;
    dist.QuadPart = offset;
    return SetFilePointerEx(file->handle, dist, NULL, move_method) != 0;
}

uint64_t get_file_offset(File file)
{
    ENGINE_ASSERT(file != INVALID_FILE, "Invalid file!");
    LARGE_INTEGER zero{};
    LARGE_INTEGER position{};
    if (!SetFilePointerEx(file->handle, zero, &position, FILE_CURRENT))
    {
        return 0;
    }
    return SCAST(uint64_t, position.QuadPart);
}

bool create(StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    wchar_t *utf16 = utf8_to_utf16(scratch, path.data(), path.get_length());
    HANDLE handle = CreateFileW(utf16, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    temp.end_scratch();
    if (handle == INVALID_HANDLE_VALUE)
    {
        return false;
    }
    CloseHandle(handle);
    return true;
}

bool remove(StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    wchar_t *utf16 = utf8_to_utf16(scratch, path.data(), path.get_length());
    BOOL result = DeleteFileW(utf16);
    temp.end_scratch();

    return result;
}

bool rename(StringView old_path, StringView new_path)
{
    ENGINE_ASSERT(!old_path.is_empty(), "Old path cannot be null!");
    ENGINE_ASSERT(!new_path.is_empty(), "New path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    wchar_t *old_utf16 = utf8_to_utf16(scratch, old_path.data(), old_path.get_length());
    wchar_t *new_utf16 = utf8_to_utf16(scratch, new_path.data(), new_path.get_length());
    BOOL result = MoveFileW(old_utf16, new_utf16);
    temp.end_scratch();
    return result;
}

StringView get_file_ext(StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    const char8_t *start = path.data();
    const char8_t *end = start + path.get_length();
    const char8_t *cur = end;

    while (cur != start)
    {
        --cur;
        if (*cur == u8'.')
        {
            return StringView(cur + 1, BYTE_OFFSET(end, cur + 1));
        }

        if (*cur == u8'\\' || *cur == u8'/')
        {
            break;
        }
    }
    // no extension: empty view
    return StringView();
}

DynamicArray<DirectoryInfo> find_children(Arena &arena, StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path cannot be null!");
    Arena *scratch = t_scratches.get_scratch(&arena);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);
    uint32_t filtered_len = path.get_length() + 2;
    char8_t *filtered_all_path =
        SCAST(char8_t *, scratch->push(sizeof(char8_t) * filtered_len, alignof(char8_t), nullptr));
    std::memcpy(filtered_all_path, path.data(), sizeof(char8_t) * path.get_length());
    filtered_all_path[filtered_len - 2] = u8'\\';
    filtered_all_path[filtered_len - 1] = u8'*';
    wchar_t *utf16 = utf8_to_utf16(scratch, filtered_all_path, filtered_len);

    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW(utf16, &data);

    DynamicArray<DirectoryInfo> info;
    if (handle == INVALID_HANDLE_VALUE)
    {
        temp.end_scratch();
        return info;
    }

    info.init(arena, 32);
    do
    {
        if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0)
        {
            continue;
        }

        DirectoryType type =
            (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) > 0 ? DIRECTORY_TYPE : FILE_TYPE;
        FileMeta meta = extract_metadata(data.nFileSizeLow, data.nFileSizeHigh, data.ftLastWriteTime,
                                         data.ftCreationTime);
        DirectoryInfo node;
        node.meta_ = meta;
        node.type_ = type;
        int32_t dir_len;
        char8_t *utf8_path_name = utf16_to_utf8(*scratch, data.cFileName, &dir_len);
        node.abs_path_.init(arena, dir_len + path.get_length() + 1);
        node.abs_path_.assign(arena, path);
        node.abs_path_.append(arena, u8"\\");
        node.abs_path_.append(arena, utf8_path_name);
        node.dir_name_ = StringView(node.abs_path_.data() + (path.get_length() + 1), dir_len);
        info.push_back(arena, std::move(node));

    } while (FindNextFileW(handle, &data));
    FindClose(handle);
    temp.end_scratch();

    return info;
}

String get_absolute_path(Arena &arena, StringView path)
{
    ENGINE_ASSERT(!path.is_empty(), "Path must not be null!");
    Arena *scratch = t_scratches.get_scratch(&arena);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);

    wchar_t *utf16 = utf8_to_utf16(scratch, path.data(), path.get_length());
    // size includes the null terminator; a successful second call returns the length without it
    DWORD size = GetFullPathNameW(utf16, 0, nullptr, nullptr);
    if (size == 0)
    {
        temp.end_scratch();
        return String();
    }
    wchar_t *abs_path = arena_push_array<wchar_t>(*scratch, size);
    DWORD written = GetFullPathNameW(utf16, size, abs_path, nullptr);
    if (written == 0 || written >= size)
    {
        temp.end_scratch();
        return String();
    }
    int32_t utf8_len;
    char8_t *utf8_abs_path = utf16_to_utf8(*scratch, abs_path, &utf8_len);
    String out_abs_path;
    out_abs_path.init(arena, utf8_len);
    out_abs_path.assign(arena, utf8_abs_path);

    temp.end_scratch();
    return out_abs_path;
}

String get_current_directory(Arena &arena)
{
    DWORD char_count = GetCurrentDirectoryW(0, nullptr);
    if (char_count == 0)
    {
        return String();
    }
    Arena *scratch = t_scratches.get_scratch(&arena);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);

    wchar_t *dir = arena_push_array<wchar_t>(*scratch, char_count);
    DWORD written = GetCurrentDirectoryW(char_count, dir);
    ENGINE_ASSERT(written, "Failed to get current directory!");
    int32_t utf8_len = 0;
    char8_t *utf8 = utf16_to_utf8(*scratch, dir, &utf8_len);

    String out_dir;
    out_dir.init(arena, utf8_len);
    out_dir.assign(arena, utf8);

    temp.end_scratch();
    return out_dir;
}

String get_current_directory(Vallocator &vallocator)
{
    DWORD char_count = GetCurrentDirectoryW(0, nullptr);
    if (char_count == 0)
    {
        return String();
    }
    Arena *scratch = t_scratches.get_scratch(nullptr);
    ScopedScratchTemp temp;
    temp.start_scratch(scratch);

    wchar_t *dir = arena_push_array<wchar_t>(*scratch, char_count);
    DWORD written = GetCurrentDirectoryW(char_count, dir);
    ENGINE_ASSERT(written, "Failed to get current directory!");
    int32_t utf8_len = 0;
    char8_t *utf8 = utf16_to_utf8(*scratch, dir, &utf8_len);

    String out_dir;
    out_dir.init(vallocator, utf8_len);
    out_dir.assign(vallocator, utf8);

    temp.end_scratch();
    return out_dir;
}
} // namespace VoidEngine::FS
#endif // VOID_WIN32
