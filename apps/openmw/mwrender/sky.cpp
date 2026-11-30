#include "sky.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <string>

#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Math>
#include <osg/PositionAttitudeTransform>

#include <osgParticle/BoxPlacer>
#include <osgParticle/ModularEmitter>
#include <osgParticle/ModularProgram>
#include <osgParticle/Operator>
#include <osgParticle/ParticleSystemUpdater>

#include <components/settings/values.hpp>
#include <components/settings/weather.hpp>

#include <components/sceneutil/controller.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/rtt.hpp>
#include <components/sceneutil/shadow.hpp>
#include <components/sceneutil/visitor.hpp>

#include <components/resource/imagemanager.hpp>
#include <components/resource/scenemanager.hpp>

#include <components/vfs/manager.hpp>

#include <components/misc/resourcehelpers.hpp>
#include <components/misc/rng.hpp>
#include <components/stereo/stereomanager.hpp>

#include <components/nifosg/particle.hpp>

#include "../mwworld/datetimemanager.hpp"
#include "../mwworld/weather.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"

#include "gpuscene.hpp"
#include "renderbin.hpp"
#include "skyutil.hpp"
#include "util.hpp"
#include "vismask.hpp"

namespace
{
    /// Outdoor frames the bolt draws dark after the scene attaches.
    constexpr int sBoltWarmFrames = 4;
    constexpr float sSnowSpread = 0.35f;

    void prepareWeatherState(osgParticle::ParticleSystem& system, bool occlusion, bool nearFade)
    {
        system.setUserValue("simpleLighting", true);
        system.setUserValue("nearFade", nearFade);
        if (occlusion)
            system.setUserValue("particleOcclusion", true);
    }

    osg::ref_ptr<osgParticle::ParticleSystem> createRainSystem(Resource::SceneManager& sceneManager)
    {
        osg::ref_ptr<osgParticle::ParticleSystem> system = new NifOsg::ParticleSystem;
        system->setUserValue("weatherName", std::string("rain"));

        system->setParticleAlignment(osgParticle::ParticleSystem::FIXED);
        // Downward alignment keeps texture coordinates upright.
        system->setAlignVectors(osg::Vec3f(0.1f, 0, 0), osg::Vec3f(0, 0, -1.f));

        osg::ref_ptr<osg::StateSet> stateset = system->getOrCreateStateSet();

        constexpr VFS::Path::NormalizedView raindropImage("textures/tx_raindrop_01.dds");
        osg::ref_ptr<osg::Texture2D> raindropTex
            = new osg::Texture2D(sceneManager.getImageManager()->getImage(raindropImage));
        raindropTex->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        raindropTex->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);

        stateset->setTextureAttribute(0, raindropTex);
        stateset->setNestRenderBins(false);
        stateset->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        stateset->setMode(GL_CULL_FACE, osg::StateAttribute::OFF);
        stateset->setMode(GL_BLEND, osg::StateAttribute::ON);

        osg::ref_ptr<SceneUtil::Material> mat = new SceneUtil::Material;
        mat->setAmbient(osg::Vec4f(1, 1, 1, 1));
        mat->setDiffuse(osg::Vec4f(1, 1, 1, 1));
        mat->setVertexColorMode(SceneUtil::VertexColorModes::AmbientAndDiffuse);
        stateset->setAttributeAndModes(mat);

        osgParticle::Particle& particleTemplate = system->getDefaultParticleTemplate();
        particleTemplate.setSizeRange(osgParticle::rangef(5.f, 15.f));
        particleTemplate.setAlphaRange(osgParticle::rangef(1.f, 1.f));
        particleTemplate.setLifeTime(1);

