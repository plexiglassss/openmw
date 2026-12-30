#include "occlusionculling.hpp"

#include <osg/BoundingBox>
#include <osg/BoundingSphere>
#include <osg/Camera>
#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Program>
#include <osg/Shader>
#include <osg/Uniform>
#include <osg/UserDataContainer>
#include <osg/Viewport>
#include <osgUtil/CullVisitor>

#include <algorithm>
#include <cmath>
#include <components/debug/debuglog.hpp>
#include <components/misc/constants.hpp>
#include <components/sceneutil/occlusionculling.hpp>
#include <components/sceneutil/occlusionplanes.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/settings/values.hpp>
#include <components/terrain/terrainoccluder.hpp>
#include <sstream>

#include "daynightcallback.hpp"
#include "objectpaging.hpp"
#include "objects.hpp"
#include "vismask.hpp"

namespace MWRender
{
    namespace
    {
        osg::ref_ptr<osg::Viewport> makeDebugInsetViewport(
            const osg::Viewport* sceneViewport, unsigned int imageWidth, unsigned int imageHeight)
        {
            if (!sceneViewport || sceneViewport->width() <= 0. || sceneViewport->height() <= 0. || imageWidth == 0
                || imageHeight == 0)
                return nullptr;

            constexpr float maxInsetWidth = 800.f;
            constexpr float viewportFraction = 0.4f;
            const float imageAspect = static_cast<float>(imageWidth) / static_cast<float>(imageHeight);
            const float displayWidth
                = std::min({ maxInsetWidth, static_cast<float>(sceneViewport->width()) * viewportFraction,
                    static_cast<float>(sceneViewport->height()) * viewportFraction * imageAspect });
            const float displayHeight = displayWidth / imageAspect;
            if (displayWidth < 1.f || displayHeight < 1.f)
                return nullptr;

            return new osg::Viewport(static_cast<int>(sceneViewport->x()), static_cast<int>(sceneViewport->y()),
                static_cast<int>(displayWidth), static_cast<int>(displayHeight));
        }
    }

    void EarlyPlaneCollector::begin(osgUtil::CullVisitor& cv)
    {
        mVisitor = &cv;
        mCullingSet = cv.getCurrentCullingSet();
        mCandidates.clear();
    }

    bool EarlyPlaneCollector::validMask(const osg::Node& node) const
    {
        return mVisitor->validNodeMask(node);
    }

    bool EarlyPlaneCollector::inView(const osg::Node& node, const osg::Vec3f& offset)
    {
        if (!validMask(node))
            return false;
        osg::BoundingSphere bound = node.getBound();
        bound.center() += offset;
        return boundInView(bound);
    }

    bool EarlyPlaneCollector::boundInView(const osg::BoundingSphere& bound)
    {
        return bound.valid() && std::isfinite(bound.radius()) && std::isfinite(bound.center().x())
            && std::isfinite(bound.center().y()) && std::isfinite(bound.center().z()) && !mCullingSet.isCulled(bound);
    }

    double EarlyPlaneCollector::score(const SceneUtil::OcclusionPlaneSet& planes, const osg::Quat& attitude,
        const osg::Vec3f& worldCenter, double scale) const
    {
        const osg::Vec3d towardEye
            = attitude.inverse() * (osg::Vec3d(mVisitor->getEyePoint()) - osg::Vec3d(worldCenter));
        const double spread = double(worldCenter * mCullingSet.getPixelSizeVector());
        const double area = planes.directionalArea(towardEye);
        // The floor still allows a useful patch from a direction between the coarse bins.
        return std::max(1., area) * scale * scale / std::max(1e-8, spread * spread);
    }

    void EarlyPlaneCollector::add(const osg::Group& group, const SceneUtil::PositionAttitudeTransform& source,
        const SceneUtil::OcclusionPlaneSet& planes, const osg::Node* pageWrapper, const osg::Vec3f& offset)
    {
        if (source.getNumParents() != 1 || source.getParent(0) != &group
            || source.getReferenceFrame() != osg::Transform::RELATIVE_RF || source.getCullCallback()
            || source.getUpdateCallback() || (pageWrapper && source.getNumChildrenRequiringUpdateTraversal() != 0)
            || !inView(source, offset))
            return;

        const osg::Vec3d scale(source.getScale());
        if (!std::isfinite(scale.x()) || !std::isfinite(scale.y()) || !std::isfinite(scale.z()) || scale.x() <= 0.
            || scale.y() <= 0. || scale.z() <= 0.)
            return;
        const double candidateScore = score(planes, source.getAttitude(), source.getBound().center() + offset,
            std::max({ scale.x(), scale.y(), scale.z() }));
        if (std::isfinite(candidateScore))
            mCandidates.push_back({ &group, &source, nullptr, static_cast<const osg::Node*>(&source), &planes,
                pageWrapper, offset, candidateScore });
    }

