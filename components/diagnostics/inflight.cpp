#include "inflight.hpp"

#include "crasharena.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace Diagnostics
{
    namespace
    {
        /// Written by its thread, read unlocked by a crash.
        struct Slot
        {
            std::atomic<std::uint64_t> mThreadId{ 0 };
            std::atomic<std::uint32_t> mCall{ 0 };
            std::atomic<std::uint32_t> mDepth{ 0 };
            std::atomic<std::int64_t> mStart{ 0 };
            std::array<std::atomic<std::uint64_t>, 2> mValues{};
            std::array<char, 16> mThread{};
            std::array<char, 72> mDetail{};
        };

        // Static storage, so a signal handler can read it.
        std::array<Slot, sInFlightThreads> sSlots;

        std::int64_t now()
        {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count();
        }

        /// The system's thread id; never zero.
        std::uint64_t threadId()
        {
#ifdef _WIN32
            return GetCurrentThreadId();
#elif defined(__linux__)
            return static_cast<std::uint64_t>(gettid());
#else
            return std::hash<std::thread::id>{}(std::this_thread::get_id()) | 1;
#endif
        }

        /// Frees the thread's slot when the thread ends.
        struct Owner
        {
            Slot* mSlot = nullptr;

            ~Owner()
            {
                if (mSlot != nullptr)
                    mSlot->mThreadId.store(0, std::memory_order_release);
            }
        };

        thread_local Owner tOwner;

        /// Null once every slot is taken.
        Slot* current()
        {
            if (tOwner.mSlot != nullptr)
                return tOwner.mSlot;
            const std::uint64_t id = threadId();
            for (Slot& slot : sSlots)
            {
                std::uint64_t free = 0;
                if (!slot.mThreadId.compare_exchange_strong(free, id, std::memory_order_acq_rel))
                    continue;
                slot.mCall.store(0, std::memory_order_relaxed);
                slot.mDepth.store(0, std::memory_order_relaxed);
                copyText(slot.mThread, "thread");
                tOwner.mSlot = &slot;
                return &slot;
            }
            return nullptr;
        }
    }

    std::string_view driverCallName(DriverCall call)
    {
        switch (call)
        {
            case DriverCall::None:
                return "none";
            case DriverCall::Pipeline:
                return "pipeline creation";
            case DriverCall::Submit:
                return "queue submit";
            case DriverCall::Wait:
                return "wait";
            case DriverCall::Acquire:
                return "image acquire";
            case DriverCall::Present:
                return "present";
            case DriverCall::Swapchain:
                return "swapchain creation";
            case DriverCall::Allocation:
                return "allocation";
            case DriverCall::Descriptors:
                return "descriptor allocation";
        }
        return "unknown";
    }

    void nameThread(std::string_view name)
    {
        if (Slot* const slot = current())
            copyText(slot->mThread, name);
    }

    InFlightCall::InFlightCall(DriverCall call, std::string_view detail, std::uint64_t first, std::uint64_t second)
    {
        Slot* const slot = current();
        if (slot == nullptr || slot->mDepth.fetch_add(1, std::memory_order_relaxed) != 0)
            return;
        copyText(slot->mDetail, detail);
        slot->mValues[0].store(first, std::memory_order_relaxed);
        slot->mValues[1].store(second, std::memory_order_relaxed);
        slot->mStart.store(now(), std::memory_order_relaxed);
        slot->mCall.store(static_cast<std::uint32_t>(call), std::memory_order_release);
    }

    InFlightCall::~InFlightCall()
    {
        Slot* const slot = tOwner.mSlot;
        if (slot != nullptr && slot->mDepth.fetch_sub(1, std::memory_order_relaxed) == 1)
            slot->mCall.store(0, std::memory_order_release);
    }

    std::size_t copyInFlight(std::span<char> room)
    {
        if (room.size() < sizeof(RawHeader))
            return 0;
        const std::int64_t time = now();
        std::size_t used = sizeof(RawHeader);
        std::uint32_t records = 0;
        for (const Slot& slot : sSlots)
        {
            const std::uint64_t id = slot.mThreadId.load(std::memory_order_acquire);
            if (id == 0 || used + sizeof(RawInFlight) > room.size())
                continue;
            RawInFlight record;
            record.mThreadId = id;
            record.mThread = slot.mThread;
            record.mCall = slot.mCall.load(std::memory_order_acquire);
            if (record.mCall != 0)
            {
                record.mDepth = slot.mDepth.load(std::memory_order_relaxed) - 1;
                record.mAgeNanoseconds = static_cast<std::uint64_t>(
                    std::max<std::int64_t>(0, time - slot.mStart.load(std::memory_order_relaxed)));
                record.mValues = { slot.mValues[0].load(std::memory_order_relaxed),
                    slot.mValues[1].load(std::memory_order_relaxed) };
                record.mDetail = slot.mDetail;
            }
            std::memcpy(room.data() + used, &record, sizeof(record));
            used += sizeof(record);
            ++records;
        }
        RawHeader header;
        header.mRecordBytes = static_cast<std::uint32_t>(sizeof(RawInFlight));
        header.mRecords = records;
        header.mTotal = records;
        std::memcpy(room.data(), &header, sizeof(header));
        return used;
    }
}
