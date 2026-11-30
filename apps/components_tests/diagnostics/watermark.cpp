#include <components/diagnostics/watermark.hpp>

#include <gtest/gtest.h>

#include <array>
#include <vector>

namespace Diagnostics
{
    namespace
    {
        TEST(DiagnosticsWatermark, rectangleSitsInTheBottomLeft)
        {
            constexpr int width = 320;
            constexpr int height = 180;
            std::vector<unsigned char> pixels(static_cast<std::size_t>(width) * height * 3, 200);
            const std::array<std::string, 3> lines
                = { "openmw 0.52.0 abcdef1 clockwork", "opengl llvmpipe", "Balmora f600" };

            const WatermarkRect rect = drawWatermark(pixels.data(), width, height, 3, lines);
            EXPECT_EQ(rect.mX, 4);
            EXPECT_EQ(rect.mHeight, 27);
            EXPECT_EQ(rect.mY, height - 4 - rect.mHeight);
            EXPECT_EQ(rect.mWidth, static_cast<int>(lines[0].size()) * 6 + 4);

            const std::size_t inside = (static_cast<std::size_t>(4) * width + 4) * 3;
            EXPECT_EQ(pixels[inside], 0);
            EXPECT_EQ(pixels[0], 200);
        }

        TEST(DiagnosticsWatermark, emptyImagesAreRefused)
        {
            const WatermarkRect rect = drawWatermark(nullptr, 100, 100, 3, {});
            EXPECT_EQ(rect.mWidth, 0);
        }
    }
}
