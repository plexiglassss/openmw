#ifndef OPENMW_MWRENDER_RENDERINGMANAGER_H
#define OPENMW_MWRENDER_RENDERINGMANAGER_H

#include "objects.hpp"
#include "renderinginterface.hpp"
#include "rendermode.hpp"
#include "locationrenderingprofiles.hpp"

#include <components/settings/settings.hpp>
#include <components/vfs/pathutil.hpp>

#include <osg/ref_ptr>

#include <osgUtil/IncrementalCompileOperation>

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace osg
{
    class Group;
    class PositionAttitudeTransform;
    class State;
    class Texture2D;
}

namespace osgUtil
{
    class IntersectionVisitor;
    class Intersector;
}

namespace Diagnostics
{
    struct TraceShot;
}

namespace Resource
{
    class ResourceSystem;
}

namespace osgViewer
{
    class Viewer;
}

namespace ESM
{
    struct Cell;
    struct FormId;
    using RefNum = FormId;
}

namespace Terrain
{
    class World;
}

namespace Fallback
{
    class Map;
}

namespace SceneUtil
{
    class GeometryBoundCache;
    class ShadowManager;
    class WorkQueue;
    class LightManager;
    class UnrefQueue;
    class PerViewUniformStateUpdater;
    class SharedUniformStateUpdater;
    class StateUpdater;
    class Light;
    class LightSource;
}

namespace DetourNavigator
{
    struct Navigator;
    struct Settings;
    struct AgentBounds;
}

namespace MWWorld
{
    class GroundcoverStore;
    class Cell;
    class WeatherStore;
}

namespace Debug
{
    struct DebugDrawer;
}

namespace Loading
{
    class Listener;
}

namespace MWRender::Clockwork
{
    struct CompileProgress;
    class DiscoveryRounds;
    class FogGloom;
    class WeatherLight;
    class SurfaceWeather;
    struct SurfaceCover;
    struct Precipitation;
    struct WeatherSky;
    class Renderer;
    class TerrainHorizon;
    struct SceneState;
    struct ShadowState;
}

namespace MWRender
{
    class NegativeLightTracker;
    class IntersectionVisitorWithIgnoreList;

    struct Lightning;

    class CaptureManager;
    class CharacterPreview;
    class EffectManager;
    class ScreenshotManager;
    class FogManager;
    class SkyManager;
    class NpcAnimation;
    class Pathgrid;
    class Camera;
    class Water;
    class TerrainStorage;
    class LandManager;
    class NavMesh;
    class ActorsPaths;
    class RecastMesh;
    class ObjectPaging;
    class GpuScene;
    class Groundcover;
    class PostProcessor;
    class InventoryPreview;
    class RaceSelectionPreview;
    class LocalMap;

    class RenderingManager : public MWRender::RenderingInterface
    {
    public:
        RenderingManager(osgViewer::Viewer* viewer, osg::ref_ptr<osg::Group> rootNode,
            Resource::ResourceSystem* resourceSystem, const std::shared_ptr<SceneUtil::WorkQueue>& workQueue,
            DetourNavigator::Navigator& navigator, const MWWorld::GroundcoverStore& groundcoverStore,
            SceneUtil::UnrefQueue& unrefQueue);
        ~RenderingManager();

        osgUtil::IncrementalCompileOperation* getIncrementalCompileOperation();

        MWRender::Objects& getObjects() override;

        Resource::ResourceSystem* getResourceSystem();

        std::unique_ptr<InventoryPreview> createInventoryPreview(const MWWorld::Ptr& character);
        std::unique_ptr<RaceSelectionPreview> createRaceSelectionPreview();
        std::unique_ptr<LocalMap> createLocalMap();

        const std::shared_ptr<SceneUtil::WorkQueue>& getWorkQueue() const;
        Terrain::World* getTerrain();
        Terrain::World* getTerrainForPreload(ESM::RefId worldspace);

        void preloadCommonAssets(const MWWorld::WeatherStore&);

