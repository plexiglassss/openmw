#ifndef OPENMW_COMPONENTS_MISC_THREAD_H
#define OPENMW_COMPONENTS_MISC_THREAD_H

#include <cstdint>

namespace Misc
{
    void setCurrentThreadIdlePriority();

    /// Threads this process may run at once.
    unsigned getUsableThreadCount();

    /// Installed memory in bytes, zero when unknown.
    std::uint64_t getPhysicalMemoryBytes();
}

#endif
