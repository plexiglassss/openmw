#ifndef OPENMW_COMPONENTS_SCENEUTIL_WORLDSHADOWS_H
#define OPENMW_COMPONENTS_SCENEUTIL_WORLDSHADOWS_H

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <span>
#include <vector>

#include <osg/BoundingSphere>
#include <osg/Camera>
#include <osg/NodeCallback>

#include <components/vulkan/bindings.hpp>

#include "lightmanager.hpp"

namespace osgUtil
{
    class CullVisitor;
}

namespace SceneUtil
{
    /// Guard band texels past ninety degrees.
    inline constexpr float sWorldGuard = 4.f;
    /// Face size of a moving light's cube.
    inline constexpr int sWorldFineSize = 1024;

    /// A camera does not keep pushed bins.
    class ShadowBinCallback : public osg::NodeCallback
    {
    public:
        explicit ShadowBinCallback(osg::StateSet* bin)
            : mBin(bin)
        {
        }

        void operator()(osg::Node* node, osg::NodeVisitor* nv) override;

    private:
        osg::ref_ptr<osg::StateSet> mBin;
    };

    /// Half a face's tangent, guard band included.
    float worldFaceTangent(int size);

    /// The view a cube face draws through.
    osg::Matrixf worldFaceView(const osg::Vec3f& origin, unsigned int face);

    /// The setting, -1 asking the device, within its layers.
    /// Two more cubes hand lights over.
    int worldShadowLights(int setting, std::uint64_t deviceMemory, bool discrete, std::uint32_t maxLayers);

    /// Fine cubes the device keeps; none without a finer size.
    int worldFineSlots(int mapSize, std::uint64_t deviceMemory, bool discrete);

    /// Moving casters' cache layers; none off discrete devices.
    int worldCacheLayers(int mapSize, std::uint64_t budget, bool discrete, std::uint32_t maxLayers);

    /// Cubes the atlas grows by at once.
    int worldAtlasStep(int mapSize, std::uint64_t budget);

    /// Whether a sphere meets a face's volume.
    bool worldFaceMeets(
        const osg::Vec3f& origin, float reach, unsigned int face, float tangent, const osg::BoundingSphere& sphere);

    /// What a face camera draws.
    enum class FaceContent
    {
        Static = 0,
        /// Moving casters only, over the cached depth.
        Movers = 1,
        All = 2,
    };

    /// What a face's draw does with its cache layer.
    enum class FaceCache
    {
        None = 0,
        /// Copies the drawn depth into the cache.
        Store = 1,
        /// Starts from the cached depth.
        Load = 2,
    };

    /// The content a face camera asks for.
    FaceContent faceContent(const osg::Camera& camera);
    /// A face camera's cache work and its cache layer.
    FaceCache faceCache(const osg::Camera& camera, int& layer);

    /// A caster that came, went or moved.
    struct CasterChange
    {
        osg::BoundingSphere mBounds;
        /// World units it moved; unbounded when unmeasured.
        float mMotion = std::numeric_limits<float>::infinity();
    };

    /// A drawn part's box, turned with the part.
    struct WorldPart
    {
        osg::Vec3f mCenter;
        /// Half extents along the part's own axes.
        std::array<osg::Vec3f, 3> mAxes;

        bool operator==(const WorldPart& other) const = default;
    };

    /// A caster whose pose keeps changing.
    struct MovingCaster
    {
        osg::BoundingSphere mBounds;
        /// Its moving parts in the probe's part list.
        std::uint32_t mFirstPart = 0;
        std::uint32_t mParts = 0;
    };

    /// Whether a part's box holds a light's origin.
    bool worldHousing(std::span<const WorldPart> parts, const osg::Vec3f& origin, float reach);

    /// Radius at which a meshless glow keeps the fixed source.
    inline constexpr float sGlowRadius = 64.f;
    /// Most a meshless glow's source grows.
    inline constexpr float sGlowGrowth = 8.f;

    /// World units a light's source spans.
    float lightSourceRadius(const LightSource& light, float fixed, float carried);

    /// Shadows the world casts from local lights.
    class WorldShadowManager
    {
    public:
        static constexpr unsigned int sFaces = Vulkan::Bindings::sWorldFaces;
        static constexpr unsigned int sRecords = Vulkan::Bindings::sWorldRecords;
        /// Cameras one frame may draw through.
        /// Six for a moving cube, two spare.
        static constexpr unsigned int sViews = 8;
        /// Views mover redraws leave to other faces.
        static constexpr unsigned int sSpareViews = 2;
        /// The layer word's bit naming the fine atlas.
        static constexpr std::uint32_t sFineLayer = 1u << 31;
        /// Static depth cache layers at most.
        static constexpr int sCacheCap = 256;
        /// Cubes kept free for hand-overs.
        static constexpr int sSpares = 2;