    void EarlyPlaneCollector::addMerged(const osg::Group& group, const MergedPlaneInstance& source,
        const SceneUtil::OcclusionPlaneSet& planes, const osg::Node* pageWrapper, const osg::Vec3f& offset)
    {
        // The merged geometry is drawn exactly when its chunk is, which the caller has checked.
        osg::BoundingSphere bound = source.mBound;
        bound.center() += offset;
        if (!boundInView(bound) || !std::isfinite(source.mScale) || source.mScale <= 0.f)
            return;
        // Same score as add(), so merged and unmerged instances compete on equal terms.
        const double candidateScore = score(planes, source.mAttitude, bound.center(), source.mScale);
        if (std::isfinite(candidateScore))
            mCandidates.push_back({ &group, nullptr, &source, &source, &planes, pageWrapper, offset, candidateScore });
    }

    bool EarlyPlaneCollector::hasOnlyDayNightUpdates(const osg::Node& source, bool& cached)
    {
        cached = false;
        const osg::FrameStamp* frameStamp = mVisitor ? mVisitor->getFrameStamp() : nullptr;
        if (!frameStamp)
            return hasOnlyDayNightOcclusionUpdates(source);

        // Bounds how long an in-place change the count does not reveal could go unnoticed.
        constexpr unsigned int revalidateFrames = 60;
        constexpr unsigned int sweepFrames = 600;
        const unsigned int frame = frameStamp->getFrameNumber();
        if (frame - mDayNightSweepFrame >= sweepFrames)
        {
            mDayNightSweepFrame = frame;
            for (auto it = mDayNightChecks.begin(); it != mDayNightChecks.end();)
            {
                if (!it->second.mNode.valid() || frame - it->second.mUsedFrame >= sweepFrames)
                    it = mDayNightChecks.erase(it);
                else
                    ++it;
            }
        }

        const unsigned int updateChildren = source.getNumChildrenRequiringUpdateTraversal();
        DayNightCheck& check = mDayNightChecks[&source];
        // An expired observer means this address now belongs to a different node.
        if (check.mNode.get() == &source && check.mNode.valid() && check.mUpdateChildren == updateChildren
            && frame - check.mCheckedFrame < revalidateFrames)
        {
            check.mUsedFrame = frame;
            cached = true;
            return check.mSafe;
        }
        check.mNode = &source;
        check.mUpdateChildren = updateChildren;
        check.mCheckedFrame = frame;
        check.mUsedFrame = frame;
        check.mSafe = hasOnlyDayNightOcclusionUpdates(source);
        return check.mSafe;
    }

    void EarlyPlaneCollector::seed(SceneUtil::OcclusionCuller& culler, SceneUtil::PlaneOccluderSource source)
    {
        const bool timingSample = culler.isTimingEnabled();
        const auto sortStart = SceneUtil::startOcclusionTimer(timingSample);
        constexpr std::size_t maxShortlist = 128;
        auto& stats = culler.getEarlyPlaneStats(source);
        stats.mCandidates = static_cast<unsigned int>(mCandidates.size());
        const auto count = std::min(maxShortlist, mCandidates.size());
        stats.mShortlisted = static_cast<unsigned int>(count);
        const auto end = mCandidates.begin() + count;
        unsigned int dayNightAccepted = 0;
        unsigned int dayNightRejected = 0;
        unsigned int dayNightCached = 0;
        std::partial_sort(mCandidates.begin(), end, mCandidates.end(),
            [](const Candidate& a, const Candidate& b) { return a.mScore > b.mScore; });
        if (timingSample)
            stats.mSelectionNanoseconds += SceneUtil::elapsedNanoseconds(sortStart);

        for (auto it = mCandidates.begin(); it != end && culler.canRasterizeEarlyPlanes(source); ++it)
        {
            const Candidate& candidate = *it;
            if (culler.isEarlyPlaneOwner(candidate.mGroup, candidate.mKey, candidate.mPageWrapper))
                continue;
            if (candidate.mMerged)
            {
                const osg::Matrixd localToWorld
                    = candidate.mMerged->mLocalToChunk * osg::Matrixd::translate(candidate.mOffset);
                if (culler.rasterizePlaneOccluders(*candidate.mPlanes, localToWorld, source, true))
                {
                    culler.recordEarlyPlaneOwner(candidate.mGroup, candidate.mKey, candidate.mPageWrapper);
                    if (culler.supplementalMeshesEnabled())
                        culler.rasterizeSupplementalMesh(*candidate.mPlanes, localToWorld, source);
                }
                continue;
            }
            if (source == SceneUtil::PlaneOccluderSource::LiveStatic
                && candidate.mSource->getNumChildrenRequiringUpdateTraversal() != 0)
            {
                const auto start = SceneUtil::startOcclusionTimer(timingSample);
                bool cached = false;
                const bool safe = hasOnlyDayNightUpdates(*candidate.mSource, cached);
                if (timingSample)
                {
                    if (cached)
                        ++dayNightCached;
                    stats.mSelectionNanoseconds += SceneUtil::elapsedNanoseconds(start);
                    if (safe)
                        ++dayNightAccepted;
                    else
                        ++dayNightRejected;
                }
                if (!safe)
                    continue;
            }
            osg::Matrixd localToWorld = osg::Matrixd::translate(candidate.mOffset);
            if (candidate.mSource->computeLocalToWorldMatrix(localToWorld, nullptr)
                && culler.rasterizePlaneOccluders(*candidate.mPlanes, localToWorld, source, true))
            {
                // A source that submitted coverage belongs to the early pass for this frame.
                // If its budget stopped partway through the mesh, omit the remaining planes.
                culler.recordEarlyPlaneOwner(candidate.mGroup, candidate.mKey, candidate.mPageWrapper);
                if (culler.supplementalMeshesEnabled())
                    culler.rasterizeSupplementalMesh(*candidate.mPlanes, localToWorld, source);
            }
        }
        if (timingSample && source == SceneUtil::PlaneOccluderSource::LiveStatic)
            Log(Debug::Info) << "OcclusionDiagnostics: early-live-descendant-update-accepted/rejected="
                             << dayNightAccepted << "/" << dayNightRejected << " cached=" << dayNightCached;
        mCandidates.clear();
        mVisitor = nullptr;
    }

