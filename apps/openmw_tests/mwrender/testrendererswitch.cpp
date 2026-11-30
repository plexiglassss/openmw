#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>
#include <apps/openmw/rendererswitch.hpp>

#include <components/settings/values.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <vector>

namespace
{
    using MWRender::Clockwork::PreparationError;
    using OMW::RendererSwitch;
    using OMW::RendererSwitches;
    using Settings::RendererEntry;

    bool operator==(const RendererSwitch& left, const RendererSwitch& right)
    {
        return left.mEntry == right.mEntry && left.mDevice == right.mDevice;
    }

    constexpr RendererSwitch sOpenGL{ RendererEntry::OpenGL, -1 };

    /// The engine's switch steps; listed entries fail preparation.
    class OMWRendererSwitch : public testing::Test
    {
    protected:
        void SetUp() override { confirm({ RendererEntry::Vulkan14, 0 }); }

        void TearDown() override { confirm(mKept); }

        /// A confirmed renderer, as finishRenderer leaves it.
        void confirm(const RendererSwitch& renderer)
        {
            Settings::video().mRenderer.set(renderer.mEntry);
            Settings::video().mVulkanDevice.set(renderer.mDevice);
            mRunning = renderer;
        }

        /// Confirms the presented renderer; false unless it is expected.
        bool finishes(const RendererSwitch& expected)
        {
            const std::optional<RendererSwitch> done = mSwitches.finish();
            return done.has_value() && *done == expected;
        }

        RendererSwitch saved() const
        {
            return RendererSwitch{ Settings::video().mRenderer, Settings::video().mVulkanDevice };
        }

        /// Runs the pending switch as switchRenderer does.
        void run(std::initializer_list<RendererEntry> failing = {})
        {
            while (mSwitches.pending())
            {
                const RendererSwitch target = mSwitches.take();
                mVisited.push_back(target.mEntry);
                mSwitches.open(target);
                mSwitches.leave(mRunning.mEntry);
                mRunning = target;
                if (std::find(failing.begin(), failing.end(), target.mEntry) != failing.end())
                {
                    // The engine rethrows when no renderer is left.
                    if (!mSwitches.fail(PreparationError{}))
                        throw PreparationError{};
                    continue;
                }
                mSwitches.restore();
                mSwitches.present(target);
            }
        }

        RendererSwitches mSwitches;
        RendererSwitch mRunning;
        std::vector<RendererEntry> mVisited;

    private:
        const RendererSwitch mKept{ Settings::video().mRenderer, Settings::video().mVulkanDevice };
    };

    TEST_F(OMWRendererSwitch, returns_to_the_previous_renderer)
    {
        // Preparation fails inside the switch.
        mSwitches.request({ RendererEntry::Vulkan12, 0 });
        run({ RendererEntry::Vulkan12 });
        EXPECT_EQ(mVisited, (std::vector{ RendererEntry::Vulkan12, RendererEntry::Vulkan14 }));
        EXPECT_TRUE(mSwitches.presented());
        EXPECT_TRUE(mRunning == (RendererSwitch{ RendererEntry::Vulkan14, 0 }));
        EXPECT_TRUE(finishes(mRunning));

        // A frame fails before discovery confirms the switch.
        mVisited.clear();
        mSwitches.request(sOpenGL);
        run();
        ASSERT_TRUE(mSwitches.presented());
        EXPECT_TRUE(mSwitches.fail(PreparationError{}));
        EXPECT_FALSE(mSwitches.presented());
        run();
        EXPECT_EQ(mVisited, (std::vector{ RendererEntry::OpenGL, RendererEntry::Vulkan14 }));
        EXPECT_TRUE(mRunning == (RendererSwitch{ RendererEntry::Vulkan14, 0 }));
    }

    TEST_F(OMWRendererSwitch, recovery_steps_down_to_opengl)
    {
        mSwitches.request({ RendererEntry::Vulkan12, 0 });
        run({ RendererEntry::Vulkan14, RendererEntry::Vulkan13, RendererEntry::Vulkan12 });
        EXPECT_EQ(mVisited,
            (std::vector{ RendererEntry::Vulkan12, RendererEntry::Vulkan14, RendererEntry::Vulkan13,
                RendererEntry::Vulkan12, RendererEntry::OpenGL }));
        EXPECT_TRUE(mRunning == sOpenGL);
        // OpenGL is the floor.
        EXPECT_FALSE(mSwitches.fail(PreparationError{}));
        EXPECT_FALSE(mSwitches.stepDown());

        // A lost surface takes the same steps.
        RendererSwitches lost;
        std::vector<RendererSwitch> retried;
        RendererSwitch current{ RendererEntry::Vulkan14, 1 };
        while (lost.lose(current))
        {
            current = lost.take();
            retried.push_back(current);
        }
        ASSERT_EQ(retried.size(), 4u);
        EXPECT_TRUE(retried[0] == (RendererSwitch{ RendererEntry::Vulkan14, 1 }));
        EXPECT_TRUE(retried[1] == (RendererSwitch{ RendererEntry::Vulkan13, 1 }));
        EXPECT_TRUE(retried[2] == (RendererSwitch{ RendererEntry::Vulkan12, 1 }));
        EXPECT_TRUE(retried[3] == sOpenGL);
    }

