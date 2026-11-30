#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_INFLIGHT_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_INFLIGHT_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Diagnostics
{
    /// The driver entries a thread may be inside.
    enum class DriverCall : std::uint32_t
    {
        None,
        Pipeline,
        Submit,
        Wait,
        Acquire,
        Present,
        Swapchain,
        Allocation,
        Descriptors,
    };

    std::string_view driverCallName(DriverCall call);

    /// One thread's slot as a crash capture stores it.
    struct RawInFlight
    {
        std::array<char, 16> mThread{};
        /// A DriverCall; zero when the thread is outside.
        std::uint32_t mCall = 0;
        /// Calls nested inside the one named.
        std::uint32_t mDepth = 0;
        std::uint64_t mThreadId = 0;
        /// How long the call had run at the copy.
        std::uint64_t mAgeNanoseconds = 0;
        /// Stage hashes, a frame, a size.
        std::array<std::uint64_t, 2> mValues{};
        std::array<char, 72> mDetail{};
    };

    inline constexpr std::size_t sInFlightThreads = 64;

    /// Names the calling thread in the in-flight table.
    void nameThread(std::string_view name);

    /// Marks a driver call until destroyed; the outermost one shows.
    class InFlightCall
    {
    public:
        explicit InFlightCall(
            DriverCall call, std::string_view detail = {}, std::uint64_t first = 0, std::uint64_t second = 0);

        ~InFlightCall();

        InFlightCall(const InFlightCall&) = delete;
        InFlightCall& operator=(const InFlightCall&) = delete;
    };

    /// Writes every named thread's slot; allocates nothing.
    std::size_t copyInFlight(std::span<char> room);
}

#endif
