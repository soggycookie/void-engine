#include "logger/log_stress.h"

#ifdef VOID_DEBUG
#include "logger/log.h"
#include "logger/log_platform.h"

#include <cstdio> // sscanf_s: the checker only parses numbers
#include <string>

namespace Logger
{

namespace
{
constexpr uint32_t MAX_STRESS_THREADS = 32;
constexpr uint32_t MAX_STRING = 600;

void stress_thread_main(uint32_t idx, uint32_t records)
{
    char name[16];
    std::snprintf(name, sizeof(name), "stress %u", idx);
    set_thread_name(name);
    if (idx % 2 == 1)
    {
        Platform::set_thread_low_priority();
    }

    std::mt19937 rng(idx + 1);
    char text[MAX_STRING + 1];
    for (uint32_t seq = 0; seq < records; ++seq)
    {
        const uint32_t len = rng() % MAX_STRING;
        std::memset(text, 'a' + SCAST(int, idx % 26), len);
        text[len] = '\0';
        LOG_INFO("STRESS", "t=%u seq=%u len=%u [%s]", idx, seq, len, text);
        if (seq % 64 == 0)
        {
            std::this_thread::yield();
        }
    }
    unregister_thread();
}

struct ThreadCheck
{
    uint32_t next_seq = 0; // next expected sequence number, gaps filled by drop notices
    uint32_t lines = 0;
    uint32_t dropped = 0;
};
} // namespace

int run_stress_test(const char *log_path, uint32_t thread_count, uint32_t records_per_thread)
{
    thread_count = std::min(thread_count, MAX_STRESS_THREADS);
    LOG_INFO("STRESS", "Starting: %u threads x %u records", thread_count, records_per_thread);

    std::thread threads[MAX_STRESS_THREADS];
    for (uint32_t idx = 0; idx < thread_count; ++idx)
    {
        threads[idx] = std::thread(stress_thread_main, idx, records_per_thread);
    }
    for (uint32_t idx = 0; idx < thread_count; ++idx)
    {
        threads[idx].join();
    }
    flush(); // every stress thread has unregistered, so its trailing drops are reported too

    std::ifstream file(log_path, std::ios::binary);
    if (!file)
    {
        PRINT("log stress: cannot open %s\n", log_path);
        return 2;
    }

    ThreadCheck checks[MAX_STRESS_THREADS];
    uint32_t corrupt = 0;
    uint32_t backwards = 0;
    uint32_t wrong_seq = 0;
    unsigned long long prev_us = 0;
    std::string line;
    while (std::getline(file, line))
    {
        unsigned long long sec = 0;
        unsigned long long frac = 0;
        if (sscanf_s(line.c_str(), "[%llu.%llu]", &sec, &frac) == 2)
        {
            const unsigned long long us = sec * 1'000'000 + frac;
            backwards += us < prev_us ? 1 : 0;
            prev_us = std::max(prev_us, us);
        }

        uint32_t t = 0;
        uint32_t a = 0;
        uint32_t b = 0;
        const size_t thread_col = line.find("] [stress ");
        if (thread_col == std::string::npos)
        {
            continue;
        }
        if (sscanf_s(line.c_str() + thread_col, "] [stress %u] [LOGGER] dropped %u", &t, &a) == 2 &&
            t < thread_count)
        {
            checks[t].dropped += a;
            checks[t].next_seq += a;
            continue;
        }
        uint32_t owner = 0;
        uint32_t len = 0;
        const int n = sscanf_s(line.c_str() + thread_col, "] [stress %u] [STRESS] t=%u seq=%u len=%u [",
                               &owner, &t, &a, &len);
        if (n != 4 || owner != t || t >= thread_count)
        {
            ++corrupt;
            continue;
        }
        b = a;
        const size_t open = line.find(" [", line.find("len="));
        const size_t close = line.find("]  (", open);
        const bool text_ok = open != std::string::npos && close != std::string::npos &&
                             close - open - 2 == len &&
                             line.find_first_not_of(SCAST(char, 'a' + t % 26), open + 2) == close;
        corrupt += text_ok ? 0 : 1;
        wrong_seq += b == checks[t].next_seq ? 0 : 1;
        checks[t].next_seq = b + 1;
        ++checks[t].lines;
    }

    uint32_t incomplete = 0;
    uint64_t lines = 0;
    uint64_t dropped = 0;
    for (uint32_t idx = 0; idx < thread_count; ++idx)
    {
        incomplete += checks[idx].next_seq == records_per_thread ? 0 : 1;
        lines += checks[idx].lines;
        dropped += checks[idx].dropped;
    }
    const bool ok = corrupt == 0 && backwards == 0 && wrong_seq == 0 && incomplete == 0;
    LOG_INFO("STRESS",
             "%s: %llu lines + %llu dropped of %llu, %u corrupt, %u timestamps backwards, %u out of "
             "sequence, "
             "%u threads incomplete",
             ok ? "PASS" : "FAIL", VoidEngine::to_ull(lines), VoidEngine::to_ull(dropped),
             VoidEngine::to_ull(SCAST(uint64_t, thread_count) * records_per_thread), corrupt, backwards,
             wrong_seq, incomplete);
    PRINT("log stress %s: %llu lines + %llu dropped, %u corrupt, %u backwards, %u out of sequence, %u "
          "incomplete\n",
          ok ? "PASS" : "FAIL", VoidEngine::to_ull(lines), VoidEngine::to_ull(dropped), corrupt,
          backwards, wrong_seq, incomplete);
    return ok ? 0 : 1;
}

} // namespace Logger
#endif // VOID_DEBUG
