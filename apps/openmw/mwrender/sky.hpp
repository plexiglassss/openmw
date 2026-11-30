#ifndef OPENMW_MWRENDER_SKY_H
#define OPENMW_MWRENDER_SKY_H

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <osg/Vec4f>
#include <osg/ref_ptr>

#include <components/vfs/pathutil.hpp>

#include "gpuscenematerial.hpp"
#include "precipitationocclusion.hpp"
#include "skyutil.hpp"

namespace osg
{
    class Geometry;
    class Group;
    class Image;
    class Node;
    class PositionAttitudeTransform;
    class Camera;
} // namespace osg

namespace MWWorld
{
    class WeatherStore;
}

namespace osgParticle
{
    class ParticleSystem;
    class BoxPlacer;
}

namespace Resource
{
    class SceneManager;
}

namespace SceneUtil
{
    class RTTNode;
    class Material;
}

namespace MWRender
{
    class GpuScene;

    ///@brief The SkyManager handles rendering of the sky domes, celestial bodies as well as other objects that need to
    /// be rendered
    /// relative to the camera (e.g. weather particle effects)
    class SkyManager
    {
    public:
        SkyManager(osg::Group* parentNode, osg::Group* rootNode, osg::Camera* camera,
            Resource::SceneManager* sceneManager, bool enableSkyRTT, GpuScene* gpuScene);
        ~SkyManager();

        void update(float duration);

        void setEnabled(bool enabled);

        void setGpuScene(GpuScene* scene);

        /// Nothing while the sky, sun or glare is off.
        std::optional<SunDisc> sunDisc() const;

        int getMasserPhase() const;
        ///< 0 new moon, 1 waxing or waning cresecent, 2 waxing or waning half,
        /// 3 waxing or waning gibbous, 4 full moon

        int getSecundaPhase() const;
        ///< 0 new moon, 1 waxing or waning cresecent, 2 waxing or waning half,
        /// 3 waxing or waning gibbous, 4 full moon

        void setMoonColour(bool red);
        ///< change Secunda colour to red

        void setWeather(const WeatherResult& weather);

        void updateWeatherEffects();

        std::vector<MaterialRecipe> collectMaterials(
            Shader::MaterialMode mode, const std::vector<const osg::StateSet*>& inherited = {});
        std::vector<MaterialRecipe> collectWeatherMaterials(const MWWorld::WeatherStore& weather,
            Shader::MaterialMode mode, const std::vector<const osg::StateSet*>& inherited = {});

        void enableSkyRTT(bool enabled);

        void sunEnable();

        void sunDisable();

        bool isEnabled();

        bool hasRain() const;

        bool getRainRipplesEnabled() const;

        float getPrecipitationAlpha() const;

        osg::Vec3f getStormParticleDirection() const { return mStormParticleDirection; }

        void setSunDirection(const osg::Vec3f& direction);

        void setMasserState(const MoonState& state);
        void setSecundaState(const MoonState& state);

        void setGlareTimeOfDayFade(float val);

        /// Enable or disable the water plane (used to remove underwater weather particles)
        void setWaterEnabled(bool enabled);

        /// Set height of water plane (used to remove underwater weather particles)
        void setWaterHeight(float height);

        void listAssetsToPreload(
            std::vector<VFS::Path::Normalized>& models, std::vector<VFS::Path::Normalized>& textures);

        float getBaseWindSpeed() const;

        float getGlareView() const { return mGlareView; }

        /// Clear air's visibility in perceived metres.
        float getVisibility() const { return mVisibility; }

        /// Raindrops spawned a second.
        float getRainRate() const
        {
            return mRainEntranceSpeed > 0.f ? static_cast<float>(mRainMaxRaindrops) / mRainEntranceSpeed * 20.f : 0.f;
        }

        /// The storm or snow the sky's particles show, or none.
        const VFS::Path::Normalized& getParticleEffect() const { return mCurrentParticleEffect; }

        /// The live record's MWScript classification, or -1 when absent.
        int getWeatherScriptId() const { return mWeatherScriptId; }

        /// Keeps the precipitation depth for marked surfaces.
        void setSurfaceCover(bool enabled);

        /// Share of a storm, fading with its particles.
        float getStormShare() const { return mIsStorm ? mPrecipitationAlpha : 0.f; }

        /// Where the storm's particles blow, else the clouds.
        const osg::Vec3f& getWindDirection() const { return mIsStorm ? mStormParticleDirection : mStormDirection; }

        /// A cloud layer's texture image, or none.
        const osg::Image* getCloudImage(bool next) const;

        /// Where a cloud layer's mesh faces.
        const osg::Vec3f& getCloudDirection(bool next) const { return next ? mNextStormDirection : mStormDirection; }

