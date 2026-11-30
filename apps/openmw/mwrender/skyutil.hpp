#ifndef OPENMW_MWRENDER_SKYUTIL_H
#define OPENMW_MWRENDER_SKYUTIL_H

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <osg/Camera>
#include <osg/Matrixf>
#include <osg/Texture2D>
#include <osg/Transform>
#include <osg/Vec4f>
#include <osg/observer_ptr>

#include <osgParticle/ConstantRateCounter>
#include <osgParticle/ModularEmitter>
#include <osgParticle/Operator>
#include <osgParticle/ParticleSystem>
#include <osgParticle/Shooter>

#include <components/esm/refid.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/nodecallback.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/vfs/pathutil.hpp>

namespace Resource
{
    class ImageManager;
    class SceneManager;
}

namespace MWWorld
{
    class Weather;
}

namespace MWRender
{
    constexpr int sSkyMaskMapUnit = 1;

    class GpuScene;
    struct MoonUpdater;
    class SunUpdater;
    class SunFlashCallback;
    class SunGlareCallback;

    struct Lightning
    {
        osg::Vec3f mDirection{ 0.f, 0.f, 1.f };
        /// Vanilla's flash.
        float mBrightness = 0.f;
        /// The bolt's light: bright while the channel glows, then dimmer.
        float mBolt = 0.f;
        /// The bolt's hold on the sun's shadows.
        float mHold = 0.f;
        /// How far the sun's light turns to the bolt.
        float mTurn = 0.f;
        /// The dimmer tail's part of the bolt's light.
        float mTail = 0.f;
        /// The direct light kept, zero while it turns back.
        float mDirect = 1.f;
        /// The drawn trunk's and branches' glow.
        float mChannel = 0.f;
        float mBranches = 0.f;
        /// The glow on the clouds: the strokes, then the tail.
        float mCloud = 0.f;
        /// The strike the channel's shape grows from.
        std::uint32_t mSeed = 0;
        /// The storm air's colour: the weather's day fog.
        osg::Vec3f mTint{ 0.f, 0.f, 0.f };
        /// The flash's colour over its brightness; white is one.
        osg::Vec3f mFlashHue{ 1.f, 1.f, 1.f };
    };

    struct WeatherResult
    {
        VFS::Path::NormalizedView mCloudTexture;
        VFS::Path::NormalizedView mNextCloudTexture;

        osg::Vec4f mFogColor;
        osg::Vec4f mAmbientColor;
        osg::Vec4f mSkyColor;
        // sun light color
        osg::Vec4f mSunColor;
        // alpha is the sun transparency
        osg::Vec4f mSunDiscColor;

        const MWWorld::Weather* mWeather{};

        osg::Vec3f mStormDirection;
        osg::Vec3f mStormParticleDirection;
        osg::Vec3f mNextStormDirection;

        float mCloudBlendFactor{};
        float mFogDepth{};
        float mDLFogFactor{};
        float mDLFogOffset{};
        float mWindSpeed{};
        float mBaseWindSpeed{};
        float mCurrentWindSpeed{};
        float mNextWindSpeed{};
        float mCloudSpeed{};
        float mGlareView{};
        // Clear air's visibility in perceived metres.
        float mVisibility{};
        float mNightFade{}; // fading factor for night skybox
        float mAmbientSoundVolume{};
        float mPrecipitationAlpha{};

        Lightning mLightning;

        bool mNight{}; // use night skybox

        VFS::Path::NormalizedView getParticleEffect() const;
        osg::Vec3f getStormParticleRotation() const;
        VFS::Path::NormalizedView getRainEffect() const;
        float getRainSpeed() const;
        float getRainEntranceSpeed() const;
        ESM::RefId getAmbientLoopSoundID() const;
        ESM::RefId getRainLoopSoundID() const;
        float getRainDiameter() const;
        float getRainMinHeight() const;
        float getRainMaxHeight() const;
        int getRainMaxRaindrops() const;
        bool getIsStorm() const;
        bool getOcclusionEnabled() const;
        bool getRipplesEnabled() const;
        bool getUseTorches() const;
    };

    struct MoonState
    {
        enum class Phase
        {
            Full,
            WaningGibbous,
            ThirdQuarter,
            WaningCrescent,
            New,
            WaxingCrescent,
            FirstQuarter,
            WaxingGibbous,
            Unspecified
        };

