#include "occlusionculling.hpp"

#include "occlusionplanes.hpp"

// Intel's header is on the include path only in builds with OPENMW_USE_MOC on (see components/CMakeLists.txt).
#if __has_include(<MaskedOcclusionCulling.h>)
#define OPENMW_HAS_MOC
#include <MaskedOcclusionCulling.h>
#else
#include "mocunavailable.hpp"
#endif
#include <osg/Node>
#include <osg/Vec4d>

#include <components/debug/debuglog.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <iterator>
#include <limits>
#include <mutex>
#include <thread>

namespace
{
    constexpr float MocNearClipPlane = 0.1f;

    constexpr unsigned int MaxPlaneAttemptsPerFrame = 2048;
    constexpr unsigned int MaxPlaneSubmissionsPerFrame = 192;
    // Paged chunks are traversed first. The live cell pass keeps at least the 1024 attempts and 64
    // submissions it had before the paged share was raised; it may use more when paged sources need less.
    // About five paged attempts are needed per submission, so the attempt share keeps headroom.
    constexpr unsigned int MaxPagedPlaneAttemptsPerFrame = 1024;
    constexpr unsigned int MaxPagedPlaneSubmissionsPerFrame = 128;
    static_assert(MaxPlaneAttemptsPerFrame - MaxPagedPlaneAttemptsPerFrame == 1024);
    static_assert(MaxPlaneSubmissionsPerFrame - MaxPagedPlaneSubmissionsPerFrame == 64);
    constexpr unsigned int MaxLiveSupplementalTriangles = 192;
    constexpr unsigned int MaxPagedSupplementalTriangles = 96;
    constexpr unsigned int MaxLiveSupplementalSources = 12;
    constexpr unsigned int MaxPagedSupplementalSources = 6;
    constexpr double MinPlaneWidth = 16.;
    constexpr double MinPlaneHeight = 8.;

    double signedDoubleArea(const osg::Vec2d& a, const osg::Vec2d& b, const osg::Vec2d& c)
    {
        return (b.x() - a.x()) * (c.y() - a.y()) - (b.y() - a.y()) * (c.x() - a.x());
    }

    bool projectOccluderVertex(
        const osg::Vec3f& vertex, const osg::Matrixd& localToClip, osg::Vec2d& projected, float* clipPosition)
    {
        const osg::Vec4d clip = osg::Vec4d(vertex.x(), vertex.y(), vertex.z(), 1.) * localToClip;
        if (!(clip.w() >= MocNearClipPlane && clip.z() >= -clip.w() && clip.z() <= clip.w()) || !std::isfinite(clip.w())
            || !std::isfinite(clip.x()) || !std::isfinite(clip.y()))
            return false;
        projected.set(clip.x() / clip.w(), clip.y() / clip.w());
        // Move proxy depth slightly away from the camera without changing its projected coverage.
        const double bias = 1.001 + 0.02 / clip.w();
        clipPosition[0] = static_cast<float>(clip.x() * bias);
        clipPosition[1] = static_cast<float>(clip.y() * bias);
        clipPosition[2] = static_cast<float>(clip.w() * bias);
        return std::isfinite(clipPosition[0]) && std::isfinite(clipPosition[1]) && std::isfinite(clipPosition[2]);
    }

    bool hasUsefulFootprint(
        const std::array<osg::Vec2d, 4>& projected, bool pair, unsigned int width, unsigned int height)
    {
        // Clip the actual polygon to the screen for the size check. A clipped convex quad has at most eight vertices.
        std::array<osg::Vec2d, 8> vertices{ projected[0], projected[1], pair ? projected[3] : projected[2],
            projected[2] };
        unsigned int count = pair ? 4 : 3;
        for (unsigned int edge = 0; edge < 4 && count > 0; ++edge)
        {
            std::array<osg::Vec2d, 8> clipped;
            unsigned int clippedCount = 0;
            const unsigned int axis = edge / 2;
            const double sign = (edge % 2 == 0) ? 1. : -1.;
            auto fromEdge = [&](const osg::Vec2d& v) { return 1. + sign * v[axis]; };
            osg::Vec2d previous = vertices[count - 1];
            double previousDistance = fromEdge(previous);
            for (unsigned int i = 0; i < count; ++i)
            {
                const auto& current = vertices[i];
                const double distance = fromEdge(current);
                if ((distance < 0.) != (previousDistance < 0.))
                {
                    if (clippedCount == clipped.size())
                        return false;
                    clipped[clippedCount++]
                        = previous + (current - previous) * (previousDistance / (previousDistance - distance));
                }
                if (distance >= 0.)
                {
                    if (clippedCount == clipped.size())
                        return false;
                    clipped[clippedCount++] = current;
                }
                previous = current;
                previousDistance = distance;
            }
            vertices = clipped;
            count = clippedCount;
        }
        if (count < 3)
            return false;

        osg::Vec2d min(1., 1.), max(-1., -1.);
        double doubleArea = 0.;
        for (unsigned int i = 0; i < count; ++i)
        {
            min.x() = std::min(min.x(), vertices[i].x());
            min.y() = std::min(min.y(), vertices[i].y());
            max.x() = std::max(max.x(), vertices[i].x());
            max.y() = std::max(max.y(), vertices[i].y());
            if (i >= 2)
                doubleArea += signedDoubleArea(vertices[0], vertices[i - 1], vertices[i]);
        }
        return (max.x() - min.x()) * width * 0.5 >= MinPlaneWidth
            && (max.y() - min.y()) * height * 0.5 >= MinPlaneHeight
            && std::abs(doubleArea) * width * height * 0.125 >= MinPlaneWidth * MinPlaneHeight;
    }

    class ScopedTimer
    {
    public:
        ScopedTimer(std::uint64_t& accumulatedNanoseconds, bool enabled)
            : mAccumulatedNanoseconds(enabled ? &accumulatedNanoseconds : nullptr)
            , mStart(SceneUtil::startOcclusionTimer(enabled))
        {
        }

        ~ScopedTimer()
        {
            if (mAccumulatedNanoseconds)
                *mAccumulatedNanoseconds += SceneUtil::elapsedNanoseconds(mStart);
        }

    private:
        std::uint64_t* mAccumulatedNanoseconds;
        SceneUtil::OcclusionClock::time_point mStart;
    };

