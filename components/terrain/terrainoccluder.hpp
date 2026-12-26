#ifndef OPENMW_COMPONENTS_TERRAIN_TERRAINOCCLUDER_H
#define OPENMW_COMPONENTS_TERRAIN_TERRAINOCCLUDER_H

#include <atomic>
#include <map>
#include <utility>

#include <osg/Vec2f>
#include <osg/Vec2i>
#include <osg/Vec3f>

#include <components/esm/refid.hpp>

#include <vector>

namespace Terrain
{
    class Storage;

    /// Generates conservative terrain geometry for software occlusion rasterization.
    /// Fetches full-resolution heights and min-pools them to a coarse grid, ensuring
    /// the occluder mesh is always at or below the actual terrain surface.
    class TerrainOccluder
    {
    public:
        TerrainOccluder(Storage* storage, float cellWorldSize);

        void setWorldspace(ESM::RefId worldspace);
        void setEnabled(bool enabled) { mEnabled.store(enabled, std::memory_order_relaxed); }
        /// Every 2^lod-th vertex is kept, so at most 6 (one quad per cell). For the mesh to stay at or below the
        /// terrain on screen, this must be at least the coarsest vertex LOD drawn within the occluder's radius.
        void setLodLevel(int lod);

        /// Update the occluder geometry for terrain cells around the camera and return whether it can be used: not
        /// when no cell is available, nor when the eye is below the terrain, which is drawn one-sided and so hides
        /// nothing from there.
        /// Each cell's mesh is world-space and cached on its own. At most maxNewCells missing cells are built
        /// per call, nearest to the camera first, so crossing a cell border never rebuilds the whole area in
        /// one frame. A cell that is not built yet is simply absent, which can only leave objects visible.
        /// @param eyePoint Camera position in world space
        /// @param radiusCells Radius in cells to include
        bool update(const osg::Vec3f& eyePoint, int radiusCells, unsigned int maxNewCells);

        /// The world-space mesh assembled by the last update(); valid until the next update().
        const std::vector<osg::Vec3f>& getPositions() const { return mPositions; }
        const std::vector<unsigned int>& getIndices() const { return mIndices; }

        /// Cells built by the last update() call; for diagnostics.
        unsigned int getLastBuiltCells() const { return mLastBuiltCells; }
        /// Cells of the requested area that are still missing after the last update().
        unsigned int getMissingCells() const { return mMissingCells; }

        bool hasTerrainData() const;

        /// Lowest occluder-mesh height over a world-space XY rectangle, from the cached cells. The mesh is at or
        /// below the real terrain, so the real terrain in the rectangle is at least this high. Returns false if the
        /// rectangle touches a cell that is not built; a built cell without land data counts at the default land
        /// height, as drawn. Same thread as update(), outside its jobs.
        bool getMinHeight(float minX, float minY, float maxX, float maxY, float& out) const;

    private:
        struct CellMesh
        {
            std::vector<osg::Vec3f> mPositions;
            std::vector<unsigned int> mIndices; // Relative to this cell's positions
            // The same heights on a regular grid, x fastest: mGrid[j * mSide + i] is at mOrigin + (i, j) * mSpacing.
            std::vector<float> mGrid;
            int mSide = 0;
            osg::Vec2f mOrigin;
            float mSpacing = 0.f;
            // Full-resolution heights, in the same order, over the whole cell.
            std::vector<float> mFullGrid;
            int mFullSide = 0;
        };
        using CellKey = std::pair<int, int>;

        /// False too if the eye's cell could not be read.
        bool isAboveTerrain(const osg::Vec3f& eyePoint, const CellKey& key) const;

        void buildCell(int cellX, int cellY, CellMesh& out);
        void clearCache();

        Storage* mStorage;
        ESM::RefId mWorldspace;
        std::atomic_bool mEnabled{ false };
        float mCellWorldSize;
        int mLodLevel = 3;

        std::map<CellKey, CellMesh> mCells;

        // The assembled mesh and the area and cell count it was assembled from
        std::vector<osg::Vec3f> mPositions;
        std::vector<unsigned int> mIndices;
        osg::Vec2i mAssembledCellPos;
        int mAssembledRadius = -1;
        std::size_t mAssembledCells = 0;

        unsigned int mLastBuiltCells = 0;
        unsigned int mMissingCells = 0;

        // Scratch buffer for min-height pooling (reused across cells)
        std::vector<float> mQuadMins;
    };
}

#endif
