#ifndef OPENMW_COMPONENTS_SCENEUTIL_LIGHTMANAGER_H
#define OPENMW_COMPONENTS_SCENEUTIL_LIGHTMANAGER_H

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <set>
#include <span>
#include <unordered_map>
#include <vector>

#include <osg/BufferIndexBinding>
#include <osg/BufferTemplate>
#include <osg/DispatchCompute>
#include <osg/Group>
#include <osg/NodeVisitor>
#include <osg/observer_ptr>

#include <components/misc/constants.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/sceneutil/clusteredlighting.hpp>
#include <components/sceneutil/nodecallback.hpp>

namespace SceneUtil
{
    template <class T>
    using DoubleBuffer = std::array<T, 2>;

    class Light
    {
    public:
        const osg::Vec4f& getSpecular() const { return mSpecular; }
        const osg::Vec4f& getDiffuse() const { return mDiffuse; }
        const osg::Vec4f& getAmbient() const { return mAmbient; }
        const osg::Vec4f& getPosition() const { return mPosition; }
        float getLinearAttenuation() const { return mLinearAttenuation; }
        float getConstantAttenuation() const { return mConstantAttenuation; }
        float getQuadraticAttenuation() const { return mQuadraticAttenuation; }

        void setSpecular(const osg::Vec4f& specular) { mSpecular = specular; }
        void setDiffuse(const osg::Vec4f& diffuse) { mDiffuse = diffuse; }
        void setAmbient(const osg::Vec4f& ambient) { mAmbient = ambient; }
        void setPosition(const osg::Vec4f& position) { mPosition = position; }
        void setLinearAttenuation(float att) { mLinearAttenuation = att; }
        void setConstantAttenuation(float att) { mConstantAttenuation = att; }
        void setQuadraticAttenuation(float att) { mQuadraticAttenuation = att; }

    private:
        osg::Vec4f mSpecular;
        osg::Vec4f mDiffuse;
        osg::Vec4f mAmbient;
        osg::Vec4f mPosition;
        float mConstantAttenuation = 1.f;
        float mLinearAttenuation = 0.f;
        float mQuadraticAttenuation = 0.f;
    };

    class PPLightBuffer
    {
    public:
        inline static constexpr auto sMaxPPLights = 40;
        inline static constexpr auto sMaxPPLightsArraySize = sMaxPPLights * 3;

        PPLightBuffer()
        {
            for (size_t i = 0; i < 2; ++i)
            {
                mIndex[i] = 0;
                mUniformBuffers[i]
                    = new osg::Uniform(osg::Uniform::FLOAT_VEC4, "omw_PointLights", sMaxPPLightsArraySize);
                mUniformCount[i] = new osg::Uniform("omw_PointLightsCount", static_cast<int>(0));
            }
        }

        void applyUniforms(size_t frame, osg::StateSet* stateset)
        {
            size_t frameId = frame % 2;

            if (!stateset->getUniform("omw_PointLights"))
                stateset->addUniform(mUniformBuffers[frameId]);
            if (!stateset->getUniform("omw_PointLightsCount"))
                stateset->addUniform(mUniformCount[frameId]);

            mUniformBuffers[frameId]->dirty();
            mUniformCount[frameId]->dirty();
        }

        void clear(size_t frame) { mIndex[frame % 2] = 0; }

        void setLight(size_t frame, const Light* light, float radius)
        {
            size_t frameId = frame % 2;
            int i = mIndex[frameId];

            if (i >= (sMaxPPLights - 1))
                return;

            i *= 3;

            mUniformBuffers[frameId]->setElement(i + 0, light->getPosition());
            mUniformBuffers[frameId]->setElement(i + 1, light->getDiffuse());
            mUniformBuffers[frameId]->setElement(i + 2,
                osg::Vec4f(light->getConstantAttenuation(), light->getLinearAttenuation(),
                    light->getQuadraticAttenuation(), radius));

            mIndex[frameId]++;
        }

        void updateCount(size_t frame)
        {
            size_t frameId = frame % 2;
            mUniformCount[frameId]->set(mIndex[frameId]);
        }

        /// The frame's lights, then their count, as std140.
        void copyTo(size_t frame, std::span<std::byte> block) const
        {
            const size_t frameId = frame % 2;
            const int count = mIndex[frameId];
            for (unsigned element = 0; element < static_cast<unsigned>(count) * 3; ++element)
            {
                osg::Vec4f value;
                mUniformBuffers[frameId]->getElement(element, value);
                std::memcpy(block.data() + element * sizeof(value), value.ptr(), sizeof(value));
            }
            std::memcpy(block.data() + sMaxPPLightsArraySize * sizeof(osg::Vec4f), &count, sizeof(count));
        }

