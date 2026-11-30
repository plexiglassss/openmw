#include <components/sceneutil/workqueue.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>

#include <gtest/gtest.h>

namespace
{
    class FinishItem final : public SceneUtil::WorkItem
    {
    public:
        explicit FinishItem(std::atomic_bool& done)
            : mDone(done)
        {
        }

        void doWork() override { mDone = true; }

    private:
        std::atomic_bool& mDone;
    };

    class AddItem final : public SceneUtil::WorkItem
    {
    public:
        AddItem(SceneUtil::WorkQueue& queue, std::promise<void>& started, std::shared_future<void> release,
            std::atomic_bool& done)
            : mQueue(queue)
            , mStarted(started)
            , mRelease(std::move(release))
            , mDone(done)
        {
        }

        void doWork() override
        {
            mStarted.set_value();
            mRelease.wait();
            mQueue.addWorkItem(std::make_shared<FinishItem>(mDone));
        }

    private:
        SceneUtil::WorkQueue& mQueue;
        std::promise<void>& mStarted;
        std::shared_future<void> mRelease;
        std::atomic_bool& mDone;
    };

    TEST(SceneUtilWorkQueue, WaitsForNestedWork)
    {
        SceneUtil::WorkQueue queue(1);
        std::promise<void> started;
        std::promise<void> release;
        std::promise<void> waiting;
        std::atomic_bool done = false;
        queue.addWorkItem(std::make_shared<AddItem>(queue, started, release.get_future().share(), done));
        started.get_future().wait();

        std::future<bool> result = std::async(std::launch::async, [&] {
            waiting.set_value();
            queue.waitIdle();
            return done.load();
        });
        waiting.get_future().wait();
        const std::future_status early = result.wait_for(std::chrono::milliseconds(50));
        release.set_value();

        EXPECT_EQ(early, std::future_status::timeout);
        EXPECT_TRUE(result.get());
    }
    class SlicedItem final : public SceneUtil::WorkItem
    {
    public:
        explicit SlicedItem(bool maintenance = false)
            : mMaintenance(maintenance)
        {
        }

        bool doWorkSlice() override { return ++mSlices == 3; }
        bool isMaintenance() const override { return mMaintenance; }
        void abort() override { ++mAborts; }

        std::atomic_uint mSlices{ 0 };
        std::atomic_uint mAborts{ 0 };
        bool mMaintenance;
    };

    TEST(SceneUtilWorkQueue, WaitIdleIncludesYieldedMaintenanceSlices)
    {
        SceneUtil::WorkQueue queue(1);
        auto item = std::make_shared<SlicedItem>(true);
        queue.addWorkItem(item);
        queue.waitIdle();
        EXPECT_TRUE(item->isDone());
        EXPECT_EQ(item->mSlices.load(), 3u);
        EXPECT_EQ(item->mAborts.load(), 0u);
    }

    TEST(SceneUtilWorkQueue, CancelledQueuesBecomeIdle)
    {
        SceneUtil::WorkQueue queue(0);
        auto normal = std::make_shared<SlicedItem>();
        auto maintenance = std::make_shared<SlicedItem>(true);
        queue.addWorkItem(normal);
        queue.addWorkItem(maintenance);
        EXPECT_TRUE(queue.cancelWorkItem(normal));
        EXPECT_TRUE(queue.cancelWorkItem(maintenance));
        queue.waitIdle();
        EXPECT_TRUE(normal->isDone());
        EXPECT_TRUE(maintenance->isDone());
        EXPECT_EQ(normal->mAborts.load(), 1u);
        EXPECT_EQ(maintenance->mAborts.load(), 1u);
    }

    TEST(SceneUtilWorkQueue, StopCompletesBothQueuesBeforeIdle)
    {
        SceneUtil::WorkQueue queue(0);
        auto normal = std::make_shared<SlicedItem>();
        auto maintenance = std::make_shared<SlicedItem>(true);
        queue.addWorkItem(normal);
        queue.addWorkItem(maintenance);
        queue.stop();
        queue.waitIdle();
        EXPECT_TRUE(normal->isDone());
        EXPECT_TRUE(maintenance->isDone());
        EXPECT_EQ(normal->mAborts.load(), 1u);
        EXPECT_EQ(maintenance->mAborts.load(), 1u);
        // The queue remains reusable, without carrying an outstanding count across restarts.
        queue.start(1);
        auto next = std::make_shared<SlicedItem>();
        queue.addWorkItem(next);
        queue.waitIdle();
        EXPECT_TRUE(next->isDone());
        EXPECT_EQ(next->mSlices.load(), 3u);
    }

}