        system->setUserValue("simpleLighting", true);
        system->setUserValue("particleOcclusion", true);
        return system;
    }

    void spreadSnow(osgParticle::ParticleSystem& particles)
    {
        for (int i = 0; i < particles.numParticles(); ++i)
        {
            osgParticle::Particle* particle = particles.getParticle(i);
            const unsigned int seed = (static_cast<unsigned int>(i) + 1u) * 0x9e3779b9u;
            Misc::Rng::Generator random(seed);
            const float horizontal
                = static_cast<float>(osg::PI) * (2.f * Misc::Rng::rollClosedProbability(random) - 1.f);
            const float vertical
                = static_cast<float>(osg::PI) + sSnowSpread * (2.f * Misc::Rng::rollClosedProbability(random) - 1.f);
            const float speed = particle->getVelocity().length();
            const osg::Vec3f direction(std::sin(vertical) * std::cos(horizontal),
                std::sin(vertical) * std::sin(horizontal), std::cos(vertical));
            particle->setVelocity(direction * speed);
        }
    }

    unsigned int rainCapacity(double rate, int allocated)
    {
        if (!std::isfinite(rate) || rate < 0.0)
            return 0;
        // Feedback checks guard this allocation estimate.
        const double estimate = std::max(std::ceil(rate * 1.4) + 1.0, static_cast<double>(allocated));
        if (estimate >= static_cast<unsigned int>(std::numeric_limits<int>::max()))
            return static_cast<unsigned int>(std::numeric_limits<int>::max());
        return static_cast<unsigned int>(estimate);
    }

    // Updater for alpha value on a node's StateSet. Assumes the node has an existing Material StateAttribute.
    class AlphaFader : public SceneUtil::StateSetUpdater
    {
    public:
        /// @param alpha the variable alpha value is recovered from
        AlphaFader(const float& alpha)
            : mAlpha(alpha)
        {
        }

        void setDefaults(osg::StateSet* stateset) override
        {
            // need to create a deep copy of StateAttributes we will modify
            SceneUtil::Material* mat
                = static_cast<SceneUtil::Material*>(stateset->getAttribute(osg::StateAttribute::MATERIAL));
            stateset->setAttribute(osg::clone(mat, osg::CopyOp::DEEP_COPY_ALL), osg::StateAttribute::ON);
        }

        void apply(osg::StateSet* stateset, osg::NodeVisitor* nv) override
        {
            SceneUtil::Material* mat
                = static_cast<SceneUtil::Material*>(stateset->getAttribute(osg::StateAttribute::MATERIAL));
            mat->setDiffuse(osg::Vec4f(0.f, 0.f, 0.f, mAlpha));
        }

    protected:
        const float& mAlpha;
    };

    // Helper for adding AlphaFaders to a subgraph
    class SetupVisitor : public osg::NodeVisitor
    {
    public:
        SetupVisitor(const float& alpha)
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            , mAlpha(alpha)
        {
        }

        void apply(osg::Node& node) override
        {
            if (osg::StateSet* stateset = node.getStateSet())
            {
                if (stateset->getAttribute(osg::StateAttribute::MATERIAL))
                {
                    SceneUtil::CompositeStateSetUpdater* composite = nullptr;
                    osg::Callback* callback = node.getUpdateCallback();

                    while (callback)
                    {
                        composite = dynamic_cast<SceneUtil::CompositeStateSetUpdater*>(callback);
                        if (composite)
                            break;

                        callback = callback->getNestedCallback();
                    }

                    osg::ref_ptr<AlphaFader> alphaFader = new AlphaFader(mAlpha);

                    if (composite)
                        composite->addController(alphaFader);
                    else
                        node.addUpdateCallback(alphaFader);
                }
            }

            traverse(node);
        }

    private:
        const float& mAlpha;
    };

    class SkyRTT : public SceneUtil::RTTNode
    {
    public:
        SkyRTT(osg::Vec2f size, osg::Group* earlyRenderBinRoot)
            : RTTNode(static_cast<int>(size.x()), static_cast<int>(size.y()), 0, false, 1, StereoAwareness::Aware,
                MWRender::shouldAddMSAAIntermediateTarget())
            , mEarlyRenderBinRoot(earlyRenderBinRoot)
        {
            setDepthBufferInternalFormat(GL_DEPTH24_STENCIL8);
        }

        void setDefaults(osg::Camera* camera) override
        {
            camera->setReferenceFrame(osg::Camera::RELATIVE_RF);
            camera->setName("SkyCamera");
            camera->setNodeMask(MWRender::Mask_RenderToTexture);
            camera->setCullMask(MWRender::Mask_Sky);
            camera->addChild(mEarlyRenderBinRoot);
            SceneUtil::ShadowManager::instance().disableShadowsForStateSet(*camera->getOrCreateStateSet());
        }

    private:
        osg::ref_ptr<osg::Group> mEarlyRenderBinRoot;
    };

}

namespace MWRender
{
    SkyManager::SkyManager(osg::Group* parentNode, osg::Group* rootNode, osg::Camera* camera,
        Resource::SceneManager* sceneManager, bool enableSkyRTT, GpuScene* gpuScene)
        : mSceneManager(sceneManager)
        , mGpuScene(gpuScene)
        , mCamera(camera)
        , mCloudAnimationTimer(0.f)
        , mStormParticleDirection(MWWorld::Weather::defaultDirection())
        , mStormDirection(MWWorld::Weather::defaultDirection())
        , mCloudBlendFactor(0.f)
        , mCloudSpeed(0.f)
        , mStarsOpacity(0.f)
        , mRainSpeed(0.f)
        , mRainDiameter(0.f)
        , mRainMinHeight(0.f)
        , mRainMaxHeight(0.f)
        , mRainEntranceSpeed(1.f)
        , mRainMaxRaindrops(0)
        , mWindSpeed(0.f)
        , mBaseWindSpeed(0.f)
        , mGlareView(1.f)
        , mVisibility(MWWorld::sWeatherVisibility[0])
        , mPrecipitationAlpha(0.f)
        , mTimescaleClouds(Fallback::Map::getBool("Weather_Timescale_Clouds"))
    {
        mSkyRootNode = new CameraRelativeTransform;
        mSkyRootNode->setName("Sky Root");
        mSceneManager->setUpNormalsRTForStateSet(mSkyRootNode->getOrCreateStateSet(), false);
        SceneUtil::ShadowManager::instance().disableShadowsForStateSet(*mSkyRootNode->getOrCreateStateSet());
        parentNode->addChild(mSkyRootNode);

        mEarlyRenderBinRoot = new osg::Group;
        // render before the world is rendered
        mEarlyRenderBinRoot->getOrCreateStateSet()->setRenderBinDetails(RenderBin_Sky, "RenderBin");
        // Prevent unwanted clipping by water reflection camera's clipping plane
        mEarlyRenderBinRoot->getOrCreateStateSet()->setMode(GL_CLIP_PLANE0, osg::StateAttribute::OFF);

        this->enableSkyRTT(enableSkyRTT);

        mSkyNode = new osg::Group;
        mSkyNode->setNodeMask(Mask_Sky);
        mSkyNode->addChild(mEarlyRenderBinRoot);
        mSkyRootNode->addChild(mSkyNode);

        mUnderwaterSwitch = new UnderwaterSwitchCallback(mSkyRootNode);

        mPrecipitationOcclusion = Settings::shaders().mWeatherParticleOcclusion;
        mPrecipitationOccluder = std::make_unique<PrecipitationOccluder>(mSkyRootNode, parentNode, rootNode, camera);
    }