    private:
        DoubleBuffer<int> mIndex;
        DoubleBuffer<osg::ref_ptr<osg::Uniform>> mUniformBuffers;
        DoubleBuffer<osg::ref_ptr<osg::Uniform>> mUniformCount;
    };

    /// LightSource managed by a LightManager.
    /// @par Typically used for point lights. Spot lights are not supported yet. Directional lights affect the whole
    /// scene
    ///     so do not need to be managed by a LightManager - so for directional lights use a plain osg::LightSource
    ///     instead.
    /// @note LightSources must be decorated by a LightManager node in order to have an effect. Typical use would
    ///     be one LightManager as the root of the scene graph.
    /// @note One needs to attach LightListCallback's to the scene to have objects receive lighting from LightSources.
    ///     See the documentation of LightListCallback for more information.
    /// @note The position of the contained Light is automatically updated based on the LightSource's world
    /// position.
    class LightSource : public osg::Node
    {
        friend class LightManager;

        // double buffered, since one of them may be in use by the draw thread at any given time
        DoubleBuffer<Light> mLight;
        DoubleBuffer<unsigned int> mShadowMask{};

        // LightSource will affect objects within this radius
        float mRadius;

        int mId;

        float mActorFade;

        size_t mLastAppliedFrame;

        bool mEmpty = false;
        bool mCarried = false;
        bool mProjectile = false;
        bool mFirstPerson = false;
        bool mNegative = false;
        bool mDistant = false;
        size_t mDistantFrame = 0;
        int mDistantSlot = -1;
        std::uint64_t mPagedId = 0;
        osg::Vec4f mDistantDiffuse;
        osg::Vec4f mDistantSpecular;
        /// World axis, cosine; above one hides nothing.
        osg::Vec4f mFixture{ 0.f, 0.f, -1.f, 2.f };
        /// Where the hiding starts and ends.
        osg::Vec2f mFixtureSpan;

    public:
        META_Node(SceneUtil, LightSource)

        LightSource();

        LightSource(const LightSource& copy, const osg::CopyOp& copyop);

        float getRadius() const { return mRadius; }

        /// The LightSource will affect objects within this radius.
        void setRadius(float radius) { mRadius = radius; }

        void setActorFade(float alpha) { mActorFade = alpha; }

        float getActorFade() const { return mActorFade; }

        void setEmpty(bool empty) { mEmpty = empty; }

        bool getEmpty() const { return mEmpty; }

        /// An actor holds it.
        void setCarried(bool carried) { mCarried = carried; }

        bool getCarried() const { return mCarried; }

        void setProjectile(bool projectile) { mProjectile = projectile; }

        bool getProjectile() const { return mProjectile; }

        /// The player holds it in first person.
        void setFirstPerson(bool firstPerson) { mFirstPerson = firstPerson; }

        bool getFirstPerson() const { return mFirstPerson; }

        /// It subtracts its colour.
        void setNegative(bool negative) { mNegative = negative; }

        bool getNegative() const { return mNegative; }

        /// Paged light without flicker.
        void setDistant(bool distant);

        bool getDistant() const { return mDistant; }

        /// Shared reference identity; zero means none.
        void setPagedId(std::uint64_t id) { mPagedId = id; }

        std::uint64_t getPagedId() const { return mPagedId; }

        /// Get the Light safe for modification in the given frame.
        /// @par May be used externally to animate the light's color/attenuation properties,
        /// and is used internally to synchronize the light's position with the position of the LightSource.
        Light* getLight(size_t frame) { return &mLight[frame % 2]; }

        /// @warning It is recommended not to replace an existing Light, because the light StateSet cache may still
        /// hold state built from the old one under this LightSource's ID.
        void setLight(const Light& light) { mLight.fill(light); }

        /// Get the unique ID for this light source.
        int getId() const { return mId; }

        /// The cone its own fixture hides.
        void setFixture(const osg::Vec4f& cone, const osg::Vec2f& span)
        {
            mFixture = cone;
            mFixtureSpan = span;
        }

        const osg::Vec4f& getFixture() const { return mFixture; }

