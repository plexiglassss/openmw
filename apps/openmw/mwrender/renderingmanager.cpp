#include "renderingmanager.hpp"
#include "negativelighttracker.hpp"

#include <components/diagnostics/timing.hpp>

#include <algorithm>
#include <components/sceneutil/glextensions.hpp>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>

#include <thread>

#include <osg/BlendFunc>
#include <osg/ClipControl>
#include <osg/ColorMaski>
#include <osg/ComputeBoundsVisitor>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Image>
#include <osg/GraphicsContext>
#include <osg/Matrix>
#include <osg/UserDataContainer>

#include <osgDB/Registry>

#include <osgUtil/LineSegmentIntersector>
#include <osgUtil/IncrementalCompileOperation>
#include <components/sceneutil/gameplaycompile.hpp>
#include <components/sceneutil/visualraybatch.hpp>

#include <osgViewer/Viewer>

#include <components/nifosg/nifloader.hpp>

#include <components/debug/debuglog.hpp>

#include <components/diagnostics/identity.hpp>

#include <components/stereo/multiview.hpp>
#include <components/stereo/stereomanager.hpp>

#include <components/resource/imagemanager.hpp>
#include <components/resource/keyframemanager.hpp>
#include <components/resource/resourcesystem.hpp>

#include <components/shader/removedalphafunc.hpp>
#include <components/shader/shadermanager.hpp>

#include <components/settings/classic.hpp>
#include <components/settings/shading.hpp>
#include <components/settings/values.hpp>
#include <components/settings/weather.hpp>

#include <components/loadinglistener/loadinglistener.hpp>
#include <components/sceneutil/cullsafeboundsvisitor.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/farshadow.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/localshadows.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/mwshadowtechnique.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/rtt.hpp>
#include <components/sceneutil/shadow.hpp>
#include <components/sceneutil/stateupdater.hpp>
#include <components/sceneutil/texmat.hpp>
#include <components/sceneutil/userdata.hpp>
#include <components/sceneutil/visitor.hpp>
#include <components/sceneutil/workqueue.hpp>
#include <components/sceneutil/worldshadows.hpp>
#include <components/sceneutil/writescene.hpp>

#include <components/misc/constants.hpp>
#include <components/misc/thread.hpp>

#include <components/vfs/manager.hpp>

#include <components/terrain/quadtreeworld.hpp>
#include <components/terrain/terraingrid.hpp>

#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadligh.hpp>
#include <components/esm4/loadcell.hpp>

#include <components/debug/debugdraw.hpp>
#include <components/detournavigator/navigator.hpp>
#include <components/detournavigator/navmeshcacheitem.hpp>

#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/esmstore.hpp"
#include "../mwworld/groundcoverstore.hpp"
#include "../mwworld/inventorystore.hpp"
#include "../mwworld/scene.hpp"
#include "../mwworld/timestamp.hpp"
#include "../mwworld/weather.hpp"

#include "../mwgui/postprocessorhud.hpp"

#include "../mwmechanics/actorutil.hpp"

#include "../mwphysics/collisiontype.hpp"
#include "../mwphysics/raycasting.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#ifdef OPENMW_USE_VULKAN
#include <components/diagnostics/scope.hpp>
#include <components/l10n/manager.hpp>

#include "clockwork/device/renderer.hpp"
#include "clockwork/frame/framedump.hpp"
#include "clockwork/frame/pipelinetable.hpp"
#include "clockwork/scene/foggloom.hpp"
#include "clockwork/scene/lightningbolt.hpp"
#include "clockwork/scene/surfaceweather.hpp"
#include "clockwork/scene/terrainhorizon.hpp"
#include "clockwork/scene/weatherlight.hpp"
#endif

#include "actorspaths.hpp"
#include "blendmask.hpp"
#include "camera.hpp"
#include "capture.hpp"
#include "characterpreview.hpp"
#include "effectmanager.hpp"
#include "fogmanager.hpp"
#include "gpuscene.hpp"
#include "groundcover.hpp"
#include "localmap.hpp"
#include "navmesh.hpp"
#include "npcanimation.hpp"
#include "objectpaging.hpp"
#include "pathgrid.hpp"
#include "postprocessor.hpp"
#include "recastmesh.hpp"
#include "renderbin.hpp"
#include "screenshotmanager.hpp"
#include "sky.hpp"
#include "terrainstorage.hpp"
#include "util.hpp"
#include "vismask.hpp"
#include "water.hpp"

namespace
{
#ifdef OPENMW_USE_VULKAN
    /// Actors one frame occludes ambient under.
    constexpr std::size_t sOcclusionActors = 16;
    /// The fog share past which land stops hiding the bolt.
    constexpr float sBoltFogReach = 0.6f;
    /// Units past which an actor occludes nothing.
    constexpr float sOcclusionReach = 2048.f;
    /// The GI sun map's half width in world units.
    constexpr float sGiSunReach = 6144.f;

    /// Crops to the wanted aspect and scales, as classic does.
    void fitScreenshot(osg::Image& image, int width, int height)
    {
        if (width <= 0 || height <= 0 || image.data() == nullptr)
            return;
        const int screenW = image.s();
        const int screenH = image.t();
        const double aspect = static_cast<double>(width) / static_cast<double>(height);
        const int left = std::max(0, static_cast<int>(screenW - screenH * aspect) / 2);
        const int top = std::max(0, static_cast<int>(screenH - screenW / aspect) / 2);
        if (left > 0 || top > 0)
        {
            osg::ref_ptr<osg::Image> cropped = new osg::Image;
            cropped->allocateImage(screenW - left * 2, screenH - top * 2, 1, image.getPixelFormat(),
                image.getDataType(), image.getPacking());
            const std::size_t pixel
                = osg::Image::computePixelSizeInBits(image.getPixelFormat(), image.getDataType()) / 8;
            for (int row = 0; row < cropped->t(); ++row)
                std::memcpy(cropped->data(0, row), image.data(left, row + top), cropped->s() * pixel);
            image.allocateImage(cropped->s(), cropped->t(), 1, cropped->getPixelFormat(), cropped->getDataType(),
                cropped->getPacking());
            std::memcpy(image.data(), cropped->data(), cropped->getTotalSizeInBytes());
        }
        if (image.s() != width || image.t() != height)
            image.scaleImage(width, height, 1);
    }
#endif

    /// A clear line through the collision world.
    SceneUtil::LocalShadowManager::VisibilityTest rayVisibility()
    {
        return [](const osg::Vec3f& from, const osg::Vec3f& to) {
            const MWBase::World* world = MWBase::Environment::get().getWorld();
            const MWPhysics::RayCastingInterface* rays = world != nullptr ? world->getRayCasting() : nullptr;
            constexpr int mask
                = MWPhysics::CollisionType_World | MWPhysics::CollisionType_HeightMap | MWPhysics::CollisionType_Door;
            return rays == nullptr || !rays->castRay(from, to, mask).mHit;
        };
    }

    class LightManagerUpdateVisitor : public osg::NodeVisitor
    {
    public:
        LightManagerUpdateVisitor()
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
            setNodeMaskOverride(~0u);
        }

        void apply(osg::Node& node) override
        {
            if (auto* rtt = dynamic_cast<SceneUtil::RTTNode*>(&node))
            {
                for (const auto& [_, vdd] : rtt->getViewDependentDataMap())
                {
                    traverse(*vdd->mCamera.get());
                }
            }

            traverse(node);
        }

        void apply(osg::Group& node) override
        {
            if (auto* lm = dynamic_cast<SceneUtil::LightManager*>(&node))
            {
                if (mDoThreadUnsafeOps)
                {
                    lm->updateMaxLights(Settings::shaders().mMaxLights);
                    lm->enableClustered(Settings::shaders().mClusteredLighting);
                }

                const Settings::EffectiveShading shading = Settings::effectiveShading();
                lm->setVulkanReach(shading.mVulkanLightReach);
                lm->processChangedSettings(Settings::shaders().mLightRadiusMultiplier,
                    Settings::shaders().mMaximumLightDistance, Settings::shaders().mLightFadeStart);
                lm->setCarriedReachMultiplier(shading.mCarriedLightReachMultiplier);

                return;
            }
            traverse(node);
        }

        void setDoThreadUnsafeOps(bool doThreadUnsafeOps) { mDoThreadUnsafeOps = doThreadUnsafeOps; }

    private:
        bool mDoThreadUnsafeOps = false;
    };

    unsigned int getIndoorShadowCastingMask()
    {
        unsigned int mask = MWRender::Mask_Scene;
        if (Settings::shadows().mActorShadows)
            mask |= MWRender::Mask_Actor;
        if (Settings::shadows().mPlayerShadows)
            mask |= MWRender::Mask_Player;
        return mask;
    }

    unsigned int getOutdoorShadowCastingMask()
    {
        unsigned int mask = getIndoorShadowCastingMask();
        if (Settings::shadows().mObjectShadows)
            mask |= (MWRender::Mask_Object | MWRender::Mask_Static);
        if (Settings::shadows().mTerrainShadows)
            mask |= MWRender::Mask_Terrain;
        // Only the Vulkan entries draw grass casters.
        if (Settings::effectiveShading().mGroundcoverShadows)
            mask |= MWRender::Mask_Groundcover;
        return mask;
    }
}

namespace MWRender
{
    namespace
    {
        RenderingManager::RayResult makeGpuResult(
            const GpuScene::RayHit& hit, const osg::Vec3f& origin, const osg::Vec3f& dest);

#ifdef OPENMW_USE_VULKAN
        /// The most frames a loading upload takes.
        constexpr unsigned int sCompileFrames = 64;

        /// Probes after a load; each queues the twins found before.
        constexpr int sProbeFrames = 4;

        /// Bar steps the hidden frames after a load show.
        constexpr std::size_t sHiddenSteps = 16;

        /// The longest a hidden frame keeps the last screen.
        constexpr std::chrono::milliseconds sHiddenShown{ 250 };

        /// The reference a capture names.
        std::string casterName(const osg::Node& node)
        {
            const osg::UserDataContainer* const data = node.getUserDataContainer();
            for (unsigned int i = 0; data != nullptr && i < data->getNumUserObjects(); ++i)
                if (const auto* holder = dynamic_cast<const SceneUtil::UserData<MWWorld::Ptr>*>(data->getUserObject(i)))
                    return holder->mValue.getCellRef().getRefId().toDebugString();
            return node.getName();
        }

        /// Defines of the other GI state; empty without its slider.
        Shader::ShaderManager::DefineMap otherGiDefines(bool layers)
        {
            if (Settings::classicGroups().mLighting)
                return {};
            const bool on = Settings::effectiveShading().mIndirectLight <= 0.f;
            const std::string flag = on ? "1" : "0";
            return { { "indirectLight", flag }, { "indirectOcclusion", flag },
                { "sunVolume", on && layers ? "1" : "0" } };
        }
#endif
    }

    class PreloadCommonAssetsWorkItem : public SceneUtil::WorkItem
    {
    public:
        PreloadCommonAssetsWorkItem(Resource::ResourceSystem* resourceSystem)
            : mResourceSystem(resourceSystem)
        {
        }

        void doWork() override
        {
            try
            {
                for (const VFS::Path::Normalized& v : mModels)
                    mResourceSystem->getSceneManager()->getTemplate(v);
                for (const VFS::Path::Normalized& v : mTextures)
                    mResourceSystem->getImageManager()->getImage(v);
                for (const VFS::Path::Normalized& v : mKeyframes)
                    mResourceSystem->getKeyframeManager()->get(v);
            }
            catch (const std::exception& e)
            {
                Log(Debug::Warning) << "Failed to preload common assets: " << e.what();
            }
        }

        std::vector<VFS::Path::Normalized> mModels;
        std::vector<VFS::Path::Normalized> mTextures;
        std::vector<VFS::Path::Normalized> mKeyframes;

    private:
        Resource::ResourceSystem* mResourceSystem;
    };