        static constexpr unsigned int phaseToInt(Phase phase)
        {
            switch (phase)
            {
                case Phase::New:
                    return 0;
                case Phase::WaxingCrescent:
                case Phase::WaningCrescent:
                    return 1;
                case Phase::FirstQuarter:
                case Phase::ThirdQuarter:
                    return 2;
                case Phase::WaxingGibbous:
                case Phase::WaningGibbous:
                    return 3;
                case Phase::Full:
                    return 4;
                case Phase::Unspecified:
                    return 0;
            }
            return 0;
        }

        float mRotationFromHorizon;
        float mRotationFromNorth;
        Phase mPhase;
        float mShadowBlend;
        float mMoonAlpha;
    };

    class OcclusionCallback
    {
    public:
        OcclusionCallback(
            osg::ref_ptr<osg::OcclusionQueryNode> oqnVisible, osg::ref_ptr<osg::OcclusionQueryNode> oqnTotal);

        /// The Vulkan entries measure the sun on the scene.
        void setGpuScene(const GpuScene* scene) { mScene = scene; }

    protected:
        float getVisibleRatio(osg::Camera* camera);
        osg::StateSet* getStateSet(osgUtil::CullVisitor* visitor);

    private:
        osg::ref_ptr<osg::OcclusionQueryNode> mOcclusionQueryVisiblePixels;
        osg::ref_ptr<osg::OcclusionQueryNode> mOcclusionQueryTotalPixels;
        const GpuScene* mScene = nullptr;

        std::map<osg::observer_ptr<osg::Camera>, float> mLastRatio;
        std::map<osgUtil::CullVisitor*, osg::ref_ptr<osg::StateSet>> mStateSets;
    };

    class AtmosphereUpdater : public SceneUtil::StateSetUpdater
    {
    public:
        void setEmissionColor(const osg::Vec4f& emissionColor);

    protected:
        void setDefaults(osg::StateSet* stateset) override;
        void apply(osg::StateSet* stateset, osg::NodeVisitor* /*nv*/) override;

    private:
        osg::Vec4f mEmissionColor;
    };

    class AtmosphereNightUpdater : public SceneUtil::StateSetUpdater
    {
    public:
        AtmosphereNightUpdater(Resource::ImageManager* imageManager);

        void setFade(float fade);

    protected:
        void setDefaults(osg::StateSet* stateset) override;

        void apply(osg::StateSet* stateset, osg::NodeVisitor* /*nv*/) override;

    private:
        osg::Vec4f mColor;
        osg::ref_ptr<osg::Texture2D> mTexture;
    };

    class CloudUpdater : public SceneUtil::StateSetUpdater
    {
    public:
        CloudUpdater();

        void setTexture(osg::ref_ptr<osg::Texture2D> texture);

        const osg::Texture2D* getTexture() const { return mTexture.get(); }

        void setEmissionColor(const osg::Vec4f& emissionColor);
        void setOpacity(float opacity);
        void setTextureCoord(float timer);

    protected:
        void setDefaults(osg::StateSet* stateset) override;
        void apply(osg::StateSet* stateset, osg::NodeVisitor* nv) override;

    private:
        osg::ref_ptr<osg::Texture2D> mTexture;
        osg::Vec4f mEmissionColor;
        float mOpacity;
        osg::Matrixf mTexMat;
    };

    /// Transform that removes the eyepoint of the modelview matrix,
    /// i.e. its children are positioned relative to the camera.
    class CameraRelativeTransform : public osg::Transform
    {
    public:
        CameraRelativeTransform();

        CameraRelativeTransform(const CameraRelativeTransform& copy, const osg::CopyOp& copyop);

        META_Node(MWRender, CameraRelativeTransform)

        const osg::Vec3f& getLastViewPoint() const;

        bool computeLocalToWorldMatrix(osg::Matrix& matrix, osg::NodeVisitor* nv) const override;

        osg::BoundingSphere computeBound() const override;

    private:
        // viewPoint for the current frame
        mutable osg::Vec3f mViewPoint;
    };

