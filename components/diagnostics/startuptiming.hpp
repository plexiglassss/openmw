#ifndef OPENMW_DIAGNOSTICS_STARTUPTIMING_H
#define OPENMW_DIAGNOSTICS_STARTUPTIMING_H

#include <chrono>

namespace Diagnostics::StartupTiming
{
    // Set once, from the command line, before engine and scanner initialization.
    inline bool enabled = false;
    using Clock = std::chrono::steady_clock;

    inline Clock::time_point now(bool active)
    {
        return active ? Clock::now() : Clock::time_point{};
    }

    inline double elapsedMs(Clock::time_point start)
    {
        return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    }
}

#endif
