#include "scope.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>

namespace Diagnostics
{
    namespace
    {
        thread_local ScopeThread sThreadClass = ScopeThread::Record;

        std::array<std::atomic<std::int64_t>, sMaxScopes> sTimes;

        // Drains a sample repeats before it clears.
        constexpr int sSampleHold = 4;

        std::array<std::atomic<int>, sMaxScopes> sSampleAge;

        thread_local std::chrono::steady_clock::time_point sFrameStart{};

        constexpr std::int64_t sNoBegin = std::numeric_limits<std::int64_t>::max();
        constexpr std::int64_t sNoEnd = std::numeric_limits<std::int64_t>::min();

        struct SpanSlots
        {
            std::array<std::atomic<std::int64_t>, sMaxScopes> mBegin;
            std::array<std::atomic<std::int64_t>, sMaxScopes> mEnd;

            SpanSlots()
            {
                for (std::atomic<std::int64_t>& begin : mBegin)
                    begin.store(sNoBegin, std::memory_order_relaxed);
                for (std::atomic<std::int64_t>& end : mEnd)
                    end.store(sNoEnd, std::memory_order_relaxed);
            }
        };

        SpanSlots& spanSlots()
        {
            static SpanSlots slots;
            return slots;
        }
    }

    void setThreadClass(ScopeThread thread)
    {
        sThreadClass = thread;
    }

    ScopeRegistry& scopeRegistry()
    {
        static ScopeRegistry registry;
        return registry;
    }

    std::size_t registerScope(std::string_view name, const char* file, int line)
    {
        return scopeRegistry().add(name, file, line, sThreadClass, ScopeKind::Cpu);
    }

    void addScopeTime(std::size_t slot, std::int64_t nanoseconds)
    {
        if (slot < sMaxScopes)
            sTimes[slot].fetch_add(nanoseconds, std::memory_order_relaxed);
    }

    void setScopeSample(std::size_t slot, std::int64_t nanoseconds)
    {
        if (slot >= sMaxScopes)
            return;
        sTimes[slot].store(nanoseconds, std::memory_order_relaxed);
        sSampleAge[slot].store(sSampleHold, std::memory_order_relaxed);
    }

    void drainScopeTimes(TimingRow& row)
    {
        for (std::size_t slot = 0; slot < sMaxScopes; ++slot)
        {
            const int age = sSampleAge[slot].load(std::memory_order_relaxed);
            if (age > 0)
                sSampleAge[slot].store(age - 1, std::memory_order_relaxed);
            // An expired sample clears like a drained time.
            const std::int64_t taken = age > 1 ? sTimes[slot].load(std::memory_order_relaxed)
                                               : sTimes[slot].exchange(0, std::memory_order_relaxed);
            if (taken != 0)
                row.mScopes[slot] = static_cast<float>(taken) * 1e-3f;
        }
    }

    void markThreadFrame()
    {
        sFrameStart = std::chrono::steady_clock::now();
    }

    void addScopeSpan(std::size_t slot, std::int64_t begin, std::int64_t end)
    {
        if (slot >= sMaxScopes)
            return;
        SpanSlots& slots = spanSlots();
        std::int64_t first = slots.mBegin[slot].load(std::memory_order_relaxed);
        while (begin < first && !slots.mBegin[slot].compare_exchange_weak(first, begin, std::memory_order_relaxed))
        {
        }
        std::int64_t last = slots.mEnd[slot].load(std::memory_order_relaxed);
        while (end > last && !slots.mEnd[slot].compare_exchange_weak(last, end, std::memory_order_relaxed))
        {
        }
    }

    void addThreadSpan(
        std::size_t slot, std::chrono::steady_clock::time_point begin, std::chrono::steady_clock::time_point end)
    {
        if (sFrameStart == std::chrono::steady_clock::time_point{})
            return;
        const auto offset = [](std::chrono::steady_clock::duration span) {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(span).count();
        };
        addScopeSpan(slot, offset(begin - sFrameStart), offset(end - sFrameStart));
    }

    void drainScopeSpans(std::span<float> begins, std::span<float> ends)
    {
        SpanSlots& slots = spanSlots();
        constexpr float none = std::numeric_limits<float>::quiet_NaN();
        for (std::size_t slot = 0; slot < std::min({ sMaxScopes, begins.size(), ends.size() }); ++slot)
        {
            // Loads and stores; a span landing between them is lost.
            const std::int64_t begin = slots.mBegin[slot].load(std::memory_order_relaxed);
            const std::int64_t end = slots.mEnd[slot].load(std::memory_order_relaxed);
            if (begin != sNoBegin)
                slots.mBegin[slot].store(sNoBegin, std::memory_order_relaxed);
            if (end != sNoEnd)
                slots.mEnd[slot].store(sNoEnd, std::memory_order_relaxed);
            const bool timed = begin != sNoBegin && end != sNoEnd && end >= begin;
            begins[slot] = timed ? static_cast<float>(begin) * 1e-3f : none;
            ends[slot] = timed ? static_cast<float>(end) * 1e-3f : none;
        }
    }
}