        const osg::Vec2f& getFixtureSpan() const { return mFixtureSpan; }

        /// Local shadow slots this light feeds.
        unsigned int getShadowMask(size_t frame) const { return mShadowMask[frame % 2]; }

        void setShadowMask(size_t frame, unsigned int mask) { mShadowMask[frame % 2] = mask; }

        void setLastAppliedFrame(size_t lastAppliedFrame) { mLastAppliedFrame = lastAppliedFrame; }

        size_t getLastAppliedFrame() const { return mLastAppliedFrame; }
    };

    /// The shipped light radius multiplier.
    inline constexpr float sDefaultLightRadiusMultiplier = 1.75f;
    /// Vulkan's reach at a radius multiplier of one.
    inline constexpr float sVulkanLightReach = 1.f;

    struct LightSettings
    {
        bool mClusteredLighting = false;
        int mMaxLights = 8;
        float mMaximumLightDistance = Constants::CellSizeInUnits;
        float mLightFadeStart = 0;
        float mLightRadiusMultiplier = 1;
        /// The reach a radius multiplier of one gives.
        float mBaseRadiusMultiplier = 1;
        /// Vulkan: held lights reach this much farther.
        float mCarriedReachMultiplier = 1;
        osg::Vec3i mClusteredGridSize = { 16, 8, 24 };
        int mClusteredWorkGroupSize = 512;
        /// The renderer entry answers for compute support.
        bool mSupportsClustered = false;
        /// The Vulkan entries light through clusters alone.
        bool mRequiresClustered = false;
    };

    class LightManagerCullCallback;

    /// @brief Decorator node implementing the rendering of any number of LightSources that can be anywhere in the
    /// subgraph.
    class LightManager : public osg::Group
    {
    public:
        struct LightSourceBound
        {
            osg::ref_ptr<LightSource> mLightSource;
            osg::BoundingSphere mWorldBound;
            /// Classic lights keep the upstream transform.
            osg::Matrixf mWorldMatrix;
            bool mDistant = false;
        };

        struct LightSourceViewBound
        {
            osg::ref_ptr<LightSource> mLightSource;
            osg::BoundingSphere mViewBound;
            bool mCulled = false;
        };

        using LightList = std::vector<const LightSourceViewBound*>;

        struct LightGrid
        {
            osg::Vec3f mOrigin;
            float mCellSize = 1.f;
            std::array<int, 3> mSize{ 0, 0, 0 };
            std::vector<std::uint32_t> mCellStart;
            std::vector<std::uint32_t> mEntries;
            std::vector<std::uint32_t> mMark;
            std::uint32_t mStamp = 0;
            bool mBuilt = false;
        };

        struct ViewLights
        {
            std::vector<LightSourceViewBound> mBounds;
            LightGrid mGrid;
            size_t mFrame = ~size_t{ 0 };
        };

        using SupportedMethods = std::array<bool, 3>;

        META_Node(SceneUtil, LightManager)

        explicit LightManager(
            const LightSettings& settings = LightSettings{}, Resource::ResourceSystem* resourceSystem = nullptr);

        LightManager(const LightManager& copy, const osg::CopyOp& copyop);

        /// @param mask This mask is compared with the current Camera's cull mask to determine if lighting is desired.
        /// By default, it's ~0u i.e. always on.
        /// If you have some views that do not require lighting, then set the Camera's cull mask to not include
        /// the lightingMask for a much faster cull and rendering.
        void setLightingMask(size_t mask);
        size_t getLightingMask() const;

        /// Internal use only, called automatically by the LightManager's UpdateCallback
        void update(size_t frameNum);

        /// Internal use only, called automatically by the LightSource's UpdateCallback
        void addLight(LightSource* lightSource, const osg::Matrixf& worldMat, size_t frameNum);

        void addDistantBound(LightSource* lightSource, const osg::BoundingSphere& worldBound, size_t frameNum);

        /// Skips faded lights and distant lights outside the camera region.
        void getShadowLights(size_t frameNum, const osg::BoundingSphere& region, std::vector<LightSourceBound>& lights);

        const std::vector<LightSourceViewBound>& getLightsInViewSpace(
            osgUtil::CullVisitor* cv, const osg::RefMatrix* viewMatrix, size_t frameNum);

        /// Intersecting lights in collection order.
        void getLightsIntersecting(osgUtil::CullVisitor* cv, const osg::RefMatrix* viewMatrix, size_t frameNum,
            const osg::BoundingSphere& viewBound, LightList& out);