    bool isVertexBeyondNearClip(const osg::Vec3f& vertex, const float* viewProjection)
    {
        if (!std::isfinite(vertex.x()) || !std::isfinite(vertex.y()) || !std::isfinite(vertex.z()))
            return false;

        const float w = viewProjection[3] * vertex.x() + viewProjection[7] * vertex.y()
            + viewProjection[11] * vertex.z() + viewProjection[15];
        return std::isfinite(w) && w >= MocNearClipPlane;
    }

    struct TerrainRasterResult
    {
        int mTriangles = 0;
        bool mNotViewCulled = false;
    };

    // Rasterize a world-space terrain mesh into moc. Shared by the cull-thread path and the terrain worker, so
    // both submit exactly the same triangles. Touches only its arguments.
    TerrainRasterResult rasterizeTerrainMesh(MaskedOcclusionCulling& moc, const float* viewProjection,
        const std::vector<osg::Vec3f>& worldPositions, const std::vector<unsigned int>& indices,
        std::vector<unsigned int>& filteredIndices)
    {
        const int numTris = static_cast<int>(indices.size()) / 3;
        if (worldPositions.empty() || numTris <= 0)
            return {};

        const unsigned int vertexCount = static_cast<unsigned int>(worldPositions.size());
        for (const unsigned int index : indices)
        {
            if (index >= vertexCount)
                return {};
        }

        bool allVerticesValid = true;
        for (const osg::Vec3f& vertex : worldPositions)
        {
            if (!std::isfinite(vertex.x()) || !std::isfinite(vertex.y()) || !std::isfinite(vertex.z()))
                return {};
            if (!isVertexBeyondNearClip(vertex, viewProjection))
                allVerticesValid = false;
        }

        const unsigned int* rasterIndices = indices.data();
        int rasterTriangleCount = numTris;
        if (!allVerticesValid)
        {
            filteredIndices.clear();
            if (filteredIndices.capacity() < indices.size())
                filteredIndices.reserve(indices.size());
            for (int triangle = 0; triangle < numTris; ++triangle)
            {
                const unsigned int i0 = indices[triangle * 3];
                const unsigned int i1 = indices[triangle * 3 + 1];
                const unsigned int i2 = indices[triangle * 3 + 2];
                if (isVertexBeyondNearClip(worldPositions[i0], viewProjection)
                    && isVertexBeyondNearClip(worldPositions[i1], viewProjection)
                    && isVertexBeyondNearClip(worldPositions[i2], viewProjection))
                {
                    filteredIndices.insert(filteredIndices.end(), { i0, i1, i2 });
                }
            }
            rasterTriangleCount = static_cast<int>(filteredIndices.size()) / 3;
            if (rasterTriangleCount == 0)
                return {};
            rasterIndices = filteredIndices.data();
        }

        // Vec3f layout: stride=12 bytes, yOffset=4, zOffset=8
        // MOC treats (x,y,z) as (x,y,w_component) and transforms via the VP matrix
        MaskedOcclusionCulling::VertexLayout vtxLayout(12, 4, 8);

        const auto result = moc.RenderTriangles(reinterpret_cast<const float*>(worldPositions.data()), rasterIndices,
            rasterTriangleCount, viewProjection,
            MaskedOcclusionCulling::BACKFACE_NONE, // terrain can be seen from below at edges
            MaskedOcclusionCulling::CLIP_PLANE_ALL, vtxLayout);
        return { rasterTriangleCount, result != MaskedOcclusionCulling::VIEW_CULLED };
    }
}

namespace SceneUtil
{
    // One worker thread with its own MOC buffer. The worker runs at most one job at a time. The cull thread
    // starts a job only while the worker is idle and waits for it before reading the worker's buffer, so job
    // inputs, job outputs and the worker buffer are never accessed by both threads at once. The worker never
    // touches the main buffer.
    struct OcclusionCuller::AsyncTerrain
    {
        MaskedOcclusionCulling* mMOC = nullptr;
        std::thread mThread;
        std::mutex mMutex;
        std::condition_variable mWake;
        std::condition_variable mDoneSignal;
        bool mStop = false; // Guarded by mMutex
        bool mHasJob = false; // Guarded by mMutex
        std::atomic_bool mDone{ true }; // Written under mMutex; may be polled without it

        // Job inputs: written by the cull thread under mMutex while the worker is idle.
        TerrainMeshSource mSource;
        float mViewProjection[16] = {};
        float mNearClip = 0.f;
        bool mTiming = false;

        // Job outputs: written by the worker before it sets mDone; read by the cull thread after.
        TerrainRasterResult mResult;
        bool mFailed = false;
        bool mFailureReported = false; // Cull thread only
        std::uint64_t mSourceNanoseconds = 0;
        std::uint64_t mRasterNanoseconds = 0;
        std::vector<unsigned int> mFilteredIndices;

        ~AsyncTerrain()
        {
            if (mThread.joinable())
            {
                {
                    std::lock_guard lock(mMutex);
                    mStop = true;
                }
                mWake.notify_one();
                mThread.join();
            }
            if (mMOC)
                MaskedOcclusionCulling::Destroy(mMOC);
        }

        void run()
        {
            while (true)
            {
                {
                    std::unique_lock lock(mMutex);
                    mWake.wait(lock, [this] { return mStop || mHasJob; });
                    if (mStop)
                        return;
                    mHasJob = false;
                }
                execute();
                {
                    std::lock_guard lock(mMutex);
                    mDone.store(true, std::memory_order_release);
                }
                mDoneSignal.notify_one();
            }
        }

        void execute()
        {
            mResult = {};
            mFailed = false;
            mSourceNanoseconds = 0;
            mRasterNanoseconds = 0;
            try
            {
                const auto sourceStart = std::chrono::steady_clock::now();
                const std::vector<osg::Vec3f>* positions = nullptr;
                const std::vector<unsigned int>* indices = nullptr;
                const bool hasMesh = mSource && mSource(positions, indices) && positions && indices;
                if (mTiming)
                    mSourceNanoseconds = elapsedNanoseconds(sourceStart);

                const auto rasterStart = std::chrono::steady_clock::now();
                mMOC->SetNearClipPlane(mNearClip);
                mMOC->ClearBuffer();
                if (hasMesh)
                    mResult = rasterizeTerrainMesh(*mMOC, mViewProjection, *positions, *indices, mFilteredIndices);
                if (mTiming)
                    mRasterNanoseconds = elapsedNanoseconds(rasterStart);
            }
            catch (...)
            {
                // Leave this frame without terrain occlusion, which can only keep objects visible.
                mResult = {};
                mFailed = true;
            }
            mSource = nullptr;
        }
    };
}