        void loadLocationRenderingProfiles(
            const std::filesystem::path& file, const std::vector<std::string>& activeContent);
        void updateLocationRenderingProfile(const MWWorld::Cell* cell);

        double getReferenceTime() const;

        SceneUtil::LightManager* getLightRoot();

        void setNightEyeFactor(float factor);

        void setAmbientColour(const osg::Vec4f& colour);

        int skyGetMasserPhase() const;
        int skyGetSecundaPhase() const;
        void skySetMoonColour(bool red);

        const osg::Vec4f& getSunLightPosition() const;
        void setSunDirection(const osg::Vec3f& direction);
        void setSunColour(const osg::Vec4f& diffuse, const osg::Vec4f& specular, float sunVis);
        void setLightning(const Lightning& lightning);
        float getBoltDistance() const;
        /// Draws the strike's channel while it glows; Vulkan only.
        void showBolt(const Lightning& lightning, float setting);
        void setNight(bool isNight) { mNight = isNight; }

        void configureAmbient(const MWWorld::Cell& cell);
        void configureFog(const MWWorld::Cell& cell);
        void configureFog(
            float fogDepth, float underwaterFog, float dlFactor, float dlOffset, const osg::Vec4f& colour);

        void addCell(const MWWorld::CellStore* store);
        void removeCell(const MWWorld::CellStore* store);

        void enableTerrain(bool enable, ESM::RefId worldspace);

        void updatePtr(const MWWorld::Ptr& old, const MWWorld::Ptr& updated);

        void rotateObject(const MWWorld::Ptr& ptr, const osg::Quat& rot);
        void moveObject(const MWWorld::Ptr& ptr, const osg::Vec3f& pos);
        void scaleObject(const MWWorld::Ptr& ptr, const osg::Vec3f& scale);

        void removeObject(const MWWorld::Ptr& ptr);

        void setWaterEnabled(bool enabled);
        void setWaterHeight(float level);

        /// Take a screenshot of w*h, not including the GUI, encoded as JPEG. Empty on failure.
        std::vector<char> screenshot(int w, int h);

        /// Take a screenshot of w*h onto the given image, not including the GUI.
        void screenshot(osg::Image* image, int w, int h, osg::Image* withGui = nullptr);

        /// Shows the last frame in the texture; false under OpenGL.
        bool freezeView(const osg::Texture2D& texture);
        bool copyFrameToTexture(const osg::Texture2D& texture, unsigned int frame, bool afterGui);

        /// @return False under the OpenGL entry.
        bool dumpFrames(
            const std::filesystem::path& directory, double seconds, double rate, int quality, bool gui = false);

        /// A frame dump still takes frames.
        bool dumping() const;

        /// Arms the trace video; false under the OpenGL entry.
        bool setTraceVideo(std::function<void(Diagnostics::TraceShot&&)> sink);

        CaptureManager& getCaptureManager() { return *mCapture; }

        osgViewer::Viewer& getViewer() { return *mViewer; }

        /// @note Null under the OpenGL entry.
        void setClockwork(Clockwork::Renderer* renderer);

        void prepareMaterials(const std::filesystem::path& shaderDirectory, Loading::Listener& listener);

        void detachClockwork(bool restore = true);

        void refreshRenderer();

        void addPreview(CharacterPreview& preview);

        void removePreview(CharacterPreview& preview);

        void releaseContext(osg::State* state);

        /// @return False under the OpenGL entry.
        bool renderFrame();

        /// True until a load's scene first draws.
        bool isLoadedSceneHidden() const;

        struct RayResult
        {
            bool mHit;
            osg::Vec3f mHitNormalWorld;
            osg::Vec3f mHitPointWorld;
            MWWorld::Ptr mHitObject;
            ESM::RefNum mHitRefnum;
            float mRatio;
        };

        using RayCallback = std::function<void(RayResult)>;

