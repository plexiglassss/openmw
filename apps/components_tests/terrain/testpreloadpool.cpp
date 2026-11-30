#include <components/terrain/preloadpool.hpp>

#include <gtest/gtest.h>

#include <atomic>
#include <set>
#include <thread>
#include <vector>

namespace
{
    TEST(TerrainPreloadPool, sharesEveryItemOnceAcrossRuns)
    {
        Terrain::PreloadPool pool(3);
        ASSERT_EQ(pool.getHelperCount(), 3u);
        for (int round = 0; round < 50; ++round)
        {
            constexpr unsigned int count = 1000;
            std::vector<std::atomic<int>> visits(count);
            std::atomic<unsigned int> next = 0;
            std::atomic<int> callers = 0;
            std::mutex threadsMutex;
            std::set<std::thread::id> threads;
            const std::function<void()> work = [&] {
                ++callers;
                {
                    std::lock_guard<std::mutex> lock(threadsMutex);
                    threads.insert(std::this_thread::get_id());
                }
                for (unsigned int i = next++; i < count; i = next++)
                    ++visits[i];
            };
            pool.run(work);
            EXPECT_EQ(callers, 4) << round;
            EXPECT_EQ(threads.size(), 4u) << round;
            for (unsigned int i = 0; i < count; ++i)
                ASSERT_EQ(visits[i], 1) << round << ' ' << i;
        }
    }

    TEST(TerrainPreloadPool, runsOnTheCallerWithoutHelpers)
    {
        Terrain::PreloadPool pool(0);
        int calls = 0;
        pool.run([&] { ++calls; });
        EXPECT_EQ(calls, 1);
    }
}