    /// @brief Hides the node subgraph if the eye point is below water.
    /// @note Must be added as cull callback.
    /// @note Meant to be used on a node that is child of a CameraRelativeTransform.
    /// The current view point must be retrieved by the CameraRelativeTransform since we can't get it anymore once we
    /// are in camera-relative space.
    class UnderwaterSwitchCallback : public SceneUtil::NodeCallback<UnderwaterSwitchCallback>
    {
    public:
        UnderwaterSwitchCallback(CameraRelativeTransform* cameraRelativeTransform);
        bool isUnderwater();

        void operator()(osg::Node* node, osg::NodeVisitor* nv);
        void setEnabled(bool enabled);
        void setWaterLevel(float waterLevel);

    private:
        osg::ref_ptr<CameraRelativeTransform> mCameraRelativeTransform;
        bool mEnabled;
        float mWaterLevel;
    };

    /// A base class for the sun and moons.
    class CelestialBody
    {
    public:
        CelestialBody(osg::Group* parentNode, float scaleFactor, int numUvSets, unsigned int visibleMask = ~0u);

        virtual ~CelestialBody() = default;

        virtual void adjustTransparency(const float ratio) = 0;

        void setVisible(bool visible);

    protected:
        unsigned int mVisibleMask;
        static const float mDistance;
        osg::ref_ptr<osg::PositionAttitudeTransform> mTransform;
        osg::ref_ptr<osg::Geometry> mGeom;
    };

    /// The sun quad about the eye, for the occlusion test.
    struct SunDisc
    {
        osg::Vec3f mCentre;
        /// Full edges along the texture's u and v.
        osg::Vec3f mRight;
        osg::Vec3f mUp;
        /// 16 by 16 cells whose texel passes the query.
        std::array<std::uint32_t, 8> mMask{};
    };

    class Sun : public CelestialBody
    {
    public:
        Sun(osg::Group* parentNode, Resource::SceneManager& sceneManager);

        ~Sun();

        /// The sunlight's colour; the glare takes its hue.
        void setColor(const osg::Vec4f& color);
        void adjustTransparency(const float ratio) override;

        void setDirection(const osg::Vec3f& direction);
        void setGlareTimeOfDayFade(float val);
        void setSunglare(bool enabled);
        void setGpuScene(const GpuScene* scene);

        /// Nothing while the sun or its glare is hidden.
        std::optional<SunDisc> disc() const;

    private:
        /// @param queryVisible If true, queries the amount of visible pixels. If false, queries the total amount of
        /// pixels.
        osg::ref_ptr<osg::OcclusionQueryNode> createOcclusionQueryNode(osg::Group* parent, bool queryVisible);

        void createSunFlash(Resource::ImageManager& imageManager);
        void destroySunFlash();

        void createSunGlare();
        void destroySunGlare();

        osg::ref_ptr<SunUpdater> mUpdater;
        osg::ref_ptr<osg::Node> mSunFlashNode;
        osg::ref_ptr<osg::Node> mSunGlareNode;
        osg::ref_ptr<SunFlashCallback> mSunFlashCallback;
        osg::ref_ptr<SunGlareCallback> mSunGlareCallback;
        osg::ref_ptr<osg::OcclusionQueryNode> mOcclusionQueryVisiblePixels;
        osg::ref_ptr<osg::OcclusionQueryNode> mOcclusionQueryTotalPixels;
        std::array<std::uint32_t, 8> mMask{};
        bool mGpuSceneEnabled = false;
    };

    class Moon : public CelestialBody
    {
    public:
        enum Type
        {
            Type_Masser = 0,
            Type_Secunda
        };

        Moon(osg::Group* parentNode, Resource::SceneManager& sceneManager, float scaleFactor, Type type);

        ~Moon();

        void adjustTransparency(const float ratio) override;
        void setState(const MoonState state);
        void setAtmosphereColor(const osg::Vec4f& color);
        void setColor(const osg::Vec4f& color);

        unsigned int getPhaseInt() const;

    private:
        Type mType;
        MoonState::Phase mPhase;
        osg::ref_ptr<MoonUpdater> mUpdater;

        void setPhase(const MoonState::Phase& phase);
    };

