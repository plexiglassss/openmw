#include "frameratelimiter.hpp"

#ifdef _WIN32
#include "windows.hpp"

namespace Misc
{
    void FrameRateLimiter::waitUntil(std::chrono::steady_clock::time_point deadline)
    {
        // A private timer avoids changing process-wide timer resolution. Windows
        // versions without high resolution timers keep the standard sleep path.
        struct Timer
        {
            HANDLE mHandle = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */,
                TIMER_MODIFY_STATE | SYNCHRONIZE);
            ~Timer()
            {
                if (mHandle)
                    CloseHandle(mHandle);
            }
        };
        static thread_local Timer timer;
        if (timer.mHandle)
        {
            using Tick = std::chrono::duration<LONGLONG, std::ratio<1, 10000000>>;
            const auto left = deadline - std::chrono::steady_clock::now();
            if (left <= left.zero())
                return;
            LARGE_INTEGER due;
            due.QuadPart = -std::chrono::ceil<Tick>(left).count();
            if (SetWaitableTimer(timer.mHandle, &due, 0, nullptr, nullptr, FALSE)
                && WaitForSingleObject(timer.mHandle, INFINITE) == WAIT_OBJECT_0
                && std::chrono::steady_clock::now() >= deadline)
                return;
        }
        std::this_thread::sleep_until(deadline);
    }
}
#endif
