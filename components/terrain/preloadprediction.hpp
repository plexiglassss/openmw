#ifndef OPENMW_COMPONENTS_TERRAIN_PRELOADPREDICTION_H
#define OPENMW_COMPONENTS_TERRAIN_PRELOADPREDICTION_H

#include <algorithm>
#include <cmath>

namespace Terrain
{
    // More than a third of a cell of predicted travel. Restrict extra work
    // to the leading row(s) of an already requested border, never a corridor.
    inline bool isLeadingBorder(int dx, int dy, int edge, float x, float y, float cellSize)
    {
        if (edge <= 0 || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(cellSize) || cellSize <= 0)
            return false;
        const float lead = std::max(std::abs(x), std::abs(y));
        if (lead < cellSize * 0.35f || lead > cellSize)
            return false;
        const int sx = std::abs(x) >= lead * 0.35f ? (x > 0 ? 1 : -1) : 0;
        const int sy = std::abs(y) >= lead * 0.35f ? (y > 0 ? 1 : -1) : 0;
        return ((sx != 0 && dx == sx * edge) || (sy != 0 && dy == sy * edge))
            && dx >= sx - (edge - 1) && dx <= sx + (edge - 1)
            && dy >= sy - (edge - 1) && dy <= sy + (edge - 1);
    }

    struct PreloadPrediction
    {
        float mX = 0;
        float mY = 0;
        double mInterval = 0.25;
    };

    // Limit the projected distance, not the speed. A fast continuous movement
    // still prepares the next grid; a real discontinuity never sweeps a corridor.
    inline PreloadPrediction predictPreload(float dx, float dy, double dt, double lead, float cellSize)
    {
        if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dt) || !std::isfinite(lead)
            || !std::isfinite(cellSize) || dt <= 1e-6 || dt > 0.5 || lead < 0 || cellSize <= 0)
            return {};
        const double distance = std::max(std::abs(dx), std::abs(dy));
        if (distance == 0 || distance > cellSize)
            return {};
        const double speed = distance / dt;
        const double scale = std::min(std::min(lead, 4.0) / dt, double(cellSize) / distance);
        return { static_cast<float>(dx * scale), static_cast<float>(dy * scale),
            std::clamp(cellSize / (speed * 8.0), 0.025, 0.25) };
    }
}

#endif