    SceneOcclusionCallback::SceneOcclusionCallback(SceneUtil::OcclusionCuller* culler,
        Terrain::TerrainOccluder* occluder, int radiusCells, bool enableTerrainOccluder, bool enableDebugOverlay,
        bool enableDiagnostics, const Objects* earlyPlaneObjects, bool mayPagePlanes, bool shadowCasterCulling)
        : mCuller(culler)
        , mTerrainOccluder(occluder)
        , mRadiusCells(radiusCells)
        , mEnableTerrainOccluder(enableTerrainOccluder)
        , mEnableDebugOverlay(enableDebugOverlay)
        , mEnableDiagnostics(enableDiagnostics)
        , mShadowCasterCulling(shadowCasterCulling)
        , mEarlyPlaneObjects(earlyPlaneObjects)
        , mMayPagePlanes(mayPagePlanes)
    {
        // The culler asks only during a shadow pass, which follows endFrame() in the same frame: any terrain
        // worker job has been merged and the occluder is this thread's again.
        if (mCuller && mTerrainOccluder && (enableDiagnostics || shadowCasterCulling))
        {
            Terrain::TerrainOccluder* terrain = mTerrainOccluder;
            mCuller->setShadowFloorQuery([terrain](float minX, float minY, float maxX, float maxY, float& floor) {
                return terrain->getMinHeight(minX, minY, maxX, maxY, floor);
            });
        }
    }