        struct Settings
        {
            bool mEnabled = false;
            /// Lights holding a cube; two more hand over.
            int mLights = 8;
            int mMapSize = 256;
            float mDistance = 4096.f;
            /// World units a light's source spans.
            float mSourceRadius = 2.f;
            /// The same, for lights an actor holds.
            float mCarriedSourceRadius = 2.f;
            /// Cubes of sWorldFineSize faces for moving lights.
            int mFine = 0;
            /// Redraws a second of moving casters; zero leaves them out.
            int mMovingRate = 0;
            /// Cache layers the device allows; zero leaves movers out.
            int mCacheLayers = 0;
            /// Cubes the atlas grows by; zero holds every cube.
            int mGrowth = 0;
        };

        /// Mirrors the record of lib/light/worldshadows.glsl.
        struct Record
        {
            osg::Vec3f mOrigin;
            float mDepthScale = 0.f;
            float mDepthBias = 0.f;
            std::uint32_t mLayer = 0;
            /// One bit per empty face.
            std::uint32_t mOpen = (1u << sFaces) - 1u;
            float mWeight = 0.f;
            /// The light's source radius.
            float mSource = 0.f;
        };
        static_assert(sizeof(Record) == std::size_t{ Vulkan::Bindings::sWorldWords } * 4);

        /// What a capture reports per cube.
        struct Status
        {
            float mScore = 0.f;
            float mReach = 0.f;
            /// The light holding it, or none.
            int mLight = -1;
            /// One bit per standing face.
            std::uint32_t mValid = 0;
            bool mMoving = false;
            /// Its faces lie in the fine atlas.
            bool mFine = false;
        };

        /// Caster bounds meeting a sphere.
        using CasterProbe = std::function<void(const osg::BoundingSphere& sphere, std::vector<osg::BoundingSphere>&)>;
        /// Changes since a revision; boundless means all.
        using ChangeProbe = std::function<unsigned int(unsigned int since, std::vector<CasterChange>&)>;
        /// Casters that keep moving, and their moving parts.
        using MoverProbe = std::function<void(std::vector<MovingCaster>&, std::vector<WorldPart>&)>;
        using VisibilityTest = std::function<bool(const osg::Vec3f& from, const osg::Vec3f& to)>;

        WorldShadowManager(LightManager& scene, unsigned int casterMask);

        void configure(const Settings& settings);
        void prepare(bool mode, const osg::Vec3f& eye);
        void setCasterScene(osg::Node* node);
        void setVisibilityTest(VisibilityTest test);
        void setCasterProbe(CasterProbe probe);
        void setChangeProbe(ChangeProbe probe);
        void setMoverProbe(MoverProbe probe);
        /// Another world space; its cubes fill at once.
        void clearCubes();
        void update(unsigned int frame, double time);
        /// Culls this frame's face cameras.
        void cullFaces(osgUtil::CullVisitor& cv, osg::StateSet& casting, osg::StateSet& bin);
        /// The renderer dropped this frame; its faces queue again.
        void discardFrame(unsigned int frame);

        bool getMode() const { return mMode; }
        int getMapSize() const { return mSettings.mMapSize; }
        /// Layers the atlas holds: used cubes, in whole steps.
        int getLayers() const;
        /// Layers every cube takes, the spares and a step included.
        int getLayerCap() const
        {
            return mSettings.mLights > 0 ? (mSettings.mLights + sSpares + 1) * static_cast<int>(sFaces) : 0;
        }
        /// Layers the fine atlas needs.
        int getFineLayers() const { return mSettings.mFine * static_cast<int>(sFaces); }
        /// Layers the static depth cache needs.
        int getCacheLayers() const { return mCacheLayers; }
        unsigned int getQueued() const { return mQueued; }
        const std::array<Record, sRecords>& getRecords() const { return mRecords; }
        const std::array<Status, sRecords>& getStatus() const { return mStatus; }
        /// The cube queued as a moving light.
        int getMoved() const { return mMoved; }
        /// Lights in view, small, medium, large.
        const std::array<int, 3>& getClasses() const { return mClasses; }
        /// Lights holding a cube this frame.
        int getMapped() const;
        /// Whether a full map hides this light.
        bool mapsLight(const LightSource& light) const;
        /// Cubes a cell change cleared still fill.
        bool isFilling() const { return mMode && mFill != 0; }
        bool needsDraw() const { return mMode && waiting(); }

    private:
        /// Frames the largest atlas takes at every view.
        static constexpr unsigned int sFillFrames = (sRecords * sFaces + sViews - 1) / sViews;
        /// The cache grows by this many layers, within the cap.
        static constexpr int sCacheStep = 8;
        /// The queue's cube index for a slow light's step.
        static constexpr unsigned int sStep = sRecords;

