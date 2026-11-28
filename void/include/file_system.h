#pragma once
#include "arena.h"
#include "dynamic_array.h"
#include "job_system.h"
#include "str.h"
#include "utils.h"

namespace VoidEngine::FS
{

struct FileMeta
{
    uint64_t size;
    TimePoint creation_time;
    TimePoint last_modified_time;
};

constexpr FileMeta InvalidFileMeta{};

enum FileOptionFlag : uint32_t
{
    READ_ACCESS_FLAG = 0x01U,
    WRITE_ACCESS_FLAG = 0x02U,
    TRUNCATE_FLAG = 0x04U,
    CREATE_IF_NOT_EXIST_FLAG = 0x08U,
    ASYNC_FLAG = 0x10U,
    WRITE_APPEND = 0x20U,
};
using FileOptionFlags = uint32_t;

enum FileAnchor
{
    ANCHOR_BEGIN,
    ANCHOR_END,
    ANCHOR_CURRENT,
};

enum DirectoryType
{
    FILE_TYPE,
    DIRECTORY_TYPE,
    UNKNOWN_TYPE,
};

constexpr uint32_t MAX_OPENED_FILE = 1024;

struct DirectoryInfo
{
    String abs_path_;
    StringView dir_name_;
    FileMeta meta_;
    DirectoryType type_;

    DirectoryInfo() : abs_path_()
    {
    }

    DirectoryInfo(DirectoryInfo &&other)
        : abs_path_(std::move(other.abs_path_)), meta_(std::move(other.meta_)), type_(other.type_),
          dir_name_(other.dir_name_)
    {
    }
};

enum FileErrorCode
{
    FILE_NOT_FOUND,
    PATH_NOT_FOUND,
    PERMISSION_DENIED,
    SUCCESS,
};

DEFINE_HANDLE(File);
extern const File INVALID_FILE;

// ---- Async reads (docs/design/file-system.md) -------------------------------------------------

enum class IOStatus : uint8_t
{
    SUCCESS,
    END_OF_FILE, // short read or read past the end: check `transferred`
    CANCELLED,
    FAILED,
};

// Index into IOContext's request slots, plus the slot's generation. Generation 0 = invalid.
struct IOHandle
{
    uint32_t index;
    uint32_t generation;
};
constexpr IOHandle INVALID_IO_HANDLE{0, 0};
inline bool is_valid(IOHandle h)
{
    return h.generation != 0;
}

struct IOResult
{
    File file;            // may already be closed if the request was cancelled by close(): don't use
    void *buffer;
    uint64_t buffer_size; // == requested size
    uint64_t offset;
    uint64_t transferred; // < buffer_size on END_OF_FILE
    Vallocator *owner;    // non-null: FS allocated `buffer` from it; free with free_read_buffer
    void *user_data;
    uint32_t os_error;    // Win32 error code, 0 unless FAILED
    IOStatus status;
};
using IOCallback = void (*)(const IOResult &result);

struct ReadDesc
{
    File file = INVALID_FILE; // must be opened with ASYNC_FLAG
    uint64_t offset = 0;
    uint64_t size = 0;
    void *dst = nullptr;          // exactly one of dst / alloc
    Vallocator *alloc = nullptr;  // FS allocates `size` bytes here, on the calling (main) thread
    IOCallback callback = nullptr; // required; runs exactly once per valid handle, on a job worker
    void *user_data = nullptr;
    JobCounter *counter = nullptr; // optional, for chaining: signalled after the callback returns
    JobPriority priority = JobPriority::HIGH;
};

constexpr uint32_t MAX_INFLIGHT_IO = 256;
constexpr uint64_t MAX_IO_READ_SIZE = gib(1);

// Contract: a valid handle means `callback` runs exactly once, whatever the outcome. An invalid
// handle means nothing ran, nothing was kept (an FS-allocated buffer is already freed) and the
// counter was not touched. Main thread only.
IOHandle async_read(const ReadDesc &desc);
IOHandle async_read(Vallocator &alloc, File file, uint64_t offset, uint64_t size, IOCallback callback,
                    void *user_data = nullptr);

// true: a cancel was requested on an in-flight read. false: stale handle, or the read already
// completed. Either way the callback still runs once; its status is authoritative. Main thread only.
bool cancel(IOHandle h);

// false once the callback has returned, or the handle is stale. Main thread only.
bool is_pending(IOHandle h);

// Frees an FS-allocated buffer (result.owner != nullptr) on the owner's thread. No-op otherwise.
void free_read_buffer(const IOResult &result);

// ---- Lifetime ---------------------------------------------------------------------------------

// Creates the IOCP and the IO thread. Call after JobSystem::startup, on the main thread.
void startup();
// Cancels in-flight reads, waits for their callbacks, joins the IO thread. Call before
// JobSystem::shutdown (callbacks run on workers). Safe if startup never ran.
void shutdown();

// ---- Sync API ---------------------------------------------------------------------------------

FileMeta get_metadata(StringView path);
DirectoryType get_directory_type(StringView path);
bool is_existing(StringView path);

File open(StringView path, FileOptionFlags flags = SCAST(uint32_t, FileOptionFlag::READ_ACCESS_FLAG) |
                                                   SCAST(uint32_t, FileOptionFlag::WRITE_ACCESS_FLAG));

// For an async file: cancels its pending reads and waits until the IO thread has taken their
// completions (not until the callbacks ran) before closing the handle.
bool close(File file);

uint64_t get_file_size(File file);

// Reads the whole file from offset 0. Not for files opened with ASYNC_FLAG.
void *read(Vallocator &vallocator, File file, uint64_t *out_size);

bool create(StringView path);

bool remove(StringView path);

bool rename(StringView old_path, StringView new_path);

StringView get_file_ext(StringView path);

DynamicArray<DirectoryInfo> find_children(Arena &arena, StringView path);

// The sync functions below are not for files opened with ASYNC_FLAG.
bool write(File file, const void *data, uint64_t num_bytes_to_write);
bool flush(File file);

bool seek(File file, int64_t offset, FileAnchor anchor);

uint64_t get_file_offset(File file);

String get_absolute_path(Arena &arena, StringView path);

String get_current_directory(Arena &arena);
String get_current_directory(Vallocator &vallocator);

} // namespace VoidEngine::FS
