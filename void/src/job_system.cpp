#include "job_system.h"
#include "arena.h"
#include "logger/log.h"

namespace VoidEngine
{
JobSystem* JobSystem::s_instance = nullptr;
std::thread::id JobSystem::s_main_thread_id{};

JobSystem& JobSystem::get()
{
    ENGINE_ASSERT(s_instance, "Job system is uninitizlied!");
    return *s_instance;
}

bool JobSystem::is_main_thread()
{
    return std::this_thread::get_id() == s_main_thread_id;
}

void JobSystem::startup(Vallocator &allocator, uint32_t desired_worker_count)
{
    s_main_thread_id = std::this_thread::get_id();
    this->allocator = &allocator;
    uint32_t hardware_max_worker_count = std::thread::hardware_concurrency();

    hardware_max_worker_count = hardware_max_worker_count > 1 ? hardware_max_worker_count - 1 : 1;
    hardware_max_worker_count = desired_worker_count > 0 ? std::min(desired_worker_count, hardware_max_worker_count) : hardware_max_worker_count;

    ENGINE_ASSERT(hardware_max_worker_count > 0, "Worker count is 0!");
    hardware_max_worker_count = std::min(MAX_WORKER_THREAD, hardware_max_worker_count);
    for(uint32_t idx = 0; idx < hardware_max_worker_count; ++idx)
    {
        workers[worker_count_++] = std::move(std::thread(&JobSystem::worker_main, this, idx));
    }
    desired_worker_count_ = hardware_max_worker_count;
    // The main thread's t_scratches belong to Application (used after JobSystem shutdown).
}

void JobSystem::shutdown()
{
    {
        // under the lock: see the comment on `running`
        std::lock_guard lock(wake_mtx);
        running = false;
    }
    wake_cv.notify_all();
    for(uint32_t idx = 0; idx < worker_count_; ++idx)
    {
        std::thread& thread = workers[idx];
        if(thread.joinable())
        {
            thread.join();
        }
    }
}

void JobSystem::schedule(Job job, JobPriority priority)
{
    {
        std::lock_guard lock(wake_mtx);
        bool push_result = job_pool.try_push(job);
        ENGINE_ASSERT(push_result, "Failed to push job into queue!");
    }
    wake_cv.notify_one();
}

void JobSystem::signal(JobCounter *counter)
{
    ENGINE_ASSERT(counter, "Counter must not be null!");
    // Copy before the decrement: once the count reaches 0 the owner may free the counter.
    Job on_zero_job = counter->on_zero_job;
    JobPriority on_zero_priority = counter->on_zero_priority;
    int32_t prev = counter->dependency_count.fetch_sub(1, std::memory_order_acq_rel);
    ENGINE_ASSERT(prev > 0, "Job counter signalled below zero!");
    if (prev == 1 && on_zero_job.fn_)
    {
        schedule(on_zero_job, on_zero_priority);
    }
}

void JobSystem::worker_main(uint32_t idx)
{
    char thread_name[16];
    std::snprintf(thread_name, sizeof(thread_name), "worker %u", idx);
    Logger::set_thread_name(thread_name);

    t_scratches.init();
    for (;;)
    {
        Job job;
        {
            std::unique_lock lock(wake_mtx);
            wake_cv.wait(lock, [&] { return !job_pool.is_empty() || !running; });

            // Drain on shutdown: only exit once the queue is empty, so jobs already queued
            // (IO completions, chained on_zero jobs) still run.
            if (!job_pool.try_pop(job))
            {
                break;
            }
        }

        job.fn_(job.context_, job.ex_data_);
        if (job.counter_)
        {
            signal(job.counter_);
        }
    }
    t_scratches.destroy();
    Logger::unregister_thread(); // last: nothing on this thread may log after it
}
} // namespace VoidEngine