    RenderingManager::RenderingManager(osgViewer::Viewer* viewer, osg::ref_ptr<osg::Group> rootNode,
        Resource::ResourceSystem* resourceSystem, const std::shared_ptr<SceneUtil::WorkQueue>& workQueue,
        DetourNavigator::Navigator& navigator, const MWWorld::GroundcoverStore& groundcoverStore,
        SceneUtil::UnrefQueue& unrefQueue)
        : mSkyBlending(Shader::skyBlendingEnabled())
        , mViewer(viewer)
        , mRootNode(rootNode)
        , mResourceSystem(resourceSystem)
        , mNegativeLightTracker(std::make_shared<NegativeLightTracker>())
        , mWorkQueue(workQueue)
        , mNavigator(navigator)
        , mNightEyeFactor(0.f)
        // TODO: Near clip should not need to be bounded like this, but too small values break OSG shadow calculations
        // CPU-side. See issue: #6072
        , mNearClip(Settings::camera().mNearClip)
        , mViewDistance(Settings::camera().mViewingDistance)
        , mFieldOfViewOverridden(false)
        , mFieldOfViewOverride(0.f)
        , mFieldOfView(Settings::camera().mFieldOfView)
        , mFirstPersonFieldOfView(Settings::camera().mFirstPersonFieldOfView)
        , mGroundCoverStore(groundcoverStore)
    {
        bool reverseZ = SceneUtil::AutoDepth::isReversed();

        resourceSystem->getSceneManager()->setParticleSystemMask(MWRender::Mask_ParticleSystem);
        resourceSystem->getSceneManager()->setAutoUseNormalMaps(Settings::shaders().mAutoUseObjectNormalMaps);
        resourceSystem->getSceneManager()->setNormalMapPattern(Settings::shaders().mNormalMapPattern);
        resourceSystem->getSceneManager()->setNormalHeightMapPattern(Settings::shaders().mNormalHeightMapPattern);
        resourceSystem->getSceneManager()->setAutoUseSpecularMaps(Settings::shaders().mAutoUseObjectSpecularMaps);
        resourceSystem->getSceneManager()->setSpecularMapPattern(Settings::shaders().mSpecularMapPattern);
        resourceSystem->getSceneManager()->setConvertAlphaTestToAlphaToCoverage(shouldAddMSAAIntermediateTarget());
        resourceSystem->getSceneManager()->setAdjustCoverageForAlphaTest(
            Settings::shaders().mAdjustCoverageForAlphaTest);

        // Let LightManager choose which backend to use based on our hint.
        // Ultimately dependent on support for various OpenGL extensions.
        const Settings::EffectiveShading shading = Settings::effectiveShading();
        osg::ref_ptr<SceneUtil::LightManager> sceneRoot = new SceneUtil::LightManager(
            SceneUtil::LightSettings{
                .mClusteredLighting = Settings::shaders().mClusteredLighting,
                .mMaxLights = Settings::shaders().mMaxLights,
                .mMaximumLightDistance = Settings::shaders().mMaximumLightDistance,
                .mLightFadeStart = Settings::shaders().mLightFadeStart,
                .mLightRadiusMultiplier = Settings::shaders().mLightRadiusMultiplier,
                .mBaseRadiusMultiplier
                = shading.mVulkanLightReach ? SceneUtil::sVulkanLightReach : SceneUtil::sDefaultLightRadiusMultiplier,
                .mCarriedReachMultiplier = shading.mCarriedLightReachMultiplier,
                // Vulkan always has storage buffers and compute.
                .mSupportsClustered = Diagnostics::runtime().mRendererEntry != "opengl",
                .mRequiresClustered = Diagnostics::runtime().mRendererEntry != "opengl",
            },
            resourceSystem);

        sceneRoot->setVulkanReach(shading.mVulkanLightReach);
        resourceSystem->getSceneManager()->setSupportsClusteredLighting(sceneRoot->isClusteredSupported());

        // Sync clustered lighting setting so it's more intuitive when viewed in the in-game setting panel
        if (Diagnostics::runtime().mRendererEntry == "opengl")
            Settings::shaders().mClusteredLighting.set(sceneRoot->getClusteredLighting());

        sceneRoot->setLightingMask(Mask_Lighting);
        mSceneRoot = sceneRoot;
        sceneRoot->setNodeMask(Mask_Scene);
        sceneRoot->setName("Scene Root");

        mBoundCache = std::make_unique<SceneUtil::GeometryBoundCache>();
        mShadowManager = std::make_unique<SceneUtil::ShadowManager>(sceneRoot, mRootNode, getOutdoorShadowCastingMask(),
            getIndoorShadowCastingMask(), GpuScene::sWorldCasterMask, Settings::shadows(),
            mResourceSystem->getSceneManager()->getShaderManager());
        if (SceneUtil::LocalShadowManager* const local = mShadowManager->getLocalShadows())
        {
            local->setBlockerMask(Mask_Terrain | Mask_Static);
            local->setVisibilityTest(rayVisibility());
            // An arm holding a light casts nothing into it.
            local->setLimbRoots({ std::string(sBlendMaskRoots[2]), std::string(sBlendMaskRoots[3]) });
        }
        if (SceneUtil::FarShadowMap* const far = mShadowManager->getFarShadows())
            far->setCasterScene(sceneRoot, sFarShadowMask);
        if (SceneUtil::FarShadowMap* const gi = mShadowManager->getGiSun())
            gi->setCasterScene(sceneRoot, Mask_Scene | Mask_Static | Mask_Terrain);
        if (SceneUtil::WorldShadowManager* const world = mShadowManager->getWorldShadows())
        {
            world->setVisibilityTest(rayVisibility());
            if (SceneUtil::LocalShadowManager* const local = mShadowManager->getLocalShadows())
                local->setWorldShadows(world);
        }

        Shader::ShaderManager::DefineMap globalDefines = Shader::getDefaultDefines();
        const char* gpuSkinning = std::getenv("OPENMW_GPU_SKINNING");
        globalDefines["gpuSkinning"]
            = SceneUtil::supportsGpuSkinning() && (!gpuSkinning || std::string_view(gpuSkinning) != "0") ? "1" : "0";
        mAppliedShadowDefines = mShadowManager->getShadowDefines(Settings::shadows());
        Shader::ShaderManager::DefineMap lightDefines = sceneRoot->getLightDefines();

        for (const auto& [key, value] : mAppliedShadowDefines)
            globalDefines[key] = value;

        // A Vulkan entry links the 450 dialect.
        globalDefines["glslVersion"] = Diagnostics::runtime().mRendererEntry == "opengl" ? "120" : "450";
        globalDefines["preLightEnv"] = Settings::shaders().mApplyLightingToEnvironmentMaps ? "1" : "0";
        Shader::setShadingDefines(globalDefines);
        Shader::setClassicDefines(globalDefines);
        // Sun and lamp contact rays ride the Vulkan occlusion pass.
        const char* const contact = Diagnostics::runtime().mRendererEntry == "opengl" ? "0" : "1";
        globalDefines["sunContact"] = contact;
        globalDefines["pointContact"] = contact;
        if (Settings::shaders().mClassicFalloff && Diagnostics::runtime().mRendererEntry != "opengl")
            Log(Debug::Info) << "This renderer ignores classic falloff";
        const bool exponentialFog = Settings::fog().mExponentialFog;
        globalDefines["radialFog"] = (exponentialFog || Settings::fog().mRadialFog) ? "1" : "0";
        globalDefines["exponentialFog"] = exponentialFog ? "1" : "0";
        globalDefines["skyBlending"] = mSkyBlending ? "1" : "0";
        Shader::setWeatherDefines(globalDefines);
        globalDefines["particlePointLighting"] = Settings::shaders().mParticlePointLighting ? "1" : "0";

        for (auto itr = lightDefines.begin(); itr != lightDefines.end(); itr++)
            globalDefines[itr->first] = itr->second;
        // Version 450 has no GL_EXT_gpu_shader4.
        if (Diagnostics::runtime().mRendererEntry != "opengl")
            globalDefines["useGPUShader4"] = "0";

        // Refactor this at some point - most shaders don't care about these defines
        const float groundcoverDistance = Settings::groundcover().mRenderingDistance;
        globalDefines["groundcoverFadeStart"] = std::to_string(groundcoverDistance * 0.9f);
        globalDefines["groundcoverFadeEnd"] = std::to_string(groundcoverDistance);
        globalDefines["groundcoverStompMode"] = std::to_string(Settings::groundcover().mStompMode);
        globalDefines["groundcoverStompIntensity"] = std::to_string(Settings::groundcover().mStompIntensity);

        globalDefines["reverseZ"] = reverseZ ? "1" : "0";

        // It is unnecessary to stop/start the viewer as no frames are being rendered yet.
        mResourceSystem->getSceneManager()->getShaderManager().setGlobalDefines(globalDefines);

        // Only set up the shadow casting shaders once our global defines have been set
        mShadowManager->setupShaders(mResourceSystem->getSceneManager()->getShaderManager());

        mNavMesh = std::make_unique<NavMesh>(mRootNode, mWorkQueue, Settings::navigator().mEnableNavMeshRender,
            Settings::navigator().mNavMeshRenderMode);
        mActorsPaths = std::make_unique<ActorsPaths>(mRootNode, Settings::navigator().mEnableAgentsPathsRender);
        mRecastMesh = std::make_unique<RecastMesh>(mRootNode, Settings::navigator().mEnableRecastMeshRender);
        mPathgrid = std::make_unique<Pathgrid>(mRootNode);

        mObjects = std::make_unique<Objects>(mResourceSystem, sceneRoot, unrefQueue, mNegativeLightTracker, mGpuScene.get());

        // The Vulkan entry has no OSG context.
        if (getenv("OPENMW_DONT_PRECOMPILE") == nullptr && mViewer->getCamera()->getGraphicsContext() != nullptr)
        {
            mViewer->setIncrementalCompileOperation(new SceneUtil::GameplayCompileOperation(mViewer->getViewerStats(),
                std::max(Settings::cells().mTargetFramerate.get(), Settings::video().mFramerateLimit.get())));
        }

        mDebugDraw = new Debug::DebugDrawer(mResourceSystem->getSceneManager()->getShaderManager());
        mDebugDraw->setNodeMask(Mask_Debug);
        sceneRoot->addChild(mDebugDraw);

        mResourceSystem->getSceneManager()->setIncrementalCompileOperation(mViewer->getIncrementalCompileOperation());

        mEffectManager = std::make_unique<EffectManager>(sceneRoot, mResourceSystem, mGpuScene.get());

        const std::string& normalMapPattern = Settings::shaders().mNormalMapPattern;
        const std::string& heightMapPattern = Settings::shaders().mNormalHeightMapPattern;
        const std::string& specularMapPattern = Settings::shaders().mTerrainSpecularMapPattern;
        const bool useTerrainNormalMaps = Settings::shaders().mAutoUseTerrainNormalMaps;
        const bool useTerrainSpecularMaps = Settings::shaders().mAutoUseTerrainSpecularMaps;

        mTerrainStorage = std::make_unique<TerrainStorage>(mResourceSystem, normalMapPattern, heightMapPattern,
            useTerrainNormalMaps, specularMapPattern, useTerrainSpecularMaps);

        WorldspaceChunkMgr& chunkMgr = getWorldspaceChunkMgr(ESM::Cell::sDefaultWorldspaceId);
        mTerrain = chunkMgr.mTerrain.get();
        mGroundcover = chunkMgr.mGroundcover.get();
        mObjectPaging = chunkMgr.mObjectPaging.get();

        mStateUpdater = new SceneUtil::StateUpdater();
        sceneRoot->addUpdateCallback(mStateUpdater);

        mSharedUniformStateUpdater = new SceneUtil::SharedUniformStateUpdater(Settings::fog().mSkyBlendingStart);
        rootNode->addUpdateCallback(mSharedUniformStateUpdater);

        // A default on the outer root resets this uniform outside the world
        // subtree. UI/local-map cameras also explicitly override it to false.
        osg::StateSet* rootStateSet = rootNode->getOrCreateStateSet();
        rootStateSet->addUniform(new osg::Uniform("locationRenderingProfileActive", false));
        rootStateSet->addUniform(
            new osg::Uniform("ordinaryAutoUseObjectNormalMaps", Settings::shaders().mAutoUseObjectNormalMaps));
        rootStateSet->addUniform(
            new osg::Uniform("ordinaryAutoUseObjectSpecularMaps", Settings::shaders().mAutoUseObjectSpecularMaps));
        mStateUpdater->setOrdinaryAutomaticObjectMaps(Settings::shaders().mAutoUseObjectNormalMaps,
            Settings::shaders().mAutoUseObjectSpecularMaps);

        mPerViewUniformStateUpdater = new SceneUtil::PerViewUniformStateUpdater(mResourceSystem->getSceneManager(),
            mResourceSystem->getSceneManager()->getShaderManager().reserveGlobalTextureUnits(
                Shader::ShaderManager::Slot::OpaqueDepthTexture),
            mResourceSystem->getSceneManager()->getShaderManager().reserveGlobalTextureUnits(
                Shader::ShaderManager::Slot::OpaqueColorTexture));
        rootNode->addCullCallback(mPerViewUniformStateUpdater);

        mPostProcessor = new PostProcessor(*this, viewer, mRootNode, resourceSystem->getVFS());
        if (mGpuScene != nullptr)
            mGpuScene->setPostProcessor(mPostProcessor.get());
        resourceSystem->getSceneManager()->setOpaqueDepthTex(
            mPostProcessor->getTexture(PostProcessor::Tex_OpaqueDepth, 0),
            mPostProcessor->getTexture(PostProcessor::Tex_OpaqueDepth, 1));
        resourceSystem->getSceneManager()->setOpaqueColorTex(
            mPostProcessor->getTexture(PostProcessor::Tex_OpaqueColor, 0),
            mPostProcessor->getTexture(PostProcessor::Tex_OpaqueColor, 1));
        resourceSystem->getSceneManager()->setSupportsNormalsRT(mPostProcessor->getSupportsNormalsRT());
        resourceSystem->getSceneManager()->setWeatherParticleOcclusion(Settings::shaders().mWeatherParticleOcclusion);

        // water goes after terrain for correct waterculling order
        mWater = std::make_unique<Water>(sceneRoot->getParent(0), sceneRoot, mResourceSystem,
            mViewer->getIncrementalCompileOperation(), mGpuScene.get());
        mPostProcessor->setupTransparentBin(mWater.get());

        mCamera = std::make_unique<Camera>(mViewer->getCamera());

        mScreenshotManager = std::make_unique<ScreenshotManager>(viewer);

        mViewer->setLightingMode(osgViewer::View::NO_LIGHT);

        mSunLight = std::make_shared<SceneUtil::Light>();
        mSunLight->setDiffuse(osg::Vec4f(0, 0, 0, 1));
        mSunLight->setAmbient(osg::Vec4f(0, 0, 0, 1));
        mSunLight->setSpecular(osg::Vec4f(0, 0, 0, 0));
        mSunLight->setConstantAttenuation(1.f);
        sceneRoot->setSunlight(mSunLight);

        sceneRoot->getOrCreateStateSet()->setMode(GL_CULL_FACE, osg::StateAttribute::ON);
        sceneRoot->getOrCreateStateSet()->setMode(GL_NORMALIZE, osg::StateAttribute::ON);
        osg::ref_ptr<SceneUtil::Material> defaultMat(new SceneUtil::Material);
        defaultMat->updateStateSet(sceneRoot->getOrCreateStateSet());
        sceneRoot->getOrCreateStateSet()->setAttribute(defaultMat);
        if (mGpuScene != nullptr)
            mGpuScene->setDefaultMaterial(defaultMat);
        sceneRoot->getOrCreateStateSet()->addUniform(new osg::Uniform("distortionStrength", 0.f));
        sceneRoot->getOrCreateStateSet()->addUniform(new osg::Uniform("alpha", 1.f));
        sceneRoot->getOrCreateStateSet()->addUniform(new osg::Uniform("actorFade", 1.f));
        sceneRoot->getOrCreateStateSet()->addUniform(new osg::Uniform("effectFade", 0.f));

        resourceSystem->getSceneManager()->setUpNormalsRTForStateSet(sceneRoot->getOrCreateStateSet(), true);

        mFog = std::make_unique<FogManager>();
        mCapture = std::make_unique<CaptureManager>(viewer, *this, *mFog);

        mSky = std::make_unique<SkyManager>(sceneRoot, mRootNode, mViewer->getCamera(),
            resourceSystem->getSceneManager(), mSkyBlending, mGpuScene.get());
        if (mSkyBlending)
        {
            int skyTextureUnit = mResourceSystem->getSceneManager()->getShaderManager().reserveGlobalTextureUnits(
                Shader::ShaderManager::Slot::SkyTexture);
            mPerViewUniformStateUpdater->enableSkyRTT(skyTextureUnit, mSky->getSkyRTT());
        }

        osg::Camera::CullingMode cullingMode = osg::Camera::DEFAULT_CULLING | osg::Camera::FAR_PLANE_CULLING;

        if (!Settings::camera().mSmallFeatureCulling)
            cullingMode &= ~(osg::CullStack::SMALL_FEATURE_CULLING);
        else
        {
            mViewer->getCamera()->setSmallFeatureCullingPixelSize(Settings::camera().mSmallFeatureCullingPixelSize);
            cullingMode |= osg::CullStack::SMALL_FEATURE_CULLING;
        }

        mViewer->getCamera()->setComputeNearFarMode(osg::Camera::DO_NOT_COMPUTE_NEAR_FAR);
        mViewer->getCamera()->setCullingMode(cullingMode);
        mViewer->getCamera()->setName(Constants::SceneCamera);

        auto mask = ~(Mask_UpdateVisitor | Mask_SimpleWater | Mask_GpuProxy);
        MWBase::Environment::get().getWindowManager()->setCullMask(mask);
        NifOsg::Loader::setHiddenNodeMask(Mask_UpdateVisitor);
        NifOsg::Loader::setIntersectionDisabledNodeMask(Mask_Effect);
        NifOsg::Loader::setSoftEffectEnabled(Settings::shaders().mSoftParticles);

        mStateUpdater->setFogEnd(mViewDistance);

        // Hopefully, anything genuinely requiring the default alpha func of GL_ALWAYS explicitly sets it
        mViewer->getSceneData()->getOrCreateStateSet()->setAttribute(Shader::RemovedAlphaFunc::getInstance(GL_ALWAYS));
        // The transparent renderbin sets alpha testing on because that was faster on old GPUs. It's now slower and
        // breaks things.
        mRootNode->getOrCreateStateSet()->setMode(GL_ALPHA_TEST, osg::StateAttribute::OFF);

        if (reverseZ)
        {
            osg::ref_ptr<osg::ClipControl> clipcontrol
                = new osg::ClipControl(osg::ClipControl::LOWER_LEFT, osg::ClipControl::ZERO_TO_ONE);
            mRootNode->getOrCreateStateSet()->setAttributeAndModes(new SceneUtil::AutoDepth, osg::StateAttribute::ON);
            mRootNode->getOrCreateStateSet()->setAttributeAndModes(clipcontrol, osg::StateAttribute::ON);
        }

        SceneUtil::initTexMatForStateSet(*mViewer->getSceneData()->getOrCreateStateSet());

        mRootNode->getOrCreateStateSet()->setMode(
            GL_LIGHTING, osg::StateAttribute::OFF | osg::StateAttribute::PROTECTED | osg::StateAttribute::OVERRIDE);

        SceneUtil::setCameraClearDepth(mViewer->getCamera());

        updateProjectionMatrix();

        mViewer->getCamera()->setClearMask(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        mNegativeLightTracker->setCallback([this](const void* cell) {
            if (cell == mLocationRenderingCell)
                updateLocationRenderingProfile(mLocationRenderingCell);
        });
    }

    RenderingManager::~RenderingManager()
    {
        // Animations can outlive scene removal while queued for disposal. Never
        // leave a callback capturing a renderer whose members are being destroyed.
        mNegativeLightTracker->setCallback({});
#ifdef OPENMW_USE_VULKAN
        detachClockwork(false);
#endif
        // let background loading thread finish before we delete anything else
        mWorkQueue = nullptr;
    }

    osgUtil::IncrementalCompileOperation* RenderingManager::getIncrementalCompileOperation()
    {
        return mViewer->getIncrementalCompileOperation();
    }

    MWRender::Objects& RenderingManager::getObjects()
    {
        return *mObjects.get();
    }

    Resource::ResourceSystem* RenderingManager::getResourceSystem()
    {
        return mResourceSystem;
    }

    std::unique_ptr<InventoryPreview> RenderingManager::createInventoryPreview(const MWWorld::Ptr& character)
    {
        return std::make_unique<InventoryPreview>(mRootNode, mResourceSystem, character);
    }

    std::unique_ptr<RaceSelectionPreview> RenderingManager::createRaceSelectionPreview()
    {
        return std::make_unique<RaceSelectionPreview>(mRootNode, mResourceSystem);
    }

    std::unique_ptr<LocalMap> RenderingManager::createLocalMap()
    {
        return std::make_unique<LocalMap>(mRootNode);
    }

    const std::shared_ptr<SceneUtil::WorkQueue>& RenderingManager::getWorkQueue() const
    {
        return mWorkQueue;
    }

    Terrain::World* RenderingManager::getTerrainForPreload(ESM::RefId worldspace)
    {
        return getWorldspaceChunkMgr(worldspace).mTerrain.get();
    }

    Terrain::World* RenderingManager::getTerrain()
    {
        return mTerrain;
    }

    void RenderingManager::preloadCommonAssets(const MWWorld::WeatherStore& weathers)
    {
        auto workItem = std::make_shared<PreloadCommonAssetsWorkItem>(mResourceSystem);
        for (const MWWorld::Weather* weather : weathers)
        {
            if (!weather->mParticleEffect.empty())
                workItem->mModels.push_back(weather->mParticleEffect);
        }
        mSky->listAssetsToPreload(workItem->mModels, workItem->mTextures);
        mWater->listAssetsToPreload(workItem->mTextures);

        workItem->mModels.push_back(Settings::models().mXbaseanim);
        workItem->mModels.push_back(Settings::models().mXbaseanim1st);
        workItem->mModels.push_back(Settings::models().mXbaseanimfemale);
        workItem->mModels.push_back(Settings::models().mXargonianswimkna);

        workItem->mKeyframes.push_back(Settings::models().mXbaseanimkf);
        workItem->mKeyframes.push_back(Settings::models().mXbaseanim1stkf);
        workItem->mKeyframes.push_back(Settings::models().mXbaseanimfemalekf);
        workItem->mKeyframes.push_back(Settings::models().mXargonianswimknakf);

        workItem->mTextures.emplace_back("textures/_land_default.dds");

        mWorkQueue->addWorkItem(std::move(workItem));
    }

    double RenderingManager::getReferenceTime() const
    {
        return mViewer->getFrameStamp()->getReferenceTime();
    }

    SceneUtil::LightManager* RenderingManager::getLightRoot()
    {
        return mSceneRoot.get();
    }

    void RenderingManager::setNightEyeFactor(float factor)
    {
        if (factor != mNightEyeFactor)
        {
            mNightEyeFactor = factor;
            updateAmbient();
        }
    }

    void RenderingManager::setAmbientColour(const osg::Vec4f& colour)
    {
        mAmbientColor = colour;
        updateAmbient();
    }

    int RenderingManager::skyGetMasserPhase() const
    {
        return mSky->getMasserPhase();
    }

    int RenderingManager::skyGetSecundaPhase() const
    {
        return mSky->getSecundaPhase();
    }

    void RenderingManager::skySetMoonColour(bool red)
    {
        mSky->setMoonColour(red);
    }

    void RenderingManager::configureAmbient(const MWWorld::Cell& cell)
    {
        bool isInterior = !cell.isExterior() && !cell.isQuasiExterior();
        bool needsAdjusting = false;
        // The Vulkan entries light through clusters.
        const bool clustered
            = Settings::shaders().mClusteredLighting || Diagnostics::runtime().mRendererEntry != "opengl";
        needsAdjusting = isInterior && (!Settings::shaders().mClassicFalloff || clustered);

        osg::Vec4f ambient = SceneUtil::colourFromRGB(cell.getMood().mAmbiantColor);

        if (needsAdjusting)
        {
            constexpr float pR = 0.2126f;
            constexpr float pG = 0.7152f;
            constexpr float pB = 0.0722f;

            // we already work in linear RGB so no conversions are needed for the luminosity function
            float relativeLuminance = pR * ambient.r() + pG * ambient.g() + pB * ambient.b();
            const float minimumAmbientLuminance = Settings::shaders().mMinimumInteriorBrightness;
            if (relativeLuminance < minimumAmbientLuminance)
            {
                // brighten ambient so it reaches the minimum threshold but no more, we want to mess with content data
                // as least we can
                if (ambient.r() == 0.f && ambient.g() == 0.f && ambient.b() == 0.f)
                    ambient = osg::Vec4(
                        minimumAmbientLuminance, minimumAmbientLuminance, minimumAmbientLuminance, ambient.a());
                else
                    ambient *= minimumAmbientLuminance / relativeLuminance;
            }
        }

        // The Vulkan entries dim the cell's own light.
        const float fill = Settings::effectiveShading().mInteriorFill;
        setAmbientColour(SceneUtil::scaleInteriorFill(ambient, fill, isInterior));

        const osg::Vec4f diffuse = SceneUtil::scaleInteriorFill(
            SceneUtil::colourFromRGB(cell.getMood().mDirectionalColor), fill, isInterior);

        setSunColour(diffuse, diffuse, 0.f);
        // This is total nonsense but it's what Morrowind uses
        static const osg::Vec4f interiorSunPos
            = osg::Vec4f(-1.f, osg::DegreesToRadians(45.f), osg::DegreesToRadians(45.f), 0.f);
        mPostProcessor->getStateUpdater()->setSunPos(interiorSunPos, false);
        mPostProcessor->getStateUpdater()->setSunVec(-interiorSunPos);
        mSunLight->setPosition(interiorSunPos);
    }

    void RenderingManager::setSunColour(const osg::Vec4f& diffuse, const osg::Vec4f& specular, float sunVis)
    {
        // need to wrap this in a StateUpdater?
        mSunLight->setDiffuse(diffuse);
        mSunLight->setSpecular(osg::Vec4f(specular.x(), specular.y(), specular.z(), specular.w() * sunVis));

        mPostProcessor->getStateUpdater()->setSunColor(diffuse);
        mPostProcessor->getStateUpdater()->setSunVis(sunVis);
    }

    void RenderingManager::setLightning(const Lightning& lightning)
    {
#ifdef OPENMW_USE_VULKAN
        mFlash = 0.f;
        mBolt = 0.f;
        mBoltGlow = 0.f;
        mBranchGlow = 0.f;
        mCloudGlow = 0.f;
        const float setting = Settings::effectiveWeather().mLightningStrength;
        if (setting <= 0.f || (lightning.mTurn <= 0.f && lightning.mDirect >= 1.f)
            || Diagnostics::runtime().mRendererEntry == "opengl")
        {
            mSky->showBolt(false);
            return;
        }
        showBolt(lightning, setting);
        const Clockwork::LightningLight pulse = Clockwork::lightningLight(mSunLight->getPosition(), mAmbientColor,
            mSunLight->getDiffuse(), mSunLight->getSpecular(), lightning, setting);
        mFlash = pulse.mStrength;
        mBolt = pulse.mBolt;
        mAmbientColor = pulse.mAmbient;
        updateAmbient();
        mSunLight->setPosition(pulse.mPosition);
        mSunLight->setDiffuse(pulse.mDiffuse);
        mSunLight->setSpecular(pulse.mSpecular);
        mPostProcessor->getStateUpdater()->setSunVec(-pulse.mPosition);
        mPostProcessor->getStateUpdater()->setSunColor(pulse.mDiffuse);
#else
        (void)lightning;
#endif
    }

    float RenderingManager::getBoltDistance() const
    {
        return std::min(mFog->getFogEnd(false), mViewDistance * Settings::fog().mSkyBlendingStart);
    }

#ifdef OPENMW_USE_VULKAN
    void RenderingManager::showBolt(const Lightning& lightning, float setting)
    {
        mBoltGlow = lightning.mChannel * setting;
        mBoltTint = lightning.mTint;
        mBranchGlow = lightning.mBranches * setting;
        mCloudGlow = lightning.mCloud * setting;
        mSky->showBolt(mBoltGlow > 0.f);
        if (mCloudGlow <= 0.f || mBoltSeed == lightning.mSeed)
            return;
        CLOCKWORK_SCOPE("clockwork.bolt");
        // Land heights; water covers whatever lies below it.
        const float water = mWater->isVisible() ? mWater->getHeight() : std::numeric_limits<float>::lowest();
        const Clockwork::BoltGround ground
            = [this, water](float x, float y) { return std::max(mTerrain->getHeightAt(osg::Vec3f(x, y, 0.f)), water); };
        const osg::Vec3f eye = mViewer->getCamera()->getInverseViewMatrix().getTrans();
        // Whatever fog and sky blend leave visible hides it.
        const float fogStart = mFog->getFogStart(false);
        const float fogEnd = mFog->getFogEnd(false);
        const float hidden = getBoltDistance();
        // It lands behind land that still reads through the fog.
        const float reach = std::min(fogStart + sBoltFogReach * (fogEnd - fogStart), hidden);
        const Clockwork::BoltShape shape
            = Clockwork::landBolt(lightning.mSeed, lightning.mDirection, ground, eye, reach);
        mSky->setBolt(*Clockwork::boltGeometry(shape, hidden));
        mBoltTop = shape.mTop;
        mBoltSeed = lightning.mSeed;
    }
#endif

    const osg::Vec4f& RenderingManager::getSunLightPosition() const
    {
        return mSunLight->getPosition();
    }

    void RenderingManager::setSunDirection(const osg::Vec3f& direction)
    {
        osg::Vec3f position = -direction;

        // This is based on the exterior sun orbit and won't make sense for interiors, see WeatherManager::update
        position.z() = 400.f - std::abs(position.x());

        // Zero at sunrise and at nightfall.
        mSunHeight = position.z() / 400.f;

        // The sun is not always synchronized with the sunlight because reasons
        const osg::Vec3f sunlightPos = Settings::shaders().mMatchSunlightToSun ? position : -direction;
        // need to wrap this in a StateUpdater?
        mSunLight->setPosition(osg::Vec4f(sunlightPos, 0.f));

        mSky->setSunDirection(position);
        mSkySun = position;

        mPostProcessor->getStateUpdater()->setSunPos(osg::Vec4f(position, 0.f), mNight);
        mPostProcessor->getStateUpdater()->setSunVec(osg::Vec4f(-sunlightPos, 0.f));
    }

    void RenderingManager::loadLocationRenderingProfiles(
        const std::filesystem::path& file, const std::vector<std::string>& activeContent)
    {
        updateLocationRenderingProfile(nullptr);
        mLocationRenderingProfiles.load(file, activeContent);

        const auto& profiles = mLocationRenderingProfiles.profiles();
        const bool profileUsesNormalMaps = std::any_of(profiles.begin(), profiles.end(), [](const auto& profile) {
            return profile.mShaders.mAutoUseObjectNormalMaps;
        });
        const bool profileUsesSpecularMaps = std::any_of(profiles.begin(), profiles.end(), [](const auto& profile) {
            return profile.mShaders.mAutoUseObjectSpecularMaps;
        });
        mResourceSystem->getSceneManager()->setAutoUseNormalMaps(
            Settings::shaders().mAutoUseObjectNormalMaps || profileUsesNormalMaps);
        mResourceSystem->getSceneManager()->setAutoUseSpecularMaps(
            Settings::shaders().mAutoUseObjectSpecularMaps || profileUsesSpecularMaps);
    }

    void RenderingManager::updateLocationRenderingProfile(const MWWorld::Cell* cell)
    {
        mLocationRenderingCell = cell;
        const bool ordinaryNormalMaps = Settings::shaders().mAutoUseObjectNormalMaps;
        const bool ordinarySpecularMaps = Settings::shaders().mAutoUseObjectSpecularMaps;
        mStateUpdater->setOrdinaryAutomaticObjectMaps(ordinaryNormalMaps, ordinarySpecularMaps);
        if (osg::StateSet* rootStateSet = mRootNode->getStateSet())
        {
            if (osg::Uniform* normalMaps = rootStateSet->getUniform("ordinaryAutoUseObjectNormalMaps"))
                normalMaps->set(ordinaryNormalMaps);
            if (osg::Uniform* specularMaps = rootStateSet->getUniform("ordinaryAutoUseObjectSpecularMaps"))
                specularMaps->set(ordinarySpecularMaps);
        }
        const LocationRenderingProfile* profile = cell && Settings::shaders().mLocationRenderingProfiles
            ? mLocationRenderingProfiles.find(
                  cell->getNameId(), cell->isExterior(), mNegativeLightTracker->count(cell) != 0)
            : nullptr;
        mLocationProfileFlags = (ordinaryNormalMaps ? 1u << 5 : 0u) | (ordinarySpecularMaps ? 1u << 6 : 0u);
        if (profile)
        {
            const LocationRenderingShaderSettings& shaders = profile->mShaders;
            mLocationProfileFlags |= 1u | (shaders.mClampLighting ? 1u << 1 : 0u)
                | (shaders.mForcePerPixelLighting ? 1u << 2 : 0u)
                | (shaders.mAutoUseObjectNormalMaps ? 1u << 3 : 0u)
                | (shaders.mAutoUseObjectSpecularMaps ? 1u << 4 : 0u);
            mStateUpdater->setLocationRenderingProfile(true, shaders.mClampLighting,
                shaders.mForcePerPixelLighting, shaders.mAutoUseObjectNormalMaps,
                shaders.mAutoUseObjectSpecularMaps);
        }
        else
            mStateUpdater->setLocationRenderingProfile(false, false, false, true, true);

        const std::string_view profileId = profile ? std::string_view(profile->mId) : std::string_view{};
        if (profileId != mActiveLocationRenderingProfile)
        {
            if (!profile)
                Log(Debug::Info) << "Location rendering profile: ordinary rendering restored";
            else
                Log(Debug::Info) << "Location rendering profile: '" << profile->mName << "' active in "
                                 << cell->getNameId();
            mActiveLocationRenderingProfile = profileId;
        }
    }

    void RenderingManager::addCell(const MWWorld::CellStore* store)
    {
        mPathgrid->addCell(store);

        mWater->changeCell(store);

        if (store->getCell()->isExterior())
        {
            enableTerrain(true, store->getCell()->getWorldSpace());
            mTerrain->loadCell(store->getCell()->getGridX(), store->getCell()->getGridY());
        }
    }
    void RenderingManager::removeCell(const MWWorld::CellStore* store)
    {
        mPathgrid->removeCell(store);
        mActorsPaths->removeCell(store);
        mObjects->removeCell(store);

        if (store->getCell()->isExterior())
        {
            getWorldspaceChunkMgr(store->getCell()->getWorldSpace())
                .mTerrain->unloadCell(store->getCell()->getGridX(), store->getCell()->getGridY());
        }

        mWater->removeCell(store);
    }

    void RenderingManager::enableTerrain(bool enable, ESM::RefId worldspace)
    {
        if (!enable)
            mWater->setCullCallback(nullptr);
        else
        {
            WorldspaceChunkMgr& newChunks = getWorldspaceChunkMgr(worldspace);
            if (newChunks.mTerrain.get() != mTerrain)
            {
                mTerrain->enable(false);
                mTerrain = newChunks.mTerrain.get();
                mGroundcover = newChunks.mGroundcover.get();
                mObjectPaging = newChunks.mObjectPaging.get();
            }
        }
        mTerrain->enable(enable);
#ifdef OPENMW_USE_VULKAN
        mTerrainWorldspace = enable ? worldspace : ESM::RefId();
#endif
    }

    void RenderingManager::setSkyEnabled(bool enabled)
    {
        mSky->setEnabled(enabled);
        if (enabled)
            mShadowManager->enableOutdoorMode();
        else
            mShadowManager->enableIndoorMode(Settings::shadows());
        mPostProcessor->getStateUpdater()->setIsInterior(!enabled);
    }

    bool RenderingManager::toggleBorders()
    {
        bool borders = !mTerrain->getBordersVisible();
        mTerrain->setBordersVisible(borders);
        return borders;
    }

    void RenderingManager::prepareGpuScene(Loading::Listener& listener, bool discover)
    {
        if (mGpuScene == nullptr || !mGpuScene->isEnabled())
            return;
#ifdef OPENMW_USE_VULKAN
        // The first frame after the load has the camera.
        Clockwork::PipelineTable* const table = mClockwork != nullptr ? mGpuScene->pipelines() : nullptr;
        mCompileAfterLoad = discover && table != nullptr;
        if (mCompileAfterLoad)
        {
            mCompileRounds = std::make_unique<Clockwork::DiscoveryRounds>(table->progress());
            mLoadHidden = true;
        }
#else
        (void)discover;
#endif
        mGpuScene->capture(*mSceneRoot, GpuProducer::Scene);
        const unsigned int total = mGpuScene->getPendingWork();
#ifdef OPENMW_USE_VULKAN
        // Arrival frames draw whole sun maps at once.
        const auto redraw = [this] {
            for (SceneUtil::FarShadowMap* const map : { mShadowManager->getFarShadows(), mShadowManager->getGiSun() })
                if (map != nullptr)
                    map->refresh();
        };
#endif
        if (total == 0)
        {
#ifdef OPENMW_USE_VULKAN
            redraw();
#endif
            return;
        }
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
            listener.setLabel("#{OMWEngine:UploadingScene}");
#endif
        listener.setProgressRange(total);
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            // The record thread uploads each packet.
            Clockwork::drawLoadingFrames(
                *mViewer, sCompileFrames, [this] { return mGpuScene->getPendingWork(); },
                [&](unsigned int pending) {
                    listener.setProgress(total - pending);
                    mClockwork->frame(*mViewer, Clockwork::FrameKind::Loading);
                });
            listener.setProgress(total);
            redraw();
        }
#endif
    }

