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
        static constexpr float DepthRange = 256.f;
        static constexpr float DefaultLandHeight = -2048.f;
        std::vector<float> heights = std::vector<float>(Size * Size, std::numeric_limits<float>::lowest());

        void mergeCell(int cellX, int cellY, std::span<const float> samples, float waterLevel)
        {
            if (cellX < 0 || cellX >= Cells || cellY < 0 || cellY >= Cells)
                return;
            const bool valid = samples.size() == CellSamples * CellSamples;
            for (int y = 0; y < CellSamples; ++y)
                for (int x = 0; x < CellSamples; ++x)
                {
                    const float h = valid ? samples[y * CellSamples + x] : DefaultLandHeight;
                    float& dst = heights[(cellY * (CellSamples - 1) + y) * Size
                        + cellX * (CellSamples - 1) + x];
                    // At mismatching LAND borders choose the higher surface.
                    dst = std::max(dst, std::isfinite(h) ? h : waterLevel);
                }
        }

        std::vector<std::uint8_t> encode(float waterLevel) const
        {
            std::vector<std::uint8_t> result(Size * Size);
            for (int y = 0; y < Size; ++y)
                for (int x = 0; x < Size; ++x)
                {
                    // A conservative envelope over neighbouring terrain
                    // vertices. Interpolation cannot increase wave height at
                    // an individual high LAND corner. It also avoids sampling
                    // a sharp mask seam where adjacent terrain cells differ.
                    float highest = std::numeric_limits<float>::lowest();
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                            highest = std::max(highest, heights[std::clamp(y + dy, 0, Size - 1) * Size
                                + std::clamp(x + dx, 0, Size - 1)]);
                    const float depth = highest == std::numeric_limits<float>::lowest() || !std::isfinite(waterLevel)
                        ? 0.f : std::clamp(waterLevel - highest, 0.f, DepthRange);
                    // Round down, never grant more clearance than measured.
                    result[y * Size + x] = static_cast<std::uint8_t>(depth * (255.f / DepthRange));
                }
            return result;
        }
    };
}

#endif
