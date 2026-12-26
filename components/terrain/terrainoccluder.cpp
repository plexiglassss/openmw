#include "terrainoccluder.hpp"
#include "storage.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

#include <osg/Array>

#include <components/debug/debuglog.hpp>

namespace Terrain
{
    TerrainOccluder::TerrainOccluder(Storage* storage, float cellWorldSize)
        : mStorage(storage)
        , mCellWorldSize(cellWorldSize)
    {
    }

    void TerrainOccluder::setWorldspace(ESM::RefId worldspace)
    {
        if (worldspace != mWorldspace)
            clearCache();
        mWorldspace = worldspace;
    }

    void TerrainOccluder::setLodLevel(int lod)
    {
        if (lod != mLodLevel)
            clearCache();
        mLodLevel = lod;
    }

    void TerrainOccluder::clearCache()
    {
        mCells.clear();
        mPositions.clear();
        mIndices.clear();
        mAssembledRadius = -1;
        mAssembledCells = 0;
    }

    bool TerrainOccluder::hasTerrainData() const
    {
        // Only exterior worldspaces have terrain
        return mEnabled.load(std::memory_order_relaxed) && !mWorldspace.empty();
    }

    bool TerrainOccluder::update(const osg::Vec3f& eyePoint, int radiusCells, unsigned int maxNewCells)
    {
        mLastBuiltCells = 0;
        mMissingCells = 0;
        if (!hasTerrainData())
            return false;

        // Determine camera cell
        const int cellX = static_cast<int>(std::floor(eyePoint.x() / mCellWorldSize));
        const int cellY = static_cast<int>(std::floor(eyePoint.y() / mCellWorldSize));
        const osg::Vec2i cellPos(cellX, cellY);
        const bool areaChanged = cellPos != mAssembledCellPos || radiusCells != mAssembledRadius;

        if (areaChanged)
        {
            // Keep a one-cell margin so walking back and forth over a border does not rebuild cells.
            const int keep = radiusCells + 1;
            for (auto it = mCells.begin(); it != mCells.end();)
            {
                if (std::abs(it->first.first - cellX) > keep || std::abs(it->first.second - cellY) > keep)
                    it = mCells.erase(it);
                else
                    ++it;
            }
        }

        // Build missing cells ring by ring from the camera cell outward.
        std::size_t available = 0;
        for (int ring = 0; ring <= radiusCells; ++ring)
        {
            for (int cy = cellY - ring; cy <= cellY + ring; ++cy)
            {
                for (int cx = cellX - ring; cx <= cellX + ring; ++cx)
                {
                    if (std::max(std::abs(cx - cellX), std::abs(cy - cellY)) != ring)
                        continue;
                    const CellKey key(cx, cy);
                    if (mCells.count(key))
                    {
                        ++available;
                        continue;
                    }
                    if (mLastBuiltCells >= maxNewCells)
                    {
                        ++mMissingCells;
                        continue;
                    }
                    // An empty result is cached too, so cells without land are not fetched again.
                    try
                    {
                        buildCell(cx, cy, mCells[key]);
                    }
                    catch (const std::exception& e)
                    {
                        // Unreadable land leaves this cell without an occluder or a shadow floor, which can only
                        // keep objects visible. It stays cached, so it is not read and reported every frame.
                        mCells[key] = CellMesh{};
                        Log(Debug::Warning) << "Occlusion culling: no terrain occluder for cell (" << cx << ", " << cy
                                            << "): " << e.what();
                    }
                    ++mLastBuiltCells;
                    ++available;
                }
            }
        }

        if (areaChanged || available != mAssembledCells)
        {
            mPositions.clear();
            mIndices.clear();
            for (int cy = cellY - radiusCells; cy <= cellY + radiusCells; ++cy)
            {
                for (int cx = cellX - radiusCells; cx <= cellX + radiusCells; ++cx)
                {
                    const auto found = mCells.find(CellKey(cx, cy));
                    if (found == mCells.end() || found->second.mPositions.empty())
                        continue;
                    const auto base = static_cast<unsigned int>(mPositions.size());
                    mPositions.insert(
                        mPositions.end(), found->second.mPositions.begin(), found->second.mPositions.end());
                    for (unsigned int index : found->second.mIndices)
                        mIndices.push_back(base + index);
                }
            }
            mAssembledCellPos = cellPos;
            mAssembledRadius = radiusCells;
            mAssembledCells = available;
        }

        return !mPositions.empty() && isAboveTerrain(eyePoint, CellKey(cellX, cellY));
    }