    TEST_F(OMWRendererSwitch, returns_once_while_frames_keep_failing)
    {
        // A record thread failure rethrows at every later check.
        mSwitches.request({ RendererEntry::Vulkan12, 0 });
        run();
        ASSERT_TRUE(mSwitches.presented());
        for (int check = 0; check < 3; ++check)
        {
            EXPECT_TRUE(mSwitches.failFrame(PreparationError{}));
        }
        run();
        EXPECT_EQ(mVisited, (std::vector{ RendererEntry::Vulkan12, RendererEntry::Vulkan14 }));

        // The returned renderer's own failure steps down.
        EXPECT_TRUE(mSwitches.failFrame(PreparationError{}));
        run();
        EXPECT_EQ(mVisited.back(), RendererEntry::Vulkan13);
        EXPECT_TRUE(finishes({ RendererEntry::Vulkan13, 0 }));

        // Confirmed, retried after a lost surface, or starting: fatal.
        EXPECT_FALSE(mSwitches.failFrame(PreparationError{}));
        EXPECT_TRUE(mSwitches.lose({ RendererEntry::Vulkan13, 0 }));
        EXPECT_FALSE(mSwitches.failFrame(PreparationError{}));
        EXPECT_FALSE(RendererSwitches().failFrame(PreparationError{}));
    }

    TEST_F(OMWRendererSwitch, startup_failure_stays_fatal)
    {
        // The engine rethrows unless a switch is presented.
        EXPECT_FALSE(mSwitches.presented());
        EXPECT_FALSE(mSwitches.fail(PreparationError{}));
        EXPECT_FALSE(mSwitches.pending());
        EXPECT_FALSE(mSwitches.recovering());
    }

    TEST_F(OMWRendererSwitch, settings_name_the_returned_renderer)
    {
        confirm({ RendererEntry::Vulkan14, 1 });
        mSwitches.request({ RendererEntry::Vulkan12, 0 });
        run({ RendererEntry::Vulkan12 });
        EXPECT_TRUE(saved() == (RendererSwitch{ RendererEntry::Vulkan14, 1 }));
        EXPECT_TRUE(finishes({ RendererEntry::Vulkan14, 1 }));
        EXPECT_TRUE(saved() == (RendererSwitch{ RendererEntry::Vulkan14, 1 }));

        confirm(sOpenGL);
        mSwitches.request({ RendererEntry::Vulkan14, 0 });
        run({ RendererEntry::Vulkan14 });
        EXPECT_TRUE(mRunning == sOpenGL);
        EXPECT_TRUE(saved() == sOpenGL);
    }

    TEST_F(OMWRendererSwitch, quits_while_returning_without_a_fatal_error)
    {
        // 1.4, an OpenGL detour, 1.2, then 1.4 fails preparation.
        for (const RendererSwitch step : { sOpenGL, RendererSwitch{ RendererEntry::Vulkan12, 0 } })
        {
            mSwitches.request(step);
            run();
            EXPECT_TRUE(finishes(step));
        }
        const RendererSwitch confirmed = mRunning;
        mSwitches.request({ RendererEntry::Vulkan14, 0 });
        EXPECT_NO_THROW(run({ RendererEntry::Vulkan14 }));
        EXPECT_TRUE(mRunning == confirmed);
        // The quit lands before discovery confirms the return.
        EXPECT_TRUE(mSwitches.presented());
        EXPECT_TRUE(saved() == confirmed);

        // A failed frame queues the return; the quit skips it.
        EXPECT_TRUE(finishes(confirmed));
        mSwitches.request({ RendererEntry::Vulkan14, 0 });
        run();
        EXPECT_TRUE(mSwitches.fail(PreparationError{}));
        EXPECT_TRUE(mSwitches.pending());
        EXPECT_TRUE(saved() == confirmed);
    }
}