    void SkyManager::create()
    {
        assert(!mCreated);

        mAtmosphereDay = mSceneManager->getInstance(Settings::models().mSkyatmosphere.get(), mEarlyRenderBinRoot);
        ModVertexAlphaVisitor modAtmosphere(ModVertexAlphaVisitor::Atmosphere);
        mAtmosphereDay->accept(modAtmosphere);

        mAtmosphereUpdater = new AtmosphereUpdater;
        mAtmosphereDay->addUpdateCallback(mAtmosphereUpdater);

        mAtmosphereNightNode = new osg::PositionAttitudeTransform;
        mAtmosphereNightNode->setNodeMask(0);
        mEarlyRenderBinRoot->addChild(mAtmosphereNightNode);

        osg::ref_ptr<osg::Node> atmosphereNight;
        if (mSceneManager->getVFS()->exists(Settings::models().mSkynight02.get()))
            atmosphereNight = mSceneManager->getInstance(Settings::models().mSkynight02.get(), mAtmosphereNightNode);
        else
            atmosphereNight = mSceneManager->getInstance(Settings::models().mSkynight01.get(), mAtmosphereNightNode);

        ModVertexAlphaVisitor modStars(ModVertexAlphaVisitor::Stars);
        atmosphereNight->accept(modStars);
        mAtmosphereNightUpdater = new AtmosphereNightUpdater(mSceneManager->getImageManager());
        atmosphereNight->addUpdateCallback(mAtmosphereNightUpdater);

        mSun = std::make_unique<Sun>(mEarlyRenderBinRoot, *mSceneManager);
        mSun->setSunglare(mSunglareEnabled);
        mSun->setGpuScene(mGpuScene);
        mMasser = std::make_unique<Moon>(
            mEarlyRenderBinRoot, *mSceneManager, Fallback::Map::getFloat("Moons_Masser_Size") / 115, Moon::Type_Masser);
        mSecunda = std::make_unique<Moon>(mEarlyRenderBinRoot, *mSceneManager,
            Fallback::Map::getFloat("Moons_Secunda_Size") / 115, Moon::Type_Secunda);

        mCloudNode = new osg::Group;
        mEarlyRenderBinRoot->addChild(mCloudNode);

        mCloudMesh = new osg::PositionAttitudeTransform;
        osg::ref_ptr<osg::Node> cloudMeshChild
            = mSceneManager->getInstance(Settings::models().mSkyclouds.get(), mCloudMesh);
        mCloudUpdater = new CloudUpdater();
        mCloudUpdater->setOpacity(1.f);
        cloudMeshChild->addUpdateCallback(mCloudUpdater);

        mNextCloudMesh = new osg::PositionAttitudeTransform;
        osg::ref_ptr<osg::Node> nextCloudMeshChild
            = mSceneManager->getInstance(Settings::models().mSkyclouds.get(), mNextCloudMesh);
        mNextCloudUpdater = new CloudUpdater();
        mNextCloudUpdater->setOpacity(0.f);
        nextCloudMeshChild->addUpdateCallback(mNextCloudUpdater);
        mNextCloudMesh->setNodeMask(0);

        mCloudNode->addChild(mCloudMesh);
        mCloudNode->addChild(mNextCloudMesh);

        ModVertexAlphaVisitor modClouds(ModVertexAlphaVisitor::Clouds);
        mCloudMesh->accept(modClouds);
        mNextCloudMesh->accept(modClouds);

        Shader::ShaderManager::DefineMap defines = { { "maskMapUnit", std::to_string(sSkyMaskMapUnit) } };
        Stereo::shaderStereoDefines(defines);
        auto program = mSceneManager->getShaderManager().getProgram(
            "sky", defines, nullptr, {}, Shader::ProgramCapability::Instanced);
        mEarlyRenderBinRoot->getOrCreateStateSet()->addUniform(new osg::Uniform("pass", -1));
        mEarlyRenderBinRoot->getOrCreateStateSet()->setAttributeAndModes(
            program, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);

        osg::ref_ptr<osg::Depth> depth = new SceneUtil::AutoDepth;
        depth->setWriteMask(false);
        mEarlyRenderBinRoot->getOrCreateStateSet()->setAttributeAndModes(depth);
        mEarlyRenderBinRoot->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON);

        mMoonScriptColor = Fallback::Map::getColour("Moons_Script_Color");