namespace SceneUtil
{
    bool OcclusionCuller::enableAsyncTerrain()
    {
        if (mAsync)
            return true;
        if (!mMOC)
            return false;
        auto async = std::make_unique<AsyncTerrain>();
        // MergeBuffer requires both buffers to use the same SIMD implementation and resolution.
        const auto implementation = mMOC->GetImplementation();
        async->mMOC = MaskedOcclusionCulling::Create(implementation);
        if (!async->mMOC || async->mMOC->GetImplementation() != implementation)
            return false;
        unsigned int width, height;
        mMOC->GetResolution(width, height);
        async->mMOC->SetResolution(width, height);
        try
        {
            async->mThread = std::thread([worker = async.get()] { worker->run(); });
        }
        catch (const std::exception&)
        {
            return false;
        }
        mAsync = std::move(async);
        return true;
    }

    bool OcclusionCuller::beginAsyncTerrain(TerrainMeshSource source)
    {
        if (!mAsync || !mMOC || !mFrameActive)
            return false;
        // Never more than one job: the worker must be idle before its inputs are written.
        finishAsyncTerrain();
        AsyncTerrain& async = *mAsync;
        {
            std::lock_guard lock(async.mMutex);
            async.mSource = std::move(source);
            std::copy(std::begin(mVPFloat), std::end(mVPFloat), std::begin(async.mViewProjection));
            async.mNearClip = mMOC->GetNearClipPlane();
            async.mTiming = mTimingEnabled;
            async.mDone.store(false, std::memory_order_relaxed);
            async.mHasJob = true;
        }
        async.mWake.notify_one();
        mAsyncPending = true;
        mFrameStats.mAsyncTerrainJob = true;
        return true;
    }

    void OcclusionCuller::finishAsyncTerrain() const
    {
        if (!mAsyncPending)
            return;
        AsyncTerrain& async = *mAsync;

        const auto waitStart = std::chrono::steady_clock::now();
        // The job is short; yield briefly before blocking to avoid a full wake-up latency.
        while (!async.mDone.load(std::memory_order_acquire)
            && std::chrono::steady_clock::now() - waitStart < std::chrono::microseconds(200))
            std::this_thread::yield();
        if (!async.mDone.load(std::memory_order_acquire))
        {
            std::unique_lock lock(async.mMutex);
            async.mDoneSignal.wait(lock, [&] { return async.mDone.load(std::memory_order_acquire); });
        }
        // Cleared only once the worker is known to be idle, so a new job can never overwrite a running one.
        mAsyncPending = false;
        if (async.mFailed && !async.mFailureReported)
        {
            async.mFailureReported = true;
            Log(Debug::Warning) << "Occlusion culling: terrain worker job failed; that frame used no terrain occluder";
        }
        if (mTimingEnabled)
            mFrameStats.mAsyncTerrainWaitNanoseconds += elapsedNanoseconds(waitStart);

        mFrameStats.mAsyncTerrainFailed = async.mFailed;
        mFrameStats.mAsyncTerrainSourceNanoseconds += async.mSourceNanoseconds;
        mFrameStats.mAsyncTerrainRasterNanoseconds += async.mRasterNanoseconds;
        if (async.mFailed || async.mResult.mTriangles == 0)
            return;
        if (mDiagnosticsEnabled)
        {
            mFrameStats.mTerrainTrianglesSubmitted += static_cast<unsigned int>(async.mResult.mTriangles);
            if (async.mResult.mNotViewCulled)
                ++mFrameStats.mTerrainSubmissionsNotViewCulled;
        }
        ScopedTimer timer(mFrameStats.mAsyncTerrainMergeNanoseconds, mTimingEnabled);
        mMOC->MergeBuffer(async.mMOC);
    }
}

namespace SceneUtil
{
    bool OcclusionCuller::isSupported()
    {
#ifdef OPENMW_HAS_MOC
        return true;
#else
        return false;
#endif
    }

    OcclusionCuller::OcclusionCuller(unsigned int bufferWidth, unsigned int bufferHeight)
        : mMOC(nullptr)
    {
        mMOC = MaskedOcclusionCulling::Create();
        if (mMOC)
        {
            // Width must be multiple of 8, height multiple of 4
            bufferWidth = (bufferWidth + 7) & ~7u;
            bufferHeight = (bufferHeight + 3) & ~3u;
            mMOC->SetResolution(bufferWidth, bufferHeight);
            mMOC->SetNearClipPlane(MocNearClipPlane);
        }
    }

    OcclusionCuller::~OcclusionCuller()
    {
        // Stops and joins the worker (finishing any job it is running) and frees its buffer. Nothing needs merging
        // any more.
        mAsyncPending = false;
        mAsync.reset();
        if (mMOC)
            MaskedOcclusionCulling::Destroy(mMOC);
    }

    void OcclusionCuller::beginFrame(
        const osg::Matrixd& viewMatrix, const osg::Matrixd& projectionMatrix, const osg::NodeVisitor* visitor)
    {
        endFrame();
        // In wireframe everything is visible through everything else.
        if (!mMOC || mWireframe)
            return;

        mFrameStats = {};
        // OpenMW supplies the unreversed culling projection even when shader depth is reversed.
        mPerspectiveProjection = projectionMatrix(2, 3) == -1. && projectionMatrix(3, 3) == 0.;
        if (!mPerspectiveProjection)
            return;
        for (unsigned int i = 0; i < 16; ++i)
            if (!std::isfinite(viewMatrix.ptr()[i]) || !std::isfinite(projectionMatrix.ptr()[i]))
                return;
        if (usesCameraNearClip())
        {
            double left, right, bottom, top, nearClip, farClip;
            if (mPerspectiveProjection && projectionMatrix.getFrustum(left, right, bottom, top, nearClip, farClip)
                && std::isfinite(nearClip) && nearClip > 0. && nearClip < std::numeric_limits<float>::max())
            {
                mPagedNearClip = std::max<double>(MocNearClipPlane, nearClip);
                if (mPagedChunkTestsEnabled)
                    mPagedChunkVisitor = visitor;
                // Clip occluders at the paged near plane (camera near, floored at the MOC minimum), which
                // paged-chunk tests also use.
                mMOC->SetNearClipPlane(
                    std::nextafter(static_cast<float>(mPagedNearClip), std::numeric_limits<float>::infinity()));
            }
            else
                mMOC->SetNearClipPlane(MocNearClipPlane);
        }
        {
            ScopedTimer timer(mFrameStats.mOcclusionWorkNanoseconds, mTimingEnabled);
            mMOC->ClearBuffer();
        }
        mViewProjection = viewMatrix * projectionMatrix;

        const double* vpDouble = mViewProjection.ptr();
        for (int i = 0; i < 16; ++i)
            mVPFloat[i] = static_cast<float>(vpDouble[i]);

        if (mEarlyPlanesEnabled && mPlaneOccludersEnabled && mPerspectiveProjection && !mWireframe)
            mEarlyPlaneVisitor = visitor;
        mFrameActive = true;
    }

