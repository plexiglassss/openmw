#include <components/misc/frameratelimiter.hpp>

#include <gtest/gtest.h>

namespace
{
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;

    TEST(FrameRateLimiter, UncappedKeepsRawTiming)
    {
        const auto start = Clock::now();
        Misc::FrameRateLimiter limiter(0ms, start);
        limiter.limit(start + 7ms);
        EXPECT_EQ(limiter.getLastFrameDuration(), 7ms);
        limiter.limit(start + 12ms);
        EXPECT_EQ(limiter.getLastFrameDuration(), 5ms);
    }

    TEST(FrameRateLimiter, MissedDeadlineDoesNotCreateCatchUpBurst)
    {
        const auto start = Clock::now();
        Misc::FrameRateLimiter limiter(8ms, start);
        limiter.limit(start + 33ms);
        EXPECT_EQ(limiter.getLastFrameDuration(), 33ms);
        limiter.limit(start + 42ms);
        EXPECT_EQ(limiter.getLastFrameDuration(), 9ms);
    }

    TEST(FrameRateLimiter, ActualWakeAnchorsTheNextFrame)
    {
        const auto start = Clock::now();
        Misc::FrameRateLimiter limiter(2ms, start);
        limiter.limit(start);
        const auto elapsed = limiter.getLastFrameDuration();
        EXPECT_GE(elapsed, 2ms);
        EXPECT_LE(elapsed, Clock::now() - start);
        limiter.limit(start + elapsed + 3ms);
        EXPECT_EQ(limiter.getLastFrameDuration(), 3ms);
    }
}
