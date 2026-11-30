#ifndef OPENMW_COMPONENTS_MISC_SPREADRELEASE_H
#define OPENMW_COMPONENTS_MISC_SPREADRELEASE_H

#include <algorithm>
#include <cstddef>
#include <deque>
#include <utility>

namespace Misc
{
    /// Destroys queued items a share per call, oldest first.
    template <class T>
    class SpreadRelease
    {
    public:
        /// Each drain destroys max(minimum, queued / share) items.
        SpreadRelease(std::size_t minimum, std::size_t share)
            : mMinimum(std::max<std::size_t>(minimum, 1))
            , mShare(std::max<std::size_t>(share, 1))
        {
        }

        void push(T&& item) { mItems.push_back(std::move(item)); }

        /// Returns how many items it destroyed.
        std::size_t drain()
        {
            const std::size_t count = std::min(mItems.size(), std::max(mMinimum, mItems.size() / mShare));
            for (std::size_t i = 0; i < count; ++i)
                mItems.pop_front();
            return count;
        }

        void clear() { mItems.clear(); }

        std::size_t size() const { return mItems.size(); }

    private:
        std::size_t mMinimum;
        std::size_t mShare;
        std::deque<T> mItems;
    };
}

#endif
