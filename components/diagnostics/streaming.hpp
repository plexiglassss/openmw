#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_STREAMING_HPP
#define OPENMW_COMPONENTS_DIAGNOSTICS_STREAMING_HPP

#include "timing.hpp"

namespace Diagnostics
{
    // Independent observations are inclusive counters, not children of Scope.
    // Keep the original scopes' self time comparable to pre-instrumentation traces.
    inline void observe(std::string_view category, std::string_view source, std::string_view label,
        Clock::time_point begin, Clock::time_point end, double value) noexcept
    {
        if (!enabled() || state().failed)
            return;
        try
        {
            const auto epoch = output().epoch;
            auto& total = state().rows[Key{ std::string(category), std::string(source), std::string(label) }];
            total.add(value, 0., microseconds(begin - epoch), microseconds(end - epoch));
        }
        catch (...)
        {
            state().failed = true;
        }
    }

    class AssetObservation
    {
        std::string_view mCategory;
        std::string_view mSource;
        std::string_view mStage;
        Clock::time_point mStart;

    public:
        // Source is owned by the enclosing insertion call and outlives the observation.
        AssetObservation(std::string_view source, std::string_view stage, std::string_view category = "model-asset")
            : mCategory(category), mSource(source), mStage(stage)
        {
            if (enabled())
                mStart = Clock::now();
        }
        ~AssetObservation()
        {
            if (!enabled())
                return;
            const auto end = Clock::now();
            observe(mCategory, mSource, mStage, mStart, end, microseconds(end - mStart));
        }
    };
}
#endif