    class WrapAroundOperator : public osgParticle::Operator
    {
    public:
        WrapAroundOperator() = default;
        WrapAroundOperator(osg::Camera* camera, const osg::Vec3f& range);
        WrapAroundOperator(const WrapAroundOperator& copy, const osg::CopyOp& copyop);
        META_Object(MWRender, WrapAroundOperator)

        void operate(osgParticle::Particle*, double) override {}
        void operateParticles(osgParticle::ParticleSystem* particles, double dt) override;
        void setRange(const osg::Vec3f& range) { mRange = range; }
        void setTail(const osg::Matrixd* world);

    private:
        osg::Vec3f cameraPosition() const;
        osg::observer_ptr<osg::Camera> mCamera;
        osg::Vec3f mPreviousCameraPosition;
        osg::Vec3f mRange;
        osg::Matrixd mToWorld;
        osg::Matrixd mToLocal;
        bool mDetached = false;
    };

    class WeatherAlphaOperator : public osgParticle::Operator
    {
    public:
        WeatherAlphaOperator() = default;
        WeatherAlphaOperator(std::shared_ptr<const float> alpha, bool rain);
        WeatherAlphaOperator(const WeatherAlphaOperator& copy, const osg::CopyOp& copyop);
        META_Object(MWRender, WeatherAlphaOperator)

        void operate(osgParticle::Particle* particle, double dt) override;
        void operateParticles(osgParticle::ParticleSystem* particles, double dt) override;
        void setTail(bool detached);

    private:
        float alpha() const;
        std::shared_ptr<const float> mAlpha = std::make_shared<float>(0.f);
        float mFrozenAlpha = 0.f;
        bool mRain = false;
        bool mDetached = false;
    };

    class RainEmitter : public osgParticle::ModularEmitter
    {
    public:
        RainEmitter() = default;
        RainEmitter(const RainEmitter& copy, const osg::CopyOp& copyop);
        META_Node(MWRender, RainEmitter)

        bool supportsGpu() const;
        void traverse(osg::NodeVisitor& visitor) override;

    protected:
        void emitParticles(double dt) override;
    };

    bool supportsWeather(const osgParticle::ParticleProcessor& processor);

    /// Flakes draw unsorted; layered blending hides their order.
    void prepareWeatherFlakes(osg::Node& effect);

    /// Modern weather's particles per NIF particle.
    constexpr float sSnowParticleScale = 1.f / 3.5f;
    constexpr float sBlizzardParticleScale = 0.5f;

    /// Scales each NIF emitter's birth rate and system's quota.
    void scaleWeatherParticles(osg::Node& effect, float scale);

    /// Rain, snow and blizzard flakes, not mist, follow the camera.
    bool wrapsWeather(
        const osgParticle::ParticleSystem& particles, int weatherScriptId, bool rain, bool modern);

    void setWeatherTail(osg::Node& node, const osg::Matrixd* world,
        std::vector<std::pair<osg::ref_ptr<osgParticle::Operator>, osg::ref_ptr<osgParticle::Operator>>>& saved);

    class RainCounter : public osgParticle::ConstantRateCounter
    {
    public:
        RainCounter() = default;
        RainCounter(const RainCounter& copy, const osg::CopyOp& copyop)
            : osgParticle::ConstantRateCounter(copy, copyop)
        {
        }
        META_Object(MWRender, RainCounter)

        int numParticlesToCreate(double dt) const override;
    };

    class RainShooter : public osgParticle::Shooter
    {
    public:
        RainShooter();

        osg::Object* cloneType() const override;

        osg::Object* clone(const osg::CopyOp&) const override;

        void shoot(osgParticle::Particle* particle) const override;

        void setVelocity(float speed, float wind);

    private:
        osg::Vec3f mVelocity;
        float mAngle;
    };

    class ModVertexAlphaVisitor : public osg::NodeVisitor
    {
    public:
        enum MeshType
        {
            Atmosphere,
            Stars,
            Clouds
        };

        ModVertexAlphaVisitor(MeshType type);

        void apply(osg::Geometry& geometry) override;

    private:
        MeshType mType;
    };

    /// Covers the clear that no sky layer reaches.
    osg::ref_ptr<osg::Node> createSkyFloor();

    /// Lightning channel, drawn after land, before water; starts dark.
    osg::ref_ptr<osg::Group> createSkyBolt();
}

#endif