        mCreated = true;
        setGpuScene(mGpuScene);
    }

    void SkyManager::createRain()
    {
        if (mRainNode)
            return;

        mRainNode = new osg::Group;

        mRainParticleSystem = createRainSystem(*mSceneManager);
        const float diameter = getRainDiameter();
        osg::Vec3 rainRange = osg::Vec3(diameter, diameter, (mRainMinHeight + mRainMaxHeight) / 2.f);

        osg::ref_ptr<RainEmitter> emitter = new RainEmitter;
        emitter->setParticleSystem(mRainParticleSystem);

        osg::ref_ptr<osgParticle::BoxPlacer> placer = new osgParticle::BoxPlacer;
        placer->setXRange(-rainRange.x() / 2, rainRange.x() / 2);
        placer->setYRange(-rainRange.y() / 2, rainRange.y() / 2);
        placer->setZRange(-rainRange.z() / 2, rainRange.z() / 2);
        emitter->setPlacer(placer);
        mPlacer = placer;

        // FIXME: vanilla engine does not use a particle system to handle rain, it uses a NIF-file with 20 raindrops in
        // it. It spawns the (maxRaindrops-getParticleSystem()->numParticles())*dt/rainEntranceSpeed batches every frame
        // (near 1-2). Since the rain is a regular geometry, it produces water ripples, also in theory it can be removed
        // if collides with something.
        osg::ref_ptr<RainCounter> counter = new RainCounter;
        const float scale = mRainDiameter > 0.f && diameter != mRainDiameter ? diameter / mRainDiameter : 1.f;
        counter->setNumberOfParticlesPerSecondToCreate(mRainMaxRaindrops / mRainEntranceSpeed * 20 * scale * scale);
        emitter->setCounter(counter);
        mCounter = counter;
        static_cast<SceneUtil::ParticleSystem*>(mRainParticleSystem.get())
            ->setEmissionCapacity(
                rainCapacity(counter->getNumberOfParticlesPerSecondToCreate(), mRainParticleSystem->numParticles()));

        osg::ref_ptr<RainShooter> shooter = new RainShooter;
        mRainShooter = shooter;
        emitter->setShooter(shooter);

        osg::ref_ptr<osgParticle::ParticleSystemUpdater> updater = new osgParticle::ParticleSystemUpdater;
        updater->addParticleSystem(mRainParticleSystem);

        osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
        mRainWrap = new WrapAroundOperator(mCamera, rainRange);
        program->addOperator(mRainWrap);
        program->addOperator(new WeatherAlphaOperator(mWeatherAlpha, true));
        program->setParticleSystem(mRainParticleSystem);
        mRainNode->addChild(program);

        mRainNode->addChild(emitter);
        mRainNode->addChild(mRainParticleSystem);
        mRainNode->addChild(updater);

        // Note: if we ever switch to regular geometry rain, it'll need to use an AlphaFader.
        mRainNode->addCullCallback(mUnderwaterSwitch);
        mRainNode->setNodeMask(Mask_WeatherParticles);

        mSceneManager->recreateShaders(mRainNode);

        mSkyNode->addChild(mRainNode);
        if (mGpuScene != nullptr)
            mGpuScene->capture(*mRainNode, GpuProducer::Sky);
        if (mPrecipitationOcclusion)
            mPrecipitationOccluder->enable();
    }

    void SkyManager::destroyRain()
    {
        if (!mRainNode)
            return;

        mSkyNode->removeChild(mRainNode);
        mRainNode = nullptr;
        mPlacer = nullptr;
        mCounter = nullptr;
        mRainParticleSystem = nullptr;
        mRainShooter = nullptr;
        mRainWrap = nullptr;
        mPrecipitationOccluder->disable();
    }

    SkyManager::~SkyManager()
    {
        if (mSkyRootNode)
        {
            mSkyRootNode->getParent(0)->removeChild(mSkyRootNode);
            mSkyRootNode = nullptr;
        }
    }

    int SkyManager::getMasserPhase() const
    {
        if (!mCreated)
            return 0;
        return mMasser->getPhaseInt();
    }

    int SkyManager::getSecundaPhase() const
    {
        if (!mCreated)
            return 0;
        return mSecunda->getPhaseInt();
    }

    bool SkyManager::isEnabled()
    {
        return mEnabled;
    }

    bool SkyManager::hasRain() const
    {
        return mRainNode != nullptr;
    }

    bool SkyManager::getRainRipplesEnabled() const
    {
        return mEnabled && mRipplesEnabled;
    }

    const osg::Image* SkyManager::getCloudImage(bool next) const
    {
        if (!mCreated || (next && (mNextClouds.empty() || mCloudBlendFactor <= 0.f)))
            return nullptr;
        const osg::Texture2D* const texture = (next ? mNextCloudUpdater : mCloudUpdater)->getTexture();
        return texture != nullptr ? texture->getImage() : nullptr;
    }

    void SkyManager::setSurfaceCover(bool enabled)
    {
        mPrecipitationOccluder->setCover(enabled);
    }

    float SkyManager::getPrecipitationAlpha() const
    {
        return mPrecipitationAlpha;
    }

    void SkyManager::update(float duration)
    {
        if (!mEnabled)
            return;

        switchUnderwaterRain();

        const MWWorld::DateTimeManager& timeManager = *MWBase::Environment::get().getWorld()->getTimeManager();

        // UV Scroll the clouds
        float cloudDelta = duration * mCloudSpeed / 400.f;
        if (mTimescaleClouds)
            cloudDelta *= timeManager.getGameTimeScale() / 60.f;

        mCloudAnimationTimer += cloudDelta;
        if (mCloudAnimationTimer >= 4.f)
            mCloudAnimationTimer -= 4.f;

        mNextCloudUpdater->setTextureCoord(mCloudAnimationTimer);
        mCloudUpdater->setTextureCoord(mCloudAnimationTimer);

        // morrowind rotates each cloud mesh independently
        osg::Quat rotation;
        rotation.makeRotate(MWWorld::Weather::defaultDirection(), mStormDirection);
        mCloudMesh->setAttitude(rotation);

        if (mNextCloudMesh->getNodeMask())
        {
            rotation.makeRotate(MWWorld::Weather::defaultDirection(), mNextStormDirection);
            mNextCloudMesh->setAttitude(rotation);
        }

        if (mAtmosphereNightNode->getNodeMask() != 0)
        {
            // morrowind rotates the stars counter-clockwise (from player pov) by 360 degrees every 4 days
            const double rollAngle = timeManager.getGameTime() * osg::DegreesToRadians(-360.0) / (3600.0 * 96.0);
            mAtmosphereNightNode->setAttitude(osg::Quat(rollAngle, osg::Vec3f(0, 0, 1)));
        }
        mPrecipitationOccluder->update();
    }

    void SkyManager::setEnabled(bool enabled)
    {
        if (enabled && !mCreated)
            create();

        const osg::Node::NodeMask mask = enabled ? Mask_Sky : 0u;

        mEarlyRenderBinRoot->setNodeMask(mask);
        mSkyNode->setNodeMask(mask);
        if (mGpuScene != nullptr)
            mGpuScene->setSkyEnabled(enabled);

        if (!enabled && mParticleNode && mParticleEffect)
        {
            mCurrentParticleEffect.clear();
            mDirtyParticlesEffect = true;
        }

        mEnabled = enabled;
    }

    void SkyManager::setMoonColour(bool red)
    {
        if (!mCreated)
            return;
        mSecunda->setColor(red ? mMoonScriptColor : osg::Vec4f(1, 1, 1, 1));
    }

    float SkyManager::getRainDiameter() const
    {
        if (mGpuScene != nullptr && !Settings::effectiveWeather().mClassic && mRainDiameter > 0.f)
            return std::max(mRainDiameter, std::min(mRainDiameter * 4.f, 2400.f));
        return mRainDiameter;
    }

    void SkyManager::updateRainParameters()
    {
        if (mRainShooter)
        {
            mRainShooter->setVelocity(mRainSpeed, mWindSpeed);

            const float diameter = getRainDiameter();
            osg::Vec3 rainRange = osg::Vec3(diameter, diameter, (mRainMinHeight + mRainMaxHeight) / 2.f);

            mPlacer->setXRange(-rainRange.x() / 2, rainRange.x() / 2);
            mPlacer->setYRange(-rainRange.y() / 2, rainRange.y() / 2);
            mPlacer->setZRange(-rainRange.z() / 2, rainRange.z() / 2);

            mRainWrap->setRange(rainRange);
            const float scale = mRainDiameter > 0.f && diameter != mRainDiameter ? diameter / mRainDiameter : 1.f;
            mCounter->setNumberOfParticlesPerSecondToCreate(
                mRainMaxRaindrops / mRainEntranceSpeed * 20 * scale * scale);
            auto* particles = static_cast<SceneUtil::ParticleSystem*>(mRainParticleSystem.get());
            const unsigned int capacity
                = rainCapacity(mCounter->getNumberOfParticlesPerSecondToCreate(), particles->numParticles());
            particles->setEmissionCapacity(capacity);
            if (const auto simulation = particles->getSimulation();
                mGpuScene != nullptr && simulation != nullptr && simulation->getCapacity() < capacity)
            {
                simulation->mHandoff();
                mGpuScene->capture(*mRainNode, GpuProducer::Sky);
            }
            mPrecipitationOccluder->updateRange(rainRange);
        }
    }

    void SkyManager::switchUnderwaterRain()
    {
        if (!mRainParticleSystem)
            return;

        bool freeze = mUnderwaterSwitch->isUnderwater();
        mRainParticleSystem->setFrozen(freeze);
    }

    void SkyManager::enableSkyRTT(bool enabled)
    {
        if (enabled && !mSkyRTT)
        {
            mSkyRTT = new SkyRTT(Settings::fog().mSkyRttResolution, mEarlyRenderBinRoot);
            mSkyRootNode->addChild(mSkyRTT);
        }
        else if (!enabled && mSkyRTT)
        {
            mSkyRootNode->removeChild(mSkyRTT);
            mSkyRTT = nullptr;
        }
    }

    std::vector<MaterialRecipe> SkyManager::collectMaterials(
        Shader::MaterialMode mode, const std::vector<const osg::StateSet*>& inherited)
    {
        if (!mCreated)
            create();
        std::vector<const osg::StateSet*> states = inherited;
        if (mSkyRootNode->getStateSet() != nullptr)
            states.push_back(mSkyRootNode->getStateSet());
        if (mSkyNode->getStateSet() != nullptr)
            states.push_back(mSkyNode->getStateSet());
        auto result = MWRender::collectMaterials(
            *mEarlyRenderBinRoot, mSceneManager->getShaderManager(), mode, false, false, states, true);
        for (MaterialRecipe& recipe : result)
            recipe.mSky = true;
        return result;
    }

    std::vector<MaterialRecipe> SkyManager::collectWeatherMaterials(const MWWorld::WeatherStore& weather,
        Shader::MaterialMode mode, const std::vector<const osg::StateSet*>& inherited)
    {
        std::vector<MaterialRecipe> result;
        std::vector<const osg::StateSet*> states = inherited;
        if (mSkyRootNode->getStateSet() != nullptr)
            states.push_back(mSkyRootNode->getStateSet());
        if (mSkyNode->getStateSet() != nullptr)
            states.push_back(mSkyNode->getStateSet());
        const auto collect = [&](osg::Group& root) {
            mSceneManager->recreateShaders(&root);
            auto materials
                = MWRender::collectMaterials(root, mSceneManager->getShaderManager(), mode, false, false, states, true);
            result.insert(
                result.end(), std::make_move_iterator(materials.begin()), std::make_move_iterator(materials.end()));
        };
        bool rain = false;
        for (const MWWorld::Weather* item : weather)
        {
            const bool withRain = !item->mRainEffect.empty();
            rain = rain || withRain;
            if (item->mParticleEffect.empty())
                continue;
            const VFS::Path::Normalized path(item->mParticleEffect);
            osg::ref_ptr<osg::Group> root = new osg::Group;
            osg::ref_ptr<osg::Node> effect = mSceneManager->getInstance(mSceneManager->getTemplate(path, false));
            root->addChild(effect);
            SceneUtil::FindByClassVisitor particles("ParticleSystem");
            effect->accept(particles);
            for (osg::Node* node : particles.mFoundNodes)
                prepareWeatherState(*static_cast<osgParticle::ParticleSystem*>(node),
                    item->mOcclusionEnabled, Settings::effectiveWeather().mParticleFades);
            collect(*root);
        }
        if (rain)
        {
            osg::ref_ptr<osg::Group> root = new osg::Group;
            root->addChild(createRainSystem(*mSceneManager));
            collect(*root);
        }
        return result;
    }

    void SkyManager::updateWeatherEffects()
    {
        updateRainParameters();
        if (!mParticleEffect)
            return;
        if (mWeatherScriptId == MWWorld::sSnowWeather)
        {
            bool snowMotion = false;
            mParticleEffect->getUserValue("snowMotion", snowMotion);
            const bool expectedSnowMotion = mGpuScene != nullptr && !Settings::effectiveWeather().mClassic;
            if (snowMotion != expectedSnowMotion)
                mDirtyParticlesEffect = true;
        }
        SceneUtil::FindByClassVisitor visitor("ParticleSystem");
        mParticleEffect->accept(visitor);
        const bool fade = Settings::effectiveWeather().mParticleFades;
        for (osg::Node* node : visitor.mFoundNodes)
            node->setUserValue("nearFade", fade);
    }

    void SkyManager::setWeather(const WeatherResult& weather)
    {
        const int weatherScriptId = weather.mWeather != nullptr ? weather.mWeather->mScriptId : -1;
        if (mWeatherScriptId != weatherScriptId)
        {
            mWeatherScriptId = weatherScriptId;
            mDirtyParticlesEffect = true;
        }
        mStormParticleDirection = weather.mStormParticleDirection;
        if (!mCreated)
            return;

        mRainEntranceSpeed = weather.getRainEntranceSpeed();
        mRainMaxRaindrops = weather.getRainMaxRaindrops();
        mRainDiameter = weather.getRainDiameter();
        mRainMinHeight = weather.getRainMinHeight();
        mRainMaxHeight = weather.getRainMaxHeight();
        mRainSpeed = weather.getRainSpeed();
        mWindSpeed = weather.mWindSpeed;
        mBaseWindSpeed = weather.mBaseWindSpeed;
        mRipplesEnabled = weather.getRipplesEnabled();
        mGlareView = weather.mGlareView;
        mVisibility = weather.mVisibility;

        if (mRainEffect != weather.getRainEffect())
        {
            mRainEffect = weather.getRainEffect();
            if (!mRainEffect.empty())
            {
                createRain();
            }
            else
            {
                destroyRain();
            }
        }

        updateRainParameters();

        mIsStorm = weather.getIsStorm();

        if (mIsStorm)
            mStormDirection = weather.mStormDirection;

        if (mDirtyParticlesEffect || mCurrentParticleEffect != weather.getParticleEffect()
            || mParticleOcclusion != weather.getOcclusionEnabled())
        {
            mDirtyParticlesEffect = false;
            mCurrentParticleEffect = weather.getParticleEffect();
            mParticleOcclusion = weather.getOcclusionEnabled();

            // cleanup old particles
            if (mParticleEffect)
            {
                mParticleNode->removeChildren(0, mParticleNode->getNumChildren());
                mParticleEffect = nullptr;
            }

            if (mCurrentParticleEffect.empty())
            {
                if (mParticleNode)
                {
                    mSkyNode->removeChild(mParticleNode);
                    mParticleNode = nullptr;
                }
                if (mRainEffect.empty())
                {
                    mPrecipitationOccluder->disable();
                }
            }
            else
            {
                if (!mParticleNode)
                {
                    mParticleNode = new osg::PositionAttitudeTransform;
                    mParticleNode->addCullCallback(mUnderwaterSwitch);
                    mParticleNode->setNodeMask(Mask_WeatherParticles);
                    mSkyNode->addChild(mParticleNode);
                }

                mParticleEffect = mSceneManager->getInstance(mCurrentParticleEffect, mParticleNode);

                const bool snowEffect = mWeatherScriptId == MWWorld::sSnowWeather;
                const bool blizzardEffect = mWeatherScriptId == MWWorld::sBlizzardWeather;
                const bool modernFlakes = mGpuScene != nullptr && !Settings::effectiveWeather().mClassic;
                if ((snowEffect || blizzardEffect) && modernFlakes)
                {
                    prepareWeatherFlakes(*mParticleEffect);
                    scaleWeatherParticles(*mParticleEffect, snowEffect ? sSnowParticleScale : sBlizzardParticleScale);
                }
                const bool snowMotion = snowEffect && modernFlakes;
                if (snowEffect)
                    mParticleEffect->setUserValue("snowMotion", snowMotion);
                if (snowMotion)
                {
                    SceneUtil::FindByClassVisitor visitor("Emitter");
                    mParticleEffect->accept(visitor);
                    for (osg::Node* node : visitor.mFoundNodes)
                        if (auto* emitter = dynamic_cast<NifOsg::Emitter*>(node))
                            emitter->setSpread(static_cast<float>(osg::PI), sSnowSpread);
                }

                SceneUtil::AssignControllerSourcesVisitor assignVisitor(std::make_shared<SceneUtil::FrameTimeSource>());
                mParticleEffect->accept(assignVisitor);

                SetupVisitor alphaFaderSetupVisitor(mPrecipitationAlpha);
                mParticleEffect->accept(alphaFaderSetupVisitor);

                SceneUtil::FindByClassVisitor findPSVisitor("ParticleSystem");
                mParticleEffect->accept(findPSVisitor);

                const osg::Vec3 defaultWrapRange = osg::Vec3(1024, 1024, 800);

                for (unsigned int i = 0; i < findPSVisitor.mFoundNodes.size(); ++i)
                {
                    osgParticle::ParticleSystem* ps
                        = static_cast<osgParticle::ParticleSystem*>(findPSVisitor.mFoundNodes[i]);
                    if (snowMotion)
                        spreadSnow(*ps);

                    osg::ref_ptr<osgParticle::ModularProgram> program = new osgParticle::ModularProgram;
                    if (mParticleOcclusion
                        || (modernFlakes && wrapsWeather(*ps, mWeatherScriptId, !mRainEffect.empty(), true)))
                        program->addOperator(new WrapAroundOperator(mCamera, defaultWrapRange));
                    program->addOperator(new WeatherAlphaOperator(mWeatherAlpha, false));
                    program->setParticleSystem(ps);
                    mParticleNode->addChild(program);

                    for (int particleIndex = 0; particleIndex < ps->numParticles(); ++particleIndex)
                    {
                        ps->getParticle(particleIndex)
                            ->setAlphaRange(osgParticle::rangef(mPrecipitationAlpha, mPrecipitationAlpha));
                        ps->getParticle(particleIndex)->update(0, true);
                    }

                    ps->setUserValue("weatherName", std::string(mCurrentParticleEffect.value()));
                    prepareWeatherState(*ps, mParticleOcclusion, Settings::effectiveWeather().mParticleFades);
                }

                mSceneManager->recreateShaders(mParticleNode);
                if (mGpuScene != nullptr)
                    mGpuScene->capture(*mParticleNode, GpuProducer::Sky);

                if (mPrecipitationOcclusion && mParticleOcclusion)
                {
                    mPrecipitationOccluder->enable();
                    mPrecipitationOccluder->updateRange(defaultWrapRange);
                }
            }
        }

        if (mClouds != weather.mCloudTexture)
        {
            mClouds = weather.mCloudTexture;

            osg::ref_ptr<osg::Texture2D> cloudTex
                = new osg::Texture2D(mSceneManager->getImageManager()->getImage(mClouds));
            cloudTex->setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT);
            cloudTex->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);

            mCloudUpdater->setTexture(std::move(cloudTex));
        }

        if (mStormDirection != weather.mStormDirection)
            mStormDirection = weather.mStormDirection;

        if (mNextStormDirection != weather.mNextStormDirection)
            mNextStormDirection = weather.mNextStormDirection;

        if (mNextClouds != weather.mNextCloudTexture)
        {
            mNextClouds = weather.mNextCloudTexture;

            if (!mNextClouds.empty())
            {
                osg::ref_ptr<osg::Texture2D> cloudTex
                    = new osg::Texture2D(mSceneManager->getImageManager()->getImage(mNextClouds));
                cloudTex->setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT);
                cloudTex->setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT);

                mNextCloudUpdater->setTexture(std::move(cloudTex));
                mNextStormDirection = weather.mStormDirection;
            }
        }

        if (mCloudBlendFactor != weather.mCloudBlendFactor)
        {
            mCloudBlendFactor = std::clamp(weather.mCloudBlendFactor, 0.f, 1.f);

            mCloudUpdater->setOpacity(1.f - mCloudBlendFactor);
            mNextCloudUpdater->setOpacity(mCloudBlendFactor);
            mNextCloudMesh->setNodeMask(mCloudBlendFactor > 0.f ? ~0u : 0);
        }

        if (mCloudColour != weather.mFogColor)
        {
            osg::Vec4f clr(weather.mFogColor);
            clr += osg::Vec4f(0.13f, 0.13f, 0.13f, 0.f);

            mCloudUpdater->setEmissionColor(clr);
            mNextCloudUpdater->setEmissionColor(clr);

            mCloudColour = weather.mFogColor;
        }

        if (mSkyColour != weather.mSkyColor)
        {
            mSkyColour = weather.mSkyColor;

            mAtmosphereUpdater->setEmissionColor(mSkyColour);
            mMasser->setAtmosphereColor(mSkyColour);
            mSecunda->setAtmosphereColor(mSkyColour);
        }

        if (mFogColour != weather.mFogColor)
        {
            mFogColour = weather.mFogColor;
        }

        mCloudSpeed = weather.mCloudSpeed;

        mMasser->adjustTransparency(weather.mGlareView);
        mSecunda->adjustTransparency(weather.mGlareView);

        const bool modernWeather = mGpuScene != nullptr && !Settings::effectiveWeather().mClassic;
        mSun->setColor(modernWeather ? weather.mSunColor : weather.mSunDiscColor);
        mSun->adjustTransparency(weather.mGlareView * weather.mSunDiscColor.a());

        float nextStarsOpacity = weather.mNightFade * weather.mGlareView;

        if (weather.mNight && mStarsOpacity != nextStarsOpacity)
        {
            mStarsOpacity = nextStarsOpacity;

            mAtmosphereNightUpdater->setFade(mStarsOpacity);
        }

        mAtmosphereNightNode->setNodeMask(weather.mNight ? ~0u : 0);
        mPrecipitationAlpha = weather.mPrecipitationAlpha;
        *mWeatherAlpha = mPrecipitationAlpha;

        if (mIsStorm && mParticleNode)
        {
            osg::Quat quat;
            quat.makeRotate(weather.getStormParticleRotation(), mStormParticleDirection);
            mParticleNode->setAttitude(quat);
        }
    }

    float SkyManager::getBaseWindSpeed() const
    {
        if (!mCreated)
            return 0.f;

        return mBaseWindSpeed;
    }

    void SkyManager::setGpuScene(GpuScene* scene)
    {
        if (scene == nullptr && mSkyFloor != nullptr)
        {
            mEarlyRenderBinRoot->removeChild(mSkyFloor);
            mSkyFloor = nullptr;
            mEarlyRenderBinRoot->removeChild(mSkyBolt);
            mSkyBolt = nullptr;
        }
        mGpuScene = scene;
        updateRainParameters();
        if (mSun != nullptr)
            mSun->setGpuScene(scene);
        if (scene == nullptr || !mCreated)
            return;
        if (mSkyFloor == nullptr)
        {
            // The GPU material reads the sampler unit.
            mEarlyRenderBinRoot->getOrCreateStateSet()->addUniform(new osg::Uniform("diffuseMap", 0));
            // Fog glow covers areas without a sky layer.
            mSkyFloor = createSkyFloor();
            mEarlyRenderBinRoot->addChild(mSkyFloor);
            mSkyBolt = createSkyBolt();
            mEarlyRenderBinRoot->addChild(mSkyBolt);
            mBoltWarmFrames = sBoltWarmFrames;
        }
        scene->capture(*mEarlyRenderBinRoot, GpuProducer::Sky);
        if (mRainNode != nullptr)
            scene->capture(*mRainNode, GpuProducer::Sky);
        if (mParticleNode != nullptr)
            scene->capture(*mParticleNode, GpuProducer::Sky);
    }

    std::optional<SunDisc> SkyManager::sunDisc() const
    {
        if (!mCreated || !mEnabled)
            return std::nullopt;
        return mSun->disc();
    }

    void SkyManager::setBolt(osg::Geometry& geometry)
    {
        if (mSkyBolt == nullptr || mGpuScene == nullptr)
            return;
        mSkyBolt->removeChildren(0, mSkyBolt->getNumChildren());
        mSkyBolt->addChild(&geometry);
        mGpuScene->capture(*mSkyBolt, GpuProducer::Sky);
    }

    void SkyManager::showBolt(bool visible)
    {
        if (mSkyBolt == nullptr)
            return;
        // The first outdoor frames build its bucket and pipelines.
        if (mBoltWarmFrames > 0 && mEnabled)
        {
            --mBoltWarmFrames;
            visible = true;
        }
        mSkyBolt->setNodeMask(visible ? ~0u : 0u);
    }

    void SkyManager::setSunglare(bool enabled)
    {
        mSunglareEnabled = enabled;

        if (mSun)
            mSun->setSunglare(mSunglareEnabled);
    }

    void SkyManager::sunEnable()
    {
        if (!mCreated)
            return;

        mSun->setVisible(true);
    }

    void SkyManager::sunDisable()
    {
        if (!mCreated)
            return;

        mSun->setVisible(false);
    }

    void SkyManager::setSunDirection(const osg::Vec3f& direction)
    {
        if (!mCreated)
            return;

        mSun->setDirection(direction);
    }

    void SkyManager::setMasserState(const MoonState& state)
    {
        if (!mCreated)
            return;

        mMasser->setState(state);
    }

    void SkyManager::setSecundaState(const MoonState& state)
    {
        if (!mCreated)
            return;

        mSecunda->setState(state);
    }

    void SkyManager::setGlareTimeOfDayFade(float val)
    {
        mSun->setGlareTimeOfDayFade(val);
    }

    void SkyManager::setWaterHeight(float height)
    {
        mUnderwaterSwitch->setWaterLevel(height);
    }

    void SkyManager::listAssetsToPreload(
        std::vector<VFS::Path::Normalized>& models, std::vector<VFS::Path::Normalized>& textures)
    {
        models.push_back(Settings::models().mSkyatmosphere);
        if (mSceneManager->getVFS()->exists(Settings::models().mSkynight02.get()))
            models.push_back(Settings::models().mSkynight02);
        models.push_back(Settings::models().mSkynight01);
        models.push_back(Settings::models().mSkyclouds);

        textures.emplace_back("textures/tx_mooncircle_full_s.dds");
        textures.emplace_back("textures/tx_mooncircle_full_m.dds");

        textures.emplace_back("textures/tx_masser_new.dds");
        textures.emplace_back("textures/tx_masser_one_wax.dds");
        textures.emplace_back("textures/tx_masser_half_wax.dds");
        textures.emplace_back("textures/tx_masser_three_wax.dds");
        textures.emplace_back("textures/tx_masser_one_wan.dds");
        textures.emplace_back("textures/tx_masser_half_wan.dds");
        textures.emplace_back("textures/tx_masser_three_wan.dds");
        textures.emplace_back("textures/tx_masser_full.dds");

        textures.emplace_back("textures/tx_secunda_new.dds");
        textures.emplace_back("textures/tx_secunda_one_wax.dds");
        textures.emplace_back("textures/tx_secunda_half_wax.dds");
        textures.emplace_back("textures/tx_secunda_three_wax.dds");
        textures.emplace_back("textures/tx_secunda_one_wan.dds");
        textures.emplace_back("textures/tx_secunda_half_wan.dds");
        textures.emplace_back("textures/tx_secunda_three_wan.dds");
        textures.emplace_back("textures/tx_secunda_full.dds");

        textures.emplace_back("textures/tx_sun_05.dds");
        textures.emplace_back("textures/tx_sun_flash_grey_05.dds");

        textures.emplace_back("textures/tx_raindrop_01.dds");
    }

    void SkyManager::setWaterEnabled(bool enabled)
    {
        mUnderwaterSwitch->setEnabled(enabled);
    }
}
