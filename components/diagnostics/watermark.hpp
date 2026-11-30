#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_WATERMARK_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_WATERMARK_H

#include <array>
#include <string>

namespace Diagnostics
{
    struct WatermarkRect
    {
        int mX = 0;
        int mY = 0;
        int mWidth = 0;
        int mHeight = 0;
    };

    // Draws three lines, bottom left, bottom up.
    WatermarkRect drawWatermark(
        unsigned char* pixels, int width, int height, int channels, const std::array<std::string, 3>& lines);
}

#endif
