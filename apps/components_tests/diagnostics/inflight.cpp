#include <components/diagnostics/crasharena.hpp>
#include <components/diagnostics/inflight.hpp>

#include <gtest/gtest.h>

#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

namespace Diagnostics
{
    namespace
    {
        /// The named thread's record in a copy, if listed.
        std::optional<RawInFlight> recordOf(std::string_view thread)
        {
            std::string room(sizeof(RawHeader) + sInFlightThreads * sizeof(RawInFlight), '\0');
            const std::size_t used = copyInFlight(room);
            RawHeader header;
            std::memcpy(&header, room.data(), sizeof(header));
            EXPECT_EQ(used, sizeof(RawHeader) + header.mRecords * sizeof(RawInFlight));
            for (std::uint32_t index = 0; index < header.mRecords; ++index)
            {
                RawInFlight record;
                std::memcpy(&record, room.data() + sizeof(header) + index * sizeof(record), sizeof(record));
                if (std::string_view(record.mThread.data()) == thread)
                    return record;
            }
            return std::nullopt;
        }

        TEST(DiagnosticsInFlight, listsAnOpenCallAndClearsAClosedOne)
        {
            std::thread([] {
                nameThread("inflight test");
                {
                    const InFlightCall outer(DriverCall::Submit, "frame", 42, 1);
                    // The outermost call keeps the slot.
                    const InFlightCall inner(DriverCall::Wait, "frame slot", 7);
                    const std::optional<RawInFlight> open = recordOf("inflight test");
                    ASSERT_TRUE(open.has_value());
                    EXPECT_EQ(open->mCall, static_cast<std::uint32_t>(DriverCall::Submit));
                    EXPECT_EQ(open->mDepth, 1u);
                    EXPECT_EQ(std::string_view(open->mDetail.data()), "frame");
                    EXPECT_EQ(open->mValues[0], 42u);
                    EXPECT_NE(open->mThreadId, 0u);
                }
                const std::optional<RawInFlight> closed = recordOf("inflight test");
                ASSERT_TRUE(closed.has_value());
                EXPECT_EQ(closed->mCall, 0u);
            }).join();
            // An ended thread frees its slot.
            EXPECT_FALSE(recordOf("inflight test").has_value());
        }
    }
}