    bool TerrainOccluder::isAboveTerrain(const osg::Vec3f& eyePoint, const CellKey& key) const
    {
        const auto found = mCells.find(key);
        if (found == mCells.end() || found->second.mFullSide < 2)
            return false;
        const std::vector<float>& heights = found->second.mFullGrid;
        const int side = found->second.mFullSide;
        const float spacing = mCellWorldSize / static_cast<float>(side - 1);
        const float x = (eyePoint.x() - key.first * mCellWorldSize) / spacing;
        const float y = (eyePoint.y() - key.second * mCellWorldSize) / spacing;
        const int i = std::clamp(static_cast<int>(std::floor(x)), 0, side - 2);
        const int j = std::clamp(static_cast<int>(std::floor(y)), 0, side - 2);
        const float u = std::clamp(x - i, 0.f, 1.f);
        const float v = std::clamp(y - j, 0.f, 1.f);
        const auto at = [&](int di, int dj) { return heights[static_cast<std::size_t>(j + dj) * side + i + di]; };
        const float h00 = at(0, 0), h10 = at(1, 0), h01 = at(0, 1), h11 = at(1, 1);
        // The quad may be split along either diagonal; the higher surface is the cautious one.
        const float first = u >= v ? h00 + u * (h10 - h00) + v * (h11 - h10) : h00 + v * (h01 - h00) + u * (h11 - h01);
        const float second = u + v <= 1.f ? h00 + u * (h10 - h00) + v * (h01 - h00)
                                          : h11 + (1.f - u) * (h01 - h11) + (1.f - v) * (h10 - h11);
        return eyePoint.z() >= std::max(first, second);
    }

    bool TerrainOccluder::getMinHeight(float minX, float minY, float maxX, float maxY, float& out) const
    {
        if (!(minX <= maxX && minY <= maxY) || !std::isfinite(minX) || !std::isfinite(maxX) || !std::isfinite(minY)
            || !std::isfinite(maxY))
            return false;
        const int cellMinX = static_cast<int>(std::floor(minX / mCellWorldSize));
        const int cellMaxX = static_cast<int>(std::floor(maxX / mCellWorldSize));
        const int cellMinY = static_cast<int>(std::floor(minY / mCellWorldSize));
        const int cellMaxY = static_cast<int>(std::floor(maxY / mCellWorldSize));
        constexpr int maxCellsPerSide = 4;
        if (cellMaxX - cellMinX >= maxCellsPerSide || cellMaxY - cellMinY >= maxCellsPerSide)
            return false;

        float lowest = std::numeric_limits<float>::max();
        for (int cy = cellMinY; cy <= cellMaxY; ++cy)
        {
            for (int cx = cellMinX; cx <= cellMaxX; ++cx)
            {
                const auto found = mCells.find(CellKey(cx, cy));
                if (found == mCells.end() || found->second.mSide < 2)
                    return false;
                const CellMesh& cell = found->second;
                // Every grid vertex of a quad the rectangle overlaps: the mesh, and so the real terrain above it,
                // is nowhere in that quad lower than its lowest corner.
                const auto index = [&](float coord, float origin, bool upper) {
                    const float t = (coord - origin) / cell.mSpacing;
                    const float rounded = upper ? std::ceil(t) : std::floor(t);
                    return static_cast<int>(std::clamp(rounded, 0.f, static_cast<float>(cell.mSide - 1)));
                };
                const int i0 = index(minX, cell.mOrigin.x(), false);
                const int i1 = index(maxX, cell.mOrigin.x(), true);
                const int j0 = index(minY, cell.mOrigin.y(), false);
                const int j1 = index(maxY, cell.mOrigin.y(), true);
                for (int j = j0; j <= j1; ++j)
                    for (int i = i0; i <= i1; ++i)
                        lowest = std::min(lowest, cell.mGrid[static_cast<std::size_t>(j) * cell.mSide + i]);
            }
        }
        if (lowest == std::numeric_limits<float>::max())
            return false;
        out = lowest;
        return true;
    }