    void SceneOcclusionCallback::setupDebugOverlay()
    {
        unsigned int w, h;
        mCuller->getResolution(w, h);
        if (w == 0 || h == 0)
            return;

        mDepthPixels.resize(w * h);

        // Create image to hold depth data (luminance float -> converted to RGBA)
        mDebugImage = new osg::Image;
        mDebugImage->allocateImage(w, h, 1, GL_LUMINANCE, GL_FLOAT);

        // Create texture from image
        mDebugTexture = new osg::Texture2D(mDebugImage);
        mDebugTexture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST);
        mDebugTexture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);
        mDebugTexture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        mDebugTexture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        mDebugTexture->setResizeNonPowerOfTwoHint(false);

        // Create POST_RENDER camera in corner of screen
        mDebugCamera = new osg::Camera;
        mDebugCamera->setName("OcclusionDebugCamera");
        mDebugCamera->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
        mDebugCamera->setRenderOrder(osg::Camera::POST_RENDER, 100);
        mDebugCamera->setAllowEventFocus(false);
        mDebugCamera->setClearMask(0);
        mDebugCamera->setProjectionMatrix(osg::Matrix::ortho2D(0, 1, 0, 1));
        mDebugCamera->setViewMatrix(osg::Matrix::identity());
        mDebugCamera->getOrCreateStateSet()->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF);
        mDebugCamera->getOrCreateStateSet()->setMode(GL_LIGHTING, osg::StateAttribute::OFF);
        mDebugCamera->getOrCreateStateSet()->setMode(GL_BLEND, osg::StateAttribute::OFF);
        mDebugCamera->setCullingActive(false);

        // Create textured quad
        osg::ref_ptr<osg::Geometry> quad
            = osg::createTexturedQuadGeometry(osg::Vec3(0, 0, 0), osg::Vec3(1, 0, 0), osg::Vec3(0, 1, 0));
        quad->setCullingActive(false);

        // Give the diagnostic quad its own minimal shader. Without this, the scene's active
        // shader can be inherited and the inset may show scene content instead of the MOC image.
        osg::ref_ptr<osg::Program> displayProgram = new osg::Program;
        displayProgram->addShader(new osg::Shader(osg::Shader::VERTEX,
            "varying vec2 debugUv; void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex; "
            "debugUv = gl_MultiTexCoord0.xy; }"));
        displayProgram->addShader(new osg::Shader(osg::Shader::FRAGMENT,
            "uniform sampler2D debugTexture; varying vec2 debugUv; "
            "void main() { float d = texture2D(debugTexture, debugUv).r; gl_FragColor = vec4(d, d, d, 1.0); }"));

        osg::StateSet* ss = quad->getOrCreateStateSet();
        ss->setTextureAttributeAndModes(0, mDebugTexture, osg::StateAttribute::ON);
        ss->setAttributeAndModes(displayProgram, osg::StateAttribute::ON);
        ss->addUniform(new osg::Uniform("debugTexture", 0));

        mDebugCamera->addChild(quad);
    }

    void SceneOcclusionCallback::updateDebugOverlay(osgUtil::CullVisitor* cv)
    {
        if (!mDebugCamera)
            return;

        unsigned int w, h;
        mCuller->getResolution(w, h);

        const osg::Camera* sceneCamera = cv->getCurrentCamera();
        osg::ref_ptr<osg::Viewport> insetViewport
            = makeDebugInsetViewport(sceneCamera ? sceneCamera->getViewport() : nullptr, w, h);
        mDebugCamera->setViewport(insetViewport);
        if (!insetViewport)
            return;

        // Read depth buffer from MOC
        mCuller->computePixelDepthBuffer(mDepthPixels.data());

        // Copy to image (normalize: MOC stores 1/w, so closer = larger values)
        float* imageData = reinterpret_cast<float*>(mDebugImage->data());
        for (unsigned int i = 0; i < w * h; ++i)
        {
            float d = mDepthPixels[i];
            // MOC depth is 1/w (reciprocal clip-space w). 0 = far/empty, larger = closer.
            // Clamp and invert for visualization: dark = far, bright = near
            imageData[i] = std::min(d * 50.0f, 1.0f);
        }
        mDebugImage->dirty();

        // Inject debug camera into the cull visitor so it gets rendered
        unsigned int traversalMask = cv->getTraversalMask();
        cv->setTraversalMask(0xffffffff);
        mDebugCamera->accept(*cv);
        cv->setTraversalMask(traversalMask);
    }

    void SceneOcclusionCallback::operator()(osg::Node* node, osgUtil::CullVisitor* cv)
    {
        // Only run occlusion for the main scene camera.
        // Skip shadow cameras, water reflection, and any other cameras.
        osg::Camera* cam = cv->getCurrentCamera();
        if (!cam || cam->getName() != Constants::SceneCamera)
        {
            // Shadow caster tests. MWShadowTechnique culls each shadow map through a camera named
            // "ShadowCamera" right after the main view, in the same frame; the culler accepts the pass only then.
            // Only the main view reaches the shadowed scene: water, local map and preview cameras render below it.
            if ((mEnableDiagnostics || mShadowCasterCulling) && cam && cam->getName() == "ShadowCamera")
            {
                osg::Vec3d eye, center, up;
                cam->getViewMatrixAsLookAt(eye, center, up);
                osg::Vec3f direction = center - eye;
                direction.normalize();
                if (mCuller->beginShadowPass(direction))
                {
                    const auto start = SceneUtil::startOcclusionTimer(mCuller->shadowSampling());
                    traverse(node, cv);
                    mCuller->endShadowPass(SceneUtil::elapsedNanoseconds(start));
                    return;
                }
            }
            traverse(node, cv);
            return;
        }

        const osg::FrameStamp* frameStamp = cv->getFrameStamp();
        if (!frameStamp)
        {
            if (mEnableDiagnostics && !mHasReportedUnavailable)
            {
                Log(Debug::Warning) << "OcclusionDiagnostics: main scene camera reached without a frame stamp";
                mHasReportedUnavailable = true;
            }
            mCuller->endFrame();
            traverse(node, cv);
            return;
        }

        const unsigned int frameNumber = frameStamp->getFrameNumber();
        if (mHasProcessedFrame && frameNumber == mLastFrameNumber)
        {
            traverse(node, cv);
            return;
        }
        mHasProcessedFrame = true;
        mLastFrameNumber = frameNumber;
        // The previous frame's shadow passes are over; keep their counts for the next summary.
        mCuller->archiveShadowMeasure();
        // The ground rule ends each shadow at the terrain beneath it, which holds only while terrain casts
        // shadows. Both shadow settings can change in game, so they are checked every frame.
        mCuller->setShadowCasterCullingEnabled(
            mShadowCasterCulling && Settings::shadows().mEnableShadows && Settings::shadows().mTerrainShadows);

        // Never reuse a previous camera or cell's occlusion buffer.
        mCuller->endFrame();

        // Skip if no terrain data (interiors)
        if (!mTerrainOccluder->hasTerrainData())
        {
            if (mEnableDiagnostics && !mHasReportedNoTerrain)
            {
                Log(Debug::Info) << "OcclusionDiagnostics: main camera reached, MOC inactive (no terrain data)";
                mHasReportedNoTerrain = true;
            }
            traverse(node, cv);
            return;
        }

        const bool timingSample
            = mEnableDiagnostics && (!mHasReportedFrameSummary || (mDiagnosticFrameCount + 1) % 300 == 0);
        mCuller->setTimingEnabled(timingSample);

        // Begin occlusion frame with camera matrices
        mCuller->beginFrame(cam->getViewMatrix(), cam->getProjectionMatrix(), cv);
        if (!mCuller->isFrameActive())
        {
            if (mEnableDiagnostics && !mHasReportedUnavailable)
            {
                Log(Debug::Warning)
                    << "OcclusionDiagnostics: main camera reached, MOC not active (wireframe or no buffer)";
                mHasReportedUnavailable = true;
            }
            traverse(node, cv);
            return;
        }

        if (mEnableDiagnostics && !mHasReportedActivation)
        {
            Log(Debug::Info) << "OcclusionDiagnostics: MOC active in main-camera traversal frame=" << frameNumber
                             << " terrain=" << (mEnableTerrainOccluder ? "on" : "off")
                             << " early-planes=" << (mEarlyPlaneObjects ? "on" : "off")
                             << " supplemental-meshes=" << (mCuller->supplementalMeshesEnabled() ? "on" : "off")
                             << " paged-chunks=" << (mCuller->pagedChunkTestsEnabled() ? "on" : "off")
                             << " moc-near-clip-policy=" << (mCuller->usesCameraNearClip() ? "camera" : "legacy");
            mHasReportedActivation = true;
        }
        mTerrainBuildNanoseconds = 0;

        // Build and rasterize terrain occluder mesh
        // One cell per frame keeps a border crossing from fetching a whole row of land data at once.
        constexpr unsigned int maxNewTerrainCellsPerFrame = 1;
        bool asyncTerrain = false;
        if (mEnableTerrainOccluder && mCuller->asyncTerrainEnabled())
        {
            // The terrain occluder belongs to the worker until the culler merges the job; this thread reads it
            // again only after endFrame() below.
            Terrain::TerrainOccluder* occluder = mTerrainOccluder;
            const osg::Vec3f eye = cv->getEyePoint();
            const int radius = mRadiusCells;
            asyncTerrain = mCuller->beginAsyncTerrain([occluder, eye, radius](const std::vector<osg::Vec3f>*& positions,
                                                          const std::vector<unsigned int>*& indices) {
                if (!occluder->update(eye, radius, maxNewTerrainCellsPerFrame))
                    return false;
                positions = &occluder->getPositions();
                indices = &occluder->getIndices();
                return true;
            });
        }
        if (mEnableTerrainOccluder && !asyncTerrain)
        {
            const auto buildStart = SceneUtil::startOcclusionTimer(timingSample);
            const bool hasTerrainMesh
                = mTerrainOccluder->update(cv->getEyePoint(), mRadiusCells, maxNewTerrainCellsPerFrame);
            if (timingSample)
                mTerrainBuildNanoseconds = SceneUtil::elapsedNanoseconds(buildStart);
            mTerrainCellsBuilt += mTerrainOccluder->getLastBuiltCells();

            if (hasTerrainMesh)
                mCuller->rasterizeOccluder(mTerrainOccluder->getPositions(), mTerrainOccluder->getIndices());
        }

        if (mEarlyPlaneObjects && mCuller->isEarlyPlaneFrame(cv)
            && osg::computeLocalToWorld(cv->getNodePath()).isIdentity())
        {
            if (mMayPagePlanes && (cv->getTraversalMask() & Mask_Static) != 0)
                mCuller->reserveEarlyPageCapacity();
            constexpr auto source = SceneUtil::PlaneOccluderSource::LiveStatic;
            const auto start = SceneUtil::startOcclusionTimer(timingSample);
            mEarlyPlaneCollector.begin(*cv);
            mEarlyPlaneObjects->collectEarlyOccluders(*node, mEarlyPlaneCollector);
            if (timingSample)
                mCuller->getEarlyPlaneStats(source).mSelectionNanoseconds += SceneUtil::elapsedNanoseconds(start);
            mEarlyPlaneCollector.seed(*mCuller, source);
        }

        // Continue normal cull traversal — CellOcclusionCallbacks will test against the buffer
        traverse(node, cv);

        // Update debug overlay AFTER traversal (terrain + building occluders now in buffer)
        if (mEnableDebugOverlay)
        {
            if (!mDebugCamera)
                setupDebugOverlay();
            updateDebugOverlay(cv);
        }

        // Also waits for and merges any terrain job, so the occluder is this thread's again.
        mCuller->endFrame();
        if (asyncTerrain)
        {
            mTerrainCellsBuilt += mTerrainOccluder->getLastBuiltCells();
            mTerrainBuildNanoseconds = mCuller->getFrameStats().mAsyncTerrainSourceNanoseconds;
        }

        if (mEnableDiagnostics)
        {
            ++mDiagnosticFrameCount;
            if (!mHasReportedFrameSummary || mDiagnosticFrameCount % 300 == 0)
            {
                const SceneUtil::OcclusionCullingFrameStats& stats = mCuller->getFrameStats();
                const SceneUtil::PlaneRasterBudgetStatus planeBudget = mCuller->getPlaneRasterBudgetStatus();
                const auto& activeChunks = stats.mActivePagedChunks;
                const auto& distantChunks = stats.mDistantPagedChunks;
                const auto& earlyLive = stats.mEarlyLivePlanes;
                const auto& earlyPaged = stats.mEarlyPagedPlanes;
                const auto& meshLive = stats.mLiveSupplementalMeshes;
                const auto& meshPaged = stats.mPagedSupplementalMeshes;
                Log(Debug::Info)
                    << "OcclusionDiagnostics: active-frame-sample=" << mDiagnosticFrameCount
                    << " osg-frame=" << frameNumber << " cell-tests/rejected=" << stats.mCellTests << "/"
                    << stats.mCellRejected << " live-tests/rejected=" << stats.mLiveObjectTests << "/"
                    << stats.mLiveObjectsRejected << " rect-queries=" << stats.mRectQueries
                    << " terrain-tris-submitted=" << stats.mTerrainTrianglesSubmitted
                    << " terrain-submissions-not-view-culled=" << stats.mTerrainSubmissionsNotViewCulled
                    << " plane-sources=" << stats.mPlaneSources << " plane-attempts=" << stats.mPlaneAttempts
                    << " plane-submitted=" << stats.mPlaneSubmissions
                    << " plane-not-view-culled=" << stats.mPlaneSubmissionsNotViewCulled
                    << " live-plane-sources=" << stats.mPlaneSources - stats.mPagedPlaneSources
                    << " live-plane-attempts=" << stats.mPlaneAttempts - stats.mPagedPlaneAttempts
                    << " live-plane-submitted=" << stats.mPlaneSubmissions - stats.mPagedPlaneSubmissions
                    << " live-plane-depth-skips=" << stats.mLivePlaneRejections.mDepthClipOrNonfinite
                    << " live-plane-facing-skips=" << stats.mLivePlaneRejections.mDegenerateOrFacing
                    << " live-plane-winding-skips=" << stats.mLivePlaneRejections.mSecondTriangleWinding
                    << " live-plane-footprint-skips=" << stats.mLivePlaneRejections.mFootprint
                    << " paged-plane-sources=" << stats.mPagedPlaneSources
                    << " paged-plane-attempts=" << stats.mPagedPlaneAttempts
                    << " paged-plane-submitted=" << stats.mPagedPlaneSubmissions
                    << " paged-plane-depth-skips=" << stats.mPagedPlaneRejections.mDepthClipOrNonfinite
                    << " paged-plane-facing-skips=" << stats.mPagedPlaneRejections.mDegenerateOrFacing
                    << " paged-plane-winding-skips=" << stats.mPagedPlaneRejections.mSecondTriangleWinding
                    << " paged-plane-footprint-skips=" << stats.mPagedPlaneRejections.mFootprint
                    << " shared-plane-attempt-quota-reached=" << planeBudget.mSharedAttemptsReached
                    << " shared-plane-submission-quota-reached=" << planeBudget.mSharedSubmissionsReached
                    << " paged-plane-attempt-quota-reached=" << planeBudget.mPagedAttemptsReached
                    << " paged-plane-submission-quota-reached=" << planeBudget.mPagedSubmissionsReached
                    << " plane-project-raster-us=" << stats.mPlaneWorkNanoseconds / 1000
                    << " active-page-visits/bounds/rects/rejected=" << activeChunks.mVisited << "/"
                    << activeChunks.mBoundsTested << "/" << activeChunks.mRectQueries << "/" << activeChunks.mRejected
                    << " active-page-decision-us=" << activeChunks.mDecisionNanoseconds / 1000
                    << " distant-page-visits/bounds/rects/rejected=" << distantChunks.mVisited << "/"
                    << distantChunks.mBoundsTested << "/" << distantChunks.mRectQueries << "/"
                    << distantChunks.mRejected
                    << " distant-page-decision-us=" << distantChunks.mDecisionNanoseconds / 1000
                    << " terrain-build-us=" << mTerrainBuildNanoseconds / 1000
                    << " terrain-cells-built-since-last-sample/missing=" << mTerrainCellsBuilt << "/"
                    << mTerrainOccluder->getMissingCells()
                    << " terrain-async=" << (stats.mAsyncTerrainJob ? "on" : "off")
                    << " terrain-async-raster/wait/merge-us=" << stats.mAsyncTerrainRasterNanoseconds / 1000 << "/"
                    << stats.mAsyncTerrainWaitNanoseconds / 1000 << "/" << stats.mAsyncTerrainMergeNanoseconds / 1000
                    << " terrain-async-failed=" << stats.mAsyncTerrainFailed
                    << " MOC-call-us=" << stats.mOcclusionWorkNanoseconds / 1000
                    << " early-live-candidates/shortlist/attempts/planes/sources=" << earlyLive.mCandidates << "/"
                    << earlyLive.mShortlisted << "/" << earlyLive.mAttempts << "/" << earlyLive.mSubmissions << "/"
                    << earlyLive.mContributingSources
                    << " early-page-candidates/shortlist/attempts/planes/sources=" << earlyPaged.mCandidates << "/"
                    << earlyPaged.mShortlisted << "/" << earlyPaged.mAttempts << "/" << earlyPaged.mSubmissions << "/"
                    << earlyPaged.mContributingSources
                    << " early-selection-live/page-us=" << earlyLive.mSelectionNanoseconds / 1000 << "/"
                    << earlyPaged.mSelectionNanoseconds / 1000
                    << " early-page-reserve-attempts/planes=" << stats.mEarlyPagedAttemptsReserved << "/"
                    << stats.mEarlyPagedSubmissionsReserved
                    << " early-page-ready/testrect/planes-before/sources-before=" << stats.mEarlyPageViewReady << "/"
                    << stats.mEarlyFirstPageTargetReached << "/" << stats.mEarlyPagePlanesBeforeFirstTarget << "/"
                    << stats.mEarlyPageSourcesBeforeFirstTarget
                    << " early-owned-live/cell/page=" << earlyLive.mOwnTargetBypasses << "/"
                    << earlyLive.mOwnAggregateBypasses << "/" << earlyPaged.mOwnAggregateBypasses
                    << " early-inline-skips-live/page=" << earlyLive.mDuplicateSkips << "/"
                    << earlyPaged.mDuplicateSkips
                    << " supplemental-live-sources/attempted/submitted/contributors/us=" << meshLive.mSourceAttempts
                    << "/" << meshLive.mTriangleAttempts << "/" << meshLive.mTrianglesSubmitted << "/"
                    << meshLive.mContributingSources << "/" << meshLive.mWorkNanoseconds / 1000
                    << " supplemental-page-sources/attempted/submitted/contributors/us=" << meshPaged.mSourceAttempts
                    << "/" << meshPaged.mTriangleAttempts << "/" << meshPaged.mTrianglesSubmitted << "/"
                    << meshPaged.mContributingSources << "/" << meshPaged.mWorkNanoseconds / 1000;
                // Counts come from the previous sample frame's shadow passes. With skipping=1 the ground-rule visits
                // were skipped, so their skip time is not measured.
                const SceneUtil::ShadowCasterMeasureStats& shadow = mCuller->getLastShadowMeasure();
                const auto counts = [](const SceneUtil::ShadowCasterCounts& c) {
                    std::ostringstream out;
                    out << c.mVisits << "/" << c.mCameraHidden << "/" << c.mHiddenGround << "/" << c.mNoFloor << "/"
                        << c.mUntestable << " skip-us=" << c.mGroundSkipNanoseconds / 1000;
                    return out.str();
                };
                Log(Debug::Info)
                    << "OcclusionDiagnostics: shadow-caster-measure previous-sample sampled=" << shadow.mSampled
                    << " skipping=" << shadow.mSkipping << " passes=" << shadow.mPasses
                    << " rejected-passes=" << shadow.mRejectedPasses << " pass-us=" << shadow.mPassNanoseconds / 1000
                    << " test-us=" << shadow.mTestNanoseconds / 1000 << " tested-casters=" << shadow.mTestedCasters
                    << " mean-ground-sweep="
                    << (shadow.mGroundSweeps != 0 ? static_cast<long>(shadow.mGroundSweepSum / shadow.mGroundSweeps)
                                                  : 0L)
                    << " light-agreement-min=" << shadow.mMinLightAgreement
                    << " live-visits/camera-hidden/hidden-ground/no-floor/untestable=" << counts(shadow.mLive)
                    << " paged-visits/camera-hidden/hidden-ground/no-floor/untestable=" << counts(shadow.mPaged);
                mHasReportedFrameSummary = true;
                mTerrainCellsBuilt = 0;
            }
        }
    }

    CellOcclusionCallback::CellOcclusionCallback(SceneUtil::OcclusionCuller* culler)
        : mCuller(culler)
    {
    }

    void CellOcclusionCallback::operator()(osg::Group* node, osgUtil::CullVisitor* cv)
    {
        const auto bypassOcclusion = [](osg::Node* child) {
            if (!child->isCullingActive() || (child->getNodeMask() & Mask_Actor) != 0)
                return true;
            bool skipOcclusion = false;
            child->getUserValue("skipOcclusion", skipOcclusion);
            return skipOcclusion;
        };

        // If occlusion is not active this frame (interior, shadow camera, etc.), traverse normally
        osg::Camera* camera = cv->getCurrentCamera();
        if (!mCuller->isFrameActive() || !camera || camera->getName() != Constants::SceneCamera)
        {
            // Shadow caster tests: test the casters this shadow map reaches. Children are visited as
            // Group::traverse would, in the same order, except that with shadow caster culling on a child the ground
            // rule hides is not visited, as if it were outside this shadow map. Actors and doors (bypassOcclusion)
            // are never tested, so they always cast. Sample frames time the visits that could be skipped.
            if (mCuller->shadowPassActive() && getNestedCallback() == nullptr
                && cv->getTraversalMode() == osg::NodeVisitor::TRAVERSE_ACTIVE_CHILDREN)
            {
                const bool sampling = mCuller->shadowSampling();
                for (unsigned int i = 0; i < node->getNumChildren(); ++i)
                {
                    osg::Node* child = node->getChild(i);
                    SceneUtil::ShadowCasterVerdict verdict;
                    if (cv->validNodeMask(*child) && !bypassOcclusion(child) && !cv->isCulled(*child))
                    {
                        const osg::BoundingSphere& bs = child->getBound();
                        if (bs.valid())
                        {
                            osg::BoundingBox childBB;
                            childBB.expandBy(bs);
                            verdict = mCuller->testShadowCaster(child, childBB, false);
                        }
                    }
                    if (mCuller->skipShadowCaster(verdict))
                        continue;
                    if (!sampling || !verdict.skippable())
                    {
                        child->accept(*cv);
                        continue;
                    }
                    const auto start = SceneUtil::startOcclusionTimer(true);
                    child->accept(*cv);
                    mCuller->addShadowSkipTime(verdict, false, SceneUtil::elapsedNanoseconds(start));
                }
                return;
            }
            traverse(node, cv);
            return;
        }

        auto* earlyStats = mCuller->isEarlyPlaneFrame(cv)
            ? &mCuller->getEarlyPlaneStats(SceneUtil::PlaneOccluderSource::LiveStatic)
            : nullptr;
        // Each early source also registers its group. A cell with no
        // owners needs no per-object hash probes for this view.
        const bool hasEarlyOwner = earlyStats && mCuller->isEarlyPlaneOwner(node, nullptr);
        const auto isEarlySource = [&](const osg::Node* child) {
            return hasEarlyOwner && (child->getNodeMask() & Mask_Static) != 0 && mCuller->isEarlyPlaneOwner(node, child);
        };

        // Test cell bounding box first — if fully occluded, skip entire cell
        const osg::BoundingSphere& cellBS = node->getBound();
        if (hasEarlyOwner)
            ++earlyStats->mOwnAggregateBypasses;
        else if (cellBS.valid())
        {
            osg::BoundingBox cellBB;
            cellBB.expandBy(cellBS);

            if (!mCuller->testVisibleAABB(cellBB, SceneUtil::OcclusionTestType::CellBounds))
            {
                // Actors and explicitly exempted nodes are never hidden by MOC, even when
                // their containing cell is occluded.
                for (unsigned int i = 0; i < node->getNumChildren(); ++i)
                {
                    osg::Node* child = node->getChild(i);
                    if (cv->validNodeMask(*child) && bypassOcclusion(child))
                        child->accept(*cv);
                }
                return; // Remaining cell contents are occluded
            }
        }

        const unsigned int numChildren = node->getNumChildren();

        // Classify each child once. The loops below read these flags instead of repeating the user-value and
        // early-owner lookups per loop. Culling does not change the children, their masks or the owner records.
        enum : std::uint8_t
        {
            Hidden = 1, // Fails the visitor's node mask.
            EarlySource = 2, // Already rasterized by this frame's early plane pass; never hidden.
            Bypass = 4, // Actor or exempt node; never hidden.
        };
        mChildFlags.assign(numChildren, 0);
        for (unsigned int i = 0; i < numChildren; ++i)
        {
            osg::Node* child = node->getChild(i);
            if (!cv->validNodeMask(*child))
                mChildFlags[i] = Hidden;
            else if (isEarlySource(child))
                mChildFlags[i] = EarlySource;
            else if (bypassOcclusion(child))
                mChildFlags[i] = Bypass;
        }

        // Seed the buffer from eligible live render instances before testing other children of this cell.
        for (unsigned int i = 0; i < numChildren && mCuller->canRasterizePlanes(); ++i)
        {
            osg::Node* child = node->getChild(i);
            const std::uint8_t flags = mChildFlags[i];
            if ((flags & (Hidden | Bypass)) || !(child->getNodeMask() & Mask_Static))
                continue;
            if (flags & EarlySource)
            {
                ++earlyStats->mDuplicateSkips;
                continue;
            }
            const auto* transform = dynamic_cast<SceneUtil::PositionAttitudeTransform*>(child);
            if (!transform || transform->getNumChildren() != 1)
                continue;
            const osg::Node* model = transform->getChild(0);
            const auto* planes = dynamic_cast<const SceneUtil::OcclusionPlaneSet*>(
                osg::getUserObject(model, SceneUtil::OcclusionPlaneSet::Name));
            if (!planes || !cv->validNodeMask(*model) || cv->isCulled(*child))
                continue;

            osg::Matrixd localToWorld;
            transform->computeLocalToWorldMatrix(localToWorld, cv);
            mCuller->rasterizePlaneOccluders(*planes, localToWorld, SceneUtil::PlaneOccluderSource::LiveStatic, false);
        }

        // Very large objects are rarely hidden; draw them without a test.
        constexpr float maxTestedRadius = 5000.f;

        for (unsigned int i = 0; i < numChildren; ++i)
        {
            const std::uint8_t flags = mChildFlags[i];
            if (flags & Hidden)
                continue;
            osg::Node* child = node->getChild(i);
            if (flags & EarlySource)
                ++earlyStats->mOwnTargetBypasses;
            if (flags == 0)
            {
                // Test the current OSG bound. Do not cache world-space bounds: movable objects can
                // change transform, scale, cell, or node lifetime while this callback persists.
                const osg::BoundingSphere& bs = child->getBound();
                if (bs.valid() && bs.radius() <= maxTestedRadius)
                {
                    osg::BoundingBox childBB;
                    childBB.expandBy(bs);
                    if (!mCuller->testVisibleAABB(childBB, SceneUtil::OcclusionTestType::LiveObjectBounds))
                        continue; // Occluded: skip.
                }
            }
            child->accept(*cv);
        }
    }
}