        RayResult castRay(const osg::Vec3f& origin, const osg::Vec3f& dest, bool ignorePlayer,
            bool ignoreActors = false, bool ignoreTerrain = false, std::span<const MWWorld::Ptr> ignoreList = {});
        void asyncCastRenderingRay(RayCallback callback, const osg::Vec3f& origin, const osg::Vec3f& dest,
            bool ignorePlayer, bool ignoreActors = false, bool ignoreTerrain = false,
            std::span<const MWWorld::Ptr> ignoreList = {});

        std::vector<RayResult> castRays(const osg::Vec3f& origin, std::span<const osg::Vec3f> ends,
            std::span<const MWWorld::Ptr> ignore);

        /// Return the object under the mouse cursor / crosshair position, given by nX and nY normalized screen
        /// coordinates, where (0,0) is the top left corner.
        RayResult castCameraToViewportRay(const float nX, const float nY, float maxDistance, bool ignorePlayer,
            bool ignoreActors = false, bool ignoreTerrain = false);

        /// Get normalized screen coordinates of the bounding box's summit, where (0,0) is the top left corner
        osg::Vec2f getScreenCoords(const osg::BoundingBox& bb);

        /// Get the bounding box of the object's scene graph, leaving out nodes in ignoreMask. Invalid if the object
        /// is not in the scene.
        osg::BoundingBox getObjectBounds(const MWWorld::Ptr& ptr, unsigned int ignoreMask) const;

        void setSkyEnabled(bool enabled);

        bool toggleRenderMode(RenderMode mode);

        /// Completes GPU uploads during loading.
        /// @param discover Build the scene's pipelines behind the screen.
        void prepareGpuScene(Loading::Listener& listener, bool discover);

        /// @note Null under the OpenGL entry.
        const GpuScene* getGpuScene() const { return mGpuScene.get(); }
        const Clockwork::Renderer* getClockwork() const { return mClockwork; }
        Clockwork::Renderer* getClockwork() { return mClockwork; }
        GpuScene* getGpuScene() { return mGpuScene.get(); }

        /// The cascades a capture reports, moved out.
        Clockwork::ShadowState takeShadowState();

        SkyManager* getSkyManager();

        void spawnEffect(VFS::Path::NormalizedView model, std::string_view texture, const osg::Vec3f& worldPosition,
            float scale = 1.f, bool isMagicVFX = true, bool useAmbientLight = true, std::string_view effectId = {},
            bool loop = false);

        void removeEffect(std::string_view effectId);

        /// Clear all savegame-specific data
        void clear();

        /// Clear all worldspace-specific data
        void notifyWorldSpaceChanged();

        /// Wet, dusty or snowy surfaces restart from the weather.
        void resetSurfaceWeather();

        /// A teleport into another region; its surfaces catch up.
        void notifyRegionArrival();

        /// Null without the Vulkan renderer.
        const Clockwork::SurfaceCover* surfaceCover() const;

        void update(float dt, bool paused);

        Animation* getAnimation(const MWWorld::Ptr& ptr);
        const Animation* getAnimation(const MWWorld::ConstPtr& ptr) const;

        PostProcessor* getPostProcessor();

        void addWaterRippleEmitter(const MWWorld::Ptr& ptr);
        /// A loaded object grows in on the GPU scene.
        void fadeInObject(const MWWorld::Ptr& ptr);
        void removeWaterRippleEmitter(const MWWorld::Ptr& ptr);
        void emitWaterRipple(const osg::Vec3f& pos);
        void footstep(const MWWorld::Ptr& ptr, bool left);

        void updatePlayerPtr(const MWWorld::Ptr& ptr);

        void removePlayer(const MWWorld::Ptr& player);
        void setupPlayer(const MWWorld::Ptr& player);
        void renderPlayer(const MWWorld::Ptr& player);

        void rebuildPtr(const MWWorld::Ptr& ptr);

        void processChangedSettings(const Settings::CategorySettingVector& settings);

        float getNearClipDistance() const { return mNearClip; }
        float getViewDistance() const { return mViewDistance; }

        void setViewDistance(float distance, bool delay = false);

