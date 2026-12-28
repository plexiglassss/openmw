#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_THREADSAMPLE_HPP
#define OPENMW_COMPONENTS_DIAGNOSTICS_THREADSAMPLE_HPP

#include "streaming.hpp"
#include <cstdint>
#include <optional>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <time.h>
#endif

namespace Diagnostics
{
    inline std::optional<std::uint64_t> threadNanoseconds() noexcept
    {
#if defined(_WIN32)
        FILETIME created, exited, kernel, user;
        if (GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
        {
            const auto ticks = [](FILETIME t) { return (std::uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
            return (ticks(kernel) + ticks(user)) * 100;
        }
#elif defined(__linux__)
        timespec value{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &value) == 0)
            return std::uint64_t(value.tv_sec) * 1000000000ULL + value.tv_nsec;
#endif
        return std::nullopt;
    }

    // Thread time is not a wall-clock interval. In particular, the Windows
    // scheduler may account several frames of CPU in a single clock tick.
    class ThreadSample
    {
        std::string_view mName;
        Clock::time_point mStart;
        std::optional<std::uint64_t> mCpu;
    public:
        explicit ThreadSample(std::string_view name) : mName(name)
        {
            if (!enabled())
                return;
            mStart = Clock::now();
            mCpu = threadNanoseconds();
        }
        ~ThreadSample()
        {
            if (!enabled())
                return;
            const auto cpu = threadNanoseconds();
            const auto end = Clock::now();
            observe("thread-sample", mName, "wall", mStart, end, microseconds(end - mStart));
            if (cpu && mCpu && *cpu >= *mCpu)
                observe("thread-sample", mName, "cpu", mStart, end, static_cast<double>(*cpu - *mCpu) / 1000.);
        }
    };
}
#endif