    bool RenderingManager::toggleRenderMode(RenderMode mode)
    {
        if (mode == Render_CollisionDebug || mode == Render_Pathgrid)
            return mPathgrid->toggleRenderMode(mode);
        else if (mode == Render_Wireframe || mode == Render_WireframeDepth)
        {
#ifdef OPENMW_USE_VULKAN
            // The reset drops a state set records read.
            if (mClockwork != nullptr)
                mClockwork->quiesce();
#endif
            bool wireframe = !mStateUpdater->getWireframe();
            mStateUpdater->setWireframe(wireframe);
            mGpuOcclusion = !wireframe || mode == Render_WireframeDepth;
            if (mGpuScene != nullptr)
            {
                mGpuScene->setOcclusionEnabled(mGpuOcclusion);
#ifdef OPENMW_USE_VULKAN
                discoverPipelines();
#endif
                Log(Debug::Info) << "GPU occlusion " << (mGpuOcclusion ? "on" : "off");
            }
            return wireframe;
        }
        else if (mode == Render_Water)
        {
            const bool enabled = mWater->toggle();
            mStateUpdater->setWaterEnabled(mWater->isVisible());
            return enabled;
        }
        else if (mode == Render_Scene)
        {
            const auto wm = MWBase::Environment::get().getWindowManager();
            unsigned int mask = wm->getCullMask();
            bool enabled = !(mask & sToggleWorldMask);
            if (enabled)
                mask |= sToggleWorldMask;
            else
                mask &= ~sToggleWorldMask;
            mWater->showWorld(enabled);
            wm->setCullMask(mask);
            return enabled;
        }
        else if (mode == Render_NavMesh)
        {
            return mNavMesh->toggle();
        }
        else if (mode == Render_ShadowTerm || mode == Render_GIOnly || mode == Render_GIRaymarchOnly)
        {
#ifdef OPENMW_USE_VULKAN
            if (mClockwork == nullptr)
                return false;
            // A define, so the view off costs nothing.
            Shader::ShaderManager& shaders = mResourceSystem->getSceneManager()->getShaderManager();
            Shader::ShaderManager::DefineMap defines = shaders.getGlobalDefines();
            const char* key = mode == Render_ShadowTerm ? "shadowTermView" : "giView";
            const char* selected = mode == Render_GIRaymarchOnly ? "2" : "1";
            const bool enabled = defines[key] != selected;
            defines[key] = enabled ? selected : "0";
            mClockwork->quiesce();
            mViewer->stopThreading();
            shaders.setGlobalDefines(defines);
            mViewer->startThreading();
            return enabled;
#else
            return false;
#endif
        }
        else if (mode == Render_ActorsPaths)
        {
            return mActorsPaths->toggle();
        }
        else if (mode == Render_RecastMesh)
        {
            return mRecastMesh->toggle();
        }
        return false;
    }

    void RenderingManager::configureFog(const MWWorld::Cell& cell)
    {
        mFog->configure(mViewDistance, cell);
    }

    void RenderingManager::configureFog(
        float fogDepth, float underwaterFog, float dlFactor, float dlOffset, const osg::Vec4f& color)
    {
        mFog->configure(mViewDistance, fogDepth, underwaterFog, dlFactor, dlOffset, color);
        mWeatherFogDepth = fogDepth;
    }

    SkyManager* RenderingManager::getSkyManager()
    {
        return mSky.get();
    }

    void RenderingManager::updateRaycasts()
    {
        if (mGpuScene == nullptr)
            return;
        // Hits hold actor refs; drain them.
        std::vector<GpuScene::RayHit> hits = mGpuScene->takeRayHits();
        for (const GpuScene::RayHit& hit : hits)
        {
            const auto found = mPendingRays.find(hit.mId);
            if (found == mPendingRays.end())
                continue;
            PendingRay pending = std::move(found->second);
            mPendingRays.erase(found);

            RayResult result;
            if (!hit.mValid)
                result = castSceneRay(pending.mOrigin, pending.mDest, pending.mIgnorePlayer, pending.mIgnoreActors,
                    pending.mIgnoreTerrain, pending.mIgnoreList, false);
            else if (!hit.mHit)
                result = pending.mCpuResult;
            else
            {
                RayResult gpu = makeGpuResult(hit, pending.mOrigin, pending.mDest);
                if (!gpu.mHit)
                    result = castSceneRay(pending.mOrigin, pending.mDest, pending.mIgnorePlayer, pending.mIgnoreActors,
                        pending.mIgnoreTerrain, pending.mIgnoreList, false);
                else if (!pending.mCpuResult.mHit || gpu.mRatio < pending.mCpuResult.mRatio)
                    result = gpu;
                else
                    result = pending.mCpuResult;
            }
            pending.mCallback(result);
        }
    }

    void RenderingManager::update(float dt, bool paused)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
            mClockwork->retryShadows();
        const auto weather = Settings::effectiveWeather();
#endif
        updateRaycasts();
        reportStats();
        mObjects->flushGpuRefresh();
        // Selects paged night-day children.
        if (mGpuScene != nullptr)
        {
            mGpuScene->advanceFades(dt);
            mGpuScene->setNightDayMode(MWBase::Environment::get().getWorld()->getNightDayMode());
            mGpuScene->setFadeDistance(mViewDistance);
        }

        Shader::ShaderManager& shaders = mResourceSystem->getSceneManager()->getShaderManager();
#ifdef OPENMW_USE_VULKAN
        shaders.update(*mViewer, [this] {
            if (mClockwork != nullptr)
            {
                mClockwork->quiesce();
                mClockwork->checkPreparation();
            }
        });
#else
        shaders.update(*mViewer);
#endif

        mWater->setRainIntensity(mSky->getRainRipplesEnabled() ? mSky->getPrecipitationAlpha() : 0.f);

        mWater->update(dt, paused);
        if (!paused)
        {
            mEffectManager->update(dt);
            mSky->update(dt);

            const MWWorld::Ptr& player = mPlayerAnimation->getPtr();
            osg::Vec3f playerPos(player.getRefData().getPosition().asVec3());

            float windSpeed = mSky->getBaseWindSpeed();
            mSharedUniformStateUpdater->setWindSpeed(windSpeed);
            mSharedUniformStateUpdater->setPlayerPos(playerPos);
#ifdef OPENMW_USE_VULKAN
            if (mFogGloom != nullptr)
            {
                // The sky's sun fades in near the horizon.
                const float sunDisc = mNight ? 0.f : std::clamp(mSunHeight / 0.1f, 0.f, 1.f);
                mFogGloom->advance({ weather.mFogHeight, weather.mFogWisps, weather.mFogSkyLight, weather.mFogStorms },
                    { windSpeed, mSky->getWindDirection(), mSky->getStormShare(), mSkySun, sunDisc }, dt);
            }
#endif
        }
#ifdef OPENMW_USE_VULKAN
        if (mWeatherLight != nullptr)
        {
            const float softness = Settings::effectiveShading().mSunShadowSoftness;
            mWeatherLight->advance({ weather.mCloudShadows, weather.mSkyLight, weather.mBacklitFoliage,
                                       weather.mSkyVisibility, weather.mRainbow, softness, weather.mSunShadowWeather,
                                       weather.mCaustics, weather.mUnderwaterShafts },
                weatherSky(), paused ? 0.f : dt);
        }
        if (mSurfaceWeather != nullptr)
        {
            updateSurfaceWeather();
            const bool exterior = mSky->isEnabled();
            // Marked surfaces read the roof map.
            const bool marked = exterior && weather.mSurfaceWeather > 0.f && mSurfaceWeather->maximum().any();
            mSky->setSurfaceCover(marked);
            const bool mirrored = marked && mSurfaceWeather->maximum().mWet > 0.f && weather.mPuddleReflections;
            if (mirrored && mPuddleReflections == nullptr)
                createPuddleReflections();
            if (mPuddleReflections != nullptr)
                mPuddleReflections->setNodeMask(mirrored ? Mask_Water : 0u);
        }
#endif

