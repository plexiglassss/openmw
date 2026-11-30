#include <apps/openmw/mwrender/gpuscene.hpp>

#include <gtest/gtest.h>

namespace
{
    using MWRender::GpuScene;

    TEST(GpuRangeAllocator, ReusesFreedRangesFirst)
    {
        GpuScene::RangeAllocator pool;
        EXPECT_EQ(pool.allocate(10), 0u);
        EXPECT_EQ(pool.allocate(5), 10u);
        EXPECT_EQ(pool.mUsed, 15u);
        pool.free(0, 10);
        EXPECT_EQ(pool.mUsed, 5u);
        EXPECT_EQ(pool.allocate(4), 0u);
        EXPECT_EQ(pool.allocate(6), 4u);
        EXPECT_EQ(pool.mExtent, 15u);
    }

    TEST(GpuRangeAllocator, RefusesPastLimit)
    {
        GpuScene::RangeAllocator pool;
        EXPECT_EQ(pool.allocate(8, 12), 0u);
        EXPECT_EQ(pool.allocate(8, 12), GpuScene::sInvalid);
        EXPECT_EQ(pool.mExtent, 8u);
        EXPECT_EQ(pool.mUsed, 8u);
        pool.free(0, 8);
        EXPECT_EQ(pool.allocate(8, 12), 0u);
        EXPECT_EQ(pool.allocate(4, 12), 8u);
        EXPECT_EQ(pool.allocate(1, 12), GpuScene::sInvalid);
    }

    TEST(GpuRangeAllocator, RefusesReusePastLimit)
    {
        GpuScene::RangeAllocator pool;
        EXPECT_EQ(pool.allocate(8), 0u);
        EXPECT_EQ(pool.allocate(8), 8u);
        pool.free(8, 8);
        EXPECT_EQ(pool.allocate(8, 12), GpuScene::sInvalid);
        EXPECT_EQ(pool.allocate(4, 12), 8u);
        pool.free(0, 8);
        EXPECT_EQ(pool.allocate(8, 12), 0u);
        EXPECT_EQ(pool.mExtent, 16u);
    }

    TEST(GpuRangeAllocator, CoalescesNeighbours)
    {
        GpuScene::RangeAllocator pool;
        pool.allocate(4);
        pool.allocate(4);
        pool.allocate(4);
        pool.free(4, 4);
        pool.free(0, 4);
        pool.free(8, 4);
        ASSERT_EQ(pool.mFree.size(), 1u);
        EXPECT_EQ(pool.mFree.begin()->first, 0u);
        EXPECT_EQ(pool.mFree.begin()->second, 12u);
        EXPECT_EQ(pool.mUsed, 0u);
    }
}