        float getTerrainHeightAt(const osg::Vec3f& pos, ESM::RefId worldspace);

        // camera stuff
        Camera* getCamera() { return mCamera.get(); }

        /// temporarily override the field of view with given value.
        void overrideFieldOfView(float val);
        void setFieldOfView(float val);
        float getFieldOfView() const;
        /// reset a previous overrideFieldOfView() call, i.e. revert to field of view specified in the settings file.
        void resetFieldOfView();

        osg::Vec3f getHalfExtents(const MWWorld::ConstPtr& object) const;

        // Return local bounding box. Safe to be called in parallel with cull thread.
        osg::BoundingBox getCullSafeBoundingBox(const MWWorld::Ptr& ptr) const;

        void exportSceneGraph(
            const MWWorld::Ptr& ptr, const std::filesystem::path& filename, const std::string& format);

        Debug::DebugDrawer& getDebugDrawer() const { return *mDebugDraw; }

        LandManager* getLandManager() const;

        bool toggleBorders();

        void updateActorPath(const MWWorld::ConstPtr& actor, const std::deque<osg::Vec3f>& path,
            const DetourNavigator::AgentBounds& agentBounds, const osg::Vec3f& start, const osg::Vec3f& end) const;

        void removeActorPath(const MWWorld::ConstPtr& actor) const;

        void setNavMeshNumber(const std::size_t value);

        void setActiveGrid(const osg::Vec4i& grid);

        /// The world predicts a cell grid change soon.
        void expectCellLoad(bool expected);

        bool pagingEnableObject(int type, const MWWorld::ConstPtr& ptr, bool enabled);
        /// Applies this frame's enable changes; true if terrain reloads.
        void pagingBlacklistObject(int type, const MWWorld::ConstPtr& ptr);
        bool pagingUnlockCache();
        void getPagedRefnums(const osg::Vec4i& activeGrid, std::vector<ESM::RefNum>& out);

        void updateProjectionMatrix();
        /// The player's equipped light, or null.
        const SceneUtil::LightSource* getCarriedLight() const;

        void setScreenRes(int width, int height);

        void setNavMeshMode(Settings::NavMeshRenderMode value);

        void setProjectionOffset(const osg::Vec2f& offset)
        {
            mProjectionOffset = offset;
            mUpdateProjectionMatrix = true;
        }
        osg::Vec2f getProjectionOffset() const { return mProjectionOffset; }

#ifdef OPENMW_USE_VULKAN
        /// Main thread, after the Lua update: reads the load's probes.
        void readProbes();

        /// Labels a hidden frame on the loading screen.
        void showHidden();
#endif

    private:
        void updateTextureFiltering();
        void updateAmbient();

        void createGpuScene();

        /// Hands a late-created scene to consumers.
        void wireGpuScene(GpuScene* scene);

#ifdef OPENMW_USE_VULKAN
        /// The per-frame values the draw reads.
        Clockwork::SceneState makeSceneState(float dt) const;

        /// Builds the loaded scene's pipelines behind a loading screen.
        void compilePipelines();

        void lendHelpers(bool lend);

        void showRound(const Clockwork::CompileProgress& since);

        /// The next frame starts discovery rounds.
        void discoverPipelines();

        /// Shows the pending builds on the loading screen.
        void showBuilds(const Clockwork::CompileProgress& since, bool complete = false);

        /// Queues one hidden frame that finds pipelines.
        void drawProbe();

        /// Sets the sun volume define for the drawn layers.
        void applySunVolume();

        /// Haze tint and strength; negative is off.
        osg::Vec4f aerialHaze() const;

        /// The sky's cloud layers and the sun.
        Clockwork::WeatherSky weatherSky() const;

        /// What the sky's weather lets fall.
        Clockwork::Precipitation precipitation() const;
        void updateSurfaceWeather();

        /// The screen-space reflection over the puddles.
        void createPuddleReflections();
#endif