        updateNavMesh();
        updateRecastMesh();

        if (mUpdateProjectionMatrix)
        {
            mUpdateProjectionMatrix = false;
            updateProjectionMatrix();
        }
        mCamera->update(dt, paused);

        const auto& shadowSettings = Settings::shadows();
        const Settings::EffectiveShading shading = Settings::effectiveShading();
        SceneUtil::LocalShadowManager* const localShadows = mShadowManager->getLocalShadows();
        if (localShadows != nullptr)
        {
            const bool indoor = !mSky->isEnabled();
            const bool everyLight
                = indoor ? shadowSettings.mEnableIndoorShadows.get() : mNight && shading.mNightActorShadows;
            // The player's own light always casts.
            const SceneUtil::LightSource* const carried = everyLight ? nullptr : getCarriedLight();
            const bool localMode = shadowSettings.mEnableShadows && shading.mLocalActorShadows
                && (shadowSettings.mActorShadows || shadowSettings.mPlayerShadows)
                && (everyLight || carried != nullptr);
            localShadows->prepare(localMode, mCamera->getPosition(), getIndoorShadowCastingMask(), !indoor);
            localShadows->limitToLight(carried);
            localShadows->setBlockerScene(
                mGpuScene != nullptr && mGpuScene->isEnabled() ? mGpuScene->getNode() : nullptr);
            localShadows->clearCasters();
            if (localMode)
            {
                if (mPlayerAnimation)
                    localShadows->addCaster(mPlayerAnimation->getPtr().getRefData().getBaseNode(), true);
                mObjects->addShadowCasters(*localShadows);
            }
        }
        if (SceneUtil::WorldShadowManager* const world = mShadowManager->getWorldShadows())
            world->prepare(
                shadowSettings.mEnableShadows && shading.mWorldCubes && mGpuScene != nullptr && mGpuScene->isEnabled(),
                mCamera->getPosition());

        float fogStart = mFog->getFogStart(false);
        float fogEnd = mFog->getFogEnd(false);
        osg::Vec4f fogColor = mFog->getFogColor(false);

        float fogUnderwaterStart = mFog->getFogStart(true);
        float fogUnderwaterEnd = mFog->getFogEnd(true);
        osg::Vec4f fogUnderwaterColor = mFog->getFogColor(true);

        bool isUnderwater = mWater->isUnderwater(mCamera->getPosition());

        mStateUpdater->setFogColor(fogColor);
        mStateUpdater->setFogStart(fogStart);
        mStateUpdater->setFogEnd(fogEnd);
        mStateUpdater->setUnderwaterFogStart(fogUnderwaterStart);
        mStateUpdater->setUnderwaterFogEnd(fogUnderwaterEnd);
        mStateUpdater->setUnderwaterFogColor(fogUnderwaterColor);

        mViewer->getCamera()->setClearColor(isUnderwater ? fogUnderwaterColor : fogColor);

        auto world = MWBase::Environment::get().getWorld();
        const auto& stateUpdater = mPostProcessor->getStateUpdater();

        stateUpdater->setFogRange(fogStart, fogEnd);
        stateUpdater->setNearFar(mNearClip, mViewDistance);
        stateUpdater->setIsUnderwater(isUnderwater);
        stateUpdater->setFogColor(fogColor);
        stateUpdater->setGameHour(world->getTimeStamp().getHour());
        stateUpdater->setWeatherId(world->getCurrentWeatherScriptId());
        stateUpdater->setNextWeatherId(world->getNextWeatherScriptId());
        stateUpdater->setWeatherTransition(world->getWeatherTransition());
        stateUpdater->setWindSpeed(world->getWindSpeed());
        stateUpdater->setSkyColor(mSky->getSkyColor());
        mPostProcessor->setUnderwaterFlag(isUnderwater);
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            mClockwork->setSceneState(makeSceneState(dt));
            if (mHorizon != nullptr)
                mHorizon->update(
                    mCamera->getPosition(), mViewDistance, mTerrainWorldspace == ESM::Cell::sDefaultWorldspaceId, dt);
            mClockwork->setLocalShadows(localShadows);
            mClockwork->setWorldShadows(mShadowManager->getWorldShadows());
            SceneUtil::FarShadowMap* const far = mShadowManager->getFarShadows();
            if (far != nullptr)
                far->setReach(mViewDistance);
            mClockwork->setFarShadows(far);
            SceneUtil::FarShadowMap* const gi = mShadowManager->getGiSun();
            if (gi != nullptr)
            {
                // Exteriors on cards with the voxel grid draw it.
                const bool voxels
                    = mClockwork->device().caps().mDiscrete && Settings::effectiveShading().mIndirectLight > 0.f;
                gi->setReach(voxels && mSky->isEnabled() ? sGiSunReach : 0.f);
            }
            mClockwork->setGiSun(gi);
            std::vector<SceneUtil::ActorCapsule> capsules;
            if (Settings::effectiveShading().mActorContactOcclusion)
            {
                capsules.reserve(sOcclusionActors * SceneUtil::sActorCapsules);
                mObjects->addOcclusionCapsules(mCamera->getPosition(), sOcclusionReach, sOcclusionActors, dt, capsules);
            }
            mClockwork->setActorCapsules(std::move(capsules));
            // A resize or failed slot allocation changes the layers.
            if (mGpuScene->layersDrawn() != mSunVolumeLayers)
                applySunVolume();
            compilePipelines();
        }
#endif
    }

#ifdef OPENMW_USE_VULKAN
    void RenderingManager::discoverPipelines()
    {
        if (Clockwork::PipelineTable* const table = mGpuScene != nullptr ? mGpuScene->pipelines() : nullptr)
        {
            mCompileRounds = std::make_unique<Clockwork::DiscoveryRounds>(table->progress());
            mCompileAfterLoad = true;
        }
    }

    void RenderingManager::applySunVolume()
    {
        bool layers = false;
        mSunVolumeLayers = mGpuScene != nullptr ? mGpuScene->layersDrawn() : std::nullopt;
        if (mGpuScene != nullptr)
        {
            // Before a frame reports, the presented size and samples.
            const Clockwork::PresentState present = mClockwork->presentState();
            const Settings::VideoCategory& video = Settings::video();
            const std::uint32_t width
                = present.mWidth != 0 ? present.mWidth : static_cast<std::uint32_t>(video.mResolutionX.get());
            const std::uint32_t height
                = present.mHeight != 0 ? present.mHeight : static_cast<std::uint32_t>(video.mResolutionY.get());
            layers = mGpuScene->layersExpected(width, height, mClockwork->device().caps().mSamples);
        }
        mSunLayers = layers;
        Shader::ShaderManager& shaders = mResourceSystem->getSceneManager()->getShaderManager();
        Shader::ShaderManager::DefineMap defines = shaders.getGlobalDefines();
        // Only layers run the volume; without them cascades stay.
        const std::string wanted = layers && Settings::effectiveShading().mIndirectLight > 0.f ? "1" : "0";
        // Wave-uniform bindless handles sample without a loop.
        const Vulkan::VulkanCaps& caps = mClockwork->device().caps();
        const std::string subgroups = caps.mFragmentSubgroups && caps.mImageIndexLoops ? "1" : "0";
        const std::string early = caps.mFloatBlend ? "1" : "0";
        if (defines["sunVolume"] == wanted && defines["bindlessSubgroups"] == subgroups
            && defines["earlyBlockers"] == early)
            return;
        defines["sunVolume"] = wanted;
        defines["bindlessSubgroups"] = subgroups;
        defines["earlyBlockers"] = early;
        mClockwork->quiesce();
        mViewer->stopThreading();
        shaders.setGlobalDefines(defines);
        mViewer->startThreading();
    }

    void RenderingManager::compilePipelines()
    {
        Clockwork::PipelineTable* const table = mGpuScene->pipelines();
        if (table == nullptr)
            return;
        // This frame draws the scene on screen.
        if (!isLoadedSceneHidden())
        {
            mHiddenShown = std::chrono::steady_clock::now();
            mHiddenSteps = 0;
        }
        const auto generation = mResourceSystem->getSceneManager()->getShaderManager().getDefineGeneration();
        // Shadow settings change slot keys without a define.
        const bool slots = mClockwork->slotSurface();
        // Post chains change normals, distortion and depth keys.
        const bool postChanged = mClockwork->takePostChange();
        if (mCompileGeneration != generation || mCompileSlots != slots || postChanged)
        {
            if (mCompileGeneration != generation)
                lendHelpers(true);
            mSlotsChanged = mSlotsChanged || mCompileSlots != slots;
            mPostChanged = mPostChanged || postChanged;
            mCompileGeneration = generation;
            mCompileSlots = slots;
            mCompileRounds = std::make_unique<Clockwork::DiscoveryRounds>(table->progress());
            mCompileAfterLoad = true;
        }
        // Pending chains switch only behind discovery.
        else if (mCompileRounds == nullptr && mClockwork->preparingPost())
            discoverPipelines();
        if (mCompileRounds == nullptr)
            return;
        // An unread probe goes before the next round.
        readProbes();
        if (std::exchange(mCompileAfterLoad, false))
        {
            showHidden();
            mClockwork->quiesce();
            mClockwork->checkPreparation();
            const bool slotsChanged = std::exchange(mSlotsChanged, false);
            if (std::exchange(mPostChanged, false) || slotsChanged)
            {
                const std::optional<Clockwork::PostWish> post = mClockwork->postWish();
                // Uncaptured materials need targets their preparation skipped.
                if (post.has_value()
                    && ((post->mNormalsFormat != VK_FORMAT_UNDEFINED && !mPreparedNormals)
                        || (post->mDistortionFormat != VK_FORMAT_UNDEFINED && !mPreparedDistortion)
                        || (post->mPostDepth && !mPreparedPostDepth)))
                    prepareMaterials(
                        mShaderDirectory, *MWBase::Environment::get().getWindowManager()->getLoadingScreen());
                mGpuScene->prepareWishes(
                    mCompileSlots, post.has_value() ? &*post : nullptr, slotsChanged && !mCompileSlots);
            }
            mClockwork->retryShadows();
            SceneUtil::FarShadowMap* const far = mShadowManager->getFarShadows();
            mFarCompileCycle = far != nullptr ? far->refresh() : 0;
            mGpuScene->takeTwinWaits();
            mGpuScene->setFlipDefines(otherGiDefines(mSunLayers));
            // Hidden probes queue what the loaded scene draws with.
            drawProbe();
            mProbeUnread = true;
            // The views draw next, before the world moves.
            mClockwork->discoverNext();
            return;
        }
        showHidden();
        mClockwork->quiesce();
        mClockwork->checkPreparation();
        const bool retry = mClockwork->retryShadows();
        // Hi-Z may drop the prepass in any profile it draws.
        mGpuScene->prepareProfile();
        // Builds for cells out of view keep no one waiting.
        const std::size_t twinWaits = mGpuScene->takeTwinWaits();
        const std::size_t misses = mGpuScene->takeMisses() + twinWaits;
        const Clockwork::DiscoveryRounds::Verdict verdict = mCompileRounds->next(table->progress(), misses);
        const Clockwork::CompileProgress start = mCompileRounds->start();
        if (verdict.mWait)
            showBuilds(start);
        const SceneUtil::WorldShadowManager* const world = mShadowManager->getWorldShadows();
        // Hidden rounds also fill the cleared world cubes.
        const SceneUtil::FarShadowMap* const far = mShadowManager->getFarShadows();
        const bool worldPending = world != nullptr && (world->isFilling() || world->needsDraw());
        const bool farPending = far != nullptr && far->getMode() && far->cycle() >= mFarCompileCycle
            && mClockwork->farShadowCycle() < mFarCompileCycle;
        const bool filling = retry || worldPending || farPending;
        Log(Debug::Verbose) << "Discovery round " << mCompileRounds->rounds() - 1 << " queued " << verdict.mQueued
                            << " pipelines, shadows " << worldPending << '/' << farPending << ", retries " << retry;
        // A compiled twin's pipelines queue in the next round.
        const bool compiling = twinWaits != 0;
        const bool postPending = mClockwork->preparingPost();
        const bool viewsPending = mClockwork->preparingViews();
        if (!verdict.mLast || filling || compiling || postPending || viewsPending)
        {
            showRound(start);
            mClockwork->discoverNext();
            return;
        }
        // Requests that missed no draw finish before play too.
        const bool building = table->progress().pending() != 0;
        showBuilds(start, true);
        // Draws waiting on those builds queue in one more round.
        // Game frames leave the twin switch to discovery.
        if (building || mGpuScene->twinsPending() || mGpuScene->flipPending())
        {
            mClockwork->discoverNext();
            return;
        }
        mGpuScene->finishBirths();
        const Clockwork::CompileProgress end = table->progress();
        const std::chrono::steady_clock::time_point begin = mCompileRounds->begin();
        mCompileRounds.reset();
        const std::size_t workers = table->workers();
        lendHelpers(false);
        mLoadHidden = false;
        if (end.mQueued == start.mQueued)
            return;
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
        const std::size_t tasks = end.mTasks - start.mTasks;
        Log(Debug::Info) << "Built " << end.mQueued - start.mQueued - tasks << " pipelines in " << seconds << " s on "
                         << workers << " workers, "
                         << static_cast<double>(end.mMicroseconds - start.mMicroseconds) / 1e6 << " s of builds, "
                         << tasks << " compile tasks";
        mClockwork->savePipelineCache();
    }

    void RenderingManager::lendHelpers(bool lend)
    {
        Clockwork::PipelineTable* const table = mGpuScene != nullptr ? mGpuScene->pipelines() : nullptr;
        if (table == nullptr || std::exchange(mCompileHelpers, lend) == lend)
            return;
        // Every twin and pipeline rebuilds, as in preparation.
        const std::size_t pool = table->workers();
        const std::size_t desired
            = Clockwork::compileWorkers(Misc::getUsableThreadCount(), 0, Misc::getPhysicalMemoryBytes());
        table->setHelpers(lend && desired > pool ? desired - pool : 0);
    }

    void RenderingManager::showBuilds(const Clockwork::CompileProgress& since, bool complete)
    {
        const Clockwork::PipelineTable& table = *mGpuScene->pipelines();
        Loading::Listener& listener = *MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        const auto l10n = MWBase::Environment::get().getL10nManager()->getContext("OMWEngine");
        // Discovery may queue more builds; totals wait for its end.
        Clockwork::showCompiles(table, listener, since, complete ? mCompileRounds->exactBar() : mCompileRounds->bar(),
            [&](std::size_t done, std::size_t total) {
                if (!complete)
                    return l10n->formatMessage(
                        "CompilingShadersBuilt", { "built" }, { static_cast<std::int64_t>(done) });
                return l10n->formatMessage("CompilingShaders", { "done", "total" },
                    { static_cast<std::int64_t>(done), static_cast<std::int64_t>(total) });
            });
    }

    void RenderingManager::showRound(const Clockwork::CompileProgress& since)
    {
        // Settings rounds show the builds running behind them.
        const Clockwork::CompileProgress now = mGpuScene->pipelines()->progress();
        const std::chrono::steady_clock::time_point time = std::chrono::steady_clock::now();
        if (mLoadHidden || now.pending() == 0 || time - mHiddenShown < sHiddenShown)
            return;
        mHiddenShown = time;
        Loading::Listener& listener = *MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        const auto l10n = MWBase::Environment::get().getL10nManager()->getContext("OMWEngine");
        const std::size_t done = Clockwork::compileCount(now, since).mDone;
        listener.drawLabel(
            l10n->formatMessage("CompilingShadersBuilt", { "built" }, { static_cast<std::int64_t>(done) }),
            mCompileRounds->bar().step(now, since), Clockwork::CompileBar::sRange);
    }

    void RenderingManager::showHidden()
    {
        // Settings changes in play keep the last frame.
        if (!mLoadHidden)
            return;
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (now - mHiddenShown < sHiddenShown)
            return;
        mHiddenShown = now;
        mHiddenSteps = std::min(mHiddenSteps + 1, sHiddenSteps - 1);
        Loading::Listener& listener = *MWBase::Environment::get().getWindowManager()->getLoadingScreen();
        const auto l10n = MWBase::Environment::get().getL10nManager()->getContext("OMWEngine");
        listener.drawLabel(l10n->formatMessage("FindingShaders", {}, {}), mHiddenSteps, sHiddenSteps);
    }

    void RenderingManager::drawProbe()
    {
        Clockwork::drawProbeFrame(*mViewer, [this] {
            mClockwork->probeNext();
            mClockwork->frame(*mViewer);
        });
    }

    void RenderingManager::readProbes()
    {
        if (!std::exchange(mProbeUnread, false))
            return;
        // Draws after this frame's queued one take new numbers.
        mViewer->setDone(false);
        mViewer->advance(mViewer->getFrameStamp()->getSimulationTime());
        for (int probe = 1;; ++probe)
        {
            mClockwork->quiesce();
            mClockwork->checkPreparation();
            showBuilds(mCompileRounds->start());
            // The next probe queues the compiled twins' pipelines.
            if (mGpuScene->takeTwinWaits() == 0 || probe >= sProbeFrames)
                break;
            drawProbe();
        }
        // The first round's misses waited with the probes.
        mGpuScene->takeMisses();
        showHidden();
    }
#endif