    void OcclusionCuller::endFrame()
    {
        // A job never outlives its frame: the worker must be idle before the next frame writes its inputs.
        finishAsyncTerrain();
        // Only the end of an active frame leaves a complete buffer to test shadow casters against; any other call
        // (including the one at the start of every frame) withdraws it. Tests run when casters are culled, or on
        // diagnostics sample frames to measure them.
        const bool sample = mTimingEnabled && mDiagnosticsEnabled;
        mShadowPassReady = mFrameActive && mShadowLightValid && (mShadowCasterCulling || sample);
        mShadowSampling = mShadowPassReady && sample;
        if (mShadowSampling)
        {
            mShadowMeasure.mSampled = true;
            mShadowMeasure.mSkipping = mShadowCasterCulling;
        }
        mFrameActive = false;
        mEarlyPlaneVisitor = nullptr;
        mPagedChunkVisitor = nullptr;
        mEarlyPlaneOwners.clear();
        mEarlyPlaneOwnerGroups.clear();
    }

    void OcclusionCuller::setShadowLightDirection(const osg::Vec3f& travel)
    {
        const float length = travel.length();
        mShadowLightValid = std::isfinite(length) && length > 0.f;
        if (mShadowLightValid)
            mShadowLightTravel = travel / length;
    }

    void OcclusionCuller::archiveShadowMeasure()
    {
        // Keep only sample frames, including those with no shadow passes, so a summary never repeats older data.
        if (mShadowMeasure.mSampled)
            mLastShadowMeasure = mShadowMeasure;
        mShadowMeasure = {};
        mShadowVerdicts.clear();
        mShadowPassReady = false;
        mShadowSampling = false;
        mShadowPassActive = false;
    }

    bool OcclusionCuller::beginShadowPass(const osg::Vec3f& shadowCameraDirection)
    {
        if (!mShadowPassReady || mShadowPassActive || !mMOC)
            return false;
        // Every test sweeps along mShadowLightTravel; a shadow camera looking more than ~0.26 degrees away is not
        // lit by that light, so its pass is left alone. In practice the agreement is 1 (diagnostics report the
        // minimum). The swept volume is widened for the remaining angle (shadowSidewaysSlope).
        constexpr float minLightAgreement = 0.99999f;
        const float agreement = shadowCameraDirection * mShadowLightTravel;
        if (mShadowSampling)
            mShadowMeasure.mMinLightAgreement = std::min(mShadowMeasure.mMinLightAgreement, agreement);
        if (!(agreement >= minLightAgreement))
        {
            if (mShadowSampling)
                ++mShadowMeasure.mRejectedPasses;
            return false;
        }
        mShadowPassActive = true;
        if (mShadowSampling)
            ++mShadowMeasure.mPasses;
        return true;
    }

    void OcclusionCuller::endShadowPass(std::uint64_t passNanoseconds)
    {
        mShadowPassActive = false;
        if (mShadowSampling)
            mShadowMeasure.mPassNanoseconds += passNanoseconds;
    }