        struct WorldspaceChunkMgr
        {
            std::unique_ptr<Terrain::World> mTerrain;
            std::unique_ptr<ObjectPaging> mObjectPaging;
            std::unique_ptr<Groundcover> mGroundcover;
        };

        WorldspaceChunkMgr& getWorldspaceChunkMgr(ESM::RefId worldspace);

        void reportStats() const;

        void updateNavMesh();

        void updateRecastMesh();

        void updateRaycasts();

        bool mSkyBlending;
        /// Classic wireframe draws every object, occluded or not.
        bool mGpuOcclusion = true;
#ifdef OPENMW_USE_VULKAN
        /// A cell load waits for its pipelines.
        bool mCompileAfterLoad = false;
        /// The hidden frames follow a loading screen.
        bool mLoadHidden = false;
        /// A queued probe whose records nothing read yet.
        bool mProbeUnread = false;
        /// Bar steps the hidden frames showed.
        std::size_t mHiddenSteps = 0;
        /// When a scene or hidden-frame label last showed.
        std::chrono::steady_clock::time_point mHiddenShown;
        unsigned int mFarCompileCycle = 0;
        std::uint64_t mCompileGeneration = 0;
        /// The slot surface wish the requested keys follow.
        bool mCompileSlots = false;
        bool mSlotsChanged = false;
        bool mPostChanged = false;
        std::filesystem::path mShaderDirectory;
        /// Post targets the last material preparation covered.
        bool mPreparedNormals = false;
        bool mPreparedDistortion = false;
        bool mPreparedPostDepth = false;
        std::unique_ptr<Clockwork::DiscoveryRounds> mCompileRounds;
        /// Define rebuilds borrow preparation's extra workers.
        bool mCompileHelpers = false;
        /// The frame report the sun volume define follows.
        std::optional<bool> mSunVolumeLayers;
        /// Whether the sun volume finds layers to light.
        bool mSunLayers = false;
#endif

        osg::ref_ptr<osgUtil::IntersectionVisitor> getIntersectionVisitor(osgUtil::Intersector* intersector,
            bool ignorePlayer, bool ignoreActors, bool ignoreTerrain, std::span<const MWWorld::Ptr> ignoreList = {},
            bool skipGpuRigs = false);
        RayResult castSceneRay(const osg::Vec3f& origin, const osg::Vec3f& dest, bool ignorePlayer, bool ignoreActors,
            bool ignoreTerrain, std::span<const MWWorld::Ptr> ignoreList, bool skipGpuRigs);

        struct PendingRay
        {
            RayCallback mCallback;
            RayResult mCpuResult;
            osg::Vec3f mOrigin;
            osg::Vec3f mDest;
            bool mIgnorePlayer = false;
            bool mIgnoreActors = false;
            bool mIgnoreTerrain = false;
            std::vector<MWWorld::Ptr> mIgnoreList;
        };

        osg::ref_ptr<IntersectionVisitorWithIgnoreList> mIntersectionVisitor;
        std::unordered_map<std::uint64_t, PendingRay> mPendingRays;

        osg::ref_ptr<osgViewer::Viewer> mViewer;
        osg::ref_ptr<osg::Group> mRootNode;
        osg::ref_ptr<SceneUtil::LightManager> mSceneRoot;
        Resource::ResourceSystem* mResourceSystem;
        Clockwork::Renderer* mClockwork = nullptr;
        std::unique_ptr<GpuScene> mGpuScene;
        std::uint32_t mLocationProfileFlags = 0;
        std::vector<CharacterPreview*> mPreviews;

        LocationRenderingProfiles mLocationRenderingProfiles;
        std::string mActiveLocationRenderingProfile;
        const MWWorld::Cell* mLocationRenderingCell = nullptr;
        std::shared_ptr<NegativeLightTracker> mNegativeLightTracker;

        std::shared_ptr<SceneUtil::WorkQueue> mWorkQueue;

        std::shared_ptr<SceneUtil::Light> mSunLight;