#ifdef OPENMW_USE_VULKAN
    osg::Vec4f RenderingManager::aerialHaze() const
    {
        const auto weather = Settings::effectiveWeather();
        if (!weather.mAerialPerspective || !mSky->isEnabled())
            return { 0.f, 0.f, 0.f, -1.f };
        // How far the haze turns sunward.
        constexpr float tint = 0.6f;
        // Arc fraction the lobe fades over.
        constexpr float ramp = 0.1f;
        const float strength = weather.mAerialStrength;
        // Clouds hide the lobe with the sun.
        const float lobe = mNight ? 0.f : std::min(1.f, mSunHeight / ramp) * tint * strength * mSky->getGlareView();
        const osg::Vec4f& diffuse = mSunLight->getDiffuse();
        const float grey = 0.2126f * diffuse.x() + 0.7152f * diffuse.y() + 0.0722f * diffuse.z();
        if (grey <= 0.f)
            return { 0.f, 0.f, 0.f, strength };
        // The hue alone keeps the fog's brightness.
        return { (diffuse.x() / grey - 1.f) * lobe, (diffuse.y() / grey - 1.f) * lobe,
            (diffuse.z() / grey - 1.f) * lobe, strength };
    }

    Clockwork::WeatherSky RenderingManager::weatherSky() const
    {
        Clockwork::WeatherSky sky;
        sky.mExterior = mSky->isEnabled();
        const float blend = mSky->getCloudBlend();
        for (std::size_t layer = 0; layer < sky.mLayers.size(); ++layer)
        {
            const bool next = layer == 1;
            sky.mLayers[layer].mImage = mSky->getCloudImage(next);
            sky.mLayers[layer].mDirection = mSky->getCloudDirection(next);
            sky.mLayers[layer].mOpacity = next ? blend : 1.f - blend;
        }
        sky.mScroll = mSky->getCloudScroll();
        const osg::Vec4f& sunlight = mSunLight->getPosition();
        sky.mSun = osg::Vec3f(sunlight.x(), sunlight.y(), sunlight.z());
        // The sky's sun fades in near the horizon.
        sky.mDay = mNight ? 0.f : std::clamp(mSunHeight / 0.1f, 0.f, 1.f);
        sky.mSkyColour = mSky->getSkyColor();
        sky.mSkySun = mSkySun;
        sky.mGlare = mSky->getGlareView();
        sky.mRain = mSky->hasRain() ? mSky->getPrecipitationAlpha() : 0.f;
        sky.mFogDepth = mWeatherFogDepth;
        sky.mFlash = mFlash;
        sky.mBolt = mBolt;
        sky.mBoltTop = mBoltTop;
        sky.mBoltGlow = mBoltGlow;
        sky.mBoltTint = mBoltTint;
        sky.mBranchGlow = mBranchGlow;
        sky.mCloudGlow = mCloudGlow;
        return sky;
    }

    void RenderingManager::updateSurfaceWeather()
    {
        CLOCKWORK_SCOPE("clockwork.surface");
        MWBase::World& world = *MWBase::Environment::get().getWorld();
        const MWWorld::Ptr& player = mPlayerAnimation->getPtr();
        const bool exterior = mSky->isEnabled();
        const ESM::RefId current = player.getCell()->getCell()->getRegion();
        const MWWorld::TimeStamp clock = world.getTimeStamp();
        const double hours = clock.getDay() * 24.0 + clock.getHour();
        const float drying = Settings::weather().mSurfaceDryingTime;
        if (exterior)
        {
            mSurfaceWeather->select(current);
            const osg::Vec3f eye = mCamera->getPosition();
            const int reach = static_cast<int>(std::ceil(mViewDistance / 8192.f)) + 1;
            const int x = static_cast<int>(std::floor(eye.x() / 8192.f));
            const int y = static_cast<int>(std::floor(eye.y() / 8192.f));
            const std::array<int, 4> bounds{ x - reach, y - reach, 2 * reach + 1, 2 * reach + 1 };
            const auto& previous = mSurfaceWeather->grid();
            if (previous == nullptr || previous->mBounds != bounds)
            {
                auto grid = std::make_shared<Clockwork::SurfaceGrid>();
                grid->mBounds = bounds;
                grid->mRegions.emplace_back();
                const auto& cells = world.getStore().get<ESM::Cell>();
                for (int row = 0; row < bounds[3]; ++row)
                {
                    for (int column = 0; column < bounds[2]; ++column)
                    {
                        const ESM::Cell* cell = cells.search(bounds[0] + column, bounds[1] + row);
                        const ESM::RefId region = cell == nullptr ? ESM::RefId{} : cell->mRegion;
                        auto found = std::find(grid->mRegions.begin(), grid->mRegions.end(), region);
                        const auto index = static_cast<std::uint32_t>(found - grid->mRegions.begin());
                        if (found == grid->mRegions.end())
                        {
                            grid->mRegions.push_back(region);
                            mSurfaceWeather->regions().try_emplace(region);
                        }
                        grid->mCells.push_back(index);
                    }
                }
                mSurfaceWeather->setGrid(std::move(grid));
            }
        }
        mSurfaceWeather->advance(precipitation(), exterior, hours, drying);
        for (auto& [region, history] : mSurfaceWeather->regions())
        {
            if (exterior && region == current)
                continue;
            const MWWorld::Weather* weather = world.getRegionWeather(region);
            // Unknown weather waits for the game's own roll.
            if (weather == nullptr && !region.empty())
            {
                history.hold();
                continue;
            }
            history.resume(hours);
            Clockwork::Precipitation falling;
            if (weather != nullptr)
            {
                if (!weather->mRainEffect.empty() && weather->mRainEntranceSpeed > 0.f)
                    falling.mRain = std::min(
                        weather->mRainMaxRaindrops / weather->mRainEntranceSpeed * 20.f / Clockwork::sStormRainRate,
                        1.f);
                if (weather->mScriptId == MWWorld::sAshstormWeather)
                    falling.mAsh = 1.f;
                else if (weather->mScriptId == MWWorld::sBlightWeather)
                    falling.mBlight = 1.f;
                else if (weather->mScriptId == MWWorld::sSnowWeather)
                    falling.mSnow = 0.5f;
                else if (weather->mScriptId == MWWorld::sBlizzardWeather)
                    falling.mSnow = 1.f;
                falling.mWind = weather->mWindSpeed;
            }
            history.advance(falling, true, hours, drying);
        }
        mSurfaceWeather->refresh();
    }

    Clockwork::Precipitation RenderingManager::precipitation() const
    {
        Clockwork::Precipitation result;
        // A thunderstorm's drop rate wets fastest.
        const float alpha = mSky->getPrecipitationAlpha();
        if (mSky->hasRain())
            result.mRain = alpha * std::min(mSky->getRainRate() / Clockwork::sStormRainRate, 1.f);
        const int weatherScriptId = mSky->getWeatherScriptId();
        if (weatherScriptId == MWWorld::sAshstormWeather)
            result.mAsh = alpha;
        else if (weatherScriptId == MWWorld::sBlightWeather)
            result.mBlight = alpha;
        // A blizzard settles snow twice as fast.
        else if (weatherScriptId == MWWorld::sSnowWeather)
            result.mSnow = 0.5f * alpha;
        else if (weatherScriptId == MWWorld::sBlizzardWeather)
            result.mSnow = alpha;
        result.mWind = mSky->getBaseWindSpeed();
        return result;
    }

    void RenderingManager::createPuddleReflections()
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        // Clip positions: one triangle over the screen.
        osg::ref_ptr<osg::Vec3Array> corners = new osg::Vec3Array;
        corners->push_back(osg::Vec3f(-1.f, -1.f, 0.f));
        corners->push_back(osg::Vec3f(3.f, -1.f, 0.f));
        corners->push_back(osg::Vec3f(-1.f, 3.f, 0.f));
        geometry->setVertexArray(corners);
        geometry->addPrimitiveSet(new osg::DrawArrays(osg::PrimitiveSet::TRIANGLES, 0, 3));
        // Every view's cull keeps a bound this wide.
        geometry->setInitialBound(osg::BoundingBox(-1.e6f, -1.e6f, -1.e6f, 1.e6f, 1.e6f, 1.e6f));
        osg::StateSet* state = geometry->getOrCreateStateSet();
        state->setAttributeAndModes(mResourceSystem->getSceneManager()->getShaderManager().getProgram(
            "puddles", {}, nullptr, {}, Shader::ProgramCapability::Instanced));
        // Added over the opaque scene, before water and blended objects.
        state->setAttributeAndModes(new osg::BlendFunc(GL_ONE, GL_ONE));
        state->setAttributeAndModes(new osg::Depth(osg::Depth::ALWAYS, 0.0, 1.0, false));
        state->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        state->setAttribute(new osg::ColorMaski(1, false, false, false, false));
        state->setRenderBinDetails(RenderBin_OpaqueResolve, "RenderBin");
        mSceneRoot->addChild(geometry);
        mGpuScene->capture(*geometry, GpuProducer::Water);
        mPuddleReflections = geometry;
    }

    Clockwork::SceneState RenderingManager::makeSceneState(float dt) const
    {
        Clockwork::SceneState state;
        state.mLocationProfileFlags = mLocationProfileFlags;
        state.mSunPosition = mSunLight->getPosition();
        state.mSunDiffuse = mSunLight->getDiffuse();
        state.mSunAmbient = mSunLight->getAmbient();
        state.mSunSpecular = mSunLight->getSpecular();
        state.mFogColour = mFog->getFogColor(false);
        state.mUnderwaterFogColour = mFog->getFogColor(true);
        state.mAerial = aerialHaze();
        state.mVisibility = mSky->getVisibility();
        state.mSun = mSky->sunDisc();
        state.mFogStart = mFog->getFogStart(false);
        state.mFogEnd = mFog->getFogEnd(false);
        state.mUnderwaterFogStart = mFog->getFogStart(true);
        state.mUnderwaterFogEnd = mFog->getFogEnd(true);
        if (mPlayerAnimation != nullptr && !mPlayerAnimation->getPtr().isEmpty())
            state.mPlayerPos = mPlayerAnimation->getPtr().getRefData().getPosition().asVec3();
        state.mLodEye = mViewer->getCamera()->getInverseViewMatrix().getTrans();
        state.mNear = mNearClip;
        state.mFar = mViewDistance;
        // Beyond the far plane, no fade.
        state.mSkyBlendingStart
            = mViewDistance * (Settings::fog().mSkyBlending ? Settings::fog().mSkyBlendingStart : 2.f);
        state.mWindSpeed = mSky->getBaseWindSpeed();
        state.mWaterHeight = mWater->getHeight();
        state.mDeltaFrameTime = dt;
        state.mWaterEnabled = mWater->isVisible();
        state.mWireframe = mStateUpdater->getWireframe();
        state.mWireframeDepth = state.mWireframe && mGpuOcclusion;
        if (mFogGloom != nullptr)
            mFogGloom->write(state);
        if (mWeatherLight != nullptr)
            mWeatherLight->write(state.mWeather);
        if (mSurfaceWeather != nullptr)
            mSurfaceWeather->write(state.mWeather, Settings::effectiveWeather().mSurfaceWeather);
        return state;
    }
#endif

    void RenderingManager::updatePlayerPtr(const MWWorld::Ptr& ptr)
    {
        if (mPlayerAnimation.get())
        {
            setupPlayer(ptr);
            mPlayerAnimation->updatePtr(ptr);
        }
        mCamera->attachTo(ptr);
    }

    void RenderingManager::removePlayer(const MWWorld::Ptr& player)
    {
        mWater->removeEmitter(player);
    }

    void RenderingManager::rotateObject(const MWWorld::Ptr& ptr, const osg::Quat& rot)
    {
        if (ptr == mCamera->getTrackingPtr() && !mCamera->isVanityOrPreviewModeEnabled())
        {
            mCamera->rotateCameraToTrackingPtr();
        }

        ptr.getRefData().getBaseNode()->setAttitude(rot);
        if (Animation* anim = mObjects->getAnimation(ptr))
            anim->updateGpuTransform();
    }

    void RenderingManager::moveObject(const MWWorld::Ptr& ptr, const osg::Vec3f& pos)
    {
        ptr.getRefData().getBaseNode()->setPosition(pos);
        if (Animation* anim = mObjects->getAnimation(ptr))
            anim->updateGpuTransform();
    }

    void RenderingManager::scaleObject(const MWWorld::Ptr& ptr, const osg::Vec3f& scale)
    {
        ptr.getRefData().getBaseNode()->setScale(scale);
        if (Animation* anim = mObjects->getAnimation(ptr))
            anim->updateGpuTransform();

        if (ptr == mCamera->getTrackingPtr()) // update height of camera
            mCamera->processViewChange();
    }

    void RenderingManager::removeObject(const MWWorld::Ptr& ptr)
    {
        mActorsPaths->remove(ptr);
        mObjects->removeObject(ptr);
        mWater->removeEmitter(ptr);
    }

    void RenderingManager::setWaterEnabled(bool enabled)
    {
        mWater->setEnabled(enabled);
        mSky->setWaterEnabled(enabled);
        mStateUpdater->setWaterEnabled(mWater->isVisible());

        mPostProcessor->getStateUpdater()->setIsWaterEnabled(enabled);
    }

    void RenderingManager::setWaterHeight(float height)
    {
        mWater->setCullCallback(mTerrain->getHeightCullCallback(height, Mask_Water));
        mWater->setHeight(height);
        mSky->setWaterHeight(height);
        mStateUpdater->setWaterHeight(height);

        mPostProcessor->getStateUpdater()->setWaterHeight(height);
    }

    void RenderingManager::setClockwork(Clockwork::Renderer* renderer)
    {
        if (mClockwork == renderer)
            return;
        detachClockwork();
        mClockwork = renderer;
        if (renderer == nullptr)
            return;
        if (mGpuScene == nullptr)
            createGpuScene();
#ifdef OPENMW_USE_VULKAN
        // Startup frames may still be recording.
        renderer->quiesce();
        mResourceSystem->getSceneManager()->getShaderManager().setSpirvCache(renderer->sceneDevice().mCachePath);
#endif
        refreshRenderer();
#ifdef OPENMW_USE_VULKAN
        mGpuScene->attachDevice(renderer->sceneDevice(), true);
        applySunVolume();
        renderer->device().setLostCallback([this] { mCapture->deviceLost(); });
        renderer->setScene(mGpuScene.get(), &mResourceSystem->getSceneManager()->getShaderManager());
        renderer->setPostProcessor(mPostProcessor.get());
        mFogGloom = std::make_unique<Clockwork::FogGloom>();
        mWeatherLight = std::make_unique<Clockwork::WeatherLight>();
        mSurfaceWeather = std::make_unique<Clockwork::SurfaceWeather>();
        mResourceSystem->getSceneManager()->setMarkFoliage(true);
        mResourceSystem->getSceneManager()->setRetainRigState(true);
        const Settings::ShadowsCategory& shadows = Settings::shadows();
        if (shadows.mEnableShadows && shadows.mDistantTerrainShadows && shadows.mMaximumShadowMapDistance > 0)
        {
            mHorizon = std::make_unique<Clockwork::TerrainHorizon>(
                *mTerrainStorage, shadows.mDistantTerrainShadowQuality.get(), renderer->images().maxVolume());
            renderer->setTerrainHorizon(mHorizon.get());
        }
#endif
        mGpuScene->setEnabled(true);
        wireGpuScene(mGpuScene.get());
        mGpuScene->capture(*mSceneRoot, GpuProducer::Scene);
    }

    void RenderingManager::detachClockwork(bool restore)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork == nullptr)
            return;
        mClockwork->detachScene(restore);
        mClockwork->device().setLostCallback({});
        if (mGpuScene != nullptr)
        {
            mGpuScene->setEnabled(false, restore);
            if (restore)
                mResourceSystem->getSceneManager()->setRetainRigState(false);
            wireGpuScene(nullptr);
            mGpuScene->detachDevice(restore);
            updateRaycasts();
            mGpuScene.reset();
        }
        mHorizon.reset();
        mFogGloom.reset();
        mWeatherLight.reset();
        mSurfaceWeather.reset();
        mCompileRounds.reset();
        mCompileHelpers = false;
        mCompileAfterLoad = false;
        mLoadHidden = false;
        mProbeUnread = false;
        mClockwork = nullptr;
#endif
    }

    void RenderingManager::refreshRenderer()
    {
        const bool vulkan = mClockwork != nullptr;
        mViewer->stopThreading();
        if (vulkan)
            SceneUtil::AutoDepth::setReversed(false);
        const bool reverseZ = SceneUtil::AutoDepth::isReversed();
        osg::StateSet* const rootState = mRootNode->getOrCreateStateSet();
        if (reverseZ)
        {
            rootState->setAttributeAndModes(new SceneUtil::AutoDepth, osg::StateAttribute::ON);
            rootState->setAttributeAndModes(
                new osg::ClipControl(osg::ClipControl::LOWER_LEFT, osg::ClipControl::ZERO_TO_ONE),
                osg::StateAttribute::ON);
        }
        else
            rootState->removeAttribute(osg::StateAttribute::CLIPCONTROL);
        mSharedUniformStateUpdater->reset();
        SceneUtil::setCameraClearDepth(mViewer->getCamera());
        mSceneRoot->configureBackend(vulkan, Settings::shaders().mClusteredLighting);
        mResourceSystem->getSceneManager()->setSupportsClusteredLighting(mSceneRoot->isClusteredSupported());
        mResourceSystem->getSceneManager()->setMarkFoliage(vulkan);
        mResourceSystem->getSceneManager()->setRetainRigState(vulkan);
        mSceneRoot->setDistantLightsEnabled(vulkan);
        mResourceSystem->getSceneManager()->setConvertAlphaTestToAlphaToCoverage(shouldAddMSAAIntermediateTarget());

        auto& shaders = mResourceSystem->getSceneManager()->getShaderManager();
        if (mSkyBlending)
        {
            mSky->enableSkyRTT(false);
            mSky->enableSkyRTT(true);
            const int unit = shaders.reserveGlobalTextureUnits(Shader::ShaderManager::Slot::SkyTexture);
            mPerViewUniformStateUpdater->enableSkyRTT(unit, mSky->getSkyRTT());
            mPerViewUniformStateUpdater->reset();
        }
        auto defines = shaders.getGlobalDefines();
        defines["glslVersion"] = vulkan ? "450" : "120";
        defines["disableNormals"] = vulkan || mPostProcessor->getNormals() ? "0" : "1";
        defines["reverseZ"] = reverseZ ? "1" : "0";
        defines["classicFalloff"] = Shader::classicFalloffDefine();
        Shader::setClassicDefines(defines);
        for (const auto& [name, value] : mSceneRoot->getLightDefines())
            defines[name] = value;
        if (vulkan)
            defines["useGPUShader4"] = "0";

        mShadowManager->setupShadowSettings(Settings::shadows(), shaders);
        unsigned int outdoorMask = getIndoorShadowCastingMask();
        if (Settings::shadows().mObjectShadows)
            outdoorMask |= Mask_Object | Mask_Static;
        if (Settings::shadows().mTerrainShadows)
            outdoorMask |= Mask_Terrain;
        if (vulkan && Settings::vulkanShading().mGroundcoverShadows)
            outdoorMask |= Mask_Groundcover;
        mShadowManager->setIndoorShadowCastingMask(getIndoorShadowCastingMask());
        mShadowManager->setOutdoorShadowCastingMask(outdoorMask);

        const auto shadowDefines = mShadowManager->getShadowDefines(Settings::shadows());
        for (const auto& [name, value] : mAppliedShadowDefines)
            defines.erase(name);
        for (const auto& [name, value] : shadowDefines)
            defines[name] = value;
        mAppliedShadowDefines = shadowDefines;
        shaders.setGlobalDefines(defines);
        mShadowManager->setupShaders(shaders);
        mWater->updateWaterMaterial();
        for (CharacterPreview* preview : mPreviews)
            preview->refreshRenderer();
        mStateUpdater->reset();
        mPostProcessor->resize();
        mViewer->startThreading();
    }

    void RenderingManager::releaseContext(osg::State* state)
    {
        mRootNode->releaseGLObjects(state);
        mResourceSystem->releaseGLObjects(state);
    }

    void RenderingManager::createGpuScene()
    {
        mGpuScene = std::make_unique<GpuScene>(
            mResourceSystem->getSceneManager()->getShaderManager(), *mViewer->getViewerStats());
        mGpuScene->setEnabled(true);
        mGpuScene->setOcclusionEnabled(mGpuOcclusion);
        mGpuScene->setLightManager(mSceneRoot.get());
        mSceneRoot->setDistantLightsEnabled(true);
        // With the fade off, paged lights reach the view distance.
        mSceneRoot->setDistantLightRange(mViewDistance);
        mGpuScene->setPostProcessor(mPostProcessor.get());
        if (const auto* material = dynamic_cast<const SceneUtil::Material*>(
                mSceneRoot->getOrCreateStateSet()->getAttribute(osg::StateAttribute::MATERIAL)))
            mGpuScene->setDefaultMaterial(material);
        mGpuScene->setWorkQueue(mWorkQueue.get());
        mGpuScene->setPrepassCamera(mViewer->getCamera());
        mGpuScene->getNode()->setNodeMask(Mask_Actor | Mask_Player | Mask_Static | Mask_Object | Mask_Terrain);
        mSceneRoot->addChild(mGpuScene->getNode());
    }

    void RenderingManager::wireGpuScene(GpuScene* scene)
    {
        for (CharacterPreview* preview : mPreviews)
            preview->setScene(scene);
        if (scene != nullptr)
        {
            scene->setCasterPrograms(mShadowManager->getCasterPrograms());
        }
        if (SceneUtil::LocalShadowManager* const local = mShadowManager->getLocalShadows())
            local->setGpuNode(scene != nullptr ? scene->getNode() : nullptr);
        if (SceneUtil::WorldShadowManager* const world = mShadowManager->getWorldShadows())
        {
            world->setCasterScene(scene != nullptr ? scene->getNode() : mSceneRoot.get());
            if (scene != nullptr)
            {
                world->setCasterProbe([scene](const osg::BoundingSphere& sphere,
                                          std::vector<osg::BoundingSphere>& out) { scene->casterBounds(sphere, out); });
                world->setChangeProbe([scene](unsigned int since, std::vector<SceneUtil::CasterChange>& out) {
                    return scene->casterChanges(since, out);
                });
                world->setMoverProbe([scene](std::vector<SceneUtil::MovingCaster>& out,
                                         std::vector<SceneUtil::WorldPart>& parts) { scene->moverBounds(out, parts); });
            }
            else
            {
                world->setCasterProbe({});
                world->setChangeProbe({});
                world->setMoverProbe({});
            }
        }
        for (SceneUtil::FarShadowMap* const map : { mShadowManager->getFarShadows(), mShadowManager->getGiSun() })
        {
            if (map == nullptr)
                continue;
            if (scene != nullptr)
                map->setChangeProbe([scene] { return scene->staticRevision(); });
            else
                map->setChangeProbe({});
        }
        for (auto& item : mWorldspaceChunks)
        {
            WorldspaceChunkMgr& chunks = item.second;
            chunks.mTerrain->setGpuChunkFactory(scene, Mask_GpuProxy);
            if (chunks.mObjectPaging != nullptr)
                chunks.mObjectPaging->setGpuScene(scene);
            if (chunks.mGroundcover != nullptr)
                chunks.mGroundcover->setGpuScene(scene);
        }
        mObjects->setGpuScene(scene);
        mWater->setGpuScene(scene);
        mSky->setGpuScene(scene);
        mEffectManager->setGpuScene(scene);
        if (mPlayerAnimation != nullptr)
            mPlayerAnimation->setGpuScene(scene);
        mResourceSystem->clearCache();
        for (auto& item : mWorldspaceChunks)
            item.second.mTerrain->rebuildViews();
    }

    void RenderingManager::addPreview(CharacterPreview& preview)
    {
        mPreviews.push_back(&preview);
        preview.setScene(mGpuScene != nullptr && mGpuScene->isEnabled() ? mGpuScene.get() : nullptr);
    }

    void RenderingManager::removePreview(CharacterPreview& preview)
    {
        preview.setScene(nullptr);
        std::erase(mPreviews, &preview);
    }

    bool RenderingManager::renderFrame()
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            // advance() returns early while the viewer reports done.
            mViewer->setDone(false);
            if (!mClockwork->frame(*mViewer, Clockwork::FrameKind::Loading))
                MWBase::Environment::get().getStateManager()->requestQuit();
            mCapture->noteViews(mClockwork->viewNames());
            return true;
        }