    ShadowCasterResult OcclusionCuller::testShadowVolume(const osg::BoundingBox& worldBB, float sweep) const
    {
        // The AABB of the box at both ends of the sweep contains every point of the box swept along the light.
        // A shadow test (sweep >= 0) widens it for filtered and biased shadow lookups at the shadow's edge and
        // for the light angle beginShadowPass() still accepts; the camera test (sweep < 0) uses the box as is.
        osg::BoundingBox volume = worldBB;
        if (sweep >= 0.f)
        {
            const osg::Vec3f offset = mShadowLightTravel * sweep;
            volume.expandBy(worldBB._min + offset);
            volume.expandBy(worldBB._max + offset);
            constexpr float shadowEdgePadding = 64.f; // Several shadow-map texels at the default settings
            constexpr float shadowSidewaysSlope = 0.0045f; // sqrt(1 - 0.99999^2)
            const float pad = shadowEdgePadding + sweep * shadowSidewaysSlope;
            volume._min -= osg::Vec3f(pad, pad, pad);
            volume._max += osg::Vec3f(pad, pad, pad);
        }

        float minX = std::numeric_limits<float>::max(), minY = std::numeric_limits<float>::max();
        float maxX = std::numeric_limits<float>::lowest(), maxY = std::numeric_limits<float>::lowest();
        float minW = std::numeric_limits<float>::max();
        const double* m = mViewProjection.ptr();
        for (unsigned int i = 0; i < 8; ++i)
        {
            const osg::Vec3f c = volume.corner(i);
            const double cx = c.x() * m[0] + c.y() * m[4] + c.z() * m[8] + m[12];
            const double cy = c.x() * m[1] + c.y() * m[5] + c.z() * m[9] + m[13];
            const double cw = c.x() * m[3] + c.y() * m[7] + c.z() * m[11] + m[15];
            // Crossing the near plane would need clipping; count it as not hideable.
            if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cw) || cw < MocNearClipPlane)
                return ShadowCasterResult::Untestable;
            const float x = static_cast<float>(cx / cw), y = static_cast<float>(cy / cw);
            minX = std::min(minX, x);
            minY = std::min(minY, y);
            maxX = std::max(maxX, x);
            maxY = std::max(maxY, y);
            minW = std::min(minW, static_cast<float>(cw));
        }
        // Strictly outside only: a box touching the screen edge counts as on screen.
        if (maxX < -1.f || maxY < -1.f || minX > 1.f || minY > 1.f)
            return ShadowCasterResult::Offscreen;
        minX = std::max(minX, -1.f);
        minY = std::max(minY, -1.f);
        maxX = std::min(maxX, 1.f);
        maxY = std::min(maxY, 1.f);
        if (minX >= maxX || minY >= maxY)
            return ShadowCasterResult::Visible;
        const auto result = mMOC->TestRect(minX, minY, maxX, maxY, minW);
        if (result == MaskedOcclusionCulling::OCCLUDED)
            return ShadowCasterResult::Occluded;
        if (result == MaskedOcclusionCulling::VIEW_CULLED)
            return ShadowCasterResult::Offscreen;
        return ShadowCasterResult::Visible;
    }

    ShadowCasterResult OcclusionCuller::testGroundShadow(const osg::BoundingBox& worldBB, float& sweep) const
    {
        // Sweep the caster along the light until its top reaches the lowest terrain under the whole sweep. Every
        // ray from the caster then meets the terrain (or something above it) inside the swept volume, so every
        // point its shadow can fall on is in that volume. The sweep's footprint depends on its length, so the
        // floor is looked up again over the new footprint until it stops getting lower.
        constexpr float minDescent = 0.05f; // Sun at least ~3 degrees above the horizon
        constexpr float maxSweep = 16384.f;
        constexpr float floorMargin = 32.f; // Below the conservative terrain mesh, for rounding
        constexpr int maxRefinements = 4;
        const float descent = -mShadowLightTravel.z();
        if (descent < minDescent)
            return ShadowCasterResult::Untestable;
        if (!mShadowFloorQuery)
            return ShadowCasterResult::NoFloor;

        float floor = 0.f;
        // The drawn terrain may be coarser than the occluder grid: widen every query by the vertex spacing of the
        // coarsest terrain that can be drawn in range, so any drawn triangle over the rectangle has all its
        // vertices inside the query and its surface stays above the floor.
        const float pad = mShadowFloorPadding;
        if (!mShadowFloorQuery(
                worldBB.xMin() - pad, worldBB.yMin() - pad, worldBB.xMax() + pad, worldBB.yMax() + pad, floor))
            return ShadowCasterResult::NoFloor;
        for (int refinement = 0;; ++refinement)
        {
            sweep = std::max(0.f, worldBB.zMax() - (floor - floorMargin)) / descent;
            if (!std::isfinite(sweep) || sweep > maxSweep)
                return ShadowCasterResult::Untestable;
            const osg::Vec3f offset = mShadowLightTravel * sweep;
            const float minX = std::min(worldBB.xMin(), worldBB.xMin() + offset.x());
            const float minY = std::min(worldBB.yMin(), worldBB.yMin() + offset.y());
            const float maxX = std::max(worldBB.xMax(), worldBB.xMax() + offset.x());
            const float maxY = std::max(worldBB.yMax(), worldBB.yMax() + offset.y());
            float footprintFloor = 0.f;
            if (!mShadowFloorQuery(minX - pad, minY - pad, maxX + pad, maxY + pad, footprintFloor))
                return ShadowCasterResult::NoFloor;
            if (footprintFloor >= floor)
                break; // The terrain under this sweep is nowhere lower than the floor it was sized for.
            if (refinement == maxRefinements)
                return ShadowCasterResult::Untestable;
            floor = footprintFloor;
        }
        return testShadowVolume(worldBB, sweep);
    }

    ShadowCasterVerdict OcclusionCuller::testShadowCaster(
        const osg::Node* caster, const osg::BoundingBox& worldBB, bool paged)
    {
        if (!mShadowPassActive || !worldBB.valid())
            return {};

        // Each shadow map visits the same casters, and every test here is camera-based, so one test per caster
        // per frame serves all maps. The bounds are compared too, in case a node is reached at two placements.
        auto found = mShadowVerdicts.find(caster);
        if (found == mShadowVerdicts.end() || found->second.mBounds._min != worldBB._min
            || found->second.mBounds._max != worldBB._max)
        {
            CachedShadowVerdict entry;
            entry.mBounds = worldBB;
            {
                ScopedTimer timer(mShadowMeasure.mTestNanoseconds, mShadowSampling);
                if (mShadowSampling)
                    ++mShadowMeasure.mTestedCasters;
                const auto hidden = [](ShadowCasterResult r) {
                    return r == ShadowCasterResult::Occluded || r == ShadowCasterResult::Offscreen;
                };
                // A caster visible to the camera is never skippable; its shadow tests are not needed.
                entry.mCameraHidden = hidden(testShadowVolume(worldBB, -1.f));
                if (entry.mCameraHidden)
                {
                    float sweep = 0.f;
                    const ShadowCasterResult ground = testGroundShadow(worldBB, sweep);
                    entry.mVerdict.mGroundSkip = hidden(ground);
                    entry.mNoFloor = ground == ShadowCasterResult::NoFloor;
                    entry.mUntestable = ground == ShadowCasterResult::Untestable;
                    if (mShadowSampling && !entry.mNoFloor && !entry.mUntestable)
                    {
                        mShadowMeasure.mGroundSweepSum += sweep;
                        ++mShadowMeasure.mGroundSweeps;
                    }
                }
            }
            found = mShadowVerdicts.insert_or_assign(caster, entry).first;
        }

        const CachedShadowVerdict& entry = found->second;
        if (!mShadowSampling)
            return entry.mVerdict;
        ShadowCasterCounts& counts = paged ? mShadowMeasure.mPaged : mShadowMeasure.mLive;
        ++counts.mVisits;
        counts.mCameraHidden += entry.mCameraHidden ? 1 : 0;
        counts.mHiddenGround += entry.mVerdict.mGroundSkip ? 1 : 0;
        counts.mNoFloor += entry.mNoFloor ? 1 : 0;
        counts.mUntestable += entry.mUntestable ? 1 : 0;
        return entry.mVerdict;
    }

    void OcclusionCuller::addShadowSkipTime(const ShadowCasterVerdict& verdict, bool paged, std::uint64_t nanoseconds)
    {
        ShadowCasterCounts& counts = paged ? mShadowMeasure.mPaged : mShadowMeasure.mLive;
        if (verdict.mGroundSkip)
            counts.mGroundSkipNanoseconds += nanoseconds;
    }

    void OcclusionCuller::rasterizeOccluder(
        const std::vector<osg::Vec3f>& worldPositions, const std::vector<unsigned int>& indices)
    {
        if (!mFrameActive || worldPositions.empty() || indices.empty())
            return;

        ScopedTimer timer(mFrameStats.mOcclusionWorkNanoseconds, mTimingEnabled);
        const TerrainRasterResult result
            = rasterizeTerrainMesh(*mMOC, mVPFloat, worldPositions, indices, mFilteredIndices);
        if (mDiagnosticsEnabled && result.mTriangles > 0)
        {
            mFrameStats.mTerrainTrianglesSubmitted += static_cast<unsigned int>(result.mTriangles);
            if (result.mNotViewCulled)
                ++mFrameStats.mTerrainSubmissionsNotViewCulled;
        }
    }

    bool OcclusionCuller::canRasterizePlanes(PlaneOccluderSource source) const
    {
        return mFrameActive && mPlaneOccludersEnabled && !mWireframe && mPerspectiveProjection
            && mFrameStats.mPlaneAttempts < MaxPlaneAttemptsPerFrame
            && mFrameStats.mPlaneSubmissions < MaxPlaneSubmissionsPerFrame
            && (source != PlaneOccluderSource::PagedStatic
                || (mFrameStats.mPagedPlaneAttempts < MaxPagedPlaneAttemptsPerFrame
                    && mFrameStats.mPagedPlaneSubmissions < MaxPagedPlaneSubmissionsPerFrame));
    }

    bool OcclusionCuller::isEarlyPlaneFrame(const osg::NodeVisitor* visitor) const
    {
        return mFrameActive && visitor && visitor == mEarlyPlaneVisitor;
    }

    void OcclusionCuller::reserveEarlyPageCapacity()
    {
        mFrameStats.mEarlyPagedAttemptsReserved = MaxPagedPlaneAttemptsPerFrame;
        mFrameStats.mEarlyPagedSubmissionsReserved = MaxPagedPlaneSubmissionsPerFrame;
    }

    bool OcclusionCuller::canRasterizeEarlyPlanes(PlaneOccluderSource source) const
    {
        if (!mEarlyPlaneVisitor || !canRasterizePlanes(source))
            return false;
        return source == PlaneOccluderSource::PagedStatic
            || (mFrameStats.mEarlyLivePlanes.mAttempts
                    < MaxPlaneAttemptsPerFrame - mFrameStats.mEarlyPagedAttemptsReserved
                && mFrameStats.mEarlyLivePlanes.mSubmissions
                    < MaxPlaneSubmissionsPerFrame - mFrameStats.mEarlyPagedSubmissionsReserved);
    }

    void OcclusionCuller::recordEarlyPlaneOwner(
        const osg::Node* group, const void* source, const osg::Node* pageWrapper)
    {
        mEarlyPlaneOwners.insert({ group, source, pageWrapper });
        mEarlyPlaneOwnerGroups.insert({ group, nullptr, pageWrapper });
    }

    bool OcclusionCuller::isEarlyPlaneOwner(
        const osg::Node* group, const void* source, const osg::Node* pageWrapper) const
    {
        // A null source asks whether any source of this group (and page wrapper) is an owner.
        if (!source)
            return mEarlyPlaneOwnerGroups.count({ group, nullptr, pageWrapper }) != 0;
        return mEarlyPlaneOwners.count({ group, source, pageWrapper }) != 0;
    }

    EarlyPlaneStats& OcclusionCuller::getEarlyPlaneStats(PlaneOccluderSource source)
    {
        return source == PlaneOccluderSource::PagedStatic ? mFrameStats.mEarlyPagedPlanes
                                                          : mFrameStats.mEarlyLivePlanes;
    }

    PlaneRasterBudgetStatus OcclusionCuller::getPlaneRasterBudgetStatus() const
    {
        return { mFrameStats.mPlaneAttempts >= MaxPlaneAttemptsPerFrame,
            mFrameStats.mPlaneSubmissions >= MaxPlaneSubmissionsPerFrame,
            mFrameStats.mPagedPlaneAttempts >= MaxPagedPlaneAttemptsPerFrame,
            mFrameStats.mPagedPlaneSubmissions >= MaxPagedPlaneSubmissionsPerFrame };
    }

    bool OcclusionCuller::rasterizePlaneOccluders(
        const OcclusionPlaneSet& planes, const osg::Matrixd& localToWorld, PlaneOccluderSource source, bool early)
    {
        const auto withinBudget = [&] { return early ? canRasterizeEarlyPlanes(source) : canRasterizePlanes(source); };
        if (!withinBudget())
            return false;
        ScopedTimer timer(mFrameStats.mPlaneWorkNanoseconds, mTimingEnabled);
        const bool paged = source == PlaneOccluderSource::PagedStatic;
        EarlyPlaneStats* const earlyStats = early ? &getEarlyPlaneStats(source) : nullptr;
        PlaneRasterRejections* const rejections = mDiagnosticsEnabled && mTimingEnabled
            ? &(paged ? mFrameStats.mPagedPlaneRejections : mFrameStats.mLivePlaneRejections)
            : nullptr;
        ++mFrameStats.mPlaneSources;
        if (paged)
            ++mFrameStats.mPagedPlaneSources;
        const osg::Matrixd localToClip = localToWorld * mViewProjection;
        unsigned int width, height;
        getResolution(width, height);
        constexpr std::array<unsigned int, 6> indices{ 0, 1, 2, 2, 1, 3 };
        bool contributed = false;
        for (const auto& plane : planes.mPlanes)
        {
            if (!withinBudget())
                break;
            ++mFrameStats.mPlaneAttempts;
            if (earlyStats)
                ++earlyStats->mAttempts;
            if (paged)
                ++mFrameStats.mPagedPlaneAttempts;
            const unsigned int vertexCount = plane.mHasSecondTriangle ? 4 : 3;
            std::array<osg::Vec2d, 4> projected;
            std::array<float, 12> clipPositions;
            bool withinDepthClip = true;
            for (unsigned int i = 0; i < vertexCount; ++i)
            {
                if (!projectOccluderVertex(plane.mVertices[i], localToClip, projected[i], clipPositions.data() + 3 * i))
                {
                    withinDepthClip = false;
                    break;
                }
            }
            if (!withinDepthClip)
            {
                if (rejections)
                    ++rejections->mDepthClipOrNonfinite;
                continue;
            }

            // The mesh faces are normalized to OpenGL CCW. The library receives exactly the checked triangles.
            const double area = signedDoubleArea(projected[0], projected[1], projected[2]);
            if (area == 0. || (area < 0. && !plane.mTwoSided))
            {
                if (rejections)
                    ++rejections->mDegenerateOrFacing;
                continue;
            }
            if (plane.mHasSecondTriangle && area * signedDoubleArea(projected[2], projected[1], projected[3]) <= 0.)
            {
                if (rejections)
                    ++rejections->mSecondTriangleWinding;
                continue;
            }
            if (!hasUsefulFootprint(projected, plane.mHasSecondTriangle, width, height))
            {
                if (rejections)
                    ++rejections->mFootprint;
                continue;
            }

            const auto result = mMOC->RenderTriangles(clipPositions.data(), indices.data(),
                plane.mHasSecondTriangle ? 2 : 1, nullptr, MaskedOcclusionCulling::BACKFACE_NONE,
                MaskedOcclusionCulling::CLIP_PLANE_ALL, MaskedOcclusionCulling::VertexLayout(12, 4, 8));
            ++mFrameStats.mPlaneSubmissions;
            if (earlyStats)
                ++earlyStats->mSubmissions;
            if (paged)
                ++mFrameStats.mPagedPlaneSubmissions;
            if (result != MaskedOcclusionCulling::VIEW_CULLED)
            {
                ++mFrameStats.mPlaneSubmissionsNotViewCulled;
                contributed = true;
            }
        }
        if (earlyStats && contributed)
            ++earlyStats->mContributingSources;
        return contributed;
    }

    void OcclusionCuller::rasterizeSupplementalMesh(
        const OcclusionPlaneSet& planes, const osg::Matrixd& localToWorld, PlaneOccluderSource source)
    {
        if (!mSupplementalMeshesEnabled || !mFrameActive || !mEarlyPlaneVisitor
            || planes.mSupplementalTriangles.empty())
            return;
        const bool paged = source == PlaneOccluderSource::PagedStatic;
        auto& stats = paged ? mFrameStats.mPagedSupplementalMeshes : mFrameStats.mLiveSupplementalMeshes;
        const auto triangleLimit = paged ? MaxPagedSupplementalTriangles : MaxLiveSupplementalTriangles;
        const auto sourceLimit = paged ? MaxPagedSupplementalSources : MaxLiveSupplementalSources;
        const auto count = std::min({ planes.mSupplementalTriangles.size(), OcclusionPlaneSet::MaxSupplementalTriangles,
            std::size_t(triangleLimit - stats.mTriangleAttempts) });
        if (stats.mSourceAttempts >= sourceLimit || count == 0)
            return;
        ScopedTimer timer(stats.mWorkNanoseconds, mTimingEnabled);
        ++stats.mSourceAttempts;
        stats.mTriangleAttempts += static_cast<unsigned int>(count);
        const osg::Matrixd localToClip = localToWorld * mViewProjection;
        unsigned int triangles = 0;
        std::array<float, OcclusionPlaneSet::MaxSupplementalTriangles * 9> clipPositions;
        static constexpr auto indices = [] {
            std::array<unsigned int, OcclusionPlaneSet::MaxSupplementalTriangles * 3> result{};
            for (unsigned int i = 0; i < result.size(); ++i)
                result[i] = i;
            return result;
        }();
        osg::Vec2d min(1., 1.), max(-1., -1.);
        for (std::size_t i = 0; i < count; ++i)
        {
            const auto& triangle = planes.mSupplementalTriangles[i];
            std::array<osg::Vec2d, 3> projected;
            float* clip = clipPositions.data() + triangles * 9;
            if (!projectOccluderVertex(triangle.mVertices[0], localToClip, projected[0], clip)
                || !projectOccluderVertex(triangle.mVertices[1], localToClip, projected[1], clip + 3)
                || !projectOccluderVertex(triangle.mVertices[2], localToClip, projected[2], clip + 6))
                continue;
            const double area = signedDoubleArea(projected[0], projected[1], projected[2]);
            if (!std::isfinite(area) || area == 0. || (area < 0. && !triangle.mTwoSided))
                continue;
            ++triangles;
            for (const auto& vertex : projected)
            {
                min.x() = std::min(min.x(), vertex.x());
                min.y() = std::min(min.y(), vertex.y());
                max.x() = std::max(max.x(), vertex.x());
                max.y() = std::max(max.y(), vertex.y());
            }
        }
        unsigned int width, height;
        getResolution(width, height);
        // The span only gates the batch. Rasterization still uses each original triangle individually.
        if (triangles == 0 || (std::min(1., max.x()) - std::max(-1., min.x())) * width * 0.5 < MinPlaneWidth
            || (std::min(1., max.y()) - std::max(-1., min.y())) * height * 0.5 < MinPlaneHeight)
            return;
        const auto result = mMOC->RenderTriangles(clipPositions.data(), indices.data(), static_cast<int>(triangles),
            nullptr, MaskedOcclusionCulling::BACKFACE_NONE, MaskedOcclusionCulling::CLIP_PLANE_ALL,
            MaskedOcclusionCulling::VertexLayout(12, 4, 8));
        stats.mTrianglesSubmitted += triangles;
        if (result != MaskedOcclusionCulling::VIEW_CULLED)
            ++stats.mContributingSources;
    }

    bool OcclusionCuller::testVisibleAABB(const osg::BoundingBox& worldBB, OcclusionTestType testType) const
    {
        // Every test sees the frame's terrain: merge the worker's buffer before the first one.
        finishAsyncTerrain();
        if (!mFrameActive || !worldBB.valid())
            return true;
        for (unsigned int axis = 0; axis < 3; ++axis)
            if (!std::isfinite(worldBB._min[axis]) || !std::isfinite(worldBB._max[axis]))
                return true;

        ScopedTimer timer(mFrameStats.mOcclusionWorkNanoseconds, mTimingEnabled);

        if (mDiagnosticsEnabled)
        {
            if (testType == OcclusionTestType::CellBounds)
                ++mFrameStats.mCellTests;
            else
                ++mFrameStats.mLiveObjectTests;
        }

        // Project all 8 AABB corners to clip space, find NDC screen rect + minimum w
        const osg::Vec3f corners[8] = {
            osg::Vec3f(worldBB.xMin(), worldBB.yMin(), worldBB.zMin()),
            osg::Vec3f(worldBB.xMax(), worldBB.yMin(), worldBB.zMin()),
            osg::Vec3f(worldBB.xMin(), worldBB.yMax(), worldBB.zMin()),
            osg::Vec3f(worldBB.xMax(), worldBB.yMax(), worldBB.zMin()),
            osg::Vec3f(worldBB.xMin(), worldBB.yMin(), worldBB.zMax()),
            osg::Vec3f(worldBB.xMax(), worldBB.yMin(), worldBB.zMax()),
            osg::Vec3f(worldBB.xMin(), worldBB.yMax(), worldBB.zMax()),
            osg::Vec3f(worldBB.xMax(), worldBB.yMax(), worldBB.zMax()),
        };

        float ndcMinX = 1.0f, ndcMinY = 1.0f;
        float ndcMaxX = -1.0f, ndcMaxY = -1.0f;
        float wMin = std::numeric_limits<float>::max();

        const double* m = mViewProjection.ptr();
        for (int i = 0; i < 8; ++i)
        {
            // Transform to clip space: pos * ViewProjection
            double x = corners[i].x(), y = corners[i].y(), z = corners[i].z();
            float cx = static_cast<float>(x * m[0] + y * m[4] + z * m[8] + m[12]);
            float cy = static_cast<float>(x * m[1] + y * m[5] + z * m[9] + m[13]);
            float cw = static_cast<float>(x * m[3] + y * m[7] + z * m[11] + m[15]);

            if (!std::isfinite(cx) || !std::isfinite(cy) || !std::isfinite(cw))
                return true;
            if (cw > 0.0f)
            {
                float invW = 1.0f / cw;
                float ndcX = cx * invW;
                float ndcY = cy * invW;
                ndcMinX = std::min(ndcMinX, ndcX);
                ndcMinY = std::min(ndcMinY, ndcY);
                ndcMaxX = std::max(ndcMaxX, ndcX);
                ndcMaxY = std::max(ndcMaxY, ndcY);
                wMin = std::min(wMin, cw);
            }
            else
            {
                // Corner is behind camera — conservatively expand to full screen
                ndcMinX = -1.0f;
                ndcMinY = -1.0f;
                ndcMaxX = 1.0f;
                ndcMaxY = 1.0f;
                wMin = std::min(wMin, 0.0001f);
            }
        }

        // Clamp to NDC range
        ndcMinX = std::max(ndcMinX, -1.0f);
        ndcMinY = std::max(ndcMinY, -1.0f);
        ndcMaxX = std::min(ndcMaxX, 1.0f);
        ndcMaxY = std::min(ndcMaxY, 1.0f);

        if (ndcMinX >= ndcMaxX || ndcMinY >= ndcMaxY)
            return true; // degenerate rect, assume visible

        // As for paged chunks: enlarge the rectangle by one MOC pixel and test a slightly nearer depth, to cover
        // rounding. A gap between occluders narrower than one MOC pixel can still close.
        unsigned int width, height;
        getResolution(width, height);
        if (width == 0 || height == 0)
            return true;
        const float padX = 2.f / static_cast<float>(width);
        const float padY = 2.f / static_cast<float>(height);
        ndcMinX = std::max(ndcMinX - padX, -1.0f);
        ndcMinY = std::max(ndcMinY - padY, -1.0f);
        ndcMaxX = std::min(ndcMaxX + padX, 1.0f);
        ndcMaxY = std::min(ndcMaxY + padY, 1.0f);
        wMin = std::max(wMin * 0.999f - 0.02f, 0.0001f);

        if (mDiagnosticsEnabled)
            ++mFrameStats.mRectQueries;
        if (mMOC->TestRect(ndcMinX, ndcMinY, ndcMaxX, ndcMaxY, wMin) != MaskedOcclusionCulling::OCCLUDED)
            return true;

        if (mDiagnosticsEnabled)
        {
            if (testType == OcclusionTestType::CellBounds)
                ++mFrameStats.mCellRejected;
            else
                ++mFrameStats.mLiveObjectsRejected;
        }
        return false;
    }

    bool OcclusionCuller::testVisiblePagedChunk(const osg::BoundingBox& worldBB, PagedChunkOcclusionStats* sample) const
    {
        finishAsyncTerrain();
        if (!canTestPagedChunk(mPagedChunkVisitor) || !worldBB.valid())
            return true;
        if (sample)
            ++sample->mBoundsTested;

        constexpr double infinity = std::numeric_limits<double>::infinity();
        double minX = infinity, minY = infinity, maxX = -infinity, maxY = -infinity;
        double minW = infinity;
        for (unsigned int i = 0; i < 8; ++i)
        {
            const osg::Vec3f v = worldBB.corner(i);
            const osg::Vec4d clip = osg::Vec4d(v.x(), v.y(), v.z(), 1.) * mViewProjection;
            if (!std::isfinite(clip.x()) || !std::isfinite(clip.y()) || !std::isfinite(clip.z())
                || !std::isfinite(clip.w()) || clip.w() <= mPagedNearClip || clip.z() <= -clip.w())
                return true;
            const double x = clip.x() / clip.w();
            const double y = clip.y() / clip.w();
            minX = std::min(minX, x);
            maxX = std::max(maxX, x);
            minY = std::min(minY, y);
            maxY = std::max(maxY, y);
            minW = std::min(minW, clip.w());
        }
        if (minX >= maxX || minY >= maxY || minX >= 1. || maxX <= -1. || minY >= 1. || maxY <= -1.)
            return true;

        // Enlarge the screen rectangle by one MOC pixel and test a slightly nearer depth to cover rounding.
        unsigned int width, height;
        getResolution(width, height);
        if (!width || !height)
            return true;
        const double padX = 2. / width;
        const double padY = 2. / height;
        const double nearW = minW * 0.999 - 0.02;
        if (nearW <= mPagedNearClip || nearW >= std::numeric_limits<float>::max())
            return true;
        if (sample)
            ++sample->mRectQueries;
        if (mEarlyPlaneVisitor && !mFrameStats.mEarlyFirstPageTargetReached)
        {
            mFrameStats.mEarlyFirstPageTargetReached = true;
            mFrameStats.mEarlyPagePlanesBeforeFirstTarget = mFrameStats.mEarlyPagedPlanes.mSubmissions;
            mFrameStats.mEarlyPageSourcesBeforeFirstTarget = mFrameStats.mEarlyPagedPlanes.mContributingSources;
        }
        const float testMinX = static_cast<float>(std::max(-1., minX - padX));
        const float testMinY = static_cast<float>(std::max(-1., minY - padY));
        const float testMaxX = static_cast<float>(std::min(1., maxX + padX));
        const float testMaxY = static_cast<float>(std::min(1., maxY + padY));
        if (mMOC->TestRect(testMinX, testMinY, testMaxX, testMaxY, static_cast<float>(nearW))
            != MaskedOcclusionCulling::OCCLUDED)
            return true;
        if (sample)
            ++sample->mRejected;
        return false;
    }

    void OcclusionCuller::computePixelDepthBuffer(float* depthData) const
    {
        finishAsyncTerrain();
        if (mMOC)
            mMOC->ComputePixelDepthBuffer(depthData, true); // flipY for OpenGL bottom-to-top
    }

    void OcclusionCuller::getResolution(unsigned int& width, unsigned int& height) const
    {
        if (mMOC)
            mMOC->GetResolution(width, height);
        else
        {
            width = 0;
            height = 0;
        }
    }
}
