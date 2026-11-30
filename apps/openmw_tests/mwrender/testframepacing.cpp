#include <apps/openmw/mwrender/clockwork/frame/framepacing.hpp>

#include <gtest/gtest.h>

namespace
{
    using MWRender::Clockwork::cullsAhead;
    using MWRender::Clockwork::DisplayWait;
    using MWRender::Clockwork::displayWait;
    using MWRender::Clockwork::missedVblanks;
    using MWRender::Clockwork::startDelay;
    using MWRender::Clockwork::startLead;

    constexpr double sRefresh = 1.0 / 120;

    TEST(MWRenderFramePacing, delays_input_while_the_gpu_limits)
    {
        // 33 ms GPU frames, 10 ms from input to submission.
        const auto delay = startDelay(0.033, 0.010, sRefresh);
        ASSERT_TRUE(delay.has_value());
        EXPECT_NEAR(*delay, 0.033 * 0.9 - 0.001 - 0.010, 1e-9);
        // Submission lands before the GPU runs dry.
        EXPECT_LT(*delay + 0.010, 0.033);
    }

    TEST(MWRenderFramePacing, delays_input_without_vsync)
    {
        EXPECT_TRUE(startDelay(0.020, 0.005, 0).has_value());
    }

    TEST(MWRenderFramePacing, leaves_cpu_bound_frames_alone)
    {
        EXPECT_FALSE(startDelay(0.005, 0.012, 0).has_value());
        EXPECT_FALSE(startDelay(0.005, 0.012, sRefresh).has_value());
    }

    TEST(MWRenderFramePacing, leaves_display_bound_frames_alone)
    {
        // The GPU finishes inside a vblank; display pacing owns these.
        EXPECT_FALSE(startDelay(0.006, 0.001, sRefresh).has_value());
    }

    TEST(MWRenderFramePacing, keeps_the_gpu_fed_when_the_chain_is_long)
    {
        // A chain near the GPU frame would idle it.
        EXPECT_FALSE(startDelay(0.033, 0.029, sRefresh).has_value());
        EXPECT_FALSE(startDelay(0.033, 0.040, 0).has_value());
    }

    TEST(MWRenderFramePacing, holds_pacing_while_half_the_slack_is_left)
    {
        // The chain leaves 2.5 of the 4.3 ms slack.
        EXPECT_FALSE(startDelay(0.033, 0.0305, sRefresh).has_value());
        const auto held = startDelay(0.033, 0.0305, sRefresh, true);
        ASSERT_TRUE(held.has_value());
        EXPECT_EQ(*held, 0);
        // Past half the slack, pacing ends.
        EXPECT_FALSE(startDelay(0.033, 0.031, sRefresh, true).has_value());
    }

    TEST(MWRenderFramePacing, leads_input_before_a_predicted_load)
    {
        // 33 ms GPU frames: 4.3 ms slack, a 19 ms wait.
        const double step = 0.033 * 0.1 + 0.001;
        double lead = 0;
        unsigned frames = 0;
        while (lead < 0.019 && frames < 100)
        {
            const double next = startLead(lead, 0.033, 0.019, true);
            // Input moves at most one slack per frame.
            EXPECT_LE(next - lead, step + 1e-12);
            lead = next;
            ++frames;
        }
        // Input then samples as the GPU takes a frame.
        EXPECT_EQ(lead, 0.019);
        EXPECT_EQ(frames, 5u);
    }

    TEST(MWRenderFramePacing, returns_to_just_in_time_after_the_load)
    {
        double lead = 0.019;
        unsigned frames = 0;
        while (lead > 0 && frames < 100)
        {
            lead = startLead(lead, 0.033, 0.019, false);
            ++frames;
        }
        EXPECT_EQ(lead, 0);
        EXPECT_EQ(frames, 5u);
    }

    TEST(MWRenderFramePacing, leads_only_while_a_load_is_predicted)
    {
        EXPECT_EQ(startLead(0, 0.033, 0.019, false), 0);
        // A longer chain shrinks the wait; the lead follows.
        EXPECT_EQ(startLead(0.019, 0.033, 0.010, true), 0.010);
        EXPECT_EQ(startLead(0.019, 0.033, 0, true), 0);
    }

    TEST(MWRenderFramePacing, keeps_display_pacing_for_frames_that_fit)
    {
        EXPECT_EQ(displayWait(true, false), DisplayWait::Shown);
        EXPECT_EQ(displayWait(false, false), DisplayWait::Idle);
    }

    TEST(MWRenderFramePacing, queues_one_frame_when_frames_run_late)
    {
        EXPECT_EQ(displayWait(true, true), DisplayWait::PreviousShown);
        // Without present wait, the previous frame's fence.
        EXPECT_EQ(displayWait(false, true), DisplayWait::PreviousDone);
    }

    TEST(MWRenderFramePacing, keeps_one_frame_behind_a_fence)
    {
        EXPECT_TRUE(cullsAhead(DisplayWait::PreviousShown));
        // A queued packet behind a fence adds a frame.
        EXPECT_FALSE(cullsAhead(DisplayWait::PreviousDone));
    }

    TEST(MWRenderFramePacing, goes_deep_after_three_missed_vblanks)
    {
        unsigned count = 0;
        EXPECT_FALSE(missedVblanks(count, 2 * sRefresh, sRefresh));
        EXPECT_FALSE(missedVblanks(count, 2 * sRefresh, sRefresh));
        // An interval on time starts the count over.
        EXPECT_FALSE(missedVblanks(count, sRefresh, sRefresh));
        EXPECT_FALSE(missedVblanks(count, 2 * sRefresh, sRefresh));
        EXPECT_FALSE(missedVblanks(count, 2 * sRefresh, sRefresh));
        EXPECT_TRUE(missedVblanks(count, 2 * sRefresh, sRefresh));
        EXPECT_EQ(count, 0u);
    }
}