        /// Drops ignored sources, then applies max lights.
        void limitLightList(
            const osg::BoundingSphere& viewBound, const std::set<LightSource*>* ignored, LightList& list) const;

        /// The mat4 a light list entry holds.
        osg::Matrixf makeLightData(
            const LightSourceViewBound& bound, size_t frameNum, const osg::RefMatrix* viewMatrix) const;

        osg::ref_ptr<osg::StateSet> getLightListStateSet(
            const LightList& lightList, size_t frameNum, const osg::RefMatrix* viewMatrix);

        void setSunlight(std::shared_ptr<Light> sun);
        const std::shared_ptr<Light>& getSunlight() const;

        bool getClusteredLighting() const;

        int getMaxLights() const;

        bool isClusteredSupported() { return mSupportsClustered; }

        /// What the clustered cull cached per camera.
        struct ClusterView
        {
            const std::vector<PointLight>* mLights = nullptr;
            /// Fixture cones, then a mask per light.
            std::vector<unsigned int> mMasks;
            /// The light source id behind each mask.
            std::vector<int> mIds;
            /// Why the masks are absent, or empty.
            const char* mMaskReason = "";
            osg::Matrixd mProjection;
            osg::Matrixd mViewInverse;
            float mClusterFar = 0.f;
            osg::Vec3i mGridSize;
            int mWorkGroupSize = 0;
            int mMaxLightsPerCluster = 0;
        };

        /// Cones one view shades, nearest first.
        static constexpr std::size_t sFixtureLights = 8;
        /// Index, position, span, axis, cosine, weight.
        static constexpr std::size_t sFixtureWords = 11;
        /// View distance where fixture shade ends.
        static constexpr float sFixtureDistance = 1536.f;

        ClusterView clusterView(const osg::Camera* camera, size_t frameNum) const;

        /// Only local actor shadows read slot masks.
        void setShadowMasks(bool masks) { mShadowMasks = masks; }

        /// Reserves world shadow records in the head.
        void setWorldShadows(bool world) { mWorldShadows = world; }

        /// The records the world shadow receiver reads.
        void setWorldRecords(std::size_t frameNum, std::span<const unsigned int> words);

        std::map<std::string, std::string> getLightDefines() const;

        void processChangedSettings(float lightBoundsMultiplier, float maximumLightDistance, float lightFadeStart);

        /// Not thread safe, it is the responsibility of the caller to stop/start threading on the viewer
        void updateMaxLights(int maxLights);

        osg::ref_ptr<osg::Uniform> generateLightBufferUniform();

        // Whether to collect main scene camera points lights into a buffer to be later sent to postprocessing shaders
        void setCollectPPLights(bool enabled);

        std::shared_ptr<PPLightBuffer> getPPLightsBuffer() { return mPPLightBuffer; }

        float getPointLightRadiusMultiplier() const { return mPointLightRadiusMultiplier; }

        /// Vulkan: negative lights stop at the shipped reach; carried reach farther.
        float getLightRadiusMultiplier(const LightSource& light) const
        {
            if (!mDistantLightsEnabled || !mVulkanReach)
                return mPointLightRadiusMultiplier;
            if (light.getNegative())
                return std::min(mPointLightRadiusMultiplier, sDefaultLightRadiusMultiplier);
            if (light.getCarried())
                return mPointLightRadiusMultiplier * mCarriedReachMultiplier;
            if (light.getProjectile())
                return mPointLightRadiusMultiplier * 2.f;
            return mPointLightRadiusMultiplier;
        }

        void setCarriedReachMultiplier(float multiplier) { mCarriedReachMultiplier = multiplier; }

        /// Vulkan's reach rules, else OpenGL's; settings apply them.
        void setVulkanReach(bool enabled);

        bool getVulkanReach() const { return mVulkanReach; }

        /// Vulkan: the record's fourth position word the fog reads.
        float getFogWord(const LightSource& light) const
        {
            if (!mDistantLightsEnabled)
                return 1.f;
            // The fog glow keeps the placed reach.
            const float share = light.getCarried() && !light.getNegative() ? 1.f / mCarriedReachMultiplier : 1.f;
            // Negative marks the player's own light.
            return light.getFirstPerson() ? -share : share;
        }

        float getPointLightFadeEnd() const { return mPointLightFadeEnd; }

        /// Depth the light clusters reach.
        float getClusterFar() const;

