#include "lightmanager.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include <osgUtil/CullVisitor>

#include <components/debug/debuglog.hpp>
#include <components/misc/constants.hpp>
#include <components/misc/hash.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/glextensions.hpp>
#include <components/sceneutil/util.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/bindings.hpp>

#include "memorybarrier.hpp"

namespace
{
    void configurePosition(osg::Matrixf& mat, const osg::Vec4& pos)
    {
        mat(0, 0) = pos.x();
        mat(0, 1) = pos.y();
        mat(0, 2) = pos.z();
    }

    void configureAmbient(osg::Matrixf& mat, const osg::Vec4& color)
    {
        mat(1, 0) = color.r();
        mat(1, 1) = color.g();
        mat(1, 2) = color.b();
    }

    void configureDiffuse(osg::Matrixf& mat, const osg::Vec4& color)
    {
        mat(2, 0) = color.r();
        mat(2, 1) = color.g();
        mat(2, 2) = color.b();
    }

    void configureSpecular(osg::Matrixf& mat, const osg::Vec4& color)
    {
        mat(3, 0) = color.r();
        mat(3, 1) = color.g();
        mat(3, 2) = color.b();
        mat(3, 3) = color.a();
    }

    void configureAttenuation(osg::Matrixf& mat, float c, float l, float q, float r)
    {
        mat(0, 3) = c;
        mat(1, 3) = l;
        mat(2, 3) = q;
        mat(3, 3) = r;
    }
}

namespace SceneUtil
{
    static std::atomic<int> sLightId{ 0 };

    void configureStateSetSunOverride(const Light* light, osg::StateSet* stateset, int mode)
    {
        stateset->addUniform(new osg::Uniform("sun.position", light->getPosition()), mode);
        stateset->addUniform(new osg::Uniform("sun.diffuse", light->getDiffuse()), mode);
        stateset->addUniform(new osg::Uniform("sun.ambient", light->getAmbient()), mode);
        stateset->addUniform(new osg::Uniform("sun.specular", light->getSpecular()), mode);
    }

    void configureSunAmbientOverride(const osg::Vec4f& ambient, osg::StateSet* stateset)
    {
        stateset->getOrCreateUniform("sun.ambient", osg::Uniform::FLOAT_VEC4)->set(ambient);
    }

    LightManager* findLightManager(const osg::NodePath& path)
    {
        for (size_t i = 0; i < path.size(); ++i)
        {
            if (LightManager* lightManager = dynamic_cast<LightManager*>(path[i]))
                return lightManager;
        }
        return nullptr;
    }

    // Set on a LightSource. Adds the light source to its light manager for the current frame.
    // This allows us to keep track of the current lights in the scene graph without tying creation & destruction to the
    // manager.
    class CollectLightCallback : public NodeCallback<CollectLightCallback>
    {
    public:
        CollectLightCallback()
            : mLightManager(nullptr)
        {
        }

        CollectLightCallback(const CollectLightCallback& copy, const osg::CopyOp& copyop)
            : NodeCallback<CollectLightCallback>(copy, copyop)
            , mLightManager(nullptr)
        {
        }

        META_Object(SceneUtil, CollectLightCallback)

        void operator()(osg::Node* node, osg::NodeVisitor* nv)
        {
            if (!mLightManager)
            {
                mLightManager = findLightManager(nv->getNodePath());

                if (!mLightManager)
                    throw std::runtime_error("can't find parent LightManager");
            }

            mLightManager->addLight(
                static_cast<LightSource*>(node), osg::computeLocalToWorld(nv->getNodePath()), nv->getTraversalNumber());

            traverse(node, nv);
        }

    private:
        LightManager* mLightManager;
    };

    // Set on a LightManager. Clears the data from the previous frame.
    class LightManagerUpdateCallback : public SceneUtil::NodeCallback<LightManagerUpdateCallback>
    {
    public:
        void operator()(osg::Node* node, osg::NodeVisitor* nv)
        {
            LightManager* lightManager = static_cast<LightManager*>(node);
            lightManager->update(nv->getTraversalNumber());

            traverse(node, nv);
        }
    };

    LightManagerCullCallback::LightManagerCullCallback(const LightSettings& settings)
        : mGridSizeX(settings.mClusteredGridSize.x())
        , mGridSizeY(settings.mClusteredGridSize.y())
        , mGridSizeZ(settings.mClusteredGridSize.z())
        , mNumClusters(mGridSizeX * mGridSizeY * mGridSizeZ)
        , mWorkGroupSize(settings.mClusteredWorkGroupSize)
    {
    }

    void LightManagerCullCallback::operator()(LightManager* node, osgUtil::CullVisitor* cv)
    {
        if (!(cv->getTraversalMask() & node->getLightingMask()))
        {
            traverse(node, cv);
            return;
        }

        const size_t frame = cv->getTraversalNumber();
        const size_t frameId = frame % 2;

        if (cv->getCurrentCamera()->getName() == Constants::SceneCamera && cv->getViewport() != nullptr)
            node->setDistantPixelScale(
                static_cast<float>((*cv->getProjectionMatrix())(1, 1) * cv->getViewport()->height() * 0.5));

        auto& cache = mCache[cv->getCurrentCamera()];

        const float clusterFar = node->getClusterFar();

        bool rebuildCluster = false;

        if (node->getClusteredLighting())
        {
            auto& clusterNode = cache.mClusterComputeNode[frameId];
            auto& cullNode = cache.mCullComputeNode[frameId];

            if (!clusterNode || !cullNode)
            {
                if (!node->getResourceSystem())
                    throw std::runtime_error("Resource system must be defined");

                auto& shaderManager = node->getResourceSystem()->getSceneManager()->getShaderManager();

                clusterNode = new osg::DispatchCompute;
                clusterNode->setCullingActive(false);
                clusterNode->getOrCreateStateSet()->addUniform(
                    new osg::Uniform("inverseProjectionMatrix", osg::Matrixf{}));
                clusterNode->getOrCreateStateSet()->setAttribute(
                    shaderManager.getProgram(nullptr,
                        shaderManager.getShader(
                            "core/lighting/cluster.comp", { { "glslVersion", "430 core" } }, osg::Shader::COMPUTE)),
                    osg::StateAttribute::ON);
                clusterNode->setDrawCallback(new MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT));

                cullNode = new osg::DispatchCompute;
                cullNode->setCullingActive(false);
                cullNode->getOrCreateStateSet()->setAttribute(
                    shaderManager.getProgram(nullptr,
                        shaderManager.getShader("core/lighting/cull.comp",
                            {
                                { "glslVersion", "430 core" },
                                { "workGroupSize", std::to_string(mWorkGroupSize) },
                                { "maxLightsPerCluster", std::to_string(mMaxLightsPerCluster) },
                            },
                            osg::Shader::COMPUTE)),
                    osg::StateAttribute::ON);

                cullNode->setComputeGroups(mNumClusters, 1, 1);
                cullNode->setDrawCallback(new MemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT));
            }

