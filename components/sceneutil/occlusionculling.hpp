#ifndef OPENMW_COMPONENTS_SCENEUTIL_OCCLUSIONCULLING_H
#define OPENMW_COMPONENTS_SCENEUTIL_OCCLUSIONCULLING_H

#include <osg/BoundingBox>
#include <osg/Matrixd>
#include <osg/Referenced>
#include <osg/Vec3f>

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class MaskedOcclusionCulling;

namespace osg
{
    class Node;
    class NodeVisitor;
}

namespace SceneUtil
{
    /// Clock for the occlusion diagnostics timers. A timer that is not sampling keeps no start time.
    using OcclusionClock = std::chrono::steady_clock;

    inline OcclusionClock::time_point startOcclusionTimer(bool enabled)
    {
        return enabled ? OcclusionClock::now() : OcclusionClock::time_point{};
    }

    inline std::uint64_t elapsedNanoseconds(OcclusionClock::time_point start)
    {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(OcclusionClock::now() - start).count());
    }

    class OcclusionPlaneSet;

    enum class OcclusionTestType
    {
        CellBounds,
        LiveObjectBounds
    };

    enum class PlaneOccluderSource
    {
        LiveStatic,
        PagedStatic
    };

    struct PlaneRasterRejections
    {
        unsigned int mDepthClipOrNonfinite = 0;
        unsigned int mDegenerateOrFacing = 0;
        unsigned int mSecondTriangleWinding = 0;
        unsigned int mFootprint = 0;
    };

    struct PlaneRasterBudgetStatus
    {
        bool mSharedAttemptsReached;
        bool mSharedSubmissionsReached;
        bool mPagedAttemptsReached;
        bool mPagedSubmissionsReached;
    };

    struct PagedChunkOcclusionStats
    {
        unsigned int mVisited = 0;
        unsigned int mBoundsTested = 0;
        unsigned int mRectQueries = 0;
        unsigned int mRejected = 0;
        std::uint64_t mDecisionNanoseconds = 0;
    };

    struct EarlyPlaneStats
    {
        unsigned int mCandidates = 0;
        unsigned int mShortlisted = 0;
        unsigned int mAttempts = 0;
        unsigned int mSubmissions = 0;
        unsigned int mContributingSources = 0;
        unsigned int mDuplicateSkips = 0;
        unsigned int mOwnTargetBypasses = 0;
        unsigned int mOwnAggregateBypasses = 0;
        std::uint64_t mSelectionNanoseconds = 0;
    };

    struct SupplementalMeshStats
    {
        unsigned int mSourceAttempts = 0;
        unsigned int mTriangleAttempts = 0;
        unsigned int mTrianglesSubmitted = 0;
        unsigned int mContributingSources = 0;
        std::uint64_t mWorkNanoseconds = 0;
    };

    struct OcclusionCullingFrameStats
    {
        unsigned int mCellTests = 0;
        unsigned int mCellRejected = 0;
        unsigned int mLiveObjectTests = 0;
        unsigned int mLiveObjectsRejected = 0;
        unsigned int mRectQueries = 0;
        unsigned int mTerrainTrianglesSubmitted = 0;
        unsigned int mTerrainSubmissionsNotViewCulled = 0;
        unsigned int mPlaneSources = 0;
        unsigned int mPlaneAttempts = 0;
        unsigned int mPlaneSubmissions = 0;
        unsigned int mPlaneSubmissionsNotViewCulled = 0;
        unsigned int mPagedPlaneSources = 0;
        unsigned int mPagedPlaneAttempts = 0;
        unsigned int mPagedPlaneSubmissions = 0;
        PlaneRasterRejections mLivePlaneRejections;
        PlaneRasterRejections mPagedPlaneRejections;
        PagedChunkOcclusionStats mActivePagedChunks;
        PagedChunkOcclusionStats mDistantPagedChunks;
        EarlyPlaneStats mEarlyLivePlanes;
        EarlyPlaneStats mEarlyPagedPlanes;
        SupplementalMeshStats mLiveSupplementalMeshes;
        SupplementalMeshStats mPagedSupplementalMeshes;
        unsigned int mEarlyPagedAttemptsReserved = 0;
        unsigned int mEarlyPagedSubmissionsReserved = 0;
        unsigned int mEarlyPagePlanesBeforeFirstTarget = 0;
        unsigned int mEarlyPageSourcesBeforeFirstTarget = 0;
        bool mEarlyPageViewReady = false;
        bool mEarlyFirstPageTargetReached = false;
        std::uint64_t mPlaneWorkNanoseconds = 0;
        std::uint64_t mOcclusionWorkNanoseconds = 0;
        // Async terrain (worker thread). Worker times are measured on the worker; wait and merge on the cull thread.
        bool mAsyncTerrainJob = false;
        bool mAsyncTerrainFailed = false;
        std::uint64_t mAsyncTerrainSourceNanoseconds = 0;
        std::uint64_t mAsyncTerrainRasterNanoseconds = 0;
        std::uint64_t mAsyncTerrainWaitNanoseconds = 0;
        std::uint64_t mAsyncTerrainMergeNanoseconds = 0;
    };

    /// Shadow caster culling after Bittner et al., "Shadow Caster Culling for Efficient Shadow Mapping" (2011), in
    /// camera space only: a caster is skippable when its bounds swept along the sunlight down to the lowest terrain
    /// beneath the sweep are hidden in the main view's occlusion buffer. Such casters are skipped when "occlusion
    /// culling shadow casters" is on; diagnostics sample frames count them either way.
    struct ShadowCasterCounts
    {
        unsigned int mVisits = 0; // In a shadow map's frustum (counted once per map)
        unsigned int mCameraHidden = 0; // The caster's own bounds are occluded or off screen
        unsigned int mHiddenGround = 0; // Swept down to the terrain floor, hidden
        unsigned int mNoFloor = 0; // Camera-hidden, but the terrain under the sweep is not known
        unsigned int mUntestable = 0; // Low sun, too long, or crossing the near plane
        std::uint64_t mGroundSkipNanoseconds = 0; // Traversal time of visits the ground rule would skip
    };

    struct ShadowCasterMeasureStats
    {
        bool mSampled = false; // A sample frame left a complete buffer; zero passes then means none were drawn
        bool mSkipping = false; // Shadow caster culling was on: ground-rule visits were skipped, not traversed
        unsigned int mPasses = 0;
        unsigned int mRejectedPasses = 0; // Shadow camera not looking along the sunlight; nothing tested
        std::uint64_t mPassNanoseconds = 0; // Whole shadow-map scene traversals, measurement included
        std::uint64_t mTestNanoseconds = 0; // Caster tests, once per caster per frame
        unsigned int mTestedCasters = 0; // Distinct casters tested this frame
        double mGroundSweepSum = 0.0; // Sum of ground-rule sweep lengths that could be tested
        unsigned int mGroundSweeps = 0;
        float mMinLightAgreement = 1.f; // Smallest dot of sun travel direction and shadow camera direction
        ShadowCasterCounts mLive;
        ShadowCasterCounts mPaged;
    };

    enum class ShadowCasterResult
    {
        Untestable,
        NoFloor,
        Visible,
        Offscreen,
        Occluded,
    };

    /// What a shadow caster's test decided; the same for every shadow map of a frame.
    struct ShadowCasterVerdict
    {
        bool mGroundSkip = false;
        bool skippable() const { return mGroundSkip; }
    };

    /// Wraps Intel's Masked Software Occlusion Culling library.
    /// Provides a CPU-based hierarchical depth buffer for occlusion testing during cull traversal.
    class OcclusionCuller : public osg::Referenced
    {
    public:
        OcclusionCuller(unsigned int bufferWidth, unsigned int bufferHeight);
        ~OcclusionCuller();

        /// Call at the start of each frame's cull traversal.
        /// Clears the depth buffer and stores the view-projection matrix.
        void beginFrame(const osg::Matrixd& viewMatrix, const osg::Matrixd& projectionMatrix,
            const osg::NodeVisitor* visitor = nullptr);
        /// Disable tests after the main-camera scene traversal to protect later passes.
        void endFrame();

        /// Rasterize world-space triangles as occluders into the depth buffer.
        void rasterizeOccluder(const std::vector<osg::Vec3f>& worldPositions, const std::vector<unsigned int>& indices);

        /// Produces the terrain occluder mesh. Called on the worker thread; it must touch only data the worker owns
        /// for the duration of the job.
        using TerrainMeshSource
            = std::function<bool(const std::vector<osg::Vec3f>*& positions, const std::vector<unsigned int>*& indices)>;

        /// Create the terrain worker thread and its separate depth buffer. Call once during setup, before any
        /// frame. Returns false, leaving terrain rasterization on the cull thread, if either cannot be created.
        bool enableAsyncTerrain();
        bool asyncTerrainEnabled() const { return mAsync != nullptr; }

        /// Start rasterizing this frame's terrain occluder on the worker, into the worker's own buffer, using the
        /// view-projection and near clip of the current frame. The main buffer is not touched by the worker.
        /// The job is merged into the main buffer before the first test or depth read of the frame, and at the
        /// latest by endFrame(). Returns false if no job was started.
        bool beginAsyncTerrain(TerrainMeshSource source);
        /// Wait for the worker's job, if any, and merge its buffer into the main buffer.
        void finishAsyncTerrain() const;

        bool rasterizePlaneOccluders(const OcclusionPlaneSet& planes, const osg::Matrixd& localToWorld,
            PlaneOccluderSource source = PlaneOccluderSource::LiveStatic, bool early = false);
        void rasterizeSupplementalMesh(
            const OcclusionPlaneSet& planes, const osg::Matrixd& localToWorld, PlaneOccluderSource source);
        void setPlaneOccludersEnabled(bool enabled) { mPlaneOccludersEnabled = enabled; }
        void setEarlyPlanesEnabled(bool enabled) { mEarlyPlanesEnabled = enabled; }
        void setSupplementalMeshesEnabled(bool enabled) { mSupplementalMeshesEnabled = enabled; }
        bool supplementalMeshesEnabled() const { return mSupplementalMeshesEnabled; }
        bool isEarlyPlaneFrame(const osg::NodeVisitor* visitor) const;
        void reserveEarlyPageCapacity();
        bool canRasterizeEarlyPlanes(PlaneOccluderSource source) const;
        // A source is identified by its transform node, or by a stable token for a merged paged instance.
        void recordEarlyPlaneOwner(const osg::Node* group, const void* source, const osg::Node* pageWrapper);
        bool isEarlyPlaneOwner(
            const osg::Node* group, const void* source, const osg::Node* pageWrapper = nullptr) const;
        EarlyPlaneStats& getEarlyPlaneStats(PlaneOccluderSource source);
        bool isTimingEnabled() const { return mTimingEnabled; }
        void recordReadyEarlyPageView() { mFrameStats.mEarlyPageViewReady = true; }
        void setWireframe(bool wireframe) { mWireframe = wireframe; }
        bool canRasterizePlanes(PlaneOccluderSource source = PlaneOccluderSource::LiveStatic) const;
        PlaneRasterBudgetStatus getPlaneRasterBudgetStatus() const;

        /// Test if a world-space AABB is visible (not fully occluded).
        /// Returns true if the box may be visible, false if definitely occluded.
        bool testVisibleAABB(
            const osg::BoundingBox& worldBB, OcclusionTestType testType = OcclusionTestType::LiveObjectBounds) const;

        /// Shadow caster tests. The main frame's buffer and view-projection
        /// stay intact after endFrame() until the next beginFrame(), so the main view's shadow passes, which OSG
        /// culls right after the main view in the same frame, are tested against the complete buffer.
        /// Direction the sunlight travels, in world space. Update thread, before cull.
        void setShadowLightDirection(const osg::Vec3f& travel);
        /// Lowest terrain height over a world XY rectangle (minX, minY, maxX, maxY); false if unknown. Called on
        /// the cull thread during shadow passes only, when the terrain occluder is not in a worker job.
        using ShadowFloorQuery = std::function<bool(float, float, float, float, float&)>;
        void setShadowFloorQuery(ShadowFloorQuery query) { mShadowFloorQuery = std::move(query); }
        /// Widening of every floor query, in world units: the vertex spacing of the coarsest terrain drawn in range.
        void setShadowFloorPadding(float padding) { mShadowFloorPadding = padding > 0.f ? padding : 0.f; }
        /// Skip ground-rule casters in the main view's shadow maps. Set by the scene callback at the start of each
        /// frame, before endFrame(); the caller checks the settings the rule depends on (terrain shadows).
        void setShadowCasterCullingEnabled(bool enabled) { mShadowCasterCulling = enabled; }
        bool shadowCasterCullingEnabled() const { return mShadowCasterCulling; }
        /// Called by the scene callback at the start of each frame: archives the previous frame's counts.
        void archiveShadowMeasure();
        /// Called by the scene callback around one main-view shadow-map traversal. False when no complete buffer
        /// is available this frame or the shadow camera does not look along the sunlight.
        bool beginShadowPass(const osg::Vec3f& shadowCameraDirection);
        void endShadowPass(std::uint64_t passNanoseconds);
        bool shadowPassActive() const { return mShadowPassActive; }
        /// This frame is a diagnostics sample: count visits and time the passes, tests and skippable visits.
        bool shadowSampling() const { return mShadowSampling; }
        /// Returns a caster's verdict, tested once per caster per frame; counts the visit on sample frames.
        ShadowCasterVerdict testShadowCaster(const osg::Node* caster, const osg::BoundingBox& worldBB, bool paged);
        /// Whether this visit is skipped: shadow caster culling is on and the ground rule hides the caster.
        bool skipShadowCaster(const ShadowCasterVerdict& verdict) const
        {
            return mShadowCasterCulling && mShadowPassActive && verdict.mGroundSkip;
        }
        /// Adds the traversal time of a visit whose verdict says it could be skipped.
        void addShadowSkipTime(const ShadowCasterVerdict& verdict, bool paged, std::uint64_t nanoseconds);
        const ShadowCasterMeasureStats& getLastShadowMeasure() const { return mLastShadowMeasure; }

        void setPagedChunkTestsEnabled(bool enabled) { mPagedChunkTestsEnabled = enabled; }
        bool pagedChunkTestsEnabled() const { return mPagedChunkTestsEnabled; }
        void setCameraNearClipEnabled(bool enabled) { mCameraNearClipEnabled = enabled; }
        bool usesCameraNearClip() const { return mCameraNearClipEnabled || mPagedChunkTestsEnabled; }
        bool canTestPagedChunk(const osg::NodeVisitor* visitor) const
        {
            return mFrameActive && !mWireframe && visitor && mPagedChunkVisitor == visitor;
        }
        PagedChunkOcclusionStats* getPagedChunkSample(bool activeGrid)
        {
            if (!mTimingEnabled || !mDiagnosticsEnabled)
                return nullptr;
            return activeGrid ? &mFrameStats.mActivePagedChunks : &mFrameStats.mDistantPagedChunks;
        }
        bool testVisiblePagedChunk(const osg::BoundingBox& worldBB, PagedChunkOcclusionStats* sample) const;

        /// False in builds without Intel Masked Occlusion Culling (OPENMW_USE_MOC off, e.g. on ARM).
        static bool isSupported();
        /// False when the occlusion buffer could not be created; the culler then does nothing.
        bool isActive() const { return mMOC != nullptr; }
        bool isFrameActive() const { return mFrameActive; }
        void setDiagnosticsEnabled(bool enabled) { mDiagnosticsEnabled = enabled; }
        void setTimingEnabled(bool enabled) { mTimingEnabled = enabled; }
        const OcclusionCullingFrameStats& getFrameStats() const { return mFrameStats; }

        /// Write the per-pixel depth buffer to depthData (width*height floats, bottom-to-top).
        void computePixelDepthBuffer(float* depthData) const;

        void getResolution(unsigned int& width, unsigned int& height) const;

    private:
        ShadowCasterResult testShadowVolume(const osg::BoundingBox& worldBB, float sweep) const;
        ShadowCasterResult testGroundShadow(const osg::BoundingBox& worldBB, float& sweep) const;

        // Shadow caster measurement. The light is written by update, the rest by cull; both run on the main
        // thread, in that order, under OpenMW's default DrawThreadPerContext model.
        osg::Vec3f mShadowLightTravel;
        bool mShadowLightValid = false;
        bool mShadowCasterCulling = false; // Skip ground-rule casters (setting, checked each frame)
        bool mShadowPassReady = false; // This frame's buffer is complete and still intact, and tests are wanted
        bool mShadowSampling = false; // ...and it is a diagnostics sample frame
        bool mShadowPassActive = false;
        ShadowFloorQuery mShadowFloorQuery;
        float mShadowFloorPadding = 0.f;
        struct CachedShadowVerdict
        {
            osg::BoundingBox mBounds;
            ShadowCasterVerdict mVerdict;
            bool mCameraHidden = false;
            bool mNoFloor = false;
            bool mUntestable = false;
        };
        std::unordered_map<const osg::Node*, CachedShadowVerdict> mShadowVerdicts; // This frame's tests
        ShadowCasterMeasureStats mShadowMeasure;
        ShadowCasterMeasureStats mLastShadowMeasure;

        struct AsyncTerrain;
        // Set once in enableAsyncTerrain(); destroyed (worker joined) in the destructor.
        std::unique_ptr<AsyncTerrain> mAsync;
        // A worker job was started this frame and has not been merged yet. Cull thread only.
        mutable bool mAsyncPending = false;

        MaskedOcclusionCulling* mMOC;
        osg::Matrixd mViewProjection;
        float mVPFloat[16] = {};
        bool mFrameActive = false;
        bool mPlaneOccludersEnabled = false;
        bool mEarlyPlanesEnabled = false;
        bool mSupplementalMeshesEnabled = false;
        bool mWireframe = false;
        bool mPerspectiveProjection = false;
        bool mPagedChunkTestsEnabled = false;
        bool mCameraNearClipEnabled = false;
        const osg::NodeVisitor* mEarlyPlaneVisitor = nullptr;
        const osg::NodeVisitor* mPagedChunkVisitor = nullptr;
        double mPagedNearClip = 0.;
        std::vector<unsigned int> mFilteredIndices;
        struct EarlyPlaneOwner
        {
            const osg::Node* mGroup;
            const void* mSource; // Null in mEarlyPlaneOwnerGroups.
            const osg::Node* mPageWrapper;

            bool operator==(const EarlyPlaneOwner& other) const
            {
                return mGroup == other.mGroup && mSource == other.mSource && mPageWrapper == other.mPageWrapper;
            }
        };
        struct EarlyPlaneOwnerHash
        {
            std::size_t operator()(const EarlyPlaneOwner& owner) const
            {
                const std::hash<const void*> hash;
                std::size_t seed = hash(owner.mGroup);
                seed ^= hash(owner.mSource) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
                seed ^= hash(owner.mPageWrapper) + 0x9e3779b9 + (seed << 6) + (seed >> 2);
                return seed;
            }
        };
        // Recorded owners, and the same owners without their source for group-level queries. Looked up per child
        // during traversal, so both are hashed rather than scanned.
        std::unordered_set<EarlyPlaneOwner, EarlyPlaneOwnerHash> mEarlyPlaneOwners;
        std::unordered_set<EarlyPlaneOwner, EarlyPlaneOwnerHash> mEarlyPlaneOwnerGroups;

        bool mDiagnosticsEnabled = false;
        bool mTimingEnabled = false;
        mutable OcclusionCullingFrameStats mFrameStats;
    };
}

#endif
