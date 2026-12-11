#ifndef OPENMW_COMPONENTS_SCENEUTIL_WATERSHORE_H
#define OPENMW_COMPONENTS_SCENEUTIL_WATERSHORE_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace SceneUtil
{
    // ESM3 LAND samples are 128 units apart, including shared cell edges.
    // Three cells cover the entire 6600-unit maximum displacement radius
    // even when the camera is at the edge of its central cell.
    struct WaterShoreField
    {
        static constexpr int CellSamples = 65;
        static constexpr int Cells = 3;
        static constexpr int Size = Cells * (CellSamples - 1) + 1;
        static constexpr float DefaultLandHeight = -2048.f;
        static constexpr int Channels = 4;
        static constexpr std::uint8_t SignatureG = 211;
        static constexpr std::uint8_t SignatureB = 93;
        std::vector<float> heights = std::vector<float>(Size * Size, std::numeric_limits<float>::lowest());

        void mergeCell(int cellX, int cellY, std::span<const float> samples, float waterLevel)
        {
            if (cellX < 0 || cellX >= Cells || cellY < 0 || cellY >= Cells)
                return;
            const bool valid = samples.size() == CellSamples * CellSamples;
            for (int y = 0; y < CellSamples; ++y)
                for (int x = 0; x < CellSamples; ++x)
                {
                    const float h = valid ? samples[y * CellSamples + x]
                                          : (samples.empty() ? DefaultLandHeight : waterLevel);
                    float& dst = heights[(cellY * (CellSamples - 1) + y) * Size
                        + cellX * (CellSamples - 1) + x];
                    // At mismatching LAND borders choose the higher surface.
                    dst = std::max(dst, std::isfinite(h) ? h : waterLevel);
                }
        }

        // Signed clearance is retained across dry/wet boundaries. A two-unit
        // quantization rounds toward shallower water. No one-ring land dilation:
        // a steep bank must not flatten the adjoining submerged terrain samples.
        std::vector<std::uint8_t> encode(float waterLevel) const
        {
            std::vector<std::uint8_t> result(Size * Size * Channels);
            for (int i = 0; i < Size * Size; ++i)
            {
                const float height = heights[i];
                const float depth = height == std::numeric_limits<float>::lowest() || !std::isfinite(waterLevel)
                    ? 0.f : std::clamp(waterLevel - height, -256.f, 254.f);
                result[i * Channels] = static_cast<std::uint8_t>(std::floor(depth * 0.5f + 128.f));
                result[i * Channels + 1] = SignatureG;
                result[i * Channels + 2] = SignatureB;
                result[i * Channels + 3] = 255;
            }
            return result;
        }
    };
}

#endif