        /// Light strength left at a camera distance.
        float getDistanceFade(float distance) const;

        /// Minimum clustered light radius.
        static constexpr float sDistantLightPixels = 4.f;

        /// Projected pixels per world unit.
        float getDistantPixelScale() const { return mDistantLightPixelScale.load(std::memory_order_relaxed); }

        void setDistantPixelScale(float scale) { mDistantLightPixelScale.store(scale, std::memory_order_relaxed); }

        /// Paged light cluster depth while the fade is off.
        void setDistantLightRange(float range) { mDistantLightRange = range; }

        /// Distant paging follows the GPU scene.
        void setDistantLightsEnabled(bool enabled) { mDistantLightsEnabled = enabled; }

        bool getDistantLightsEnabled() const { return mDistantLightsEnabled; }

        void enableClustered(bool enabled);

        void configureBackend(bool vulkan, bool clustered);

        Resource::ResourceSystem* getResourceSystem() { return mResourceSystem; }

    private:
        struct LightListSlot
        {
            const osg::RefMatrix* mViewMatrix;
            std::uint32_t mIdsFirst;
            std::uint32_t mIdsCount;
            std::size_t mHash;
            osg::ref_ptr<osg::StateSet> mStateSet;
        };

        struct LightListView
        {
            const osg::RefMatrix* mViewMatrix;
            std::span<const LightSourceViewBound* const> mLights;
        };

        struct LightListHash
        {
            std::size_t operator()(const LightListView& key) const;
        };

        osg::ref_ptr<osg::StateSet>& getLightList(const LightList& lightList, const osg::RefMatrix* viewMatrix);

        void collectDistant(size_t frameNum);

        void initPerObjectUniform(int targetLights);
        void initClustered();

        void updateSettings(float lightBoundsMultiplier, float maximumLightDistance, float lightFadeStart);

        void setMaxLights(int value);

        Resource::ResourceSystem* mResourceSystem;

        std::vector<LightSourceBound> mLights;
        std::vector<std::uint64_t> mActiveLightIds;
        bool mActiveLightIdsDirty = false;
        std::vector<LightSourceBound> mPendingDistant;
        struct DistantLight
        {
            osg::ref_ptr<LightSource> mLightSource;
            osg::BoundingSphere mWorldBound;
            size_t mLastSeen;
        };
        /// Retains lights across chunk swaps.
        std::vector<DistantLight> mDistantLights;
        /// Tracks slots by reference identity.
        std::unordered_map<std::uint64_t, std::size_t> mDistantIds;

        DistantLight* findDistantSlot(LightSource& light);

        ViewLights& getViewLights(osgUtil::CullVisitor* cv, const osg::RefMatrix* viewMatrix, size_t frameNum);

        std::map<osg::observer_ptr<osg::Camera>, ViewLights> mLightsInViewSpace;

        struct PooledStateSet
        {
            osg::ref_ptr<osg::StateSet> mStateSet;
            osg::ref_ptr<osg::Uniform> mData;
            osg::ref_ptr<osg::Uniform> mCount;
        };

        struct StateSetPool
        {
            std::vector<PooledStateSet> mStateSets;
            std::size_t mUsed = 0;
        };

        DoubleBuffer<StateSetPool> mStateSetPools;

        /// Rebuilt per frame; capacity persists.
        std::vector<LightListSlot> mListSlots;
        std::vector<int> mListIds;
        std::vector<std::uint32_t> mListTable;

        size_t mLightingMask;

        std::shared_ptr<Light> mSun;

        bool mClusteredLighting;
        bool mDistantLightsEnabled = false;
        bool mVulkanReach = true;

        float mPointLightRadiusMultiplier;
        float mBaseRadiusMultiplier = 1;
        float mCarriedReachMultiplier;
        float mPointLightFadeEnd;
        float mPointLightFadeStart;
        float mDistantLightRange = 0.f;
        std::atomic<float> mDistantLightPixelScale{ 0.f };

        int mMaxLights;

        bool mSupportsClustered;

        bool mRequiresClustered = false;

        bool mShadowMasks = false;

        bool mWorldShadows = false;

        std::size_t mShadowMaskFrame = ~std::size_t{ 0 };

        std::array<std::vector<unsigned int>, 2> mWorldRecords;

        std::shared_ptr<PPLightBuffer> mPPLightBuffer;

        osg::ref_ptr<LightManagerCullCallback> mCullCallback;
    };