        /// The next layer's opacity.
        float getCloudBlend() const { return mCloudBlendFactor; }

        /// How far the clouds have scrolled, in texture tiles.
        float getCloudScroll() const { return mCloudAnimationTimer; }

        void setSunglare(bool enabled);

        /// Replaces the lightning channel; Vulkan only.
        void setBolt(osg::Geometry& geometry);
        void showBolt(bool visible);

        SceneUtil::RTTNode* getSkyRTT() { return mSkyRTT.get(); }

        osg::Vec4f getSkyColor() const { return mSkyColour; }

    private:
        void create();
        ///< no need to call this, automatically done on first enable()

        void createRain();
        void destroyRain();
        void switchUnderwaterRain();
        void updateRainParameters();
        float getRainDiameter() const;

        Resource::SceneManager* mSceneManager;
        GpuScene* mGpuScene;

        osg::Camera* mCamera;

        osg::ref_ptr<CameraRelativeTransform> mSkyRootNode;
        osg::ref_ptr<osg::Group> mSkyNode;
        osg::ref_ptr<osg::Group> mEarlyRenderBinRoot;
        osg::ref_ptr<osg::Node> mSkyFloor;
        osg::ref_ptr<osg::Group> mSkyBolt;
        /// Shown frames left before strikes alone show the bolt.
        int mBoltWarmFrames = 0;

        osg::ref_ptr<osg::PositionAttitudeTransform> mParticleNode;
        osg::ref_ptr<osg::Node> mParticleEffect;
        osg::ref_ptr<UnderwaterSwitchCallback> mUnderwaterSwitch;

        osg::ref_ptr<osg::Group> mCloudNode;

        osg::ref_ptr<CloudUpdater> mCloudUpdater;
        osg::ref_ptr<CloudUpdater> mNextCloudUpdater;
        osg::ref_ptr<osg::PositionAttitudeTransform> mCloudMesh;
        osg::ref_ptr<osg::PositionAttitudeTransform> mNextCloudMesh;

        osg::ref_ptr<osg::Node> mAtmosphereDay;

        osg::ref_ptr<osg::PositionAttitudeTransform> mAtmosphereNightNode;
        osg::ref_ptr<AtmosphereNightUpdater> mAtmosphereNightUpdater;

        osg::ref_ptr<AtmosphereUpdater> mAtmosphereUpdater;

        std::unique_ptr<Sun> mSun;
        std::unique_ptr<Moon> mMasser;
        std::unique_ptr<Moon> mSecunda;

        osg::ref_ptr<osg::Group> mRainNode;
        osg::ref_ptr<osgParticle::ParticleSystem> mRainParticleSystem;
        osg::ref_ptr<osgParticle::BoxPlacer> mPlacer;
        osg::ref_ptr<RainCounter> mCounter;
        osg::ref_ptr<RainShooter> mRainShooter;
        osg::ref_ptr<WrapAroundOperator> mRainWrap;

        std::unique_ptr<PrecipitationOccluder> mPrecipitationOccluder;

        float mCloudAnimationTimer;

        // particle system rotation is independent of cloud rotation internally
        osg::Vec3f mStormParticleDirection;
        osg::Vec3f mStormDirection;
        osg::Vec3f mNextStormDirection;

        // remember some settings so we don't have to apply them again if they didn't change
        VFS::Path::Normalized mClouds;
        VFS::Path::Normalized mNextClouds;
        VFS::Path::Normalized mCurrentParticleEffect;
        VFS::Path::Normalized mRainEffect;
        float mCloudBlendFactor;
        float mCloudSpeed;
        float mStarsOpacity;
        osg::Vec4f mCloudColour;
        osg::Vec4f mSkyColour;
        osg::Vec4f mFogColour;

        float mRainSpeed;
        float mRainDiameter;
        float mRainMinHeight;
        float mRainMaxHeight;
        float mRainEntranceSpeed;
        int mRainMaxRaindrops;
        float mWindSpeed;
        float mBaseWindSpeed;
        float mGlareView;
        float mVisibility;
        int mWeatherScriptId = -1;

        float mPrecipitationAlpha;
        std::shared_ptr<float> mWeatherAlpha = std::make_shared<float>(0.f);

        osg::Vec4f mMoonScriptColor;

        osg::ref_ptr<SceneUtil::RTTNode> mSkyRTT;

        bool mPrecipitationOcclusion = false;
        bool mParticleOcclusion = false;
        bool mCreated = false;
        bool mIsStorm = false;
        bool mTimescaleClouds;
        bool mRipplesEnabled = false;
        bool mEnabled = true;
        bool mSunglareEnabled = true;
        bool mDirtyParticlesEffect = false;
    };
}

#endif