        DetourNavigator::Navigator& mNavigator;
        std::unique_ptr<NavMesh> mNavMesh;
        std::size_t mNavMeshNumber = 0;
        std::unique_ptr<ActorsPaths> mActorsPaths;
        std::unique_ptr<RecastMesh> mRecastMesh;
        std::unique_ptr<Pathgrid> mPathgrid;
        std::unique_ptr<Objects> mObjects;
        std::unique_ptr<Water> mWater;
        std::unordered_map<ESM::RefId, WorldspaceChunkMgr> mWorldspaceChunks;
        Terrain::World* mTerrain;
        std::unique_ptr<TerrainStorage> mTerrainStorage;
#ifdef OPENMW_USE_VULKAN
        /// Reads the storage above, so it goes first.
        std::unique_ptr<Clockwork::TerrainHorizon> mHorizon;
        /// The worldspace terrain draws, or none.
        ESM::RefId mTerrainWorldspace;
        /// The fog's drift with the wind.
        std::unique_ptr<Clockwork::FogGloom> mFogGloom;
        /// Cloud shadows from the sky's layers.
        std::unique_ptr<Clockwork::WeatherLight> mWeatherLight;
        /// Wet, dusty or snowy ground by game time.
        std::unique_ptr<Clockwork::SurfaceWeather> mSurfaceWeather;
        /// Drawn while puddles may be in view.
        osg::ref_ptr<osg::Geometry> mPuddleReflections;
        /// The lightning pulse's hold on the sun.
        float mFlash = 0.f;
        /// The lightning bolt's own light.
        float mBolt = 0.f;
        /// The drawn channel's strike, top and glows.
        std::optional<std::uint32_t> mBoltSeed;
        osg::Vec3f mBoltTop{ 0.f, 0.f, 1.f };
        float mBoltGlow = 0.f;
        osg::Vec3f mBoltTint;
        float mBranchGlow = 0.f;
        float mCloudGlow = 0.f;
#endif
        ObjectPaging* mObjectPaging;
        Groundcover* mGroundcover;
        std::unique_ptr<SkyManager> mSky;
        std::unique_ptr<FogManager> mFog;
        std::unique_ptr<ScreenshotManager> mScreenshotManager;
        std::unique_ptr<CaptureManager> mCapture;
        std::unique_ptr<EffectManager> mEffectManager;
        std::unique_ptr<SceneUtil::ShadowManager> mShadowManager;
        std::unique_ptr<SceneUtil::GeometryBoundCache> mBoundCache;
        osg::ref_ptr<PostProcessor> mPostProcessor;
        std::unique_ptr<NpcAnimation> mPlayerAnimation;
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> mPlayerNode;
        std::unique_ptr<Camera> mCamera;
        osg::ref_ptr<Debug::DebugDrawer> mDebugDraw;

        osg::ref_ptr<SceneUtil::StateUpdater> mStateUpdater;
        osg::ref_ptr<SceneUtil::SharedUniformStateUpdater> mSharedUniformStateUpdater;
        osg::ref_ptr<SceneUtil::PerViewUniformStateUpdater> mPerViewUniformStateUpdater;

        osg::Vec4f mAmbientColor;
        float mNightEyeFactor;

        float mNearClip;
        float mViewDistance;
        bool mFieldOfViewOverridden;
        float mFieldOfViewOverride;
        float mFieldOfView;
        float mFirstPersonFieldOfView;
        bool mUpdateProjectionMatrix = false;
        bool mNight = false;
        float mSunHeight = 0;
        /// The weather's land fog depth, for the sun's penumbra.
        float mWeatherFogDepth = 0.f;
        /// Where the sky draws the sun.
        osg::Vec3f mSkySun{ 0.f, 0.f, 1.f };
        osg::Vec2f mProjectionOffset;
        const MWWorld::GroundcoverStore& mGroundCoverStore;
        std::map<std::string, std::string> mAppliedShadowDefines;

        void operator=(const RenderingManager&);
        RenderingManager(const RenderingManager&);
    };

}

#endif
