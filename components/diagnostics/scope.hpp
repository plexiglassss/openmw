#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_SCOPE_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_SCOPE_H

#include "blackbox.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Diagnostics
{
    // Labels the calling thread for its scopes.
    void setThreadClass(ScopeThread thread);

    // Holds every scope site of the process.
    ScopeRegistry& scopeRegistry();

    // Registers a scope site once.
    std::size_t registerScope(std::string_view name, const char* file, int line);

    void addScopeTime(std::size_t slot, std::int64_t nanoseconds);

    // Keeps the latest sample, never a sum, a few drains.
    void setScopeSample(std::size_t slot, std::int64_t nanoseconds);

    // Moves scope times into the row.
    void drainScopeTimes(TimingRow& row);

    // Starts the calling thread's frame for scope spans.
    void markThreadFrame();

    // Keeps the earliest begin and latest end, nanoseconds.
    void addScopeSpan(std::size_t slot, std::int64_t begin, std::int64_t end);

    // Spans from the thread's frame mark; none before one.
    void addThreadSpan(
        std::size_t slot, std::chrono::steady_clock::time_point begin, std::chrono::steady_clock::time_point end);

    // Moves offsets out in microseconds, NaN for none.
    void drainScopeSpans(std::span<float> begins, std::span<float> ends);

    // Times one scope into the black box.
    class ScopeTimer
    {
    public:
        explicit ScopeTimer(std::size_t slot)
            : mSlot(slot)
            , mStart(std::chrono::steady_clock::now())
        {
        }

        ~ScopeTimer()
        {
            const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now();
            addScopeTime(mSlot, std::chrono::duration_cast<std::chrono::nanoseconds>(end - mStart).count());
            addThreadSpan(mSlot, mStart, end);
        }

        ScopeTimer(const ScopeTimer&) = delete;

        ScopeTimer& operator=(const ScopeTimer&) = delete;

    private:
        std::size_t mSlot;
        std::chrono::steady_clock::time_point mStart;
    };
}

#define CLOCKWORK_SCOPE_PASTE(a, b) a##b
#define CLOCKWORK_SCOPE_NAME(a, b) CLOCKWORK_SCOPE_PASTE(a, b)

#define CLOCKWORK_SCOPE(name)                                                                                          \
    static const std::size_t CLOCKWORK_SCOPE_NAME(clockworkSlot, __LINE__)                                             \
        = ::Diagnostics::registerScope(name, __FILE__, __LINE__);                                                      \
    const ::Diagnostics::ScopeTimer CLOCKWORK_SCOPE_NAME(clockworkTimer, __LINE__)(                                    \
        CLOCKWORK_SCOPE_NAME(clockworkSlot, __LINE__))

#endif