#endif
        return false;
    }

    bool RenderingManager::isLoadedSceneHidden() const
    {
#ifdef OPENMW_USE_VULKAN
        // Discovery frames present nothing.
        return mCompileAfterLoad || mCompileRounds != nullptr;
#else
        return false;
#endif
    }

#ifdef OPENMW_USE_VULKAN
    Clockwork::ShadowState RenderingManager::takeShadowState()
    {
        Clockwork::ShadowState state = mClockwork != nullptr ? mClockwork->takeShadowState() : Clockwork::ShadowState{};
        const SceneUtil::LocalShadowManager* const local = mShadowManager->getLocalShadows();
        if (local == nullptr)
            return state;
        const auto& slots = local->getSlots();
        for (std::size_t index = 0; index < state.mSlots.size() && index < slots.size(); ++index)
        {
            const auto& slot = slots[index];
            if (!slot.mCaster)
                continue;
            state.mSlots[index].mCaster = casterName(*slot.mCaster);
            if (slot.mLimb != nullptr)
                state.mSlots[index].mLimb = slot.mLimb->getName();
        }
        return state;
    }
#endif

    bool RenderingManager::freezeView(const osg::Texture2D& texture)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            mClockwork->freezeView(&texture);
            return true;
        }
#endif
        return false;
    }

    bool RenderingManager::copyFrameToTexture(const osg::Texture2D& texture, unsigned int frame, bool afterGui)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
            return mClockwork->copyFrameToTexture(&texture, frame, afterGui);
#endif
        return false;
    }

    void RenderingManager::screenshot(osg::Image* image, int w, int h, osg::Image* withGui)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            if (!mClockwork->screenshot(*image, *mViewer, withGui))
                Log(Debug::Warning) << "No frame to read back yet";
            fitScreenshot(*image, w, h);
            // The capture names the views of this image.
            mCapture->noteViews(mClockwork->viewNames());
            return;
        }
#endif
        mScreenshotManager->screenshot(image, w, h, withGui);
    }

    bool RenderingManager::dumpFrames(
        const std::filesystem::path& directory, double seconds, double rate, int quality, bool gui)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            Clockwork::FrameDumpRequest request;
            request.mDirectory = directory;
            request.mSeconds = std::max(0.0, seconds);
            request.mRate = rate > 0 ? rate : 60;
            request.mQuality = std::clamp(quality, 0, 100);
            request.mWatermark = Settings::diagnostics().mWatermarkOnCapture;
            request.mGui = gui;
            mClockwork->dumpFrames(request);
            return true;
        }
#else
        (void)directory;
        (void)seconds;
        (void)rate;
        (void)quality;
        (void)gui;
#endif
        Log(Debug::Warning) << "The OpenGL entry writes no frame dump";
        return false;
    }

    bool RenderingManager::dumping() const
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
            return mClockwork->dumping();
#endif
        return false;
    }

    bool RenderingManager::setTraceVideo(std::function<void(Diagnostics::TraceShot&&)> sink)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
        {
            mClockwork->setTraceVideo(std::move(sink));
            return true;
        }
#else
        (void)sink;