        /// How a queued face draws.
        enum class FaceDraw
        {
            Static,
            /// Static casters, kept in the cache.
            Bake,
            /// The cached depth, then the moving casters.
            Overlay,
            /// Every caster, without the cache.
            Whole,
        };

        struct Cube
        {
            osg::ref_ptr<LightSource> mLight;
            osg::Vec3f mOrigin;
            /// Where its light stands this frame.
            osg::Vec3f mPosition;
            float mReach = 0.f;
            float mLocalReach = 0.f;
            float mWeight = 0.f;
            float mScore = 0.f;
            /// Faces drawn or open at this origin.
            std::uint32_t mValid = 0;
            std::uint32_t mOpen = 0;
            /// Faces whose layer holds a draw from mDrawnOrigin.
            std::uint32_t mDrawn = 0;
            osg::Vec3f mDrawnOrigin;
            /// The frame each face last drew.
            std::array<unsigned int, sFaces> mDrawnFrame{};
            /// Texels each face's casters moved since it stood.
            std::array<float, sFaces> mDrift{};
            bool mCounted = false;
            /// True once every face has drawn or stood.
            bool mFilled = false;
            /// The light left its origin this frame.
            bool mMoving = false;
            /// Lost its rank; frees the cube once faded.
            bool mLeaving = false;
            /// It waited on a fine slot; draws whole next.
            bool mDeferred = false;
            /// The fine slot holding its faces, or none.
            int mFine = -1;
            /// Faces this frame's queue holds.
            std::uint32_t mQueued = 0;
            /// Faces a moving caster meets.
            std::uint32_t mMovers = 0;
            /// A moving part holds its light.
            bool mHoused = false;
            /// Units to the nearest caster bound not holding the light.
            float mNearest = std::numeric_limits<float>::infinity();
            /// Faces whose layer holds moving casters.
            std::uint32_t mShown = 0;
            /// Faces whose cache holds their static depth.
            std::uint32_t mBaked = 0;
            /// Faces owed a moving caster redraw.
            std::uint32_t mPending = 0;
            /// Each face's cache layer, or none.
            std::array<int, sFaces> mCache{ -1, -1, -1, -1, -1, -1 };
            /// When each face's moving casters next redraw.
            std::array<double, sFaces> mDue{};
            /// When its light drifted a step, or never.
            double mStepDue = std::numeric_limits<double>::infinity();
            /// When its light took the cube.
            double mSince = 0.;
            /// When its light fell out of rank, or never.
            double mOutranked = std::numeric_limits<double>::infinity();
            /// It fades in, replacing another light.
            bool mArriving = false;
            /// The cube taking its light's place, or none.
            int mSuccessor = -1;
            /// The cube whose light it replaces, or none.
            int mReplaces = -1;

            /// Faces holding a draw from this origin.
            std::uint32_t drawnHere() const { return mDrawnOrigin == mOrigin ? mDrawn : 0u; }
        };

        struct Candidate
        {
            LightSource* mSource = nullptr;
            osg::Vec3f mPosition;
            float mReach = 0.f;
            float mScore = 0.f;
            /// The cube holding it, or none.
            int mCube = -1;
            /// It took its cube within the hold time.
            bool mFresh = false;
            /// Among the lights the cubes are for.
            bool mRanked = false;
        };

        /// A light the buried test skipped.
        struct Buried
        {
            int mLight = 0;
            osg::Vec3f mOrigin;
        };

        struct Queued
        {
            unsigned int mCube = 0;
            unsigned int mFace = 0;
            FaceDraw mDraw = FaceDraw::Static;
        };

        /// A culled face, kept while its frame may drop.
        struct CulledFace
        {
            unsigned int mFrame = 0;
            unsigned int mCube = 0;
            unsigned int mFace = 0;
            const LightSource* mLight = nullptr;
            osg::Vec3f mOrigin;
            int mFine = -1;
        };

