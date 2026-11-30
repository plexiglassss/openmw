#include <apps/openmw/mwrender/clockwork/device/renderer.hpp>

#include <components/settings/renderers.hpp>
#include <components/testing/util.hpp>

#include <gtest/gtest.h>

#include <filesystem>
#include <initializer_list>
#include <optional>

namespace
{
    using MWRender::Clockwork::StartMarker;
    using Settings::RendererEntry;

    /// Whether the next launch skips vulkan 1.4 after these frames.
    bool skippedAfter(std::initializer_list<std::optional<VkResult>> frames)
    {
        const auto path = TestingOpenMW::outputFilePath("renderer-start.status");
        const Settings::RendererStatus starting{ "vulkan 1.4", "vulkan 1.4", "starting", {}, {} };
        Settings::writeRendererStatus(path, starting);
        StartMarker marker{ path, starting };
        for (const std::optional<VkResult>& present : frames)
            marker.noteFrame(present);
        const bool skipped = Settings::skipRenderer(Settings::readRendererStatus(path), RendererEntry::Vulkan14);
        std::filesystem::remove(path);
        return skipped;
    }

    TEST(MWRenderStartMarker, blocks_only_a_start_that_drew_nothing)
    {
        // A crash or kill before the first frame.
        EXPECT_TRUE(skippedAfter({}));
        // The surface refused every present.
        EXPECT_TRUE(skippedAfter({ VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR }));
        EXPECT_FALSE(skippedAfter({ VK_SUCCESS }));
        EXPECT_FALSE(skippedAfter({ VK_SUBOPTIMAL_KHR }));
        EXPECT_FALSE(skippedAfter({ VK_ERROR_OUT_OF_DATE_KHR, VK_SUBOPTIMAL_KHR }));
        // Loading and discovery frames can draw without an image.
        EXPECT_FALSE(skippedAfter({ std::nullopt }));
    }
}
