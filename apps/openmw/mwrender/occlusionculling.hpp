#ifndef OPENMW_MWRENDER_OCCLUSIONCULLING_H
#define OPENMW_MWRENDER_OCCLUSIONCULLING_H

#include <osg/BoundingBox>
#include <osg/BoundingSphere>
#include <osg/Camera>
#include <osg/CullingSet>
#include <osg/Image>
#include <osg/Matrixd>
#include <osg/Quat>
#include <osg/Texture2D>
#include <osg/Vec3f>
#include <osg/observer_ptr>
#include <osg/ref_ptr>

#include <cstdint>
#include <unordered_map>
#include <vector>

#include <components/sceneutil/nodecallback.hpp>

namespace osgUtil
{
    class CullVisitor;
}

namespace osg
{
    class Group;
    class Node;
}

namespace SceneUtil
{
    class OcclusionCuller;
    class OcclusionPlaneSet;
    class PositionAttitudeTransform;
    enum class PlaneOccluderSource;
}

namespace Terrain
{
    class TerrainOccluder;
}

namespace MWRender
{
    class Objects;

    /// A paged static merged into its chunk's batched geometry. Optimization removes its own
    /// transform node, so these values are kept from chunk build time.
    struct MergedPlaneInstance
    {
        osg::Matrixd mLocalToChunk;
        osg::BoundingSphere mBound; // In chunk coordinates.
        osg::Quat mAttitude;
        float mScale = 1.f;
    };

    class EarlyPlaneCollector
    {
    public:
        void begin(osgUtil::CullVisitor& cv);
        bool validMask(const osg::Node& node) const;
        bool inView(const osg::Node& node, const osg::Vec3f& offset = {});
        void add(const osg::Group& group, const SceneUtil::PositionAttitudeTransform& source,
            const SceneUtil::OcclusionPlaneSet& planes, const osg::Node* pageWrapper = nullptr,
            const osg::Vec3f& offset = {});
        void addMerged(const osg::Group& group, const MergedPlaneInstance& source,
            const SceneUtil::OcclusionPlaneSet& planes, const osg::Node* pageWrapper, const osg::Vec3f& offset);
        void seed(SceneUtil::OcclusionCuller& culler, SceneUtil::PlaneOccluderSource source);

    private:
        bool boundInView(const osg::BoundingSphere& bound);
        // Larger for sources that cover more of the screen from this view.
        double score(const SceneUtil::OcclusionPlaneSet& planes, const osg::Quat& attitude,
            const osg::Vec3f& worldCenter, double scale) const;

        struct Candidate
        {
            const osg::Group* mGroup;
            // Exactly one source is set. mKey identifies either one in early-owner records.
            const SceneUtil::PositionAttitudeTransform* mSource;
            const MergedPlaneInstance* mMerged;
            const void* mKey;
            const SceneUtil::OcclusionPlaneSet* mPlanes;
            const osg::Node* mPageWrapper;
            osg::Vec3f mOffset;
            double mScore;
        };

        // Result of hasOnlyDayNightOcclusionUpdates for a live source. A static's subtree is built when the
        // object loads, so the walk is repeated only when the node is gone, its count of updating children
        // changed, or the entry is older than its revalidation interval.
        struct DayNightCheck
        {
            osg::observer_ptr<const osg::Node> mNode;
            unsigned int mUpdateChildren = 0;
            unsigned int mCheckedFrame = 0;
            unsigned int mUsedFrame = 0;
            bool mSafe = false;
        };
        bool hasOnlyDayNightUpdates(const osg::Node& source, bool& cached);

        const osgUtil::CullVisitor* mVisitor = nullptr;
        osg::CullingSet mCullingSet;
        std::vector<Candidate> mCandidates;
        std::unordered_map<const osg::Node*, DayNightCheck> mDayNightChecks;
        unsigned int mDayNightSweepFrame = 0;
    };

    /// Installed on the SceneRoot (LightManager). At the start of each main-camera cull,
    /// rasterizes terrain into the software occlusion buffer. Skips RTT cameras (shadows,
    /// water reflection) and interiors (no terrain data).
    class SceneOcclusionCallback
        : public SceneUtil::NodeCallback<SceneOcclusionCallback, osg::Node*, osgUtil::CullVisitor*>
    {
    public:
        SceneOcclusionCallback(SceneUtil::OcclusionCuller* culler, Terrain::TerrainOccluder* occluder, int radiusCells,
            bool enableTerrainOccluder, bool enableDebugOverlay, bool enableDiagnostics,
            const Objects* earlyPlaneObjects, bool mayPagePlanes, bool shadowCasterCulling);

        void operator()(osg::Node* node, osgUtil::CullVisitor* cv);

    private:
        void setupDebugOverlay();
        void updateDebugOverlay(osgUtil::CullVisitor* cv);

        osg::ref_ptr<SceneUtil::OcclusionCuller> mCuller;
        Terrain::TerrainOccluder* mTerrainOccluder;
        int mRadiusCells;
        bool mEnableTerrainOccluder;
        bool mEnableDebugOverlay;
        bool mEnableDiagnostics;
        bool mShadowCasterCulling; // Setting on; terrain shadows are checked every frame
        unsigned int mLastFrameNumber = 0;
        unsigned int mDiagnosticFrameCount = 0;
        bool mHasReportedActivation = false;
        bool mHasReportedFrameSummary = false;
        bool mHasReportedNoTerrain = false;
        bool mHasReportedUnavailable = false;
        std::uint64_t mTerrainBuildNanoseconds = 0;
        bool mHasProcessedFrame = false;
        const Objects* mEarlyPlaneObjects;
        bool mMayPagePlanes;
        EarlyPlaneCollector mEarlyPlaneCollector;

        // Terrain occluder cells built since the last diagnostic frame summary
        unsigned int mTerrainCellsBuilt = 0;

        // Debug overlay
        osg::ref_ptr<osg::Camera> mDebugCamera;
        osg::ref_ptr<osg::Image> mDebugImage;
        osg::ref_ptr<osg::Texture2D> mDebugTexture;
        std::vector<float> mDepthPixels;
    };

    /// Installed on each Cell Root group. Live statics with plane sets are rasterized first, then every child is
    /// tested against the buffer. Actors, exempt nodes (see Objects), early sources, invalid bounds and very large
    /// objects are drawn without a test.
    class CellOcclusionCallback
        : public SceneUtil::NodeCallback<CellOcclusionCallback, osg::Group*, osgUtil::CullVisitor*>
    {
    public:
        explicit CellOcclusionCallback(SceneUtil::OcclusionCuller* culler);

        void operator()(osg::Group* node, osgUtil::CullVisitor* cv);

    private:
        osg::ref_ptr<SceneUtil::OcclusionCuller> mCuller;
        // Per-child flags for the cell being culled; reused between calls to avoid an allocation per cell.
        std::vector<std::uint8_t> mChildFlags;
    };
}

#endif