        void resetCubes();
        /// A cube still lacks a first draw.
        bool waiting() const;
        void createCameras();
        void collectCandidates(unsigned int frame);
        void selectCubes();
        /// Cubes for the ranked lights and the spares.
        std::size_t entries() const
        {
            return mSettings.mLights > 0 ? static_cast<std::size_t>(mSettings.mLights + sSpares) : 0;
        }
        /// Its successor still fades in.
        bool handsOver(std::size_t index) const;
        void updateWeights();
        void applyChanges();
        void applyChange(Cube& cube, const CasterChange& change);
        void countFaces(Cube& cube);
        /// Faces to draw; counts the cube first if needed.
        std::uint32_t wantedFaces(Cube& cube);
        void queueCube(std::size_t index, std::uint32_t faces, unsigned int budget);
        void queueFace(std::size_t index, unsigned int face, FaceDraw draw);
        /// Static or whole, as moving casters ask.
        FaceDraw plainDraw(const Cube& cube, unsigned int face) const;
        /// Finds faces moving casters meet and those due.
        void findMovers(double time);
        /// Sets when a face's moving casters redraw next.
        void scheduleMovers(Cube& cube, unsigned int face, bool first);
        /// The cache holds this face's current static depth.
        static bool baked(const Cube& cube, unsigned int face);
        bool claimCache(Cube& cube, unsigned int face);
        static void dropCache(Cube& cube, unsigned int face);
        void queueMovers();
        void setFineSlot(Cube& cube, int slot);
        /// A fine slot no cube holds, or none.
        int freeFineSlot() const;
        /// False while an evicted cube redraws.
        bool claimFine(std::size_t index);
        void queueMoving();
        /// A slow light moves its origin in spare views.
        void queueSlowStep();
        /// Drift a slow light's cube may carry.
        float slowStep(const Cube& cube) const;
        /// Redraws a cube whole at its light this frame.
        bool stepInPlace(std::size_t index);
        void startStep(std::size_t index);
        void queueStep();
        /// The cube takes the step's layers and origin.
        void finishStep();
        void dropStep();
        Cube& cubeAt(std::size_t index) { return index < mCubes.size() ? mCubes[index] : mStep; }
        const Cube& cubeAt(std::size_t index) const { return index < mCubes.size() ? mCubes[index] : mStep; }
        /// Coarse layers a cube or the step draws into.
        int layerSet(std::size_t index) const;
        /// A holder in use takes the lowest free set.
        void claimSet(std::size_t index);
        void queueFaces();
        void aimCamera(osg::Camera& camera, const Cube& cube, unsigned int face) const;
        int faceSize(const Cube& cube) const { return cube.mFine >= 0 ? sWorldFineSize : mSettings.mMapSize; }
        /// Its first layer in the atlas holding it.
        std::uint32_t firstLayer(std::size_t index) const;
        bool buried(const osg::Vec3f& origin) const;
        bool standsClear(const Candidate& candidate, unsigned int& tests);

        osg::ref_ptr<LightManager> mScene;
        osg::ref_ptr<osg::Node> mCasterScene;
        unsigned int mCasterMask;
        Settings mSettings;
        bool mMode = false;
        double mTime = 0.;
        /// Seconds since the previous update.
        double mFrameTime = 0.;
        float mTangent = 1.f;
        unsigned int mRevision = 0;
        unsigned int mQueued = 0;
        /// Culled frames the fill may still take.
        unsigned int mFill = 0;
        unsigned int mUpdateFrame = ~0u;
        unsigned int mCullFrame = ~0u;
        int mMoved = -1;
        osg::Vec3f mEye;
        VisibilityTest mVisible;
        CasterProbe mCasters;
        ChangeProbe mChanges;
        MoverProbe mMoverProbe;
        std::vector<MovingCaster> mMoverBounds;
        std::vector<WorldPart> mMoverParts;
        /// Spreads entering mover faces across a period.
        double mPhase = 0.;
        int mCacheLayers = 0;
        std::vector<LightManager::LightSourceBound> mLights;
        std::vector<Candidate> mCandidates;
        /// Held cubes by light.
        std::vector<std::pair<const LightSource*, int>> mHeld;
        /// Sorted by light id.
        std::vector<Buried> mBuried;
        std::vector<osg::BoundingSphere> mBounds;
        std::vector<CasterChange> mEvents;
        /// Cubes with faces never drawn.
        std::vector<std::size_t> mWaiting;
        /// Cubes whose lights lost their rank.
        std::vector<std::size_t> mDisplaced;
        /// Drawn faces whose casters changed.
        std::vector<Queued> mStale;
        /// Faces owed a moving caster redraw.
        std::vector<Queued> mPendingFaces;
        std::array<int, 3> mClasses{};
        std::array<Cube, sRecords> mCubes;
        /// A slow light's next cube, drawn over frames.
        Cube mStep;
        /// The cube the step replaces, or none.
        int mStepping = -1;
        /// Each cube's coarse layers, the step's last; -1 its default.
        std::array<int, sRecords + 1> mSets;
        /// Most sets ever in use; cube resets keep it.
        int mUsedSets = 0;
        std::array<Record, sRecords> mRecords{};
        std::array<Status, sRecords> mStatus{};
        std::array<Queued, sViews> mQueue{};
        std::vector<CulledFace> mCulled;
        std::array<std::array<osg::ref_ptr<osg::Camera>, sViews>, 2> mCameras;
    };
}

#endif
