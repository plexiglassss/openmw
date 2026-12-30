#ifndef OPENMW_COMPONENTS_MISC_FRAMERATELIMITER_H
#define OPENMW_COMPONENTS_MISC_FRAMERATELIMITER_H

#include <chrono>
#include <thread>

namespace Misc
{
    class FrameRateLimiter
    {
    public:
        template <class Rep, class Ratio>
        explicit FrameRateLimiter(std::chrono::duration<Rep, Ratio> maxFrameDuration,
            std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
            : mMaxFrameDuration(std::chrono::duration_cast<std::chrono::steady_clock::duration>(maxFrameDuration))
            , mLastMeasurement(now)
            , mLastFrameDuration(0)
        {
        }

        std::chrono::steady_clock::duration getLastFrameDuration() const { return mLastFrameDuration; }

        void limit(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now())
        {
            // The uncapped and already-late paths take no additional clock
            // samples. A timer overshoot belongs to this frame, never the next.
            if (mMaxFrameDuration > std::chrono::steady_clock::duration::zero()
                && now - mLastMeasurement < mMaxFrameDuration)
            {
                const auto deadline = mLastMeasurement + mMaxFrameDuration;
#ifdef _WIN32
                waitUntil(deadline);
#else
                std::this_thread::sleep_until(deadline);
#endif
                now = std::chrono::steady_clock::now();
            }
            mLastFrameDuration = now - mLastMeasurement;
            mLastMeasurement = now;
        }

    private:
#ifdef _WIN32
        static void waitUntil(std::chrono::steady_clock::time_point deadline);
#endif
        std::chrono::steady_clock::duration mMaxFrameDuration;
        std::chrono::steady_clock::time_point mLastMeasurement;
        std::chrono::steady_clock::duration mLastFrameDuration;
    };

    inline Misc::FrameRateLimiter makeFrameRateLimiter(float frameRateLimit)
    {
        if (frameRateLimit > 0.0f)
            return Misc::FrameRateLimiter(std::chrono::duration<float>(1.0f / frameRateLimit));
        else
            return Misc::FrameRateLimiter(std::chrono::steady_clock::duration::zero());
    }
}

#endif
