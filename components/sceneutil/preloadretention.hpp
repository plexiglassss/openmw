#ifndef OPENMW_COMPONENTS_SCENEUTIL_PRELOADRETENTION_H
#define OPENMW_COMPONENTS_SCENEUTIL_PRELOADRETENTION_H

#include <algorithm>
#include <cmath>

namespace SceneUtil
{
    enum class PreloadPriority { Speculative, ExteriorBorder, Required };

    // Admission priority is a short lease, independent of normal cache use.
    // A nearby door must not keep an old border/arrival lease alive forever.
    struct PreloadPriorityLease
    {
        PreloadPriority mPriority = PreloadPriority::Speculative;
        double mRequested = 0;

        PreloadPriority at(double now) const
        {
            return std::isfinite(now) && std::isfinite(mRequested) && now >= mRequested
                    && now <= mRequested + 1.0
                ? mPriority : PreloadPriority::Speculative;
        }

        void refresh(PreloadPriority requested, double now)
        {
            if (std::isfinite(now) && requested >= at(now))
            {
                mPriority = requested;
                mRequested = now;
            }
        }
    };

    // Recency remains the reuse estimate. Completed preparation earns at most
    // two seconds of protection, so expensive obsolete cells cannot stay pinned.
    // The caller still enforces the original expiry and hard entry-count bound.
    inline double preloadRetentionBonus(double successfulWorkSeconds)
    {
        return std::isfinite(successfulWorkSeconds) ? std::clamp(successfulWorkSeconds * 4.0, 0.0, 2.0) : 0.0;
    }

    template <class Iterator, class LastUse, class Cost>
    Iterator selectPreloadVictim(Iterator begin, Iterator end, double now, bool costAware, LastUse lastUse, Cost cost)
    {
        auto victim = end;
        double oldest = 0;
        for (auto it = begin; it != end; ++it)
        {
            const double used = lastUse(*it);
            if (!std::isfinite(used) || !(used + 1.0 < now))
                continue;
            const double score = used + (costAware ? preloadRetentionBonus(cost(*it)) : 0.0);
            if (victim == end || score < oldest)
            {
                victim = it;
                oldest = score;
            }
        }
        return victim;
    }

    // Within a priority, preserve the established recency/cost policy. A real
    // arrival or next border may reclaim a lower-priority prediction even when
    // frequent door requests have refreshed every slot in the bounded cache.
    template <class Iterator, class LastUse, class Cost, class Priority>
    Iterator selectPrioritizedPreloadVictim(Iterator begin, Iterator end, double now, bool costAware,
        PreloadPriority incoming, LastUse lastUse, Cost cost, Priority priority)
    {
        if (!std::isfinite(now))
            return end;
        auto victim = end;
        auto lowestPriority = incoming;
        double oldest = 0;
        for (auto it = begin; it != end; ++it)
        {
            const double used = lastUse(*it);
            const auto candidate = priority(*it).at(now);
            if (!std::isfinite(used) || used > now || candidate > incoming
                || (candidate == incoming && !(used + 1.0 < now)))
                continue;
            const double score = used + (costAware ? preloadRetentionBonus(cost(*it)) : 0.0);
            if (victim == end || candidate < lowestPriority || (candidate == lowestPriority && score < oldest))
            {
                victim = it;
                lowestPriority = candidate;
                oldest = score;
            }
        }
        return victim;
    }
}

#endif
