#pragma once
#include "fixed_queue.h"
#include "vallocator.h"

namespace VoidEngine
{

constexpr uint32_t MAX_WORKER_THREAD = 16;

enum class JobPriority
{
    CRITICAL,
    HIGH,
    NORMAL,
    LOW,
    IDLE,
    COUNT,
};

struct JobCounter;

// Default member initializers: callers build Job field by field (e.g. ECS pipeline), and the worker
// signals counter_ when it is non-null, so an unset counter_ must be nullptr, never garbage.
struct Job
{
    void (*fn_)(void *context, void *ex_data) = nullptr;
    void *context_ = nullptr;
    void *ex_data_ = nullptr;
    JobCounter *counter_ = nullptr;
};

// Chaining: every job carrying this counter calls JobSystem::signal after it runs. When the count
// reaches 0, on_zero_job (if fn_ is set) is scheduled once. The caller owns the memory and must keep
// it alive until on_zero_job has been scheduled. Pattern: init the count to 1 (a guard), attach N
// jobs (adding 1 each), then signal once to drop the guard.
struct JobCounter
{
    std::atomic<int32_t> dependency_count;
    JobPriority on_zero_priority;
    Job on_zero_job;
};

class JobSystem
{
private:
    static JobSystem *s_instance;

    Vallocator *allocator;
    FixedQueue<Job, 2048> job_pool;
    std::thread workers[MAX_WORKER_THREAD];
    std::condition_variable wake_cv;
    std::mutex wake_mtx;
    uint32_t worker_count_;
    uint32_t desired_worker_count_;

    // Read and written only while holding wake_mtx: an unguarded write can land between a worker's
    // predicate check and its sleep, so the notify is lost and join() hangs.
    bool running;

    static std::thread::id s_main_thread_id;

public:
    JobSystem() : running(true), allocator(nullptr), desired_worker_count_(0), worker_count_(0)
    {
        ENGINE_ASSERT(!s_instance, "Job system is already initialized!");
        s_instance = this;
    }

    static JobSystem &get();

    uint32_t get_desired_worker_count() const
    {
        return desired_worker_count_;
    }

    void startup(Vallocator &allocator, uint32_t desired_worker_count);
    void shutdown();

    void schedule(Job job, JobPriority priority);

    // Decrements the counter. The call that takes it to 0 schedules counter->on_zero_job.
    void signal(JobCounter *counter);

    // The thread that called startup() (the main thread).
    static bool is_main_thread();

private:
    void worker_main(uint32_t idx);
};

} // namespace VoidEngine