            rebuildCluster = cache.updateCluster(frameId, clusterFar, *cv->getProjectionMatrix());

            if (rebuildCluster)
            {
                // When reverse-z is enabled ensure we pass in the "unreversed" projection matrix.
                // This just makes all the maths constant and easier to deal with in general.
                // We also work with a projection matrix with a far plane detached from the current camera.
                double fovy, aspectRatio, near, _;
                cache.mProjection[frameId].getPerspective(fovy, aspectRatio, near, _);

                const osg::Matrixd projection = osg::Matrixd::perspective(fovy, aspectRatio, near, clusterFar);

                clusterNode->setComputeGroups(mGridSizeX, mGridSizeY, mGridSizeZ);
                clusterNode->getStateSet()
                    ->getUniform("inverseProjectionMatrix")
                    ->set(osg::Matrixf::inverse(projection));
            }
        }

        auto& stateset = cache.mStateSet[frameId];

        if (!stateset)
        {
            stateset = new osg::StateSet;
            stateset->addUniform(new osg::Uniform("sun.position", osg::Vec4f{}));
            stateset->addUniform(new osg::Uniform("sun.diffuse", osg::Vec4f{}));
            stateset->addUniform(new osg::Uniform("sun.ambient", osg::Vec4f{}));
            stateset->addUniform(new osg::Uniform("sun.specular", osg::Vec4f{}));

            if (node->getClusteredLighting())
            {
                stateset->addUniform(new osg::Uniform("clusterFar", clusterFar));
                stateset->addUniform(new osg::Uniform("gridSize",
                    osg::Vec3f(static_cast<float>(mGridSizeX), static_cast<float>(mGridSizeY),
                        static_cast<float>(mGridSizeZ))));

                const int maxLightIndices = mMaxLightsPerCluster * mNumClusters;

                osg::ref_ptr<osg::UByteArray> clusterData = new osg::UByteArray(sizeof(Cluster) * mNumClusters);
                clusterData->setBufferObject(new osg::ShaderStorageBufferObject);
                cache.mClusterSSBB
                    = new osg::ShaderStorageBufferBinding(1, clusterData, 0, clusterData->getTotalDataSize());

                for (size_t i = 0; i < cache.mPointLightSSBB.size(); ++i)
                {
                    cache.mGPULights[i] = new osg::BufferTemplate<std::vector<PointLight>>();
                    cache.mGPULights[i]->setBufferObject(new osg::ShaderStorageBufferObject);

                    cache.mPointLightSSBB[i] = new osg::ShaderStorageBufferBinding(
                        2, cache.mGPULights[i], 0, cache.mGPULights[i]->getTotalDataSize());

                    osg::ref_ptr<osg::UIntArray> gridData = new osg::UIntArray(mNumClusters * 2);
                    gridData->setBufferObject(new osg::ShaderStorageBufferObject);
                    cache.mLightGridSSBB[i]
                        = new osg::ShaderStorageBufferBinding(3, gridData, 0, gridData->getTotalDataSize());

                    osg::ref_ptr<osg::UIntArray> indexData = new osg::UIntArray(maxLightIndices);
                    indexData->setBufferObject(new osg::ShaderStorageBufferObject);
                    cache.mLightIndexListSSBB[i]
                        = new osg::ShaderStorageBufferBinding(4, indexData, 0, indexData->getTotalDataSize());

                    osg::ref_ptr<osg::UIntArray> counterData = new osg::UIntArray(1);
                    counterData->setBufferObject(new osg::ShaderStorageBufferObject);
                    cache.mLightIndexCounterSSBB[i]
                        = new osg::ShaderStorageBufferBinding(5, counterData, 0, counterData->getTotalDataSize());
                }
            }
        }

        const bool updateLights = frame != cache.mLastFrameNumber;
        if (updateLights)
        {
            cache.mLastFrameNumber = frame;

            const auto& sun = node->getSunlight();

            // Don't use Camera::getViewMatrix, that one might be relative to another camera!
            const osg::RefMatrix* viewMatrix = cv->getCurrentRenderStage()->getInitialViewMatrix();

            stateset->getUniform("sun.position")->set(sun->getPosition() * (*viewMatrix));
            stateset->getUniform("sun.diffuse")->set(sun->getDiffuse());
            stateset->getUniform("sun.ambient")->set(sun->getAmbient());
            stateset->getUniform("sun.specular")->set(sun->getSpecular());

            if (node->getClusteredLighting())
            {
                if (rebuildCluster)
                {
                    stateset->getUniform("clusterFar")->set(clusterFar);
                    stateset->getUniform("gridSize")
                        ->set(osg::Vec3f(static_cast<float>(mGridSizeX), static_cast<float>(mGridSizeY),
                            static_cast<float>(mGridSizeZ)));
                }

                stateset->setAttribute(cache.mPointLightSSBB[frameId]);
                stateset->setAttribute(cache.mClusterSSBB);
                stateset->setAttribute(cache.mLightGridSSBB[frameId]);
                stateset->setAttribute(cache.mLightIndexListSSBB[frameId]);
                stateset->setAttribute(cache.mLightIndexCounterSSBB[frameId]);
            }
        }

        cv->pushStateSet(stateset);
        if (rebuildCluster)
            cache.mClusterComputeNode[frameId]->accept(*cv);
        if (node->getClusteredLighting())
            cache.mCullComputeNode[frameId]->accept(*cv);
        traverse(node, cv);
        cv->popStateSet();

        if (updateLights && node->getClusteredLighting())
        {
            const osg::RefMatrix* viewMatrix = cv->getCurrentRenderStage()->getInitialViewMatrix();
            cache.mGPULights[frameId]->getData().clear();

            for (const auto& bound : node->getLightsInViewSpace(cv, viewMatrix, frame))
            {
                if (bound.mCulled)
                    continue;

                const auto& light = bound.mLightSource->getLight(frame);
                auto gpuLight = PointLight{
                    .mPosition = light->getPosition() * (*viewMatrix),
                    .mDiffuse = light->getDiffuse(),
                    .mAmbient = light->getAmbient(),
                    .mSpecular = light->getSpecular(),
                    .mConstant = light->getConstantAttenuation(),
                    .mLinear = light->getLinearAttenuation(),
                    .mQuadratic = light->getQuadraticAttenuation(),
                    .mRadius = bound.mLightSource->getRadius() * node->getLightRadiusMultiplier(*bound.mLightSource),
                };
                gpuLight.mPosition.w() = node->getFogWord(*bound.mLightSource);
                // The fog reads alpha as the meshless flag.
                if (node->getDistantLightsEnabled())
                    gpuLight.mAmbient.w() = bound.mLightSource->getEmpty() ? 1.f : 0.f;
                gpuLight.mSpecular.w() = bound.mLightSource->getRadius();
                if (node->getDistantLightsEnabled() && node->getVulkanReach() && bound.mLightSource->getProjectile())
                {
                    gpuLight.mSpecular.w() *= 2.f;
                    gpuLight.mLinear *= 0.5f;
                    gpuLight.mDiffuse *= 0.5f;
                    gpuLight.mAmbient *= 0.25f;
                }

                cache.mGPULights[frame % 2]->getData().push_back(gpuLight);
            }

            // Always add a dummy light, SSBO can't have zero size
            auto& lights = cache.mGPULights[frameId]->getData();
            if (lights.empty())
                lights.emplace_back();

            cache.mPointLightSSBB[frameId]->setSize(cache.mGPULights[frameId]->getTotalDataSize());
            cache.mGPULights[frameId]->dirty();

            static_cast<osg::UIntArray*>(cache.mLightIndexCounterSSBB[frameId]->getBufferData())->at(0) = 0;
            static_cast<osg::UIntArray*>(cache.mLightIndexCounterSSBB[frameId]->getBufferData())->dirty();
        }

        if (node->getPPLightsBuffer() && cv->getCurrentCamera()->getName() == Constants::SceneCamera)
            node->getPPLightsBuffer()->updateCount(frame);
    }

    LightManager::LightManager(const LightSettings& settings, Resource::ResourceSystem* resourceSystem)
        : mResourceSystem(resourceSystem)
        , mLightingMask(~0u)
        , mSun(nullptr)
        , mPointLightRadiusMultiplier(1.f)
        , mCarriedReachMultiplier(settings.mCarriedReachMultiplier)
        , mPointLightFadeEnd(0.f)
        , mPointLightFadeStart(0.f)
        , mMaxLights(settings.mMaxLights)
    {
        osg::GLExtensions* exts = SceneUtil::glExtensionsReady() ? &SceneUtil::getGLExtensions() : nullptr;
        // In theory the two extensions should allow us to use SSBO and std430 layout in version 120
        //  1. GL_ARB_shader_storage_buffer_object
        //  2. GL_ARB_shading_language_420pack
        // However, this is not the case in practice and is known to be broken on at least Mesa drivers.
        bool supportsSSBO = exts && static_cast<int>(exts->glslLanguageVersion * 100) >= 430;

        mSupportsClustered = supportsSSBO || settings.mSupportsClustered;
        mRequiresClustered = settings.mRequiresClustered;

        setUpdateCallback(new LightManagerUpdateCallback);

        mCullCallback = new LightManagerCullCallback(settings);
        addCullCallback(mCullCallback);

        static bool hasLoggedWarnings = false;
        static bool hasLoggedRequirement = false;

        if (settings.mClusteredLighting && !hasLoggedWarnings)
        {
            if (!mSupportsClustered)
                Log(Debug::Warning) << "GLSL 430 or higher not supported: disabling clustered lighting";
            hasLoggedWarnings = true;
        }

        const bool wanted = settings.mClusteredLighting || settings.mRequiresClustered;
        if (settings.mRequiresClustered && !settings.mClusteredLighting && !hasLoggedRequirement)
        {
            Log(Debug::Info) << "This renderer lights through clusters";
            hasLoggedRequirement = true;
        }

        if (wanted && mSupportsClustered)
            initClustered();
        else
            initPerObjectUniform(settings.mMaxLights);

        getOrCreateStateSet()->addUniform(new osg::Uniform("PointLightCount", 0));

        mBaseRadiusMultiplier = settings.mBaseRadiusMultiplier;
        updateSettings(settings.mLightRadiusMultiplier, settings.mMaximumLightDistance, settings.mLightFadeStart);
    }

    LightManager::ClusterView LightManager::clusterView(const osg::Camera* camera, size_t frameNum) const
    {
        const auto found = mCullCallback->mCache.find(const_cast<osg::Camera*>(camera));
        if (!mClusteredLighting || found == mCullCallback->mCache.end())
            return {};
        const LightManagerCullCallback::ViewData& data = found->second;
        const size_t frameId = frameNum % 2;
        if (data.mGPULights[frameId] == nullptr)
            return {};
        ClusterView result;
        result.mLights = &data.mGPULights[frameId]->getData();
        result.mProjection = data.mProjection[frameId];
        result.mViewInverse = osg::Matrixd::inverse(camera->getViewMatrix());
        result.mClusterFar = data.mClusterFar[frameId];
        result.mGridSize = osg::Vec3i(mCullCallback->mGridSizeX, mCullCallback->mGridSizeY, mCullCallback->mGridSizeZ);
        result.mWorkGroupSize = mCullCallback->mWorkGroupSize;
        result.mMaxLightsPerCluster = mCullCallback->mMaxLightsPerCluster;
        if (!mShadowMasks)
        {
            result.mMaskReason = "shadow masks off";
            return result;
        }
        // The masks follow the uploaded lights.
        const auto view = mLightsInViewSpace.find(osg::observer_ptr<osg::Camera>(const_cast<osg::Camera*>(camera)));
        if (view == mLightsInViewSpace.end() || view->second.mFrame != frameNum)
        {
            result.mMaskReason = "no view lights for the camera";
            return result;
        }
        const osg::Matrixf viewMatrix(camera->getViewMatrix());
        const std::size_t records
            = mWorldShadows ? std::size_t{ Vulkan::Bindings::sWorldRecords } * Vulkan::Bindings::sWorldWords : 0;
        const std::size_t head = 1 + sFixtureLights * sFixtureWords + records;
        result.mMasks.assign(head, 0);
        const std::vector<unsigned int>& world = mWorldRecords[frameNum % 2];
        if (records > 0 && world.size() == records)
            std::copy(world.begin(), world.end(), result.mMasks.begin() + 1 + sFixtureLights * sFixtureWords);
        struct Coned
        {
            float mDistance;
            unsigned int mIndex;
            const LightSourceViewBound* mBound;
        };
        std::vector<Coned> coned;
        for (const LightSourceViewBound& bound : view->second.mBounds)
        {
            if (bound.mCulled)
                continue;
            const float distance = bound.mViewBound.center().length();
            // A cone hiding a negative light would brighten its rim.
            if (bound.mLightSource->getFixture().w() <= 1.f && !bound.mLightSource->getNegative()
                && distance < sFixtureDistance + bound.mLightSource->getFixtureSpan().y())
                coned.push_back({ distance, static_cast<unsigned int>(result.mMasks.size() - head), &bound });
            result.mMasks.push_back(bound.mLightSource->getShadowMask(frameNum));
            result.mIds.push_back(bound.mLightSource->getId());
        }
        // The nearest cones matter most.
        std::sort(coned.begin(), coned.end(), [](const Coned& l, const Coned& r) { return l.mDistance < r.mDistance; });
        const bool limited = coned.size() > sFixtureLights;
        const float boundary = limited ? coned[sFixtureLights].mDistance : 0.f;
        coned.resize(std::min(coned.size(), sFixtureLights));
        result.mMasks[0] = static_cast<unsigned int>(coned.size());
        for (std::size_t i = 0; i < coned.size(); ++i)
        {
            const LightSourceViewBound& bound = *coned[i].mBound;
            const osg::Vec4f& fixture = bound.mLightSource->getFixture();
            const osg::Vec3f axis
                = osg::Matrixf::transform3x3(osg::Vec3f(fixture.x(), fixture.y(), fixture.z()), viewMatrix);
            const osg::Vec3f& centre = bound.mViewBound.center();
            const osg::Vec2f& span = bound.mLightSource->getFixtureSpan();
            // Fade before the nearest omitted cone.
            const float fade = limited
                ? std::clamp((boundary - coned[i].mDistance) / std::max(boundary * 0.15f, 1.f), 0.f, 1.f)
                : 1.f;
            const float weight = fade * fade * (3.f - 2.f * fade);
            const std::array<float, 10> words{ centre.x(), centre.y(), centre.z(), span.x(), span.y(), axis.x(),
                axis.y(), axis.z(), fixture.w(), weight };
            unsigned int* const out = result.mMasks.data() + 1 + i * sFixtureWords;
            out[0] = coned[i].mIndex;
            std::memcpy(out + 1, words.data(), sizeof(words));
        }
        return result;
    }

    void LightManager::setWorldRecords(std::size_t frameNum, std::span<const unsigned int> words)
    {
        mWorldRecords[frameNum % 2].assign(words.begin(), words.end());
    }

    LightManager::LightManager(const LightManager& copy, const osg::CopyOp& copyop)
        : osg::Group(copy, copyop)
        , mResourceSystem(copy.mResourceSystem)
        , mLightingMask(copy.mLightingMask)
        , mSun(copy.mSun)
        , mClusteredLighting(copy.mClusteredLighting)
        , mVulkanReach(copy.mVulkanReach)
        , mPointLightRadiusMultiplier(copy.mPointLightRadiusMultiplier)
        , mBaseRadiusMultiplier(copy.mBaseRadiusMultiplier)
        , mCarriedReachMultiplier(copy.mCarriedReachMultiplier)
        , mPointLightFadeEnd(copy.mPointLightFadeEnd)
        , mPointLightFadeStart(copy.mPointLightFadeStart)
        , mMaxLights(copy.mMaxLights)
        , mSupportsClustered(copy.mSupportsClustered)
        , mRequiresClustered(copy.mRequiresClustered)
        , mPPLightBuffer(copy.mPPLightBuffer)
    {
    }

    bool LightManager::getClusteredLighting() const
    {
        return mClusteredLighting;
    }

    int LightManager::getMaxLights() const
    {
        return mMaxLights;
    }

    void LightManager::setMaxLights(int value)
    {
        mMaxLights = value;
        for (StateSetPool& pool : mStateSetPools)
            pool = StateSetPool();
    }

    Shader::ShaderManager::DefineMap LightManager::getLightDefines() const
    {
        Shader::ShaderManager::DefineMap defines;

        defines["maxLights"] = std::to_string(getMaxLights());
        defines["lightingMethodClustered"] = mClusteredLighting ? "1" : "0";
        defines["legacyLightList"] = mClusteredLighting ? "0" : "1";
        defines["useGPUShader4"] = std::to_string(mClusteredLighting);
        defines["simpleLighting"] = "0";

        return defines;
    }

    void LightManager::processChangedSettings(
        float lightRadiusMultiplier, float maximumLightDistance, float lightFadeStart)
    {
        updateSettings(lightRadiusMultiplier, maximumLightDistance, lightFadeStart);
    }

    void LightManager::updateMaxLights(int maxLights)
    {
        setMaxLights(maxLights);

        getStateSet()->removeUniform("LightBuffer");
        getStateSet()->addUniform(generateLightBufferUniform());
    }

    void LightManager::setVulkanReach(bool enabled)
    {
        mVulkanReach = enabled;
        mBaseRadiusMultiplier = enabled ? sVulkanLightReach : sDefaultLightRadiusMultiplier;
    }

    void LightManager::updateSettings(float lightRadiusMultiplier, float maximumLightDistance, float lightFadeStart)
    {
        mPointLightRadiusMultiplier = lightRadiusMultiplier * mBaseRadiusMultiplier;
        mPointLightFadeEnd = maximumLightDistance;
        if (mPointLightFadeEnd > 0)
            mPointLightFadeStart = mPointLightFadeEnd * lightFadeStart;
        mCullCallback->reset();
    }

    float LightManager::getClusterFar() const
    {
        if (mPointLightFadeEnd > 0.f)
            return mPointLightFadeEnd;
        const float cell = static_cast<float>(Constants::CellSizeInUnits);
        // Upgraded paged lights reach the view distance without fading.
        return mDistantLightsEnabled && mVulkanReach ? std::max(cell, mDistantLightRange) : cell;
    }

    float LightManager::getDistanceFade(float distance) const
    {
        if (mPointLightFadeEnd <= 0.f)
            return 1.f;
        if (distance >= mPointLightFadeEnd)
            return 0.f;
        const float band = mPointLightFadeEnd - mPointLightFadeStart;
        return band > 0.f ? 1.f - std::clamp((distance - mPointLightFadeStart) / band, 0.f, 1.f) : 1.f;
    }

    void LightManager::enableClustered(bool enabled)
    {
        if (!enabled && !mRequiresClustered)
        {
            initPerObjectUniform(mMaxLights);
        }
        else
        {
            initClustered();
        }
    }

    void LightManager::configureBackend(bool vulkan, bool clustered)
    {
        const osg::GLExtensions* extensions
            = !vulkan && SceneUtil::glExtensionsReady() ? &SceneUtil::getGLExtensions() : nullptr;
        const bool storage = extensions != nullptr && static_cast<int>(extensions->glslLanguageVersion * 100) >= 430;
        mSupportsClustered = vulkan || storage;
        mRequiresClustered = vulkan;
        enableClustered(mSupportsClustered && (clustered || mRequiresClustered));
    }

    void LightManager::initPerObjectUniform(int targetLights)
    {
        mClusteredLighting = false;
        setMaxLights(targetLights);

        getOrCreateStateSet()->addUniform(generateLightBufferUniform());

        mCullCallback->reset();
    }

    void LightManager::initClustered()
    {
        mClusteredLighting = true;
        mCullCallback->reset();
    }

    void LightManager::setLightingMask(size_t mask)
    {
        mLightingMask = mask;
    }

    size_t LightManager::getLightingMask() const
    {
        return mLightingMask;
    }

    LightManager::DistantLight* LightManager::findDistantSlot(LightSource& light)
    {
        if (light.mDistantSlot >= 0 && static_cast<size_t>(light.mDistantSlot) < mDistantLights.size()
            && mDistantLights[light.mDistantSlot].mLightSource == &light)
            return &mDistantLights[light.mDistantSlot];
        if (light.getPagedId() == 0)
            return nullptr;
        const auto found = mDistantIds.find(light.getPagedId());
        if (found == mDistantIds.end())
            return nullptr;
        DistantLight& distant = mDistantLights[found->second];
        distant.mLightSource->mDistantSlot = -1;
        distant.mLightSource = &light;
        light.mDistantSlot = static_cast<int>(found->second);
        return &distant;
    }

    void LightManager::update(size_t frameNum)
    {
        if (mPPLightBuffer)
            mPPLightBuffer->clear(frameNum);

        // Bridges chunk swaps.
        constexpr size_t grace = 4;
        for (std::size_t i = 0; i < mDistantLights.size();)
        {
            if (frameNum > mDistantLights[i].mLastSeen + grace)
            {
                LightSource& dropped = *mDistantLights[i].mLightSource;
                dropped.mDistantSlot = -1;
                if (dropped.getPagedId() != 0)
                    mDistantIds.erase(dropped.getPagedId());
                mDistantLights[i] = std::move(mDistantLights.back());
                mDistantLights.pop_back();
                if (i < mDistantLights.size())
                {
                    LightSource& moved = *mDistantLights[i].mLightSource;
                    moved.mDistantSlot = static_cast<int>(i);
                    if (moved.getPagedId() != 0)
                        mDistantIds[moved.getPagedId()] = i;
                }
            }
            else
                ++i;
        }
        mLights.clear();
        mActiveLightIds.clear();
        mActiveLightIdsDirty = false;
        for (auto& item : mLightsInViewSpace)
        {
            item.second.mBounds.clear();
            item.second.mGrid.mBuilt = false;
            item.second.mFrame = ~size_t{ 0 };
        }
        std::erase_if(mLightsInViewSpace, [](const auto& item) { return !item.first.valid(); });
        mListSlots.clear();
        mListIds.clear();
        std::fill(mListTable.begin(), mListTable.end(), 0u);
        mStateSetPools[frameNum % 2].mUsed = 0;
    }

    void LightManager::addLight(LightSource* lightSource, const osg::Matrixf& worldMat, size_t frameNum)
    {
        osg::BoundingSphere worldBound(osg::Vec3f(), lightSource->getRadius());
        transformBoundingSphere(worldMat, worldBound);
        osg::Vec3f pos = worldMat.getTrans();
        lightSource->getLight(frameNum)->setPosition(osg::Vec4f(pos, 1.f));

        mLights.push_back(LightSourceBound{ lightSource, worldBound, worldMat, false });
        if (mDistantLightsEnabled && lightSource->getPagedId() != 0)
        {
            mActiveLightIds.push_back(lightSource->getPagedId());
            mActiveLightIdsDirty = true;
        }
    }

    void LightManager::addDistantBound(LightSource* lightSource, const osg::BoundingSphere& worldBound, size_t frameNum)
    {
        if (lightSource->mDistantFrame == frameNum)
            return;
        lightSource->mDistantFrame = frameNum;
        mPendingDistant.push_back(LightSourceBound{ lightSource, worldBound, osg::Matrixf(), true });
    }

    void LightManager::collectDistant(size_t frameNum)
    {
        for (const LightSourceBound& pending : mPendingDistant)
        {
            LightSource& light = *pending.mLightSource;
            if (DistantLight* distant = findDistantSlot(light))
            {
                distant->mWorldBound = pending.mWorldBound;
                distant->mLastSeen = frameNum;
            }
            else
            {
                const std::size_t slot = mDistantLights.size();
                light.mDistantSlot = static_cast<int>(slot);
                if (light.getPagedId() != 0)
                    mDistantIds.emplace(light.getPagedId(), slot);
                mDistantLights.push_back(DistantLight{ &light, pending.mWorldBound, frameNum });
            }
        }
        mPendingDistant.clear();
        if (mActiveLightIdsDirty)
        {
            std::sort(mActiveLightIds.begin(), mActiveLightIds.end());
            mActiveLightIdsDirty = false;
        }
    }

    void LightManager::getShadowLights(
        size_t frameNum, const osg::BoundingSphere& region, std::vector<LightSourceBound>& lights)
    {
        collectDistant(frameNum);
        // The frame's first caller clears the masks.
        const bool clear = mShadowMaskFrame != frameNum;
        mShadowMaskFrame = frameNum;
        const auto faded = [&](const osg::BoundingSphere& bound) {
            return getDistanceFade((bound.center() - region.center()).length()) == 0.f;
        };
        lights.clear();
        for (const LightSourceBound& light : mLights)
        {
            if (clear)
                light.mLightSource->setShadowMask(frameNum, 0);
            if (!faded(light.mWorldBound))
                lights.push_back(light);
        }
        if (!mDistantLightsEnabled)
            return;
        const float multiplier = getPointLightRadiusMultiplier();
        for (const DistantLight& distant : mDistantLights)
        {
            LightSource* source = distant.mLightSource;
            // Skipped lights still light the scene.
            if (clear)
                source->setShadowMask(frameNum, 0);
            const float reach = distant.mWorldBound.radius() * multiplier + region.radius();
            if ((distant.mWorldBound.center() - region.center()).length2() > reach * reach
                || faded(distant.mWorldBound))
                continue;
            if (std::binary_search(mActiveLightIds.begin(), mActiveLightIds.end(), source->getPagedId()))
                continue;
            source->getLight(frameNum)->setPosition(osg::Vec4f(distant.mWorldBound.center(), 1.f));
            lights.push_back({ source, distant.mWorldBound, osg::Matrixf(), true });
        }
    }

    void LightManager::setSunlight(std::shared_ptr<Light> sun)
    {
        mSun = std::move(sun);
    }

    const std::shared_ptr<Light>& LightManager::getSunlight() const
    {
        return mSun;
    }

    std::size_t LightManager::LightListHash::operator()(const LightListView& key) const
    {
        std::size_t result = std::hash<const osg::RefMatrix*>{}(key.mViewMatrix);
        for (const LightSourceViewBound* light : key.mLights)
            Misc::hashCombine(result, light->mLightSource->getId());
        return result;
    }

    osg::Matrixf LightManager::makeLightData(
        const LightSourceViewBound& bound, size_t frameNum, const osg::RefMatrix* viewMatrix) const
    {
        auto* light = bound.mLightSource->getLight(frameNum);
        osg::Matrixf data;
        configurePosition(data, light->getPosition() * (*viewMatrix));
        configureAmbient(data, light->getAmbient());
        configureDiffuse(data, light->getDiffuse());
        configureSpecular(data, light->getSpecular());
        configureAttenuation(data, light->getConstantAttenuation(), light->getLinearAttenuation(),
            light->getQuadraticAttenuation(), bound.mLightSource->getRadius() * getPointLightRadiusMultiplier());
        return data;
    }

    // References last until the next insert.
    osg::ref_ptr<osg::StateSet>& LightManager::getLightList(
        const LightList& lightList, const osg::RefMatrix* viewMatrix)
    {
        const LightListView view{ viewMatrix, lightList };
        const std::size_t hash = LightListHash{}(view);
        const auto matches = [&](const LightListSlot& slot) {
            if (slot.mHash != hash || slot.mViewMatrix != viewMatrix || slot.mIdsCount != lightList.size())
                return false;
            for (std::uint32_t i = 0; i < slot.mIdsCount; ++i)
                if (mListIds[slot.mIdsFirst + i] != lightList[i]->mLightSource->getId())
                    return false;
            return true;
        };
        if (!mListTable.empty())
        {
            const std::size_t mask = mListTable.size() - 1;
            for (std::size_t probe = hash & mask;; probe = (probe + 1) & mask)
            {
                const std::uint32_t index = mListTable[probe];
                if (index == 0)
                    break;
                if (matches(mListSlots[index - 1]))
                    return mListSlots[index - 1].mStateSet;
            }
        }
        if (mListTable.empty() || (mListSlots.size() + 1) * 10 >= mListTable.size() * 7)
        {
            mListTable.assign(std::max<std::size_t>(64, mListTable.size() * 2), 0u);
            const std::size_t mask = mListTable.size() - 1;
            for (std::size_t i = 0; i < mListSlots.size(); ++i)
            {
                std::size_t probe = mListSlots[i].mHash & mask;
                while (mListTable[probe] != 0)
                    probe = (probe + 1) & mask;
                mListTable[probe] = static_cast<std::uint32_t>(i + 1);
            }
        }
        LightListSlot slot;
        slot.mViewMatrix = viewMatrix;
        slot.mIdsFirst = static_cast<std::uint32_t>(mListIds.size());
        slot.mIdsCount = static_cast<std::uint32_t>(lightList.size());
        slot.mHash = hash;
        for (const LightSourceViewBound* light : lightList)
            mListIds.push_back(light->mLightSource->getId());
        mListSlots.push_back(std::move(slot));
        const std::size_t mask = mListTable.size() - 1;
        std::size_t probe = hash & mask;
        while (mListTable[probe] != 0)
            probe = (probe + 1) & mask;
        mListTable[probe] = static_cast<std::uint32_t>(mListSlots.size());
        return mListSlots.back().mStateSet;
    }

    osg::ref_ptr<osg::StateSet> LightManager::getLightListStateSet(
        const LightList& lightList, size_t frameNum, const osg::RefMatrix* viewMatrix)
    {
        osg::ref_ptr<osg::StateSet>& stateSet = getLightList(lightList, viewMatrix);
        if (stateSet != nullptr)
            return stateSet;

        // Reuse state sets after two frames.
        StateSetPool& pool = mStateSetPools[frameNum % 2];
        if (pool.mUsed == pool.mStateSets.size())
        {
            PooledStateSet pooled;
            pooled.mStateSet = new osg::StateSet;
            pooled.mData = generateLightBufferUniform();
            pooled.mCount = new osg::Uniform("PointLightCount", 0);
            pooled.mStateSet->addUniform(pooled.mData);
            pooled.mStateSet->addUniform(pooled.mCount);
            pool.mStateSets.push_back(std::move(pooled));
        }
        const PooledStateSet& pooled = pool.mStateSets[pool.mUsed++];
        osg::Uniform& data = *pooled.mData;
        for (std::size_t i = 0; i < lightList.size(); ++i)
            data.setElement(static_cast<unsigned int>(i), makeLightData(*lightList[i], frameNum, viewMatrix));
        pooled.mCount->set(static_cast<int>(lightList.size()));
        stateSet = pooled.mStateSet;

        return stateSet;
    }

    namespace
    {
        std::array<int, 3> gridCell(const LightManager::LightGrid& grid, const osg::Vec3f& point)
        {
            std::array<int, 3> cell;
            for (int axis = 0; axis < 3; ++axis)
            {
                const float value = std::floor((point[axis] - grid.mOrigin[axis]) / grid.mCellSize);
                // The clamp passes NaN through.
                cell[axis] = std::isnan(value)
                    ? 0
                    : static_cast<int>(std::clamp(value, 0.f, static_cast<float>(grid.mSize[axis] - 1)));
            }
            return cell;
        }

        /// Whether the grid's float box holds a light.
        bool placeable(const osg::BoundingSphere& bound)
        {
            if (!bound.valid())
                return false;
            for (int axis = 0; axis < 3; ++axis)
                if (!std::isfinite(bound.center()[axis] - bound.radius())
                    || !std::isfinite(bound.center()[axis] + bound.radius()))
                    return false;
            return true;
        }

        template <class F>
        void forEachCell(const LightManager::LightGrid& grid, const osg::BoundingSphere& bound, F&& f)
        {
            const osg::Vec3f radius(bound.radius(), bound.radius(), bound.radius());
            const std::array<int, 3> lo = gridCell(grid, bound.center() - radius);
            const std::array<int, 3> hi = gridCell(grid, bound.center() + radius);
            for (int z = lo[2]; z <= hi[2]; ++z)
                for (int y = lo[1]; y <= hi[1]; ++y)
                    for (int x = lo[0]; x <= hi[0]; ++x)
                        f((static_cast<std::size_t>(z) * grid.mSize[1] + y) * grid.mSize[0] + x);
        }

        void buildLightGrid(
            LightManager::LightGrid& grid, const std::vector<LightManager::LightSourceViewBound>& bounds)
        {
            constexpr int maxCells = 32;
            grid.mBuilt = true;
            grid.mCellStart.clear();
            grid.mEntries.clear();
            grid.mMark.assign(bounds.size(), 0);
            grid.mStamp = 0;
            if (bounds.empty())
                return;
            osg::BoundingBox box;
            float cellSize = 1.f;
            // Lights past the float range stay off the grid.
            for (const LightManager::LightSourceViewBound& light : bounds)
                if (placeable(light.mViewBound))
                {
                    box.expandBy(light.mViewBound);
                    cellSize = std::max(cellSize, light.mViewBound.radius());
                }
            if (!box.valid())
                return;
            // A float extent can overflow.
            std::array<double, 3> extent;
            for (int axis = 0; axis < 3; ++axis)
            {
                extent[axis] = static_cast<double>(box._max[axis]) - box._min[axis];
                cellSize = std::max(cellSize, static_cast<float>(extent[axis] / maxCells));
            }
            grid.mOrigin = box._min;
            grid.mCellSize = cellSize;
            std::size_t cells = 1;
            for (int axis = 0; axis < 3; ++axis)
            {
                grid.mSize[axis] = std::clamp(static_cast<int>(extent[axis] / cellSize) + 1, 1, maxCells);
                cells *= grid.mSize[axis];
            }
            grid.mCellStart.assign(cells + 1, 0);
            for (const LightManager::LightSourceViewBound& light : bounds)
                if (placeable(light.mViewBound))
                    forEachCell(grid, light.mViewBound, [&](std::size_t cell) { ++grid.mCellStart[cell + 1]; });
            for (std::size_t cell = 0; cell < cells; ++cell)
                grid.mCellStart[cell + 1] += grid.mCellStart[cell];
            grid.mEntries.resize(grid.mCellStart[cells]);
            std::vector<std::uint32_t> fill(grid.mCellStart.begin(), grid.mCellStart.end() - 1);
            for (std::uint32_t index = 0; index < bounds.size(); ++index)
                if (placeable(bounds[index].mViewBound))
                    forEachCell(
                        grid, bounds[index].mViewBound, [&](std::size_t cell) { grid.mEntries[fill[cell]++] = index; });
        }
    }

    void LightManager::getLightsIntersecting(osgUtil::CullVisitor* cv, const osg::RefMatrix* viewMatrix,
        size_t frameNum, const osg::BoundingSphere& viewBound, LightList& out)
    {
        out.clear();
        if (!viewBound.valid())
            return;
        ViewLights& view = getViewLights(cv, viewMatrix, frameNum);
        const std::vector<LightSourceViewBound>& bounds = view.mBounds;
        LightGrid& grid = view.mGrid;
        if (!grid.mBuilt)
            buildLightGrid(grid, bounds);
        if (grid.mCellStart.empty())
            return;
        for (int axis = 0; axis < 3; ++axis)
        {
            const float extent = grid.mSize[axis] * grid.mCellSize;
            if (viewBound.center()[axis] + viewBound.radius() < grid.mOrigin[axis]
                || viewBound.center()[axis] - viewBound.radius() > grid.mOrigin[axis] + extent)
                return;
        }
        if (++grid.mStamp == 0)
        {
            std::fill(grid.mMark.begin(), grid.mMark.end(), 0);
            grid.mStamp = 1;
        }
        thread_local std::vector<std::uint32_t> found;
        found.clear();
        forEachCell(grid, viewBound, [&](std::size_t cell) {
            for (std::uint32_t entry = grid.mCellStart[cell]; entry < grid.mCellStart[cell + 1]; ++entry)
            {
                const std::uint32_t index = grid.mEntries[entry];
                if (grid.mMark[index] == grid.mStamp)
                    continue;
                grid.mMark[index] = grid.mStamp;
                if (bounds[index].mViewBound.intersects(viewBound))
                    found.push_back(index);
            }
        });
        std::sort(found.begin(), found.end());
        for (const std::uint32_t index : found)
            out.push_back(&bounds[index]);
    }

    void LightManager::limitLightList(
        const osg::BoundingSphere& viewBound, const std::set<LightSource*>* ignored, LightList& list) const
    {
        if (ignored != nullptr && !ignored->empty())
            std::erase_if(
                list, [&](const LightSourceViewBound* light) { return ignored->contains(light->mLightSource); });

        const std::size_t maxLights = static_cast<std::size_t>(mMaxLights);
        if (list.size() <= maxLights)
            return;

        // Sort by proximity to object: prefer closer lights with larger radius
        std::sort(list.begin(), list.end(), [&](const LightSourceViewBound* left, const LightSourceViewBound* right) {
            const float leftDist = (viewBound.center() - left->mViewBound.center()).length2();
            const float rightDist = (viewBound.center() - right->mViewBound.center()).length2();
            // A tricky way to compare normalized distance. This avoids division by near zero
            return left->mViewBound.radius() * rightDist > right->mViewBound.radius() * leftDist;
        });

        list.resize(maxLights);
    }

    const std::vector<LightManager::LightSourceViewBound>& LightManager::getLightsInViewSpace(
        osgUtil::CullVisitor* cv, const osg::RefMatrix* viewMatrix, size_t frameNum)
    {
        return getViewLights(cv, viewMatrix, frameNum).mBounds;
    }

    LightManager::ViewLights& LightManager::getViewLights(
        osgUtil::CullVisitor* cv, const osg::RefMatrix* viewMatrix, size_t frameNum)
    {
        osg::Camera* camera = cv->getCurrentCamera();

        osg::observer_ptr<osg::Camera> camPtr(camera);
        auto it = mLightsInViewSpace.try_emplace(camPtr).first;
        ViewLights& view = it->second;
        if (view.mFrame != frameNum)
        {
            collectDistant(frameNum);
            view.mFrame = frameNum;
            // A screenshot frame culls before the update clears these.
            view.mBounds.clear();
            view.mGrid.mBuilt = false;
            std::vector<LightSourceViewBound>& lights = view.mBounds;
            const osg::Matrixf viewMatrixf(*viewMatrix);
            osg::BoundingSphere viewScaleBound(osg::Vec3f(), 1.f);
            transformBoundingSphere(viewMatrixf, viewScaleBound);
            const float viewScale = viewScaleBound.radius();
            // Only the scene camera sizes a light.
            const float pixelScale = getDistantPixelScale();

            const auto addLight = [&](const LightSourceBound& light) {
                const float multiplier = getLightRadiusMultiplier(*light.mLightSource);
                const float radius = light.mLightSource->getRadius() * multiplier;
                osg::BoundingSphere viewBound;
                if (light.mDistant)
                {
                    viewBound = light.mWorldBound;
                    viewBound.radius() *= multiplier;
                    viewBound.center() = viewBound.center() * viewMatrixf;
                    viewBound.radius() *= viewScale;
                }
                else
                {
                    // Classic bounds match upstream bit for bit.
                    const osg::Matrixf worldViewMat = light.mWorldMatrix * (*viewMatrix);
                    viewBound = osg::BoundingSphere(osg::Vec3f(), radius);
                    transformBoundingSphere(worldViewMat, viewBound);
                }

                if (mClusteredLighting && mDistantLightsEnabled)
                {
                    const float distance = viewBound.center().length();
                    const float pixels = radius * pixelScale / std::max(distance, 1.f);
                    const float distanceFade = getDistanceFade(distance);
                    if (pixels < sDistantLightPixels || distanceFade == 0.f)
                        return;
                    if (light.mLightSource->getLastAppliedFrame() != frameNum)
                    {
                        float fade = std::min(pixels / sDistantLightPixels - 1.f, 1.f);
                        fade = fade * fade * (3.f - 2.f * fade) * distanceFade;
                        auto* osgLight = light.mLightSource->getLight(frameNum);
                        if (light.mLightSource->getDistant())
                        {
                            // Nothing resets these; set, never scale.
                            osgLight->setDiffuse(light.mLightSource->mDistantDiffuse * fade);
                            osgLight->setSpecular(light.mLightSource->mDistantSpecular * fade);
                        }
                        else
                        {
                            osgLight->setDiffuse(osgLight->getDiffuse() * fade);
                            osgLight->setSpecular(osgLight->getSpecular() * fade);
                        }
                        light.mLightSource->setLastAppliedFrame(frameNum);
                    }
                }
                else if (light.mLightSource->getLastAppliedFrame() != frameNum && mPointLightFadeEnd != 0.f)
                {
                    const float fadeDelta = mPointLightFadeEnd - mPointLightFadeStart;
                    const float viewDelta = viewBound.center().length() - mPointLightFadeStart;
                    float fade = 1 - std::clamp(viewDelta / fadeDelta, 0.f, 1.f);
                    if (fade == 0.f)
                        return;

                    auto* osgLight = light.mLightSource->getLight(frameNum);
                    osgLight->setDiffuse(osgLight->getDiffuse() * fade);
                    osgLight->setSpecular(osgLight->getSpecular() * fade);
                    light.mLightSource->setLastAppliedFrame(frameNum);
                }

                LightSourceViewBound l;
                l.mLightSource = light.mLightSource;
                l.mViewBound = viewBound;
                lights.push_back(l);
            };
            for (const LightSourceBound& light : mLights)
                addLight(light);
            if (mDistantLightsEnabled)
            {
                for (const DistantLight& distant : mDistantLights)
                {
                    if (std::binary_search(
                            mActiveLightIds.begin(), mActiveLightIds.end(), distant.mLightSource->getPagedId()))
                        continue;
                    distant.mLightSource->getLight(frameNum)->setPosition(
                        osg::Vec4f(distant.mWorldBound.center(), 1.f));
                    addLight(LightSourceBound{ distant.mLightSource, distant.mWorldBound, osg::Matrixf(), true });
                }
            }

            const bool fillPPBuffer = mPPLightBuffer && it->first->getName() == Constants::SceneCamera;

            if (mClusteredLighting || fillPPBuffer)
            {
                auto sorter = [](const LightManager::LightSourceViewBound& left,
                                  const LightManager::LightSourceViewBound& right) {
                    return left.mViewBound.center().length2() - left.mViewBound.radius2()
                        < right.mViewBound.center().length2() - right.mViewBound.radius2();
                };

                std::sort(lights.begin(), lights.end(), sorter);

                osg::CullingSet& cullingSet = cv->getModelViewCullingStack().front();
                for (auto& bound : lights)
                {
                    const auto* light = bound.mLightSource->getLight(frameNum);
                    const float radius
                        = bound.mLightSource->getRadius() * getLightRadiusMultiplier(*bound.mLightSource);
                    osg::BoundingSphere frustumBound = bound.mViewBound;
                    frustumBound.radius() = radius * 2.f;

                    bound.mCulled = cullingSet.isCulled(frustumBound);

                    if (bound.mCulled || bound.mLightSource->getEmpty() || light->getDiffuse().x() < 0.f)
                        continue;

                    if (fillPPBuffer)
                        getPPLightsBuffer()->setLight(frameNum, light, radius);
                }
            }
        }

        return view;
    }

    osg::ref_ptr<osg::Uniform> LightManager::generateLightBufferUniform()
    {
        osg::ref_ptr<osg::Uniform> uniform = new osg::Uniform(osg::Uniform::FLOAT_MAT4, "LightBuffer", getMaxLights());

        return uniform;
    }

    void LightManager::setCollectPPLights(bool enabled)
    {
        if (enabled)
            mPPLightBuffer = std::make_shared<PPLightBuffer>();
        else
            mPPLightBuffer = nullptr;
    }

    LightSource::LightSource()
        : mRadius(0.f)
        , mActorFade(1.f)
        , mLastAppliedFrame(0)
    {
        setUpdateCallback(new CollectLightCallback);
        mId = sLightId++;
    }

    void LightSource::setDistant(bool distant)
    {
        mDistant = distant;
        if (!distant)
            return;
        // Paging registers it without flicker.
        setUpdateCallback(nullptr);
        setInitialBound(osg::BoundingSphere(osg::Vec3f(), mRadius * 2.f));
        mDistantDiffuse = mLight[0].getDiffuse();
        mDistantSpecular = mLight[0].getSpecular();
    }

    LightSource::LightSource(const LightSource& copy, const osg::CopyOp& copyop)
        : osg::Node(copy, copyop)
        , mLight(copy.mLight)
        , mRadius(copy.mRadius)
        , mActorFade(copy.mActorFade)
        , mLastAppliedFrame(copy.mLastAppliedFrame)
        , mCarried(copy.mCarried)
        , mProjectile(copy.mProjectile)
        , mFirstPerson(copy.mFirstPerson)
        , mNegative(copy.mNegative)
        , mDistant(copy.mDistant)
        , mPagedId(copy.mPagedId)
        , mDistantDiffuse(copy.mDistantDiffuse)
        , mDistantSpecular(copy.mDistantSpecular)
        , mFixture(copy.mFixture)
        , mFixtureSpan(copy.mFixtureSpan)
    {
        mId = sLightId++;
    }

    void LightListCallback::operator()(osg::Node* node, osgUtil::CullVisitor* cv)
    {
        bool pushedState = pushLightState(node, cv);
        traverse(node, cv);
        if (pushedState)
            cv->popStateSet();
    }

    bool LightListCallback::pushLightState(osg::Node* node, osgUtil::CullVisitor* cv)
    {
        if (!mLightManager)
        {
            mLightManager = findLightManager(cv->getNodePath());
            if (!mLightManager)
                return false;
        }

        // This cull callback SHOULD REALLY NOT EXIST when clustered shading is active!
        if (mLightManager->getClusteredLighting())
            return false;

        if (!(cv->getTraversalMask() & mLightManager->getLightingMask()))
            return false;

        // Possible optimizations:
        // - organize lights in a quad tree

        // Don't use Camera::getViewMatrix, that one might be relative to another camera!
        const osg::RefMatrix* viewMatrix = cv->getCurrentRenderStage()->getInitialViewMatrix();

        // Update light list if necessary
        // This makes sure we don't update it more than once per frame when rendering with multiple cameras
        if (mLastFrameNumber != cv->getTraversalNumber())
        {
            mLastFrameNumber = cv->getTraversalNumber();

            // Get the node bounds in view space
            // NB: do not node->getBound() * modelView, that would apply the node's transformation twice
            osg::BoundingSphere nodeBound;
            const osg::Transform* transform = node->asTransform();
            if (transform)
            {
                for (unsigned int i = 0; i < transform->getNumChildren(); ++i)
                    nodeBound.expandBy(transform->getChild(i)->getBound());
            }
            else
                nodeBound = node->getBound();

            transformBoundingSphere(*cv->getModelViewMatrix(), nodeBound);

            mLightManager->getLightsIntersecting(cv, viewMatrix, mLastFrameNumber, nodeBound, mLightList);
            mLightManager->limitLightList(nodeBound, &mIgnoredLightSources, mLightList);
        }

        if (!mLightList.empty())
        {
            cv->pushStateSet(mLightManager->getLightListStateSet(mLightList, mLastFrameNumber, viewMatrix));
            return true;
        }
        return false;
    }
}
