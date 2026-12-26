#include <components/loadinglistener/asynclistener.hpp>

#include <gtest/gtest.h>

#include <vector>

namespace
{
    struct RecordingListener : Loading::Listener
    {
        std::vector<std::size_t> mRanges;
        std::vector<std::size_t> mProgress;

        void setProgressRange(std::size_t value) override { mRanges.push_back(value); }
        void setProgress(std::size_t value) override { mProgress.push_back(value); }
    };

    TEST(LoadingAsyncListenerTest, changingTheRangeDiscardsProgressFromThePreviousPhase)
    {
        RecordingListener base;
        Loading::AsyncListener listener(base);
        listener.setProgressRange(1000);
        listener.setProgress(999);
        listener.setProgressRange(2);
        listener.update();
        ASSERT_EQ(base.mRanges.size(), 1u);
        EXPECT_EQ(base.mRanges.back(), 2u);
        EXPECT_TRUE(base.mProgress.empty());
    }

    TEST(LoadingAsyncListenerTest, progressReportedAfterANewRangeIsPreserved)
    {
        RecordingListener base;
        Loading::AsyncListener listener(base);
        listener.setProgress(999);
        listener.setProgressRange(2);
        listener.setProgress(1);
        listener.update();
        ASSERT_EQ(base.mRanges.size(), 1u);
        EXPECT_EQ(base.mRanges.back(), 2u);
        ASSERT_EQ(base.mProgress.size(), 1u);
        EXPECT_EQ(base.mProgress.back(), 1u);
        listener.update();
        EXPECT_EQ(base.mRanges.size(), 1u);
        EXPECT_EQ(base.mProgress.size(), 1u);
    }
}
