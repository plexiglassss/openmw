#ifndef OPENMW_COMPONENTS_TESTS_ALLOCATIONS_H
#define OPENMW_COMPONENTS_TESTS_ALLOCATIONS_H

#include <cstddef>

namespace TestingOpenMW
{
    /// Allocations the test binary made so far.
    std::size_t allocationCount();

    class AllocationFailure
    {
    public:
        explicit AllocationFailure(std::size_t allocation);
        ~AllocationFailure();
        AllocationFailure(const AllocationFailure&) = delete;
        AllocationFailure& operator=(const AllocationFailure&) = delete;

    private:
        std::size_t mPrevious;
    };
}

#endif