#endif
        return false;
    }

    std::vector<char> RenderingManager::screenshot(int w, int h)
    {
        osg::ref_ptr<osg::Image> image(new osg::Image);
        screenshot(image.get(), w, h);

        osgDB::ReaderWriter* readerwriter = osgDB::Registry::instance()->getReaderWriterForExtension("jpg");
        if (!readerwriter)
        {
            Log(Debug::Error) << "Error: Unable to write screenshot, can't find a jpg ReaderWriter";
            return {};
        }

        std::ostringstream ostream;
        osgDB::ReaderWriter::WriteResult result = readerwriter->writeImage(*image, ostream);
        if (!result.success())
        {
            Log(Debug::Error) << "Error: Unable to write screenshot: " << result.message() << " code "
                              << result.status();
            return {};
        }

        const std::string data = ostream.str();
        return std::vector<char>(data.begin(), data.end());
    }

    osg::BoundingBox RenderingManager::getObjectBounds(const MWWorld::Ptr& ptr, unsigned int ignoreMask) const
    {
        SceneUtil::PositionAttitudeTransform* baseNode = ptr.getRefData().getBaseNode();
        if (baseNode == nullptr)
            return {};
        osg::ComputeBoundsVisitor computeBounds;
        computeBounds.setTraversalMask(~ignoreMask);
        baseNode->accept(computeBounds);
        return computeBounds.getBoundingBox();
    }

    osg::Vec2f RenderingManager::getScreenCoords(const osg::BoundingBox& bb)
    {
        if (bb.valid())
        {
            const osg::Matrix viewProj
                = mViewer->getCamera()->getViewMatrix() * mViewer->getCamera()->getProjectionMatrix();
            const osg::Vec3f worldPoint((bb.xMin() + bb.xMax()) * 0.5f, (bb.yMin() + bb.yMax()) * 0.5f, bb.zMax());
            const osg::Vec4f clipPoint = osg::Vec4f(worldPoint, 1.0f) * viewProj;
            if (clipPoint.w() > 0.f)
            {
                const float screenPointX = (clipPoint.x() / clipPoint.w() + 1.f) * 0.5f;
                const float screenPointY = (clipPoint.y() / clipPoint.w() - 1.f) * (-0.5f);
                if (screenPointX >= 0.f && screenPointX <= 1.f && screenPointY >= 0.f && screenPointY <= 1.f)
                    return osg::Vec2f(screenPointX, screenPointY);
            }
        }

        return osg::Vec2f(0.5f, 0.f);
    }

    RenderingManager::RayResult getIntersectionResult(osgUtil::LineSegmentIntersector* intersector,
        const osg::ref_ptr<osgUtil::IntersectionVisitor>& visitor, std::span<const MWWorld::Ptr> ignoreList = {})
    {
        constexpr auto nonObjectWorldMask = Mask_Terrain | Mask_Water;
        RenderingManager::RayResult result;
        result.mHit = false;
        result.mRatio = 0;

        if (!intersector->containsIntersections())
            return result;

        auto test = [&](const osgUtil::LineSegmentIntersector::Intersection& intersection) {
            const MWWorld::Ptr* hitPtr = nullptr;
            std::vector<const RefnumMarker*> refnumMarkers;
            bool hitNonObjectWorld = false;
            for (osg::Node* node : intersection.nodePath)
            {
                const auto& nodeMask = node->getNodeMask();
                if (!hitNonObjectWorld)
                    hitNonObjectWorld = nodeMask & nonObjectWorldMask;

                SceneUtil::forEachUserData<MWWorld::Ptr>(*node, [&](const MWWorld::Ptr& ptr) {
                    if (std::find(ignoreList.begin(), ignoreList.end(), ptr) == ignoreList.end())
                        hitPtr = &ptr;
                });
                SceneUtil::forEachUserData<RefnumMarker>(
                    *node, [&](const RefnumMarker& marker) { refnumMarkers.push_back(&marker); });
            }

            if (hitPtr)
                result.mHitObject = *hitPtr;

            unsigned int vertexCounter = 0;
            for (unsigned int i = 0; i < refnumMarkers.size(); ++i)
            {
                unsigned int intersectionIndex = intersection.indexList.empty() ? 0 : intersection.indexList[0];
                if (!refnumMarkers[i]->mNumVertices
                    || (intersectionIndex >= vertexCounter
                        && intersectionIndex < vertexCounter + refnumMarkers[i]->mNumVertices))
                {
                    auto it = std::find_if(
                        ignoreList.begin(), ignoreList.end(), [target = refnumMarkers[i]->mRefnum](const auto& ptr) {
                            return target == ptr.getCellRef().getRefNum();
                        });

                    if (it == ignoreList.end())
                    {
                        result.mHitRefnum = refnumMarkers[i]->mRefnum;
                    }

                    break;
                }
                vertexCounter += refnumMarkers[i]->mNumVertices;
            }

            if (!result.mHitObject.isEmpty() || result.mHitRefnum.isSet() || hitNonObjectWorld)
            {
                result.mHit = true;
                result.mHitPointWorld = intersection.getWorldIntersectPoint();
                result.mHitNormalWorld = intersection.getWorldIntersectNormal();
                result.mRatio = static_cast<float>(intersection.ratio);
            }
        };

        if (ignoreList.empty() || intersector->getIntersectionLimit() != osgUtil::LineSegmentIntersector::NO_LIMIT)
        {
            test(intersector->getFirstIntersection());
        }
        else
        {
            for (const auto& intersection : intersector->getIntersections())
            {
                test(intersection);

                if (result.mHit)
                {
                    break;
                }
            }
        }

        return result;
    }

    namespace
    {
        std::vector<SceneUtil::PositionAttitudeTransform*> getActorNodes(std::span<const MWWorld::Ptr> ignore)
        {
            std::vector<SceneUtil::PositionAttitudeTransform*> result;
            result.reserve(ignore.size());
            for (const MWWorld::Ptr& ptr : ignore)
                if (!ptr.isEmpty() && ptr.getRefData().getBaseNode() != nullptr)
                    result.push_back(ptr.getRefData().getBaseNode());
            return result;
        }

        RenderingManager::RayResult makeGpuResult(
            const GpuScene::RayHit& hit, const osg::Vec3f& origin, const osg::Vec3f& dest)
        {
            RenderingManager::RayResult result{};
            if (!hit.mHit || hit.mActor == nullptr)
                return result;
            if (const auto* ptr = SceneUtil::findUserData<MWWorld::Ptr>(*hit.mActor))
                result.mHitObject = *ptr;
            if (result.mHitObject.isEmpty())
                return result;
            result.mHit = true;
            result.mRatio = hit.mRatio;
            result.mHitPointWorld = origin + (dest - origin) * hit.mRatio;
            result.mHitNormalWorld = hit.mNormal;
            return result;
        }
    }

    class IntersectionVisitorWithIgnoreList : public osgUtil::IntersectionVisitor
    {
    public:
        bool skipTransform(osg::Transform& transform)
        {
            if (mIgnoreList.empty() || mContainsPagedRefs)
                return false;

            if (const MWWorld::Ptr* p = SceneUtil::findUserData<MWWorld::Ptr>(transform))
                return std::find(mIgnoreList.begin(), mIgnoreList.end(), *p) != mIgnoreList.end();

            return false;
        }

        void apply(osg::Transform& transform) override
        {
            if (skipTransform(transform))
            {
                return;
            }
            osgUtil::IntersectionVisitor::apply(transform);
        }

        void apply(osg::Drawable& drawable) override
        {
            if (mSkipGpuRigs)
            {
                const auto* rig = dynamic_cast<const SceneUtil::RigGeometry*>(&drawable);
                if (rig != nullptr && rig->getNodeMask() == Mask_GpuProxy)
                    return;
            }
            osgUtil::IntersectionVisitor::apply(drawable);
        }

        void setIgnoreList(std::span<const MWWorld::Ptr> ignoreList) { mIgnoreList = ignoreList; }
        void setContainsPagedRefs(bool contains) { mContainsPagedRefs = contains; }
        void setSkipGpuRigs(bool skip) { mSkipGpuRigs = skip; }

    private:
        std::span<const MWWorld::Ptr> mIgnoreList;
        bool mContainsPagedRefs = false;
        bool mSkipGpuRigs = false;
    };

    osg::ref_ptr<osgUtil::IntersectionVisitor> RenderingManager::getIntersectionVisitor(
        osgUtil::Intersector* intersector, bool ignorePlayer, bool ignoreActors, bool ignoreTerrain,
        std::span<const MWWorld::Ptr> ignoreList, bool skipGpuRigs)
    {
        if (!mIntersectionVisitor)
            mIntersectionVisitor = new IntersectionVisitorWithIgnoreList;

        mIntersectionVisitor->setUseKdTreeWhenAvailable(true);
        mIntersectionVisitor->setIgnoreList(ignoreList);
        mIntersectionVisitor->setContainsPagedRefs(false);
        mIntersectionVisitor->setSkipGpuRigs(skipGpuRigs);

        MWWorld::Scene* worldScene = MWBase::Environment::get().getWorldScene();
        for (const auto& ptr : ignoreList)
        {
            if (worldScene->isPagedRef(ptr))
            {
                mIntersectionVisitor->setContainsPagedRefs(true);
                intersector->setIntersectionLimit(osgUtil::LineSegmentIntersector::NO_LIMIT);
                break;
            }
        }

        mIntersectionVisitor->setTraversalNumber(mViewer->getFrameStamp()->getFrameNumber());
        mIntersectionVisitor->setFrameStamp(mViewer->getFrameStamp());
        mIntersectionVisitor->setIntersector(intersector);
        // Terrain picks its LOD from the eye point.
        mIntersectionVisitor->setReferenceEyePoint(osg::Vec3f());
        mIntersectionVisitor->setReferenceEyePointCoordinateFrame(osgUtil::Intersector::VIEW);

        unsigned int mask = ~0u;
        mask &= ~(Mask_RenderToTexture | Mask_Sky | Mask_Debug | Mask_Effect | Mask_Water | Mask_SimpleWater
            | Mask_Groundcover);
        if (ignorePlayer)
            mask &= ~(Mask_Player);
        if (ignoreActors)
            mask &= ~(Mask_Actor | Mask_Player);
        if (ignoreTerrain)
            mask &= ~(Mask_Terrain);

        mIntersectionVisitor->setTraversalMask(mask);
        return mIntersectionVisitor;
    }

    RenderingManager::RayResult RenderingManager::castRay(const osg::Vec3f& origin, const osg::Vec3f& dest,
        bool ignorePlayer, bool ignoreActors, bool ignoreTerrain, std::span<const MWWorld::Ptr> ignoreList)
    {
        return castSceneRay(origin, dest, ignorePlayer, ignoreActors, ignoreTerrain, ignoreList, false);
    }

    RenderingManager::RayResult RenderingManager::castSceneRay(const osg::Vec3f& origin, const osg::Vec3f& dest,
        bool ignorePlayer, bool ignoreActors, bool ignoreTerrain, std::span<const MWWorld::Ptr> ignoreList,
        bool skipGpuRigs)
    {
        osg::ref_ptr<osgUtil::LineSegmentIntersector> intersector(
            new osgUtil::LineSegmentIntersector(osgUtil::LineSegmentIntersector::MODEL, origin, dest));
        intersector->setIntersectionLimit(osgUtil::LineSegmentIntersector::LIMIT_NEAREST);

        osg::ref_ptr<osgUtil::IntersectionVisitor> visitor
            = getIntersectionVisitor(intersector, ignorePlayer, ignoreActors, ignoreTerrain, ignoreList, skipGpuRigs);
        visitor->setReferenceEyePoint(origin);
        visitor->setReferenceEyePointCoordinateFrame(osgUtil::Intersector::MODEL);
        {
            Diagnostics::Scope rayTiming("render", "ray", "traverse");
            mRootNode->accept(*visitor);
        }

        return getIntersectionResult(intersector, mIntersectionVisitor, ignoreList);
    }

    std::vector<RenderingManager::RayResult> RenderingManager::castRays(const osg::Vec3f& origin,
        std::span<const osg::Vec3f> ends, std::span<const MWWorld::Ptr> ignore)
    {
        osg::ref_ptr<osgUtil::IntersectorGroup> group = new osgUtil::IntersectorGroup;
        group->setIntersectionLimit(osgUtil::Intersector::LIMIT_NEAREST);
        auto visitor = getIntersectionVisitor(group, false, false, false, ignore);
        SceneUtil::VisualRayBatch batch;
        {
            Diagnostics::Scope timing("render", "ray", "traverse");
            batch = SceneUtil::intersectVisualRays(*mRootNode, *visitor, *group, origin, ends);
        }
        std::vector<RayResult> hits;
        hits.reserve(batch.segments.size());
        for (const auto& ray : batch.segments)
            hits.push_back(getIntersectionResult(ray, visitor, ignore));
        if (hits.size() == ends.size())
            return hits;
        std::vector<RayResult> ordered;
        ordered.reserve(ends.size());
        for (std::size_t child : batch.order)
            ordered.push_back(hits[child]);
        return ordered;
    }

    void RenderingManager::asyncCastRenderingRay(RayCallback callback, const osg::Vec3f& origin, const osg::Vec3f& dest,
        bool ignorePlayer, bool ignoreActors, bool ignoreTerrain, std::span<const MWWorld::Ptr> ignoreList)
    {
        if (ignoreActors || mGpuScene == nullptr || !mGpuScene->isEnabled())
        {
            callback(castRay(origin, dest, ignorePlayer, ignoreActors, ignoreTerrain, ignoreList));
            return;
        }
        const std::vector<SceneUtil::PositionAttitudeTransform*> ignored = getActorNodes(ignoreList);
        const GpuScene::RayId id = mGpuScene->queueRay(origin, dest, ignorePlayer, ignored);
        if (id == GpuScene::sInvalidRay)
        {
            callback(castRay(origin, dest, ignorePlayer, ignoreActors, ignoreTerrain, ignoreList));
            return;
        }

        PendingRay pending;
        pending.mCallback = std::move(callback);
        pending.mCpuResult = castSceneRay(origin, dest, ignorePlayer, ignoreActors, ignoreTerrain, ignoreList, true);
        pending.mOrigin = origin;
        pending.mDest = dest;
        pending.mIgnorePlayer = ignorePlayer;
        pending.mIgnoreActors = ignoreActors;
        pending.mIgnoreTerrain = ignoreTerrain;
        pending.mIgnoreList.assign(ignoreList.begin(), ignoreList.end());
        mPendingRays.emplace(id, std::move(pending));
    }

    RenderingManager::RayResult RenderingManager::castCameraToViewportRay(
        const float nX, const float nY, float maxDistance, bool ignorePlayer, bool ignoreActors, bool ignoreTerrain)
    {
        osg::ref_ptr<osgUtil::LineSegmentIntersector> intersector(new osgUtil::LineSegmentIntersector(
            osgUtil::LineSegmentIntersector::PROJECTION, nX * 2.f - 1.f, nY * (-2.f) + 1.f));

        osg::Vec3d dist(0.f, 0.f, -maxDistance);

        dist = dist * mViewer->getCamera()->getProjectionMatrix();

        osg::Vec3d end = intersector->getEnd();
        end.z() = dist.z();
        intersector->setEnd(end);
        intersector->setIntersectionLimit(osgUtil::LineSegmentIntersector::LIMIT_NEAREST);

        mViewer->getCamera()->accept(*getIntersectionVisitor(intersector, ignorePlayer, ignoreActors, ignoreTerrain));

        return getIntersectionResult(intersector, mIntersectionVisitor);
    }

    void RenderingManager::updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& updated)
    {
        mObjects->updatePtr(old, updated);
        mActorsPaths->updatePtr(old, updated);
    }

    void RenderingManager::spawnEffect(VFS::Path::NormalizedView model, std::string_view texture,
        const osg::Vec3f& worldPosition, float scale, bool isMagicVFX, bool useAmbientLight, std::string_view effectId,
        bool loop)
    {
        mEffectManager->addEffect(model, texture, worldPosition, scale, isMagicVFX, useAmbientLight, effectId, loop);
    }

    void RenderingManager::removeEffect(std::string_view effectId)
    {
        mEffectManager->removeEffect(effectId);
    }

    void RenderingManager::notifyWorldSpaceChanged()
    {
        mEffectManager->clear();
        if (mGpuScene != nullptr)
            mGpuScene->clearParticleTails();
        mWater->clearRipples();
        if (SceneUtil::LocalShadowManager* const local = mShadowManager->getLocalShadows())
            local->clearFloors();
        if (SceneUtil::WorldShadowManager* const world = mShadowManager->getWorldShadows())
            world->clearCubes();
    }

    void RenderingManager::resetSurfaceWeather()
    {
#ifdef OPENMW_USE_VULKAN
        if (mSurfaceWeather != nullptr)
            mSurfaceWeather->reset();
#endif
    }

    void RenderingManager::notifyRegionArrival()
    {
#ifdef OPENMW_USE_VULKAN
        if (mSurfaceWeather != nullptr)
            mSurfaceWeather->arrive();
#endif
    }

    const Clockwork::SurfaceCover* RenderingManager::surfaceCover() const
    {
#ifdef OPENMW_USE_VULKAN
        if (mSurfaceWeather != nullptr)
            return &mSurfaceWeather->cover();
#endif
        return nullptr;
    }

    void RenderingManager::clear()
    {
        updateLocationRenderingProfile(nullptr);
        if (mPlayerAnimation)
            mPlayerAnimation->setNegativeLightTracker(nullptr);
        mNegativeLightTracker->clear();
        mSky->setMoonColour(false);
        // A loaded game's weather rebuilds the surfaces.
        resetSurfaceWeather();

        mPendingRays.clear();
        // Drops actor refs held by finished rays.
        if (mGpuScene != nullptr)
            mGpuScene->takeRayHits();
        notifyWorldSpaceChanged();
        for (auto& [worldspace, chunks] : mWorldspaceChunks)
        {
            if (chunks.mObjectPaging)
                chunks.mObjectPaging->clear();
            chunks.mTerrain->rebuildViews();
        }
    }

    MWRender::Animation* RenderingManager::getAnimation(const MWWorld::Ptr& ptr)
    {
        if (mPlayerAnimation.get() && ptr == mPlayerAnimation->getPtr())
            return mPlayerAnimation.get();

        return mObjects->getAnimation(ptr);
    }

    const MWRender::Animation* RenderingManager::getAnimation(const MWWorld::ConstPtr& ptr) const
    {
        if (mPlayerAnimation.get() && ptr == mPlayerAnimation->getPtr())
            return mPlayerAnimation.get();

        return mObjects->getAnimation(ptr);
    }

    PostProcessor* RenderingManager::getPostProcessor()
    {
        return mPostProcessor;
    }

    void RenderingManager::setupPlayer(const MWWorld::Ptr& player)
    {
        if (!mPlayerNode)
        {
            mPlayerNode = new SceneUtil::PositionAttitudeTransform;
            mPlayerNode->setNodeMask(Mask_Player);
            mPlayerNode->setName("Player Root");
            mSceneRoot->addChild(mPlayerNode);
        }

        mPlayerNode->setUserDataContainer(new osg::DefaultUserDataContainer);
        SceneUtil::addUserData(*mPlayerNode, player);

        player.getRefData().setBaseNode(mPlayerNode);

        mWater->removeEmitter(player);
        mWater->addEmitter(player);
    }

    void RenderingManager::renderPlayer(const MWWorld::Ptr& player)
    {
        mPlayerAnimation = std::make_unique<NpcAnimation>(player, player.getRefData().getBaseNode(), mResourceSystem, 0,
            NpcAnimation::VM_Normal, mFirstPersonFieldOfView);
        mPlayerAnimation->setNegativeLightTracker(mNegativeLightTracker);
        mPlayerAnimation->setGpuScene(mGpuScene.get());

        mCamera->setAnimation(mPlayerAnimation.get());
        mCamera->attachTo(player);
    }

    void RenderingManager::rebuildPtr(const MWWorld::Ptr& ptr)
    {
        NpcAnimation* anim = nullptr;
        if (ptr == mPlayerAnimation->getPtr())
            anim = mPlayerAnimation.get();
        else
            anim = dynamic_cast<NpcAnimation*>(mObjects->getAnimation(ptr));
        if (anim)
        {
            anim->rebuild();
            if (mCamera->getTrackingPtr() == ptr)
            {
                mCamera->attachTo(ptr);
                mCamera->setAnimation(anim);
            }
        }
    }

    void RenderingManager::addWaterRippleEmitter(const MWWorld::Ptr& ptr)
    {
        mWater->addEmitter(ptr);
    }

    void RenderingManager::fadeInObject(const MWWorld::Ptr& ptr)
    {
        SceneUtil::PositionAttitudeTransform* node = ptr.getRefData().getBaseNode();
        if (mGpuScene == nullptr || node == nullptr)
            return;
        // Captured objects fade like actors, resident ones in the cull.
        Animation* animation = getAnimation(ptr);
        if (animation == nullptr || !animation->setGpuBirth(mGpuScene->fadeClock()))
            mGpuScene->fadeIn(*node);
    }

    void RenderingManager::removeWaterRippleEmitter(const MWWorld::Ptr& ptr)
    {
        mWater->removeEmitter(ptr);
    }

    void RenderingManager::footstep(const MWWorld::Ptr& ptr, bool left)
    {
#ifdef OPENMW_USE_VULKAN
        if (mSurfaceWeather == nullptr || !mSky->isEnabled() || Settings::effectiveWeather().mSurfaceWeather <= 0.f)
            return;
        const Clockwork::SurfaceCover& cover = mSurfaceWeather->cover(ptr.getRefData().getPosition().asVec3());
        if (cover.mSnow + cover.mAsh + cover.mBlight <= 0.f)
            return;
        CLOCKWORK_SCOPE("clockwork.footprints");
        MWBase::World& world = *MWBase::Environment::get().getWorld();
        if ((ptr.getRefData().getPosition().asVec3() - world.getPlayerPtr().getRefData().getPosition().asVec3())
                .length2()
            > 2048.f * 2048.f)
            return;
        const osg::Vec4f plane = world.groundPlane(ptr);
        if (plane.z() <= 0.f || world.isFlying(ptr))
            return;
        if (Animation* animation = getAnimation(ptr))
            animation->footprints(
                *mSurfaceWeather, left, static_cast<float>(mViewer->getFrameStamp()->getSimulationTime()), plane);
#else
        (void)ptr;
        (void)left;
#endif
    }

    void RenderingManager::emitWaterRipple(const osg::Vec3f& pos)
    {
        mWater->emitRipple(pos);
    }

    const SceneUtil::LightSource* RenderingManager::getCarriedLight() const
    {
        if (mPlayerAnimation == nullptr)
            return nullptr;
        const MWWorld::Ptr player = mPlayerAnimation->getPtr();
        if (!player.getClass().hasInventoryStore(player))
            return nullptr;
        const MWWorld::InventoryStore& inventory = player.getClass().getInventoryStore(player);
        const MWWorld::ConstContainerStoreIterator slot = inventory.getSlot(MWWorld::InventoryStore::Slot_CarriedLeft);
        if (slot == inventory.end() || slot->getType() != ESM::Light::sRecordId)
            return nullptr;
        return mPlayerAnimation->getExtraLight();
    }

    void RenderingManager::updateProjectionMatrix()
    {
        if (mNearClip < 0.0f)
            throw std::runtime_error("Near clip is less than zero");
        if (mViewDistance < mNearClip)
            throw std::runtime_error("Viewing distance is less than near clip");

        const int width = Settings::video().mResolutionX;
        const int height = Settings::video().mResolutionY;

        const double aspect = (height == 0) ? 1.0 : static_cast<double>(width) / height;
        const float fov = mFieldOfViewOverridden ? mFieldOfViewOverride : mFieldOfView;

        osg::Matrix unreversedProjectionMatrix = osg::Matrix::perspective(fov, aspect, mNearClip, mViewDistance);

        osg::Matrix projectionMatrix = SceneUtil::AutoDepth::isReversed()
            ? SceneUtil::getReversedZProjectionMatrixAsPerspective(fov, aspect, mNearClip, mViewDistance)
            : unreversedProjectionMatrix;

        if (width != 0 && height != 0)
        {
            double offsetX = (mProjectionOffset.x() / width) * 2.0;
            double offsetY = (mProjectionOffset.y() / height) * 2.0;

            const osg::Matrix translation = osg::Matrix::translate(offsetX, offsetY, 0.0);

            projectionMatrix.postMult(translation);
            unreversedProjectionMatrix.postMult(translation);
        }

        // We always set the cameras projection matrix to the un-reversed variant for correct frustum culling.
        mViewer->getCamera()->setProjectionMatrix(unreversedProjectionMatrix);

        mPerViewUniformStateUpdater->setProjectionMatrix(projectionMatrix);

        mSharedUniformStateUpdater->setNear(mNearClip);
        mSharedUniformStateUpdater->setFar(mViewDistance);

        if (Stereo::getStereo())
        {
            auto res = Stereo::Manager::instance().eyeResolution();
            setScreenRes(res.x(), res.y());
            Stereo::Manager::instance().setMasterProjectionMatrix(mPerViewUniformStateUpdater->getProjectionMatrix());
        }
        else
        {
            setScreenRes(width, height);
        }

        // Since our fog is not radial yet, we should take FOV in account, otherwise terrain near viewing distance may
        // disappear. Limit FOV here just for sure, otherwise viewing distance can be too high.
        float distanceMult = std::cos(osg::DegreesToRadians(std::min(fov, 140.f)) / 2.f);
        mTerrain->setViewDistance(mViewDistance * (distanceMult ? 1.f / distanceMult : 1.f));

        if (mPostProcessor)
        {
            mPostProcessor->getStateUpdater()->setProjectionMatrix(mPerViewUniformStateUpdater->getProjectionMatrix());
            mPostProcessor->getStateUpdater()->setFov(fov);
        }
    }

    void RenderingManager::setScreenRes(int width, int height)
    {
        mSharedUniformStateUpdater->setScreenRes(static_cast<float>(width), static_cast<float>(height));
    }

    void RenderingManager::updateTextureFiltering()
    {
        mViewer->stopThreading();

        mResourceSystem->getSceneManager()->setFilterSettings(Settings::general().mTextureMagFilter,
            Settings::general().mTextureMinFilter, Settings::general().mTextureMipmap,
            static_cast<float>(Settings::general().mAnisotropy));

        mTerrain->updateTextureFiltering();
        mWater->processChangedSettings({});
        if (mGpuScene != nullptr)
            mGpuScene->refreshSamplers();

        mViewer->startThreading();
    }

    void RenderingManager::updateAmbient()
    {
        osg::Vec4f color = mAmbientColor;

        if (mNightEyeFactor > 0.f)
            color += osg::Vec4f(0.7f, 0.7f, 0.7f, 0.0f) * mNightEyeFactor;

        mSunLight->setAmbient(color);

        mPostProcessor->getStateUpdater()->setAmbientColor(color);
        mStateUpdater->setAmbientColor(color);
    }

    RenderingManager::WorldspaceChunkMgr& RenderingManager::getWorldspaceChunkMgr(ESM::RefId worldspace)
    {
        auto existingChunkMgr = mWorldspaceChunks.find(worldspace);
        if (existingChunkMgr != mWorldspaceChunks.end())
            return existingChunkMgr->second;
        RenderingManager::WorldspaceChunkMgr newChunkMgr;

        const float lodFactor = Settings::terrain().mLodFactor;
        const bool groundcover = Settings::groundcover().mEnabled && worldspace == ESM::Cell::sDefaultWorldspaceId;
        const bool distantTerrain = Settings::terrain().mDistantTerrain;
        const double expiryDelay = Settings::cells().mCacheExpiryDelay;
        if (distantTerrain || groundcover)
        {
            const int compMapResolution = Settings::terrain().mCompositeMapResolution;
            const int compMapPower = Settings::terrain().mCompositeMapLevel;
            const float compMapLevel = static_cast<float>(std::pow(2, compMapPower));
            const int vertexLodMod = Settings::terrain().mVertexLodMod;
            const float maxCompGeometrySize = Settings::terrain().mMaxCompositeGeometrySize;
            const bool debugChunks = Settings::terrain().mDebugChunks;
            auto quadTreeWorld = std::make_unique<Terrain::QuadTreeWorld>(mSceneRoot, mRootNode, mResourceSystem,
                mTerrainStorage.get(), Mask_Terrain, Mask_PreCompile, Mask_Debug, compMapResolution, compMapLevel,
                lodFactor, vertexLodMod, maxCompGeometrySize, debugChunks, worldspace, expiryDelay);
            quadTreeWorld->setTerrainJobPool(MWBase::Environment::get().getNativeJobPoolOrNull());
            if (Settings::terrain().mObjectPaging)
            {
                newChunkMgr.mObjectPaging
                    = std::make_unique<ObjectPaging>(mResourceSystem->getSceneManager(), worldspace);
                newChunkMgr.mObjectPaging->setGpuScene(mGpuScene.get());
                newChunkMgr.mObjectPaging->setWorkQueue(mWorkQueue);
                quadTreeWorld->addBatchChunkManager(newChunkMgr.mObjectPaging.get());
                mResourceSystem->addResourceManager(newChunkMgr.mObjectPaging.get());
            }
            if (groundcover)
            {
                const float groundcoverDistance = Settings::groundcover().mRenderingDistance;
                const float density = Settings::groundcover().mDensity;

                newChunkMgr.mGroundcover = std::make_unique<Groundcover>(mResourceSystem->getSceneManager(), density,
                    groundcoverDistance, mGroundCoverStore, mGpuScene.get());
                quadTreeWorld->addChunkManager(newChunkMgr.mGroundcover.get());
                mResourceSystem->addResourceManager(newChunkMgr.mGroundcover.get());
            }
            newChunkMgr.mTerrain = std::move(quadTreeWorld);
        }
        else
            newChunkMgr.mTerrain = std::make_unique<Terrain::TerrainGrid>(mSceneRoot, mRootNode, mResourceSystem,
                mTerrainStorage.get(), Mask_Terrain, worldspace, expiryDelay, Mask_PreCompile, Mask_Debug);

        newChunkMgr.mTerrain->setGpuChunkFactory(mGpuScene.get(), Mask_GpuProxy);
        newChunkMgr.mTerrain->setTargetFrameRate(Settings::cells().mTargetFramerate);
        float distanceMult = std::cos(osg::DegreesToRadians(std::min(mFieldOfView, 140.f)) / 2.f);
        newChunkMgr.mTerrain->setViewDistance(mViewDistance * (distanceMult ? 1.f / distanceMult : 1.f));
        newChunkMgr.mTerrain->enableHeightCullCallback(Settings::terrain().mWaterCulling);

        return mWorldspaceChunks.emplace(worldspace, std::move(newChunkMgr)).first->second;
    }

    void RenderingManager::reportStats() const
    {
        osg::Stats* stats = mViewer->getViewerStats();
        unsigned int frameNumber = mViewer->getFrameStamp()->getFrameNumber();
        if (stats->collectStats("resource"))
        {
            if (const SceneUtil::LocalShadowManager* const local = mShadowManager->getLocalShadows())
            {
                const auto& slots = local->getSlots();
                stats->setAttribute(frameNumber, "Local shadow maps",
                    static_cast<double>(std::count_if(
                        slots.begin(), slots.end(), [](const auto& slot) { return slot.mCaster.valid(); })));
            }
            mTerrain->reportStats(frameNumber, stats);
            mObjects->reportStats(frameNumber, *stats);
            if (mGpuScene != nullptr)
                mGpuScene->reportStats(frameNumber, *stats);
        }
    }

    void RenderingManager::processChangedSettings(const Settings::CategorySettingVector& requested)
    {
#ifdef OPENMW_USE_VULKAN
        // stopThreading does not pause the record thread.
        if (mClockwork != nullptr)
            mClockwork->quiesce();
#endif
        std::string changedSetting;
        for (const auto& [category, name] : requested)
        {
            changedSetting = category;
            changedSetting += ' ';
            changedSetting += name;
            mCapture->event("settings", changedSetting);
        }
        mCapture->settingsChanged();

        // Upgrade switches reapply each upgrade's own handler.
        Settings::CategorySettingVector changed = requested;
        const bool lightingSwitch = changed.contains({ "Shaders", "lighting upgrades" });
        const bool weatherSwitch = changed.contains({ "Weather", "upgrades" });
        if (lightingSwitch)
            changed.insert({ { "Shaders", "indirect light" }, { "Shaders", "interior fill" },
                { "Shaders", "carried light reach multiplier" } });
        // Room maps and fog glow decide the world cubes too.
        if (lightingSwitch || weatherSwitch)
            changed.insert({ "Shadows", "local world shadows" });
        if (lightingSwitch || weatherSwitch || changed.contains({ "Shadows", "upgrades" })
            || changed.contains({ "Shaders", "particle upgrades" }))
        {
            auto& manager = mResourceSystem->getSceneManager()->getShaderManager();
            auto defines = manager.getGlobalDefines();
            Shader::setClassicDefines(defines);
            if (defines != manager.getGlobalDefines())
            {
                mViewer->stopThreading();
                manager.setGlobalDefines(defines);
                mViewer->startThreading();
            }
        }

        const bool weatherChanged = std::any_of(changed.begin(), changed.end(), [](const auto& setting) {
            const auto& [category, name] = setting;
            return category == "Weather" || category == "Water" || category == "Fog"
                || (category == "Shadows" && name == "cloud shadows")
                || (category == "Shaders"
                    && (name == "sky light" || name == "backlit foliage" || name == "sky visibility"));
        });
        if (weatherChanged)
        {
            mViewer->stopThreading();
            auto& manager = mResourceSystem->getSceneManager()->getShaderManager();
            auto defines = manager.getGlobalDefines();
            const bool blending = Shader::skyBlendingEnabled();
            if (blending != mSkyBlending)
            {
                mSkyBlending = blending;
                mSky->enableSkyRTT(blending);
                const int unit
                    = blending ? manager.reserveGlobalTextureUnits(Shader::ShaderManager::Slot::SkyTexture) : -1;
                mPerViewUniformStateUpdater->enableSkyRTT(unit, mSky->getSkyRTT());
                mPerViewUniformStateUpdater->reset();
            }
            mSky->updateWeatherEffects();
            defines["skyBlending"] = mSkyBlending ? "1" : "0";
            Shader::setWeatherDefines(defines);
            if (defines != manager.getGlobalDefines())
                manager.setGlobalDefines(defines);
            const bool waterChanged = std::any_of(changed.begin(), changed.end(), [](const auto& setting) {
                return setting.first == "Water" || setting == Settings::CategorySetting("Weather", "upgrades");
            });
            if (waterChanged)
                mWater->processChangedSettings(changed);
#ifdef OPENMW_USE_VULKAN
            if (mClockwork != nullptr)
            {
                // Replaced water and sky materials draw at once.
                mClockwork->buildNext();
                // Water defines are the water program's own.
                if (waterChanged)
                    discoverPipelines();
            }
#endif
            mViewer->startThreading();
        }

        // Only perform a projection matrix update once if a relevant setting is changed.
        bool updateProjection = false;

        for (Settings::CategorySettingVector::const_iterator it = changed.begin(); it != changed.end(); ++it)
        {
            if (it->first == "Camera" && it->second == "field of view")
            {
                mFieldOfView = Settings::camera().mFieldOfView;
                updateProjection = true;
            }
            else if (it->first == "Video" && (it->second == "resolution x" || it->second == "resolution y"))
            {
                updateProjection = true;
            }
            else if (it->first == "Camera" && it->second == "viewing distance")
            {
                setViewDistance(Settings::camera().mViewingDistance);
            }
#ifdef OPENMW_USE_VULKAN
            else if (it->first == "Video" && it->second == "vsync mode" && mClockwork != nullptr)
            {
                mClockwork->setVSync(Settings::video().mVsyncMode);
            }
#endif
            else if (it->first == "General"
                && (it->second == "texture filter" || it->second == "texture mipmap" || it->second == "anisotropy"))
            {
                updateTextureFiltering();
            }
            else if (it->first == "Water")
            {
                mWater->processChangedSettings(changed);
            }
            else if (it->first == "Shaders"
                && (it->second == "auto use object normal maps"
                    || it->second == "auto use object specular maps"))
            {
                const auto& profiles = mLocationRenderingProfiles.profiles();
                const bool profileUsesNormalMaps
                    = std::any_of(profiles.begin(), profiles.end(), [](const auto& profile) {
                          return profile.mShaders.mAutoUseObjectNormalMaps;
                      });
                const bool profileUsesSpecularMaps
                    = std::any_of(profiles.begin(), profiles.end(), [](const auto& profile) {
                          return profile.mShaders.mAutoUseObjectSpecularMaps;
                      });
                mResourceSystem->getSceneManager()->setAutoUseNormalMaps(
                    Settings::shaders().mAutoUseObjectNormalMaps || profileUsesNormalMaps);
                mResourceSystem->getSceneManager()->setAutoUseSpecularMaps(
                    Settings::shaders().mAutoUseObjectSpecularMaps || profileUsesSpecularMaps);
                const auto player = MWMechanics::getPlayer();
                updateLocationRenderingProfile(player.isInCell() ? player.getCell()->getCell() : nullptr);
            }
            else if (it->first == "Shaders" && it->second == "location rendering profiles")
            {
                const auto player = MWMechanics::getPlayer();
                updateLocationRenderingProfile(player.isInCell() ? player.getCell()->getCell() : nullptr);
            }
            else if (it->first == "Shaders"
                && (it->second == "minimum interior brightness" || it->second == "interior fill"))
            {
                if (MWMechanics::getPlayer().isInCell())
                    configureAmbient(*MWMechanics::getPlayer().getCell()->getCell());
            }
            else if (it->first == "Shaders"
                && (it->second == "force per pixel lighting" || it->second == "clamp lighting"
                    || it->second == "ambient occlusion" || it->second == "actor contact occlusion"
                    || it->second == "specular antialiasing" || it->second == "physical falloff"
                    || it->second == "surface relief" || it->second == "face normal correction"
                    || it->second == "indirect light"
                    || (it->second == "classic falloff" && Diagnostics::runtime().mRendererEntry == "opengl")))
            {
                mViewer->stopThreading();

                auto defines = mResourceSystem->getSceneManager()->getShaderManager().getGlobalDefines();
                Shader::setShadingDefines(defines);
                mResourceSystem->getSceneManager()->getShaderManager().setGlobalDefines(defines);

                if (MWMechanics::getPlayer().isInCell() && it->second == "classic falloff")
                    configureAmbient(*MWMechanics::getPlayer().getCell()->getCell());

                mViewer->startThreading();
#ifdef OPENMW_USE_VULKAN
                if (mClockwork != nullptr && it->second == "indirect light")
                    applySunVolume();
#endif
            }
            else if (it->first == "Shaders"
                && (it->second == "light radius multiplier" || it->second == "carried light reach multiplier"
                    || it->second == "maximum light distance" || it->second == "light fade start"
                    || it->second == "max lights" || it->second == "clustered lighting"
                    || it->second == "particle point lighting"))
            {
                if (MWMechanics::getPlayer().isInCell())
                    configureAmbient(*MWMechanics::getPlayer().getCell()->getCell());

                LightManagerUpdateVisitor visitor;
                bool lightManagersUpdated = false;

                if (it->second == "max lights" || it->second == "clustered lighting"
                    || it->second == "particle point lighting")
                {
                    mViewer->stopThreading();

                    visitor.setDoThreadUnsafeOps(true);
                    mViewer->getSceneData()->accept(visitor);
                    lightManagersUpdated = true;

                    auto defines = mResourceSystem->getSceneManager()->getShaderManager().getGlobalDefines();
                    for (const auto& [name, key] : getLightRoot()->getLightDefines())
                        defines[name] = key;
                    defines["particlePointLighting"] = Settings::shaders().mParticlePointLighting ? "1" : "0";
                    mResourceSystem->getSceneManager()->getShaderManager().setGlobalDefines(defines);

                    mStateUpdater->reset();

                    mViewer->startThreading();
                }

                if (!lightManagersUpdated)
                    mViewer->getSceneData()->accept(visitor);
            }
            else if (it->first == "Shadows")
            {
                if (it->second == "light fixture shadows" || it->second == "upgrades")
                    mObjects->updateLightFixtures();
                mShadowManager->setupShadowSettings(
                    Settings::shadows(), mResourceSystem->getSceneManager()->getShaderManager());
                mShadowManager->setIndoorShadowCastingMask(getIndoorShadowCastingMask());
                mShadowManager->setOutdoorShadowCastingMask(getOutdoorShadowCastingMask());
                if (mSky->isEnabled())
                    mShadowManager->enableOutdoorMode();
                else
                    mShadowManager->enableIndoorMode(Settings::shadows());

                Shader::ShaderManager::DefineMap shadowDefines = mShadowManager->getShadowDefines(Settings::shadows());
                if (mAppliedShadowDefines != shadowDefines)
                {
                    auto defines = mResourceSystem->getSceneManager()->getShaderManager().getGlobalDefines();
                    for (const auto& [key, value] : mAppliedShadowDefines)
                        defines.erase(key);
                    for (const auto& [key, value] : shadowDefines)
                        defines[key] = value;
                    mViewer->stopThreading();
                    mResourceSystem->getSceneManager()->getShaderManager().setGlobalDefines(defines);
                    mViewer->startThreading();
                    mAppliedShadowDefines = std::move(shadowDefines);
                }
            }
            else if (it->first == "Post Processing" && it->second == "enabled")
            {
                if (Settings::postProcessing().mEnabled)
                {
                    mPostProcessor->enable();
#ifdef OPENMW_USE_VULKAN
                    if (mClockwork != nullptr)
                        mClockwork->enablePost();
#endif
                }
                else
                {
                    mPostProcessor->disable();
                    if (auto* hud = MWBase::Environment::get().getWindowManager()->getPostProcessorHud())
                        hud->setVisible(false);
                }
            }
        }

        if (updateProjection)
        {
            updateProjectionMatrix();
        }
    }

    void RenderingManager::setViewDistance(float distance, bool delay)
    {
        mViewDistance = distance;
        mSceneRoot->setDistantLightRange(distance);

        if (delay)
        {
            mUpdateProjectionMatrix = true;
            return;
        }

        updateProjectionMatrix();
    }

    float RenderingManager::getTerrainHeightAt(const osg::Vec3f& pos, ESM::RefId worldspace)
    {
        return getWorldspaceChunkMgr(worldspace).mTerrain->getHeightAt(pos);
    }

    void RenderingManager::overrideFieldOfView(float val)
    {
        if (mFieldOfViewOverridden != true || mFieldOfViewOverride != val)
        {
            mFieldOfViewOverridden = true;
            mFieldOfViewOverride = val;
            updateProjectionMatrix();
        }
    }

    void RenderingManager::setFieldOfView(float val)
    {
        mFieldOfView = val;
        mUpdateProjectionMatrix = true;
    }

    float RenderingManager::getFieldOfView() const
    {
        return mFieldOfViewOverridden ? mFieldOfViewOverridden : mFieldOfView;
    }

    osg::Vec3f RenderingManager::getHalfExtents(const MWWorld::ConstPtr& object) const
    {
        osg::Vec3f halfExtents(0, 0, 0);
        VFS::Path::Normalized modelName(object.getClass().getCorrectedModel(object));
        if (modelName.empty())
            return halfExtents;

        osg::ref_ptr<const osg::Node> node = mResourceSystem->getSceneManager()->getTemplate(modelName);
        osg::ComputeBoundsVisitor computeBoundsVisitor;
        computeBoundsVisitor.setTraversalMask(~(MWRender::Mask_ParticleSystem | MWRender::Mask_Effect));
        const_cast<osg::Node*>(node.get())->accept(computeBoundsVisitor);
        osg::BoundingBox bounds = computeBoundsVisitor.getBoundingBox();

        if (bounds.valid())
        {
            halfExtents[0] = std::abs(bounds.xMax() - bounds.xMin()) / 2.f;
            halfExtents[1] = std::abs(bounds.yMax() - bounds.yMin()) / 2.f;
            halfExtents[2] = std::abs(bounds.zMax() - bounds.zMin()) / 2.f;
        }

        return halfExtents;
    }

    osg::BoundingBox RenderingManager::getCullSafeBoundingBox(const MWWorld::Ptr& ptr) const
    {
        if (ptr.isEmpty())
            return {};

        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> rootNode = ptr.getRefData().getBaseNode();

        // Recalculate bounds on the ptr's template when the object is not loaded or is loaded but paged
        MWWorld::Scene* worldScene = MWBase::Environment::get().getWorldScene();
        if (!rootNode || worldScene->isPagedRef(ptr))
        {
            const VFS::Path::Normalized model(ptr.getClass().getCorrectedModel(ptr));

            if (model.empty())
                return {};

            rootNode = new SceneUtil::PositionAttitudeTransform;
            // Hack even used by osg internally, osg's NodeVisitor won't accept const qualified nodes
            rootNode->addChild(const_cast<osg::Node*>(mResourceSystem->getSceneManager()->getTemplate(model).get()));

            const float refScale = ptr.getCellRef().getScale();
            rootNode->setScale({ refScale, refScale, refScale });
            const auto& rotation = ptr.getCellRef().getPosition().rot;
            if (!ptr.getClass().isActor())
                rootNode->setAttitude(osg::Quat(rotation[0], osg::Vec3(-1, 0, 0))
                    * osg::Quat(rotation[1], osg::Vec3(0, -1, 0)) * osg::Quat(rotation[2], osg::Vec3(0, 0, -1)));
            rootNode->setPosition(ptr.getCellRef().getPosition().asVec3());

            std::unique_ptr<Animation> animation;

            if (ptr.getClass().isNpc())
            {
                rootNode->setNodeMask(Mask_Actor);
                animation = std::make_unique<NpcAnimation>(ptr, osg::ref_ptr<osg::Group>(rootNode), mResourceSystem);
            }
        }

        SceneUtil::CullSafeBoundsVisitor computeBounds;
        computeBounds.setTraversalMask(~(MWRender::Mask_ParticleSystem | MWRender::Mask_Effect));
        computeBounds.mCache = mBoundCache.get();
        rootNode->accept(computeBounds);

        return computeBounds.mBoundingBox;
    }

    void RenderingManager::resetFieldOfView()
    {
        if (mFieldOfViewOverridden == true)
        {
            mFieldOfViewOverridden = false;

            updateProjectionMatrix();
        }
    }
    void RenderingManager::exportSceneGraph(
        const MWWorld::Ptr& ptr, const std::filesystem::path& filename, const std::string& format)
    {
        osg::Node* node = mViewer->getSceneData();
        if (!ptr.isEmpty())
            node = ptr.getRefData().getBaseNode();

        SceneUtil::writeScene(node, filename, format);
    }

    LandManager* RenderingManager::getLandManager() const
    {
        return mTerrainStorage->getLandManager();
    }

    void RenderingManager::updateActorPath(const MWWorld::ConstPtr& actor, const std::deque<osg::Vec3f>& path,
        const DetourNavigator::AgentBounds& agentBounds, const osg::Vec3f& start, const osg::Vec3f& end) const
    {
        mActorsPaths->update(actor, path, agentBounds, start, end, mNavigator.getSettings());
    }

    void RenderingManager::removeActorPath(const MWWorld::ConstPtr& actor) const
    {
        mActorsPaths->remove(actor);
    }

    void RenderingManager::setNavMeshNumber(const std::size_t value)
    {
        mNavMeshNumber = value;
    }

    void RenderingManager::updateNavMesh()
    {
        if (!mNavMesh->isEnabled())
            return;

        const auto navMeshes = mNavigator.getNavMeshes();

        auto it = navMeshes.begin();
        for (std::size_t i = 0; it != navMeshes.end() && i < mNavMeshNumber; ++i)
            ++it;
        if (it == navMeshes.end())
        {
            mNavMesh->reset();
        }
        else
        {
            try
            {
                mNavMesh->update(it->second, mNavMeshNumber, mNavigator.getSettings());
            }
            catch (const std::exception& e)
            {
                Log(Debug::Error) << "NavMesh render update exception: " << e.what();
            }
        }
    }

    void RenderingManager::updateRecastMesh()
    {
        if (!mRecastMesh->isEnabled())
            return;

        mRecastMesh->update(mNavigator.getRecastMeshTiles(), mNavigator.getSettings());
    }

    void RenderingManager::setActiveGrid(const osg::Vec4i& grid)
    {
        mTerrain->setActiveGrid(grid);
    }

    void RenderingManager::expectCellLoad(bool expected)
    {
#ifdef OPENMW_USE_VULKAN
        if (mClockwork != nullptr)
            mClockwork->expectCellLoad(expected);
#endif
    }

    bool RenderingManager::pagingEnableObject(int type, const MWWorld::ConstPtr& ptr, bool enabled)
    {
        if (!ptr.isInCell())
            return false;
        const auto* source = ptr.getCell()->getOriginCell(ptr);
        if (!source || !source->isExterior())
            return false;
        auto& chunks = getWorldspaceChunkMgr(source->getCell()->getWorldSpace());
        if (!chunks.mObjectPaging)
            return false;
        if (chunks.mObjectPaging->enableObject(type, ptr.getCellRef().getRefNum(), ptr.getCellRef().getPosition().asVec3(),
                osg::Vec2i(source->getCell()->getGridX(), source->getCell()->getGridY()), enabled))
        {
            chunks.mTerrain->rebuildViews();
            return true;
        }
        return false;
    }
    void RenderingManager::pagingBlacklistObject(int type, const MWWorld::ConstPtr& ptr)
    {
        if (!ptr.isInCell())
            return;
        const auto* source = ptr.getCell()->getOriginCell(ptr);
        if (!source || !source->isExterior())
            return;
        ESM::RefNum refnum = ptr.getCellRef().getRefNum();
        if (!refnum.hasContentFile())
            return;
        auto& chunks = getWorldspaceChunkMgr(source->getCell()->getWorldSpace());
        if (!chunks.mObjectPaging)
            return;
        if (chunks.mObjectPaging->blacklistObject(type, refnum, ptr.getCellRef().getPosition().asVec3(),
                osg::Vec2i(source->getCell()->getGridX(), source->getCell()->getGridY())))
            chunks.mTerrain->rebuildViews();
    }
    bool RenderingManager::pagingUnlockCache()
    {
        if (mObjectPaging && mObjectPaging->unlockCache())
        {
            mTerrain->rebuildViews();
            return true;
        }
        return false;
    }
    void RenderingManager::getPagedRefnums(const osg::Vec4i& activeGrid, std::vector<ESM::RefNum>& out)
    {
        if (mObjectPaging)
            mObjectPaging->getPagedRefnums(activeGrid, out);
    }

    void RenderingManager::setNavMeshMode(Settings::NavMeshRenderMode value)
    {
        mNavMesh->setMode(value);
    }
}
