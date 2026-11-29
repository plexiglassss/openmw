#ifndef OPENMW_MISC_LOCALMAPBOUNDS_H
#define OPENMW_MISC_LOCALMAPBOUNDS_H

#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <utility>

namespace Misc
{
    // Resource limits for the standalone map extractor. Reject an oversized map;
    // never clamp it and publish a cropped image as a complete extraction.
    inline constexpr int LocalMapMaxAxisTiles = 256;
    inline constexpr std::size_t LocalMapMaxTiles = 1024;
    inline constexpr double LocalMapMaxCoordinate = 16777216.0;
    inline constexpr std::size_t LocalMapMaxImageAxis = 16384;
    inline constexpr std::size_t LocalMapMaxImagePixels = 64 * 1024 * 1024;

    inline bool validLocalMapRenderGrid(std::pair<int, int> grid, int tileResolution)
    {
        if (grid.first <= 0 || grid.second <= 0 || tileResolution <= 0
            || static_cast<std::size_t>(tileResolution) > LocalMapMaxImageAxis)
            return false;
        const auto resolution = static_cast<std::size_t>(tileResolution);
        if (static_cast<std::size_t>(grid.first) > LocalMapMaxImageAxis / resolution
            || static_cast<std::size_t>(grid.second) > LocalMapMaxImageAxis / resolution)
            return false;
        const auto width = static_cast<std::size_t>(grid.first) * resolution;
        const auto height = static_cast<std::size_t>(grid.second) * resolution;
        return width <= LocalMapMaxImagePixels / height;
    }

    // min x/y/z followed by max x/y/z. Work in double before any integer cast.
    inline bool validLocalMapBounds(const std::array<double, 6>& bounds)
    {
        for (double value : bounds)
            if (!std::isfinite(value) || std::abs(value) > LocalMapMaxCoordinate)
                return false;
        return bounds[0] < bounds[3] && bounds[1] < bounds[4] && bounds[2] <= bounds[5];
    }

    inline std::optional<std::pair<int, int>> localMapGrid(
        const std::array<double, 6>& bounds, double tileSize)
    {
        if (!validLocalMapBounds(bounds) || !std::isfinite(tileSize) || tileSize <= 0.0)
            return std::nullopt;
        const double x = std::ceil((bounds[3] - bounds[0]) / tileSize);
        const double y = std::ceil((bounds[4] - bounds[1]) / tileSize);
        if (!std::isfinite(x) || !std::isfinite(y) || x < 1.0 || y < 1.0
            || x > LocalMapMaxAxisTiles || y > LocalMapMaxAxisTiles)
            return std::nullopt;
        const int columns = static_cast<int>(x);
        const int rows = static_cast<int>(y);
        if (static_cast<std::size_t>(columns) > LocalMapMaxTiles / static_cast<std::size_t>(rows))
            return std::nullopt;
        return std::pair{ columns, rows };
    }

    inline bool validLocalMapCoordinate(double value)
    {
        return std::isfinite(value) && std::abs(value) <= LocalMapMaxCoordinate;
    }
}

#endif