    class LightManagerCullCallback
        : public SceneUtil::NodeCallback<LightManagerCullCallback, LightManager*, osgUtil::CullVisitor*>
    {
    public:
        LightManagerCullCallback(const LightSettings& settings = LightSettings{});

        void operator()(LightManager* node, osgUtil::CullVisitor* cv);

        void reset() { mCache.clear(); }

        struct ViewData
        {
            bool updateCluster(size_t frameId, float clusterFar, const osg::Matrixd& projection)
            {
                const bool changed = mClusterFar[frameId] != clusterFar || mProjection[frameId] != projection;
                mClusterFar[frameId] = clusterFar;
                mProjection[frameId] = projection;
                return changed;
            }

            DoubleBuffer<osg::Matrixd> mProjection;
            DoubleBuffer<osg::ref_ptr<osg::BufferTemplate<std::vector<PointLight>>>> mGPULights;
            DoubleBuffer<osg::ref_ptr<osg::StateSet>> mStateSet;
            DoubleBuffer<osg::ref_ptr<osg::ShaderStorageBufferBinding>> mPointLightSSBB;
            DoubleBuffer<osg::ref_ptr<osg::ShaderStorageBufferBinding>> mLightGridSSBB;
            DoubleBuffer<osg::ref_ptr<osg::ShaderStorageBufferBinding>> mLightIndexListSSBB;
            DoubleBuffer<osg::ref_ptr<osg::ShaderStorageBufferBinding>> mLightIndexCounterSSBB;
            DoubleBuffer<osg::ref_ptr<osg::DispatchCompute>> mClusterComputeNode;
            DoubleBuffer<osg::ref_ptr<osg::DispatchCompute>> mCullComputeNode;
            osg::ref_ptr<osg::ShaderStorageBufferBinding> mClusterSSBB;

            DoubleBuffer<float> mClusterFar{ 1.f, 1.f };
            size_t mLastFrameNumber = 0;
        };

        std::unordered_map<osg::Camera*, ViewData> mCache;

        const int mGridSizeX;
        const int mGridSizeY;
        const int mGridSizeZ;
        const int mNumClusters;
        const int mWorkGroupSize;

        const int mMaxLightsPerCluster = 512;
    };

    /// To receive lighting, objects must be decorated by a LightListCallback. Light list callbacks must be added via
    /// node->addCullCallback(new LightListCallback). Once a light list callback is added to a node, that node and all
    /// its child nodes can receive lighting.
    /// @par The placement of these LightListCallbacks affects the granularity of light lists. Having too fine grained
    /// light lists can result in degraded performance. Too coarse grained light lists can result in lights no longer
    /// rendering when the size of a light list exceeds the OpenGL limit on the number of concurrent lights (8). A good
    /// starting point is to attach a LightListCallback to each game object's base node.
    /// @note Not thread safe for CullThreadPerCamera threading mode.
    /// @note Due to lack of OSG support, the callback does not work on Drawables.
    class LightListCallback : public SceneUtil::NodeCallback<LightListCallback, osg::Node*, osgUtil::CullVisitor*>
    {
    public:
        LightListCallback()
            : mLightManager(nullptr)
            , mLastFrameNumber(0)
        {
        }
        LightListCallback(const LightListCallback& copy, const osg::CopyOp& copyop)
            : osg::Object(copy, copyop)
            , SceneUtil::NodeCallback<LightListCallback, osg::Node*, osgUtil::CullVisitor*>(copy, copyop)
            , mLightManager(copy.mLightManager)
            , mLastFrameNumber(0)
            , mIgnoredLightSources(copy.mIgnoredLightSources)
        {
        }

        META_Object(SceneUtil, LightListCallback)

        void operator()(osg::Node* node, osgUtil::CullVisitor* nv);

        bool pushLightState(osg::Node* node, osgUtil::CullVisitor* nv);

        std::set<SceneUtil::LightSource*>& getIgnoredLightSources() { return mIgnoredLightSources; }

    private:
        LightManager* mLightManager;
        size_t mLastFrameNumber;
        LightManager::LightList mLightList;
        std::set<SceneUtil::LightSource*> mIgnoredLightSources;
    };

    void configureStateSetSunOverride(const Light* light, osg::StateSet* stateset,
        int mode = osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);

    void configureSunAmbientOverride(const osg::Vec4f& ambient, osg::StateSet* stateset);
}

#endif
