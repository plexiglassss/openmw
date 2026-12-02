#ifndef OPENMW_MWRENDER_CHUNKFADES_H
#define OPENMW_MWRENDER_CHUNKFADES_H

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace MWRender
{
    /// Crossfades paged chunks the main view swaps.
    class ChunkFades
    {
    public:
        using Id = std::uint32_t;
        using Key = std::pair<Id, Id>;
        static constexpr double sDuration = 0.3;
        static constexpr std::size_t sMaxRetiring = 512;

        /// Takes this frame's sorted main view chunks.
        template <class Visible, class WasVisible>
        void advance(double now, std::span<const Key> drawn, Visible&& visible, WasVisible&& wasVisible)
        {
            std::erase_if(mBirth, [&](const auto& entry) { return now - entry.second >= sDuration; });
            std::erase_if(mRetiring, [&](const auto& entry) {
                // A swapped out chunk fades in when drawn again.
                if (now - entry.second >= sDuration)
                {
                    mSeen.erase(entry.first);
                    return true;
                }
                if (!std::binary_search(drawn.begin(), drawn.end(), entry.first))
                    return false;
                // Drawn again: fade back from the same share.
                mBirth[entry.first] = now - (sDuration - (now - entry.second));
                return true;
            });
            for (const Key& key : mDrawn)
            {
                if (std::binary_search(drawn.begin(), drawn.end(), key) || mRetiring.size() >= sMaxRetiring)
                    continue;
                // Leaving the frustum is no swap.
                if (visible(key))
                {
                    double since = now;
                    if (const auto birth = mBirth.find(key); birth != mBirth.end())
                    {
                        since = now - (sDuration - (now - birth->second));
                        mBirth.erase(birth);
                    }
                    mRetiring.emplace(key, since);
                }
            }
            // Entering the frustum is no swap either.
            for (const Key& key : drawn)
                if (mSeen.insert(key).second && !mFresh && wasVisible(key))
                    mBirth.emplace(key, now);
            mDrawn.assign(drawn.begin(), drawn.end());
            mFresh = false;
        }

        /// After a jump the next frame draws whole.
        void reset()
        {
            mSeen.clear();
            mBirth.clear();
            mRetiring.clear();
            mDrawn.clear();
            mFresh = true;
        }

        /// Signed transparency; negative fades in.
        float transparency(const Key& key, double now) const
        {
            if (const auto birth = mBirth.find(key); birth != mBirth.end())
                return -static_cast<float>(sLevels - level(now - birth->second)) / sLevels;
            if (const auto since = mRetiring.find(key); since != mRetiring.end())
                return static_cast<float>(level(now - since->second)) / sLevels;
            return 0.f;
        }

        const std::map<Key, double>& retiring() const { return mRetiring; }

        bool holds(const Key& key) const { return mRetiring.contains(key); }

        /// A hidden loading frame cannot decide which last-view chunks retire.
        /// Keep them until the next world view can form its replacement fade.
        bool retains(const Key& key) const
        {
            return holds(key) || std::binary_search(mDrawn.begin(), mDrawn.end(), key);
        }

        void forget(const Key& key)
        {
            mSeen.erase(key);
            mBirth.erase(key);
            mRetiring.erase(key);
            std::erase(mDrawn, key);
        }

    private:
        // Whole levels keep a pair exactly complementary.
        static constexpr int sLevels = 127;

        static int level(double elapsed)
        {
            return static_cast<int>(std::lround(std::clamp(elapsed / sDuration, 0.0, 1.0) * sLevels));
        }

        std::set<Key> mSeen;
        std::map<Key, double> mBirth;
        std::map<Key, double> mRetiring;
        std::vector<Key> mDrawn;
        bool mFresh = false;
    };
}

#endif
