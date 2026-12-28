#ifndef OPENMW_COMPONENTS_MISC_STREAMINGPOLICY_HPP
#define OPENMW_COMPONENTS_MISC_STREAMINGPOLICY_HPP

#include "combinedperformance.hpp"

#include <cstddef>

namespace Misc
{
    // Only used when the foreground thread is about to wait for this exact job.
    inline bool prioritizeBlockingTerrain()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_BLOCKING_TERRAIN_FIRST");
        return useCombinedPerformance() && enabled;
    }

    inline bool warmModelEstimates()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_WARM_MODEL_ESTIMATES");
        return useRecentModelReuse() && enabled;
    }

    inline bool prepareIndividualScenery()
    {
        static const bool enabled = enabledUnlessZero("OPENMW_INDIVIDUAL_SCENERY");
        return useCellRenderPreparation() && enabled;
    }

    // The existing 512-node / 128 MiB admission limits are still authoritative.
    // This smaller speculative allowance is applied after ordinary instance requests.
    inline constexpr std::size_t sceneryPerCell = 24;
    inline constexpr std::size_t scenerySoftLimit = 320;

    constexpr bool canPrepareScenery(bool exterior, bool instances, bool distant, bool groundcover,
        bool paging, bool activeGridPaging)
    {
        return exterior && instances && !((distant || groundcover) && paging && activeGridPaging);
    }
}
#endif