    void TerrainOccluder::buildCell(int cx, int cy, CellMesh& out)
    {
        out.mPositions.clear();
        out.mIndices.clear();
        out.mGrid.clear();
        out.mSide = 0;
        out.mFullGrid.clear();
        out.mFullSide = 0;

        // Missing LAND may produce synthetic default-height vertices which are not rendered.
        if (!mStorage->hasData(ESM::ExteriorCellLocation(cx, cy, mWorldspace)))
            return;

        // Generate a conservative coarse terrain mesh for this cell.
        // We fetch full-resolution heights (LOD 0) and min-pool them to the coarse grid,
        // ensuring the occluder is always at or below the actual terrain surface. That also holds for terrain drawn
        // at a reduced vertex LOD, as long as mLodLevel is no finer than the LOD drawn (see setLodLevel).
        // This prevents false occlusion in valleys and rapid elevation changes.
        const int step = 1 << mLodLevel;
        osg::Vec2f center(cx + 0.5f, cy + 0.5f);

        // Get full-resolution heights
        osg::ref_ptr<osg::Vec3Array> fullRes(new osg::Vec3Array);
        osg::ref_ptr<osg::Vec3Array> normals(new osg::Vec3Array);
        osg::ref_ptr<osg::Vec4ubArray> colors(new osg::Vec4ubArray);
        colors->setNormalize(true);

        mStorage->fillVertexBuffers(0, 1.0f, center, mWorldspace, *fullRes, *normals, *colors);

        if (fullRes->empty())
            return;

        int fullPerSide = static_cast<int>(std::sqrt(static_cast<float>(fullRes->size())));
        if (fullPerSide < 2)
            return;

        // Full-resolution heights by position, x fastest, for isAboveTerrain().
        {
            const float spacing = mCellWorldSize / static_cast<float>(fullPerSide - 1);
            out.mFullGrid.assign(
                static_cast<std::size_t>(fullPerSide) * fullPerSide, std::numeric_limits<float>::max());
            for (const osg::Vec3f& p : *fullRes)
            {
                const long i = std::lround((p.x() + 0.5f * mCellWorldSize) / spacing);
                const long j = std::lround((p.y() + 0.5f * mCellWorldSize) / spacing);
                if (i >= 0 && j >= 0 && i < fullPerSide && j < fullPerSide)
                    out.mFullGrid[static_cast<std::size_t>(j) * fullPerSide + static_cast<std::size_t>(i)] = p.z();
            }
            out.mFullSide = fullPerSide;
        }

        int coarsePerSide = (fullPerSide - 1) / step + 1;
        if (coarsePerSide < 2)
            return;

        // Pass 1: compute min height for each coarse quad
        int numQuads = (coarsePerSide - 1) * (coarsePerSide - 1);
        mQuadMins.resize(numQuads);
        for (int qj = 0; qj < coarsePerSide - 1; ++qj)
        {
            for (int qi = 0; qi < coarsePerSide - 1; ++qi)
            {
                int startI = qi * step;
                int startJ = qj * step;
                int endI = std::min((qi + 1) * step, fullPerSide - 1);
                int endJ = std::min((qj + 1) * step, fullPerSide - 1);

                float minH = std::numeric_limits<float>::max();
                for (int fj = startJ; fj <= endJ; ++fj)
                    for (int fi = startI; fi <= endI; ++fi)
                        minH = std::min(minH, (*fullRes)[fj * fullPerSide + fi].z());

                mQuadMins[qj * (coarsePerSide - 1) + qi] = minH;
            }
        }

        // Pass 2: each coarse vertex gets the min height of its surrounding quads
        osg::Vec3f worldOffset(center.x() * mCellWorldSize, center.y() * mCellWorldSize, 0.0f);
        out.mPositions.reserve(static_cast<std::size_t>(coarsePerSide) * coarsePerSide);

        for (int cj = 0; cj < coarsePerSide; ++cj)
        {
            for (int ci = 0; ci < coarsePerSide; ++ci)
            {
                float minH = std::numeric_limits<float>::max();
                // A vertex touches up to 4 quads
                for (int dj = -1; dj <= 0; ++dj)
                {
                    for (int di = -1; di <= 0; ++di)
                    {
                        int qi = ci + di;
                        int qj = cj + dj;
                        if (qi >= 0 && qi < coarsePerSide - 1 && qj >= 0 && qj < coarsePerSide - 1)
                            minH = std::min(minH, mQuadMins[qj * (coarsePerSide - 1) + qi]);
                    }
                }

                osg::Vec3f pos = (*fullRes)[(cj * step) * fullPerSide + (ci * step)];
                pos.z() = minH;
                out.mPositions.push_back(pos + worldOffset);
            }
        }

        // Shadow floor queries need the heights by position. The vertices form a regular square grid; index them
        // by their own coordinates so this does not depend on the storage's vertex order.
        {
            osg::Vec2f origin(std::numeric_limits<float>::max(), std::numeric_limits<float>::max());
            osg::Vec2f extent(std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest());
            for (const osg::Vec3f& p : out.mPositions)
            {
                origin.x() = std::min(origin.x(), p.x());
                origin.y() = std::min(origin.y(), p.y());
                extent.x() = std::max(extent.x(), p.x());
                extent.y() = std::max(extent.y(), p.y());
            }
            const float spacing = (extent.x() - origin.x()) / static_cast<float>(coarsePerSide - 1);
            if (spacing > 0.f && std::isfinite(spacing))
            {
                out.mGrid.assign(
                    static_cast<std::size_t>(coarsePerSide) * coarsePerSide, std::numeric_limits<float>::max());
                bool complete = true;
                for (const osg::Vec3f& p : out.mPositions)
                {
                    const long i = std::lround((p.x() - origin.x()) / spacing);
                    const long j = std::lround((p.y() - origin.y()) / spacing);
                    if (i < 0 || j < 0 || i >= coarsePerSide || j >= coarsePerSide)
                    {
                        complete = false;
                        break;
                    }
                    float& h = out.mGrid[static_cast<std::size_t>(j) * coarsePerSide + static_cast<std::size_t>(i)];
                    h = std::min(h, p.z());
                }
                for (float h : out.mGrid)
                    complete = complete && h != std::numeric_limits<float>::max();
                if (complete)
                {
                    out.mSide = coarsePerSide;
                    out.mOrigin = origin;
                    out.mSpacing = spacing;
                }
                else
                    out.mGrid.clear(); // Not a regular grid: no floor queries for this cell
            }
        }

        // Generate triangle indices for the coarse grid
        out.mIndices.reserve(static_cast<std::size_t>(numQuads) * 6);
        for (int row = 0; row < coarsePerSide - 1; ++row)
        {
            for (int col = 0; col < coarsePerSide - 1; ++col)
            {
                unsigned int tl = row * coarsePerSide + col;
                unsigned int tr = tl + 1;
                unsigned int bl = tl + coarsePerSide;
                unsigned int br = bl + 1;

                out.mIndices.push_back(tl);
                out.mIndices.push_back(bl);
                out.mIndices.push_back(tr);

                out.mIndices.push_back(tr);
                out.mIndices.push_back(bl);
                out.mIndices.push_back(br);
            }
        }
    }
}
