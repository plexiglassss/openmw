#include <components/misc/spreadrelease.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace
{
    struct Tracked
    {
        explicit Tracked(std::vector<int>& destroyed, int id)
            : mDestroyed(&destroyed)
            , mId(id)
        {
        }
        Tracked(Tracked&& other) noexcept
            : mDestroyed(std::exchange(other.mDestroyed, nullptr))
            , mId(other.mId)
        {
        }
        Tracked& operator=(Tracked&&) = delete;
        ~Tracked()
        {
            if (mDestroyed != nullptr)
                mDestroyed->push_back(mId);
        }

        std::vector<int>* mDestroyed;
        int mId;
    };

    TEST(MiscSpreadRelease, spreadsABurstOverSeveralDrains)
    {
        std::vector<int> destroyed;
        Misc::SpreadRelease<Tracked> release(8, 32);
        for (int id = 0; id < 1000; ++id)
            release.push(Tracked(destroyed, id));
        EXPECT_TRUE(destroyed.empty());

        std::size_t drains = 0;
        std::size_t largest = 0;
        while (release.size() != 0)
        {
            const std::size_t before = destroyed.size();
            const std::size_t drained = release.drain();
            EXPECT_EQ(drained, destroyed.size() - before);
            largest = std::max(largest, destroyed.size() - before);
            ++drains;
            ASSERT_LT(drains, 1000u);
        }
        EXPECT_EQ(largest, 1000u / 32);
        EXPECT_GT(drains, 32u);
        ASSERT_EQ(destroyed.size(), 1000u);
        for (int id = 0; id < 1000; ++id)
            EXPECT_EQ(destroyed[static_cast<std::size_t>(id)], id);
        EXPECT_EQ(release.drain(), 0u);
    }

    TEST(MiscSpreadRelease, clearDestroysTheRest)
    {
        std::vector<int> destroyed;
        Misc::SpreadRelease<Tracked> release(1, 4);
        for (int id = 0; id < 10; ++id)
            release.push(Tracked(destroyed, id));
        EXPECT_EQ(release.drain(), 2u);
        release.clear();
        EXPECT_EQ(destroyed.size(), 10u);
        EXPECT_EQ(release.size(), 0u);
    }
}
