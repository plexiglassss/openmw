#include "worldshadows.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <span>

#include <osgUtil/CullVisitor>

#include "localshadows.hpp"

namespace
{
    // Smaller lights are not worth mapping.
    constexpr float sMinRadius = 32.f;
    // Radius classes the census counts.
    constexpr float sSmallRadius = 96.f;
    constexpr float sLargeRadius = 256.f;
    // Undrawn faces one frame may fill.
    constexpr unsigned int sFillBudget = 2;
    // A challenger needs this score factor.
    constexpr float sHold = 2.f;
    // Seconds a light keeps a cube it took.
    constexpr double sHoldTime = 2.0;
    // Nearer casters are clipped.
    constexpr float sNearPlane = 8.f;
    // Seconds a cube takes to fade in.
    constexpr float sFade = 0.25f;
    // Seconds a hand-over crossfades two cubes.
    constexpr float sHandover = 0.75f;
    // This far from its origin, redraw.
    constexpr float sSettled = 1.f;
    // Angle at the eye a slow light may drift.
    constexpr float sStepAngle = 1.f / 1024.f;
    // Attachment animation may drift a light's reach.
    constexpr float sReachDrift = 0.002f;
    // Texels a face may lag its casters or its light.
    constexpr float sStaleTexels = 1.f;
    // A housing part's half width, as a share of reach.
    constexpr float sHousingShare = 0.5f;
    // Cubes a weak or shared device keeps.
    constexpr int sBudgetFloor = 8;
    // Fine cubes any device keeps, and at most.
    constexpr int sFineFloor = 1;
    constexpr int sFineCap = 4;
    // Mover cache bytes any discrete device keeps, and at most.
    constexpr std::uint64_t sCacheFloor = std::uint64_t{ 32 } << 20;
    constexpr std::uint64_t sCacheCeiling = std::uint64_t{ 512 } << 20;
    // Atlas growth bytes any device takes, and at most.
    constexpr std::uint64_t sStepFloor = std::uint64_t{ 64 } << 20;
    constexpr std::uint64_t sStepCeiling = std::uint64_t{ 256 } << 20;
    // Rounded frame times may overshoot a whole share.
    constexpr double sShareRounding = 1e-6;
    // Rays that find a light inside geometry.
    constexpr float sBuriedReach = 16.f;
    constexpr int sBuriedHits = 4;
    // Lights the buried test may probe a frame.
    constexpr unsigned int sBuriedTests = 4;
    constexpr std::uint32_t sAllFaces = (1u << SceneUtil::WorldShadowManager::sFaces) - 1u;
    // Camera tags the renderer reads.
    constexpr const char* sContentTag = "clockworkWorldContent";
    constexpr const char* sCacheTag = "clockworkWorldCache";
    constexpr const char* sCacheOpTag = "clockworkWorldCacheOp";

    const std::array<osg::Vec3f, 6> sForward{ osg::Vec3f(1, 0, 0), osg::Vec3f(-1, 0, 0), osg::Vec3f(0, 1, 0),
        osg::Vec3f(0, -1, 0), osg::Vec3f(0, 0, 1), osg::Vec3f(0, 0, -1) };
    const std::array<osg::Vec3f, 6> sUp{ osg::Vec3f(0, 0, 1), osg::Vec3f(0, 0, 1), osg::Vec3f(0, 0, 1),
        osg::Vec3f(0, 0, 1), osg::Vec3f(0, 1, 0), osg::Vec3f(0, 1, 0) };

    // Two cubes per GiB, discrete devices only.
    int worldShadowBudget(std::uint64_t deviceMemory, bool discrete)
    {
        if (!discrete)
            return sBudgetFloor;
        const std::uint64_t halfGigabytes = deviceMemory >> 29;
        const std::uint64_t cap = Vulkan::Bindings::sWorldRecords;
        return std::max(static_cast<int>(std::min(halfGigabytes, cap)), sBudgetFloor);
    }
}

namespace SceneUtil
{
    void ShadowBinCallback::operator()(osg::Node* node, osg::NodeVisitor* nv)
    {
        osgUtil::CullVisitor* cv = static_cast<osgUtil::CullVisitor*>(nv);
        cv->pushStateSet(mBin);
        traverse(node, nv);
        cv->popStateSet();
    }

    FaceContent faceContent(const osg::Camera& camera)
    {
        int content = 0;
        camera.getUserValue(sContentTag, content);
        return static_cast<FaceContent>(std::clamp(content, 0, 2));
    }

    FaceCache faceCache(const osg::Camera& camera, int& layer)
    {
        int cache = 0;
        layer = -1;
        camera.getUserValue(sCacheOpTag, cache);
        camera.getUserValue(sCacheTag, layer);
        return layer >= 0 ? static_cast<FaceCache>(std::clamp(cache, 0, 2)) : FaceCache::None;
    }

    float worldFaceTangent(int size)
    {
        return 1.f / (1.f - 2.f * sWorldGuard / static_cast<float>(std::max(size, 16)));
    }

    osg::Matrixf worldFaceView(const osg::Vec3f& origin, unsigned int face)
    {
        return osg::Matrixf::lookAt(origin, origin + sForward[face], sUp[face]);
    }

    int worldShadowLights(int setting, std::uint64_t deviceMemory, bool discrete, std::uint32_t maxLayers)
    {
        const int lights = setting >= 0 ? setting : worldShadowBudget(deviceMemory, discrete);
        constexpr int spares = WorldShadowManager::sSpares;
        // Six layers a cube, the spares and a step included.
        const int layers = std::max(static_cast<int>(maxLayers / Vulkan::Bindings::sWorldFaces) - spares - 1, 0);
        // Each spare cube takes a record too.
        return std::min({ lights, layers, static_cast<int>(Vulkan::Bindings::sWorldRecords) - spares });
    }

    int worldFineSlots(int mapSize, std::uint64_t deviceMemory, bool discrete)
    {
        if (mapSize >= sWorldFineSize)
            return 0;
        if (!discrete)
            return sFineFloor;
        // One fine cube per 4 GiB, rounded.
        const std::uint64_t slots = (deviceMemory + (std::uint64_t{ 1 } << 31)) >> 32;
        return static_cast<int>(std::clamp<std::uint64_t>(slots, sFineFloor, sFineCap));
    }

    int worldCacheLayers(int mapSize, std::uint64_t budget, bool discrete, std::uint32_t maxLayers)
    {
        // Shared memory leaves moving casters out.
        if (!discrete)
            return 0;
        // A sixty-fourth of the budget, from 32 to 512 MiB.
        const std::uint64_t bytes = std::clamp(budget / 64, sCacheFloor, sCacheCeiling);
        const std::uint64_t size = static_cast<std::uint64_t>(std::max(mapSize, 1));
        // Each layer holds one face of 32-bit depth.
        const std::uint64_t layers = bytes / (size * size * 4);
        return static_cast<int>(
            std::min<std::uint64_t>({ layers, static_cast<std::uint64_t>(WorldShadowManager::sCacheCap), maxLayers }));
    }

    int worldAtlasStep(int mapSize, std::uint64_t budget)
    {
        // A sixty-fourth of the budget, from 64 to 256 MiB.
        const std::uint64_t bytes = std::clamp(budget / 64, sStepFloor, sStepCeiling);
        const std::uint64_t size = static_cast<std::uint64_t>(std::max(mapSize, 1));
        const std::uint64_t cube = size * size * 4 * Vulkan::Bindings::sWorldFaces;
        return static_cast<int>(std::clamp<std::uint64_t>(bytes / cube, 1, Vulkan::Bindings::sWorldRecords + 1));
    }

    bool worldFaceMeets(
        const osg::Vec3f& origin, float reach, unsigned int face, float tangent, const osg::BoundingSphere& sphere)
    {
        if (!sphere.valid())
            return false;
        const osg::Vec3f away = sphere.center() - origin;
        const float radius = sphere.radius();
        if (away.length2() > (reach + radius) * (reach + radius))
            return false;
        const osg::Vec3f& forward = sForward[face];
        const osg::Vec3f& up = sUp[face];
        const osg::Vec3f side = forward ^ up;
        const float depth = away * forward;
        const float slack = radius * std::sqrt(tangent * tangent + 1.f);
        return depth * tangent + slack >= std::abs(away * side) && depth * tangent + slack >= std::abs(away * up);
    }

    bool worldHousing(std::span<const WorldPart> parts, const osg::Vec3f& origin, float reach)
    {
        const float widest = reach * sHousingShare;
        return std::any_of(parts.begin(), parts.end(), [&](const WorldPart& part) {
            const osg::Vec3f away = origin - part.mCenter;
            // Flat parts and light-sized parts hold nothing.
            return std::all_of(part.mAxes.begin(), part.mAxes.end(), [&](const osg::Vec3f& axis) {
                const float extent = axis.length2();
                return extent > 0.f && extent <= widest * widest && std::abs(away * axis) <= extent;
            });
        });
    }

    float lightSourceRadius(const LightSource& light, float fixed, float carried)
    {
        if (light.getCarried())
            return carried;
        // A mesh holds a small flame; meshless lights are glows.
        if (!light.getEmpty())
            return fixed;
        return fixed * std::clamp(light.getRadius() / sGlowRadius, 1.f, sGlowGrowth);
    }

    WorldShadowManager::WorldShadowManager(LightManager& scene, unsigned int casterMask)
        : mScene(&scene)
        , mCasterMask(casterMask)
    {
        mScene->setShadowMasks(true);
        mTangent = worldFaceTangent(mSettings.mMapSize);
        mSets.fill(-1);
    }

    void WorldShadowManager::configure(const Settings& settings)
    {
        // The spare cubes take the last records.
        const int lights = std::min(settings.mLights, static_cast<int>(sRecords) - sSpares);
        // A fine slot holds one cube.
        const int fine = std::clamp(settings.mFine, 0, std::max(lights, 0));
        if (settings.mMapSize != mSettings.mMapSize || lights != mSettings.mLights || fine != mSettings.mFine)
            resetCubes();
        mSettings = settings;
        mSettings.mLights = lights;
        mSettings.mFine = fine;
        mSettings.mCacheLayers = std::clamp(settings.mCacheLayers, 0, sCacheCap);
        // Without a cache, moving casters stay out.
        mSettings.mMovingRate = mSettings.mCacheLayers > 0 ? std::clamp(settings.mMovingRate, 0, 60) : 0;
        // Off frees the cache; shown movers redraw once.
        if (mSettings.mMovingRate == 0 || mCacheLayers > mSettings.mCacheLayers)
        {
            for (Cube& cube : mCubes)
                for (unsigned int face = 0; face < sFaces; ++face)
                    dropCache(cube, face);
            mCacheLayers = 0;
        }
        mTangent = worldFaceTangent(mSettings.mMapSize);
        // The head grows when the receiver compiles.
        mScene->setWorldShadows(mSettings.mEnabled);
    }

    void WorldShadowManager::prepare(bool mode, const osg::Vec3f& eye)
    {
        mMode = mode && mSettings.mEnabled && mSettings.mLights > 0;
        mEye = eye;
    }

    void WorldShadowManager::setCasterScene(osg::Node* node)
    {
        mCasterScene = node;
    }

    void WorldShadowManager::setVisibilityTest(VisibilityTest test)
    {
        mVisible = std::move(test);
    }

    void WorldShadowManager::setCasterProbe(CasterProbe probe)
    {
        mCasters = std::move(probe);
    }

    void WorldShadowManager::setChangeProbe(ChangeProbe probe)
    {
        mChanges = std::move(probe);
    }

    void WorldShadowManager::setMoverProbe(MoverProbe probe)
    {
        mMoverProbe = std::move(probe);
    }

    void WorldShadowManager::clearCubes()
    {
        resetCubes();
        mFill = sFillFrames;
    }

    void WorldShadowManager::resetCubes()
    {
        mCubes = {};
        mRecords = {};
        mStatus = {};
        mBuried.clear();
        mRevision = 0;
        mCacheLayers = 0;
        dropStep();
        mSets.fill(-1);
    }

    bool WorldShadowManager::waiting() const
    {
        return std::any_of(mCubes.begin(), mCubes.end(), [](const Cube& cube) {
            return cube.mLight != nullptr && !cube.mMoving && !cube.mLeaving
                && (cube.mValid | cube.drawnHere()) != sAllFaces;
        });
    }

    int WorldShadowManager::getLayers() const
    {
        const int sets = getLayerCap() / static_cast<int>(sFaces);
        if (mSettings.mGrowth <= 0)
            return sets * static_cast<int>(sFaces);
        // One step at least, so the atlas stays bound.
        const int steps = std::max((mUsedSets + mSettings.mGrowth - 1) / mSettings.mGrowth, 1);
        return std::min(steps * mSettings.mGrowth, sets) * static_cast<int>(sFaces);
    }

    int WorldShadowManager::getMapped() const
    {
        return static_cast<int>(
            std::count_if(mCubes.begin(), mCubes.end(), [](const Cube& cube) { return cube.mLight != nullptr; }));
    }

    bool WorldShadowManager::mapsLight(const LightSource& light) const
    {
        if (!mMode)
            return false;
        return std::any_of(mCubes.begin(), mCubes.end(), [&light](const Cube& cube) {
            // Every face stands, the map full.
            return cube.mLight == &light && cube.mValid == (1u << sFaces) - 1u && cube.mWeight >= 1.f;
        });
    }

    bool WorldShadowManager::buried(const osg::Vec3f& origin) const
    {
        if (!mVisible)
            return false;
        int hits = 0;
        // The near plane clips anything closer.
        for (unsigned int face = 0; face < sFaces; ++face)
            if (!mVisible(origin + sForward[face] * sNearPlane, origin + sForward[face] * sBuriedReach))
                ++hits;
        return hits >= sBuriedHits;
    }

    void WorldShadowManager::collectCandidates(unsigned int frame)
    {
        mCandidates.clear();
        mClasses = {};
        for (const LightManager::LightSourceBound& bound : mLights)
        {
            LightSource* const source = bound.mLightSource;
            const Light& light = *source->getLight(frame);
            const float radius = bound.mWorldBound.radius();
            ++mClasses[radius < sSmallRadius ? 0 : radius < sLargeRadius ? 1 : 2];
            // Paged lights lie beyond the loaded cells.
            if (bound.mDistant)
                continue;
            const float reach = radius * mScene->getLightRadiusMultiplier(*source);
            const float luminance = lightLuminance(*source, light);
            if (luminance <= 0.f || reach < sMinRadius)
                continue;
            const osg::Vec4f& position = light.getPosition();
            const osg::Vec3f origin(position.x(), position.y(), position.z());
            // Clamping would tie lights holding the eye.
            const float distance = (origin - mEye).length() + reach;
            Candidate candidate;
            candidate.mSource = source;
            candidate.mPosition = origin;
            candidate.mReach = reach;
            // Apparent size outweighs brightness, so far lights hand over.
            candidate.mScore = reach * reach / (distance * distance) * std::sqrt(luminance);
            mCandidates.push_back(candidate);
        }
    }

    bool WorldShadowManager::standsClear(const Candidate& candidate, unsigned int& tests)
    {
        const int light = candidate.mSource->getId();
        const auto byLight = [](const Buried& entry, int id) { return entry.mLight < id; };
        auto known = std::lower_bound(mBuried.begin(), mBuried.end(), light, byLight);
        if (known != mBuried.end() && known->mLight == light)
        {
            if ((known->mOrigin - candidate.mPosition).length2() <= sSettled * sSettled)
                return false;
            mBuried.erase(known);
        }
        // Outside a fill, the rest wait a frame.
        if (tests >= sBuriedTests && mFill == 0)
            return false;
        ++tests;
        if (!buried(candidate.mPosition))
            return true;
        known = std::lower_bound(mBuried.begin(), mBuried.end(), light, byLight);
        mBuried.insert(known, Buried{ light, candidate.mPosition });
        return false;
    }

    void WorldShadowManager::selectCubes()
    {
        mHeld.clear();
        for (std::size_t index = 0; index < mCubes.size(); ++index)
            if (mCubes[index].mLight != nullptr)
                mHeld.emplace_back(mCubes[index].mLight.get(), static_cast<int>(index));
        std::sort(mHeld.begin(), mHeld.end());
        // A held light outranks a near challenger.
        for (Candidate& candidate : mCandidates)
        {
            const auto held = std::lower_bound(mHeld.begin(), mHeld.end(), candidate.mSource,
                [](const std::pair<const LightSource*, int>& entry, const LightSource* light) {
                    return entry.first < light;
                });
            if (held == mHeld.end() || held->first != candidate.mSource)
                continue;
            candidate.mCube = held->second;
            candidate.mScore *= sHold;
            // A light that just took its cube keeps it.
            const Cube& cube = mCubes[static_cast<std::size_t>(held->second)];
            candidate.mFresh = !cube.mLeaving && mTime - cube.mSince < sHoldTime;
        }
        std::sort(mCandidates.begin(), mCandidates.end(), [](const Candidate& lhs, const Candidate& rhs) {
            if (lhs.mFresh != rhs.mFresh)
                return lhs.mFresh;
            return lhs.mScore > rhs.mScore;
        });
        const std::size_t lights = static_cast<std::size_t>(std::max(mSettings.mLights, 0));
        // A buried light gives its rank away; outranked holders stay.
        std::size_t kept = 0;
        std::size_t ranked = 0;
        unsigned int tests = 0;
        for (std::size_t index = 0; index < mCandidates.size(); ++index)
        {
            Candidate& candidate = mCandidates[index];
            candidate.mRanked = ranked < lights && (candidate.mCube >= 0 || standsClear(candidate, tests));
            if (candidate.mRanked)
                ++ranked;
            if (candidate.mRanked || candidate.mCube >= 0)
                mCandidates[kept++] = candidate;
        }
        mCandidates.resize(kept);
        enum class Rank
        {
            Gone,
            Ranked,
            Displaced,
        };
        std::array<Rank, sRecords> rank{};
        for (const Candidate& candidate : mCandidates)
            if (candidate.mCube >= 0)
                rank[static_cast<std::size_t>(candidate.mCube)] = candidate.mRanked ? Rank::Ranked : Rank::Displaced;
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            Cube& cube = mCubes[index];
            if (cube.mLight == nullptr)
                continue;
            if (rank[index] == Rank::Ranked)
            {
                cube.mLeaving = false;
                cube.mSuccessor = -1;
                cube.mOutranked = std::numeric_limits<double>::infinity();
            }
            // An outranked light showing nothing frees its cube.
            else if (cube.mWeight <= 0.f)
                cube = {};
        }
        // A displaced light shows until its successor fades in.
        std::vector<std::size_t>& displaced = mDisplaced;
        displaced.clear();
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            Cube& cube = mCubes[index];
            if (cube.mLight == nullptr || rank[index] == Rank::Ranked)
                continue;
            if (!handsOver(index))
                cube.mSuccessor = -1;
            cube.mOutranked = std::min(cube.mOutranked, mTime);
            // Waiting a hand-over without a successor, it fades alone.
            cube.mLeaving = rank[index] == Rank::Gone || cube.mSuccessor >= 0 || mTime - cube.mOutranked >= sHandover;
            if (cube.mLeaving)
                cube.mMoving = false;
            else
                displaced.push_back(index);
        }
        // The weakest displaced light hands over first.
        std::sort(displaced.begin(), displaced.end(),
            [this](std::size_t lhs, std::size_t rhs) { return mCubes[lhs].mScore > mCubes[rhs].mScore; });
        const std::size_t cubes = entries();
        std::size_t free = 0;
        for (const Candidate& candidate : mCandidates)
        {
            Cube* cube = nullptr;
            if (candidate.mCube >= 0)
            {
                cube = &mCubes[static_cast<std::size_t>(candidate.mCube)];
                // Freed or leaving cubes follow no light.
                if (cube->mLight != candidate.mSource || cube->mLeaving)
                    continue;
                // A step under way holds the light at its target.
                const osg::Vec3f& held = candidate.mCube == mStepping ? mStep.mOrigin : cube->mOrigin;
                if ((candidate.mPosition - held).length2() > sSettled * sSettled)
                {
                    cube->mOrigin = candidate.mPosition;
                    cube->mValid = 0;
                    cube->mOpen = 0;
                    cube->mBaked = 0;
                    cube->mCounted = false;
                }
                cube->mMoving = cube->mDrawnOrigin != cube->mOrigin;
            }
            else
            {
                while (free < cubes && mCubes[free].mLight != nullptr)
                    ++free;
                // It waits while every cube shows a light.
                if (free == cubes)
                    continue;
                cube = &mCubes[free];
                cube->mLight = candidate.mSource;
                claimSet(free);
                cube->mOrigin = candidate.mPosition;
                cube->mDrawnOrigin = candidate.mPosition;
                cube->mSince = mTime;
                if (!displaced.empty())
                {
                    Cube& leaving = mCubes[displaced.back()];
                    leaving.mSuccessor = static_cast<int>(free);
                    leaving.mLeaving = true;
                    leaving.mMoving = false;
                    cube->mReplaces = static_cast<int>(displaced.back());
                    cube->mArriving = true;
                    displaced.pop_back();
                }
            }
            cube->mPosition = candidate.mPosition;
            cube->mScore = candidate.mScore;
            const float reach = std::max(candidate.mReach, sNearPlane * 2.f);
            const float multiplier = mScene->getLightRadiusMultiplier(*candidate.mSource);
            const float localReach = candidate.mSource->getRadius() * multiplier;
            const float roundoff = 4.f * std::numeric_limits<float>::epsilon()
                * std::max({ reach, std::abs(candidate.mPosition.x()) * multiplier,
                    std::abs(candidate.mPosition.y()) * multiplier, std::abs(candidate.mPosition.z()) * multiplier });
            const float tolerance = std::max(roundoff, std::max(cube->mReach, reach) * sReachDrift);
            const bool stable = std::isfinite(tolerance) && std::abs(cube->mReach - reach) <= tolerance;
            if (cube->mLocalReach != localReach || !stable)
            {
                // Cached depth depends on the far plane.
                cube->mValid = 0;
                cube->mDrawn = 0;
                cube->mBaked = 0;
                cube->mCounted = false;
                cube->mFilled = false;
                cube->mWeight = 0.f;
                cube->mReach = reach;
                cube->mLocalReach = localReach;
            }
        }
    }

    bool WorldShadowManager::handsOver(std::size_t index) const
    {
        const int next = mCubes[index].mSuccessor;
        if (next < 0)
            return false;
        const Cube& successor = mCubes[static_cast<std::size_t>(next)];
        return successor.mLight != nullptr && !successor.mLeaving && successor.mReplaces == static_cast<int>(index);
    }

    void WorldShadowManager::applyChanges()
    {
        if (!mChanges)
            return;
        mEvents.clear();
        mRevision = mChanges(mRevision, mEvents);
        for (const CasterChange& change : mEvents)
        {
            const osg::BoundingSphere& sphere = change.mBounds;
            // A buried light near a change is tested again.
            std::erase_if(mBuried, [&](const Buried& entry) {
                const float reach = sphere.radius() + sBuriedReach;
                return (entry.mOrigin - sphere.center()).length2() <= reach * reach;
            });
            for (Cube& cube : mCubes)
                applyChange(cube, change);
            if (mStepping >= 0)
                applyChange(mStep, change);
        }
    }

    void WorldShadowManager::applyChange(Cube& cube, const CasterChange& change)
    {
        if (cube.mLight == nullptr || cube.mValid == 0)
            return;
        const osg::BoundingSphere& sphere = change.mBounds;
        const float distance = std::max((sphere.center() - cube.mOrigin).length() - sphere.radius(), sNearPlane);
        // Corner texels cover a third of the centre's angle.
        const float texels = change.mMotion * 1.5f * static_cast<float>(faceSize(cube)) / (mTangent * distance);
        for (unsigned int face = 0; face < sFaces; ++face)
        {
            if ((cube.mValid & (1u << face)) == 0 || !worldFaceMeets(cube.mOrigin, cube.mReach, face, mTangent, sphere))
                continue;
            if (std::isfinite(texels))
            {
                cube.mDrift[face] += texels;
                // Motion under a texel keeps the face.
                if (cube.mDrift[face] < sStaleTexels)
                    continue;
            }
            cube.mValid &= ~(1u << face);
            cube.mBaked &= ~(1u << face);
            cube.mCounted = false;
        }
    }

    void WorldShadowManager::countFaces(Cube& cube)
    {
        cube.mOpen = 0;
        cube.mNearest = std::numeric_limits<float>::infinity();
        if (!mCasters)
            return;
        mBounds.clear();
        mCasters(osg::BoundingSphere(cube.mOrigin, cube.mReach), mBounds);
        for (const osg::BoundingSphere& sphere : mBounds)
        {
            // A caster holding the light gives no distance.
            const float gap = (sphere.center() - cube.mOrigin).length() - sphere.radius();
            if (gap > 0.f && gap < cube.mReach)
                cube.mNearest = std::min(cube.mNearest, std::max(gap, sNearPlane));
        }
        for (unsigned int face = 0; face < sFaces; ++face)
        {
            const bool any = std::any_of(mBounds.begin(), mBounds.end(), [&](const osg::BoundingSphere& sphere) {
                return worldFaceMeets(cube.mOrigin, cube.mReach, face, mTangent, sphere);
            });
            // An empty face needs no draw.
            if (!any)
            {
                cube.mOpen |= 1u << face;
                cube.mDrift[face] = 0.f;
            }
        }
        cube.mValid |= cube.mOpen;
        // An open face drops the depth it held.
        if (cube.mDrawnOrigin == cube.mOrigin)
            cube.mDrawn &= ~(cube.mOpen & ~cube.mShown);
    }

    std::uint32_t WorldShadowManager::wantedFaces(Cube& cube)
    {
        if (!cube.mCounted)
        {
            cube.mCounted = true;
            countFaces(cube);
        }
        return ~cube.mValid & sAllFaces;
    }

    void WorldShadowManager::queueCube(std::size_t index, std::uint32_t faces, unsigned int budget)
    {
        for (unsigned int face = 0; face < sFaces && mQueued < budget; ++face)
            if ((faces & (1u << face)) != 0)
                queueFace(index, face, plainDraw(cubeAt(index), face));
    }

    void WorldShadowManager::queueFace(std::size_t index, unsigned int face, FaceDraw draw)
    {
        mQueue[mQueued] = { static_cast<unsigned int>(index), face, draw };
        ++mQueued;
        cubeAt(index).mQueued |= 1u << face;
    }

    WorldShadowManager::FaceDraw WorldShadowManager::plainDraw(const Cube& cube, unsigned int face) const
    {
        return (cube.mMovers & (1u << face)) != 0 ? FaceDraw::Whole : FaceDraw::Static;
    }

    bool WorldShadowManager::baked(const Cube& cube, unsigned int face)
    {
        const std::uint32_t bit = 1u << face;
        return cube.mFine < 0 && cube.mCache[face] >= 0 && (cube.mBaked & cube.mValid & bit) != 0
            && cube.mDrawnOrigin == cube.mOrigin;
    }

    void WorldShadowManager::dropCache(Cube& cube, unsigned int face)
    {
        cube.mCache[face] = -1;
        cube.mBaked &= ~(1u << face);
    }

    bool WorldShadowManager::claimCache(Cube& cube, unsigned int face)
    {
        if (cube.mFine >= 0)
            return false;
        if (cube.mCache[face] >= 0)
            return true;
        std::array<bool, sCacheCap> held{};
        for (const Cube& other : mCubes)
            for (const int slot : other.mCache)
                if (slot >= 0)
                    held[slot] = true;
        for (int slot = 0; slot < mCacheLayers; ++slot)
            if (!held[slot])
            {
                cube.mCache[face] = slot;
                cube.mBaked &= ~(1u << face);
                return true;
            }
        return false;
    }

    void WorldShadowManager::findMovers(double time)
    {
        mMoverBounds.clear();
        mMoverParts.clear();
        const bool on = mSettings.mMovingRate > 0 && mMoverProbe;
        if (on)
            mMoverProbe(mMoverBounds, mMoverParts);
        int wanted = 0;
        for (Cube& cube : mCubes)
        {
            const bool housed = cube.mHoused;
            cube.mMovers = 0;
            cube.mHoused = false;
            if (cube.mLight == nullptr || cube.mLeaving)
                continue;
            for (const MovingCaster& mover : mMoverBounds)
            {
                // Most movers lie beyond a cube's reach.
                const osg::BoundingSphere& sphere = mover.mBounds;
                const float reach = cube.mReach + sphere.radius();
                if ((sphere.center() - cube.mOrigin).length2() > reach * reach)
                    continue;
                // An object never redraws the light it holds.
                const std::span<const WorldPart> parts = std::span(mMoverParts).subspan(mover.mFirstPart, mover.mParts);
                if (worldHousing(parts, cube.mOrigin, cube.mReach))
                {
                    cube.mHoused = true;
                    continue;
                }
                for (unsigned int face = 0; face < sFaces; ++face)
                    if (worldFaceMeets(cube.mOrigin, cube.mReach, face, mTangent, sphere))
                        cube.mMovers |= 1u << face;
            }
            // A hold change leaves the bake with the wrong casters.
            if (cube.mHoused != housed)
                cube.mBaked = 0;
            // Faces gaining or losing movers redraw at once.
            cube.mPending |= cube.mMovers ^ cube.mShown;
            // Shown faces redraw when due.
            for (unsigned int face = 0; face < sFaces; ++face)
                if ((cube.mMovers & cube.mShown & (1u << face)) != 0 && time >= cube.mDue[face])
                    cube.mPending |= 1u << face;
            cube.mPending &= cube.mMovers | cube.mShown;
            if (cube.mFine < 0)
                wanted += std::popcount(cube.mMovers);
        }
        // Growing loses the cached depth; it grows before any load.
        const int cap = mSettings.mCacheLayers;
        if (wanted > mCacheLayers && mCacheLayers < cap)
        {
            mCacheLayers = std::min((wanted + sCacheStep - 1) / sCacheStep * sCacheStep, cap);
            for (Cube& cube : mCubes)
                cube.mBaked = 0;
        }
    }

    void WorldShadowManager::scheduleMovers(Cube& cube, unsigned int face, bool first)
    {
        const double period = 1.0 / std::max(mSettings.mMovingRate, 1);
        double& due = cube.mDue[face];
        if (first)
        {
            // Golden ratio steps spread entering faces evenly.
            mPhase = std::fmod(mPhase + 0.6180339887498949, 1.0);
            due = mTime + period * mPhase;
            return;
        }
        // Within a period late, the phase holds.
        const double next = due + period;
        due = due <= mTime && next > mTime ? next : mTime + period;
    }

    void WorldShadowManager::queueMovers()
    {
        mPendingFaces.clear();
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            const Cube& cube = mCubes[index];
            if (cube.mLight == nullptr || cube.mMoving || cube.mLeaving)
                continue;
            for (unsigned int face = 0; face < sFaces; ++face)
                if ((cube.mPending & ~cube.mQueued & (1u << face)) != 0)
                    mPendingFaces.push_back({ static_cast<unsigned int>(index), face });
        }
        // A face movers entered or left goes first.
        const auto changed = [this](const Queued& entry) {
            const Cube& cube = mCubes[entry.mCube];
            return ((cube.mMovers ^ cube.mShown) & (1u << entry.mFace)) != 0;
        };
        // Then by time since its draw over distance.
        const double period = 1.0 / std::max(mSettings.mMovingRate, 1);
        const auto urgency = [&](const Queued& entry) {
            const Cube& cube = mCubes[entry.mCube];
            const double age = mTime - cube.mDue[entry.mFace] + period;
            return age / std::max((cube.mOrigin - mEye).length(), 1.f);
        };
        std::sort(mPendingFaces.begin(), mPendingFaces.end(), [&](const Queued& lhs, const Queued& rhs) {
            if (changed(lhs) != changed(rhs))
                return changed(lhs);
            const double left = urgency(lhs);
            const double right = urgency(rhs);
            if (left != right)
                return left > right;
            return lhs.mCube != rhs.mCube ? lhs.mCube < rhs.mCube : lhs.mFace < rhs.mFace;
        });
        unsigned int shown = 0;
        for (const Cube& cube : mCubes)
            shown += static_cast<unsigned int>(std::popcount(cube.mMovers & cube.mShown));
        // A frame takes its share of the rate, plus one.
        const double share
            = std::ceil(static_cast<double>(shown) * mSettings.mMovingRate * mFrameTime - sShareRounding);
        const unsigned int refreshes
            = std::max(mQueued, std::min(mQueued + static_cast<unsigned int>(share) + 1, sViews - sSpareViews));
        const unsigned int first = mQueued;
        for (const Queued& pending : mPendingFaces)
        {
            // One refresh a frame fits beside a moving cube.
            const unsigned int budget = changed(pending) || mQueued == first ? sViews : refreshes;
            if (mQueued >= budget)
                break;
            Cube& cube = mCubes[pending.mCube];
            const unsigned int face = pending.mFace;
            const std::uint32_t bit = 1u << face;
            if ((cube.mMovers & bit) == 0)
            {
                // An open face's layer is never read.
                if ((cube.mOpen & cube.mValid & bit) != 0)
                {
                    cube.mShown &= ~bit;
                    cube.mPending &= ~bit;
                    dropCache(cube, face);
                    continue;
                }
                // The movers left; the cache or a redraw clears them.
                queueFace(pending.mCube, face, baked(cube, face) ? FaceDraw::Overlay : FaceDraw::Static);
                continue;
            }
            // Without a cache layer the face keeps its still casters.
            if (baked(cube, face))
                queueFace(pending.mCube, face, FaceDraw::Overlay);
            else if (!claimCache(cube, face))
                cube.mPending &= ~bit;
            else if (mQueued + 2 <= budget)
            {
                queueFace(pending.mCube, face, FaceDraw::Bake);
                queueFace(pending.mCube, face, FaceDraw::Overlay);
            }
        }
    }

    void WorldShadowManager::setFineSlot(Cube& cube, int slot)
    {
        cube.mFine = slot;
        // The other atlas holds its draws.
        cube.mValid = 0;
        cube.mDrawn = 0;
        cube.mCounted = false;
        for (unsigned int face = 0; face < sFaces; ++face)
            dropCache(cube, face);
    }

    int WorldShadowManager::freeFineSlot() const
    {
        std::array<bool, sRecords> held{};
        for (const Cube& other : mCubes)
            if (other.mFine >= 0)
                held[other.mFine] = true;
        if (mStepping >= 0 && mStep.mFine >= 0)
            held[mStep.mFine] = true;
        for (int slot = 0; slot < mSettings.mFine; ++slot)
            if (!held[slot])
                return slot;
        return -1;
    }

    bool WorldShadowManager::claimFine(std::size_t index)
    {
        Cube& cube = mCubes[index];
        if (cube.mFine >= 0 || mSettings.mFine <= 0)
            return true;
        if (const int slot = freeFineSlot(); slot >= 0)
        {
            setFineSlot(cube, slot);
            return true;
        }
        // A slow light's step gives way first.
        if (mStepping >= 0 && mStep.mFine >= 0)
        {
            const int slot = mStep.mFine;
            dropStep();
            setFineSlot(cube, slot);
            return true;
        }
        // The weakest still or faded holder gives way.
        Cube* victim = nullptr;
        for (Cube& other : mCubes)
        {
            const bool still = !other.mMoving && !other.mLeaving;
            if (other.mFine < 0 || &other == &cube || (other.mWeight > 0.f && !still))
                continue;
            if (victim == nullptr || other.mScore < victim->mScore)
                victim = &other;
        }
        // Without one, it draws at the configured size.
        if (victim == nullptr)
            return true;
        const int slot = victim->mFine;
        const bool shown = victim->mWeight > 0.f;
        setFineSlot(*victim, -1);
        if (!shown)
        {
            setFineSlot(cube, slot);
            return true;
        }
        // A shown holder redraws whole this frame.
        const std::size_t at = static_cast<std::size_t>(victim - mCubes.data());
        queueCube(at, wantedFaces(*victim), sFaces);
        return false;
    }

    void WorldShadowManager::queueMoving()
    {
        // A cube that waited on a slot draws whole.
        const auto moves = [](const Cube& cube) {
            return cube.mLight != nullptr && (cube.mMoving || (cube.mDeferred && !cube.mLeaving));
        };
        // One moving cube: the best scored.
        mMoved = -1;
        std::size_t chosen = mCubes.size();
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            const Cube& cube = mCubes[index];
            if (!moves(cube))
                continue;
            if (chosen == mCubes.size() || cube.mScore > mCubes[chosen].mScore)
                chosen = index;
        }
        // Others fade out rather than tear.
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            if (index != chosen && moves(mCubes[index]))
                mCubes[index].mFilled = false;
            mCubes[index].mDeferred = false;
        }
        if (chosen == mCubes.size())
            return;
        // It reads its last draw a frame longer.
        if (!claimFine(chosen))
        {
            mCubes[chosen].mDeferred = true;
            return;
        }
        mMoved = static_cast<int>(chosen);
        queueCube(chosen, wantedFaces(mCubes[chosen]), sFaces);
    }

    void WorldShadowManager::queueSlowStep()
    {
        if (mFill != 0)
            return;
        // Due steps go by wait over distance, as due faces.
        std::size_t chosen = mCubes.size();
        double most = -1.;
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            Cube& cube = mCubes[index];
            if (cube.mLight == nullptr || cube.mMoving || cube.mLeaving)
                continue;
            if ((cube.mPosition - cube.mOrigin).length() <= slowStep(cube))
            {
                cube.mStepDue = std::numeric_limits<double>::infinity();
                continue;
            }
            cube.mStepDue = std::min(cube.mStepDue, mTime);
            if (!cube.mFilled || (cube.mValid | cube.drawnHere()) != sAllFaces)
                continue;
            const double wait = mTime - cube.mStepDue + mFrameTime;
            const double urgency = wait / std::max((cube.mOrigin - mEye).length(), 1.f);
            if (urgency > most)
            {
                chosen = index;
                most = urgency;
            }
        }
        // A step under way goes on, unless it fits whole.
        if (mStepping >= 0)
        {
            const auto index = static_cast<std::size_t>(mStepping);
            if (mCubes[index].mStepDue <= mTime && stepInPlace(index))
                dropStep();
            else
                queueStep();
            return;
        }
        if (chosen == mCubes.size() || stepInPlace(chosen))
            return;
        startStep(chosen);
        queueStep();
    }

    float WorldShadowManager::slowStep(const Cube& cube) const
    {
        const osg::Vec3f& position = cube.mPosition;
        // Float coordinates hold no finer motion.
        const float rounding = 4.f * std::numeric_limits<float>::epsilon()
            * std::max({ std::abs(position.x()), std::abs(position.y()), std::abs(position.z()), 1.f });
        float step = std::min((position - mEye).length() * sStepAngle, sSettled);
        // A housing or near caster magnifies steps on far receivers.
        const float nearest = cube.mHoused ? sNearPlane : cube.mNearest;
        if (nearest < cube.mReach)
        {
            // Edges at the reach move a corner texel at most.
            const float texel = mTangent * nearest / (1.5f * static_cast<float>(faceSize(cube)));
            step = std::min(step, sStaleTexels * texel * cube.mReach / (cube.mReach - nearest));
        }
        return std::max(step, rounding);
    }

    bool WorldShadowManager::stepInPlace(std::size_t index)
    {
        Cube& cube = mCubes[index];
        // A queued overlay loads this origin's depth.
        if (!cube.mFilled || (cube.mValid | cube.drawnHere()) != sAllFaces
            || (cube.mQueued & (cube.mMovers | cube.mShown)) != 0)
            return false;
        const Cube before = cube;
        // A free fine slot takes it; none is taken away.
        if (cube.mFine < 0)
            if (const int slot = freeFineSlot(); slot >= 0)
                setFineSlot(cube, slot);
        cube.mOrigin = cube.mPosition;
        cube.mValid = 0;
        cube.mOpen = 0;
        cube.mBaked = 0;
        cube.mPending |= cube.mMovers | cube.mShown;
        cube.mCounted = false;
        // The whole cube draws this frame or none of it.
        const std::uint32_t faces = wantedFaces(cube) & ~cube.mQueued;
        if (static_cast<unsigned int>(std::popcount(faces)) > sViews - mQueued)
        {
            cube = before;
            return false;
        }
        queueCube(index, faces, sViews);
        cube.mStepDue = std::numeric_limits<double>::infinity();
        return true;
    }

    void WorldShadowManager::startStep(std::size_t index)
    {
        const Cube& cube = mCubes[index];
        mStep = {};
        mStep.mLight = cube.mLight;
        mStep.mOrigin = cube.mPosition;
        mStep.mDrawnOrigin = cube.mPosition;
        mStep.mPosition = cube.mPosition;
        mStep.mReach = cube.mReach;
        mStep.mLocalReach = cube.mLocalReach;
        // A free fine slot takes it, as in place.
        mStep.mFine = freeFineSlot();
        mStepping = static_cast<int>(index);
        claimSet(sStep);
    }

    void WorldShadowManager::queueStep()
    {
        // Its draws take the moving casters the cube meets.
        mStep.mMovers = mCubes[static_cast<std::size_t>(mStepping)].mMovers;
        queueCube(sStep, wantedFaces(mStep) & ~mStep.drawnHere() & ~mStep.mQueued, sViews);
    }

    void WorldShadowManager::finishStep()
    {
        const auto index = static_cast<std::size_t>(mStepping);
        Cube& cube = mCubes[index];
        if (mStep.mFine < 0)
        {
            // The cube's layers become the spare set.
            const int own = layerSet(index);
            mSets[index] = layerSet(sStep);
            mSets[sStep] = own;
            // Its cache layers bake again at this origin.
            mStep.mCache = cube.mCache;
        }
        mStep.mPosition = cube.mPosition;
        mStep.mScore = cube.mScore;
        mStep.mWeight = cube.mWeight;
        mStep.mFilled = cube.mFilled;
        mStep.mMovers = cube.mMovers;
        mStep.mHoused = cube.mHoused;
        mStep.mPending = cube.mMovers ^ mStep.mShown;
        cube = mStep;
        for (CulledFace& culled : mCulled)
            if (culled.mCube == sStep)
                culled.mCube = static_cast<unsigned int>(index);
        dropStep();
    }

    void WorldShadowManager::dropStep()
    {
        mStep = {};
        mStepping = -1;
        std::erase_if(mCulled, [](const CulledFace& culled) { return culled.mCube == sStep; });
    }

    int WorldShadowManager::layerSet(std::size_t index) const
    {
        if (mSets[index] >= 0)
            return mSets[index];
        // The step's set follows the cubes' and the spares'.
        return index < mCubes.size() ? static_cast<int>(index) : mSettings.mLights + sSpares;
    }

    void WorldShadowManager::claimSet(std::size_t index)
    {
        // Sets of cubes without lights hold nothing read.
        std::array<bool, sRecords + 1> held{};
        const std::size_t cubes = entries();
        for (std::size_t other = 0; other < cubes; ++other)
            if (other != index && mCubes[other].mLight != nullptr)
                held[static_cast<std::size_t>(layerSet(other))] = true;
        if (index != sStep && mStepping >= 0)
            held[static_cast<std::size_t>(layerSet(sStep))] = true;
        const int lowest = static_cast<int>(std::find(held.begin(), held.end(), false) - held.begin());
        const int own = layerSet(index);
        for (std::size_t other = 0; lowest < own && other <= cubes; ++other)
        {
            // The lowest set's holder takes this one's.
            const std::size_t holder = other < cubes ? other : static_cast<std::size_t>(sStep);
            if (holder == index || layerSet(holder) != lowest)
                continue;
            mSets[holder] = own;
            mSets[index] = lowest;
            break;
        }
        mUsedSets = std::max(mUsedSets, layerSet(index) + 1);
    }

    void WorldShadowManager::queueFaces()
    {
        mQueued = 0;
        for (Cube& cube : mCubes)
            cube.mQueued = 0;
        mStep.mQueued = 0;
        if (mStepping >= 0)
        {
            const Cube& cube = mCubes[static_cast<std::size_t>(mStepping)];
            // A step ends when its cube moves, leaves or resizes.
            if (mFill != 0 || cube.mLight != mStep.mLight || cube.mMoving || cube.mLeaving
                || cube.mReach != mStep.mReach || cube.mLocalReach != mStep.mLocalReach)
                dropStep();
            else if (mStep.mCounted && (mStep.drawnHere() | mStep.mOpen) == sAllFaces)
                finishStep();
        }
        queueMoving();
        // A fill draws at every view.
        const unsigned int budget = mFill != 0 ? sViews : std::min(mQueued + sFillBudget, sViews);
        mWaiting.clear();
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            const Cube& cube = mCubes[index];
            if (cube.mLight != nullptr && !cube.mMoving && !cube.mLeaving
                && (cube.mValid | cube.drawnHere()) != sAllFaces)
                mWaiting.push_back(index);
        }
        const auto nearer = [this](std::size_t lhs, std::size_t rhs) {
            return (mCubes[lhs].mOrigin - mEye).length2() < (mCubes[rhs].mOrigin - mEye).length2();
        };
        // Faces never drawn first, nearest cube first.
        std::sort(mWaiting.begin(), mWaiting.end(), nearer);
        for (std::size_t index = 0; index < mWaiting.size() && mQueued < budget; ++index)
        {
            Cube& cube = mCubes[mWaiting[index]];
            const std::uint32_t wanted = wantedFaces(cube);
            queueCube(mWaiting[index], wanted & ~cube.drawnHere() & ~cube.mQueued, budget);
        }
        queueMovers();
        if (mQueued >= sViews)
            return;
        mStale.clear();
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            const Cube& cube = mCubes[index];
            if (cube.mLight == nullptr || cube.mMoving || cube.mLeaving)
                continue;
            // Faces with moving casters redraw at the rate.
            const std::uint32_t stale = cube.drawnHere() & ~cube.mValid & ~cube.mMovers;
            for (unsigned int face = 0; face < sFaces; ++face)
                if ((stale & (1u << face)) != 0)
                    mStale.push_back({ static_cast<unsigned int>(index), face });
        }
        const auto older = [&](const Queued& lhs, const Queued& rhs) {
            const unsigned int left = mCubes[lhs.mCube].mDrawnFrame[lhs.mFace];
            const unsigned int right = mCubes[rhs.mCube].mDrawnFrame[rhs.mFace];
            if (left != right)
                return left < right;
            if (lhs.mCube != rhs.mCube)
                return nearer(lhs.mCube, rhs.mCube);
            return lhs.mFace < rhs.mFace;
        };
        auto first = mStale.begin();
        if (first != mStale.end())
        {
            std::iter_swap(first, std::min_element(first, mStale.end(), older));
            ++first;
        }
        // Reserve one stale view for global fairness.
        std::sort(first, mStale.end(), [&](const Queued& lhs, const Queued& rhs) {
            const float leftScore = mCubes[lhs.mCube].mScore;
            const float rightScore = mCubes[rhs.mCube].mScore;
            if (leftScore != rightScore)
                return leftScore > rightScore;
            return older(lhs, rhs);
        });
        for (std::size_t index = 0; index < mStale.size() && mQueued < sViews; ++index)
        {
            const Queued& stale = mStale[index];
            Cube& cube = mCubes[stale.mCube];
            // A recount can leave the face open.
            const std::uint32_t wanted = wantedFaces(cube);
            queueCube(stale.mCube, wanted & cube.drawnHere() & ~cube.mQueued & (1u << stale.mFace), sViews);
        }
        queueSlowStep();
    }

    void WorldShadowManager::createCameras()
    {
        for (unsigned int parity = 0; parity < mCameras.size(); ++parity)
            for (unsigned int view = 0; view < sViews; ++view)
            {
                if (mCameras[parity][view] != nullptr)
                    continue;
                osg::ref_ptr<osg::Camera> camera = new osg::Camera;
                camera->setName("WorldShadowCamera");
                camera->setUserValue("clockworkWorldFace", static_cast<int>(view));
                camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
                camera->setRenderOrder(osg::Camera::PRE_RENDER, 0);
                camera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
                camera->setImplicitBufferAttachmentMask(0, 0);
                camera->setClearMask(0);
                camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
                camera->setCullingMode(osg::CullSettings::VIEW_FRUSTUM_CULLING);
                camera->setCullMask(mCasterMask);
                mCameras[parity][view] = camera;
            }
    }

    void WorldShadowManager::aimCamera(osg::Camera& camera, const Cube& cube, unsigned int face) const
    {
        const float near = sNearPlane;
        const float far = std::max(cube.mReach, near * 2.f);
        const float half = near * mTangent;
        camera.setViewMatrix(worldFaceView(cube.mOrigin, face));
        camera.setProjectionMatrix(osg::Matrixf::frustum(-half, half, -half, half, near, far));
        camera.setViewport(0, 0, faceSize(cube), faceSize(cube));
    }

    std::uint32_t WorldShadowManager::firstLayer(std::size_t index) const
    {
        const int fine = cubeAt(index).mFine;
        return static_cast<std::uint32_t>(fine >= 0 ? fine : layerSet(index)) * sFaces;
    }

    void WorldShadowManager::update(unsigned int frame, double time)
    {
        mFrameTime = std::clamp(time - mTime, 0., 0.1);
        mTime = time;
        mUpdateFrame = frame;
        createCameras();
        if (!mMode)
        {
            if (getMapped() > 0)
                resetCubes();
            mQueued = 0;
            mMoved = -1;
            mClasses = {};
            mScene->setWorldRecords(frame, {});
            return;
        }
        mScene->getShadowLights(frame, osg::BoundingSphere(mEye, mSettings.mDistance), mLights);
        collectCandidates(frame);
        selectCubes();
        applyChanges();
        findMovers(time);
        queueFaces();
        osg::Node* const casters = mCasterScene != nullptr ? mCasterScene.get() : mScene.get();
        for (unsigned int view = 0; view < mQueued; ++view)
        {
            osg::Camera& camera = *mCameras[frame % 2][view];
            const Queued& queued = mQueue[view];
            const Cube& cube = cubeAt(queued.mCube);
            aimCamera(camera, cube, queued.mFace);
            camera.setUserValue("clockworkWorldLayer", static_cast<int>(firstLayer(queued.mCube) + queued.mFace));
            camera.setUserValue("clockworkWorldFine", cube.mFine >= 0);
            const FaceDraw draw = queued.mDraw;
            const FaceContent content = draw == FaceDraw::Overlay ? FaceContent::Movers
                : draw == FaceDraw::Whole                         ? FaceContent::All
                                                                  : FaceContent::Static;
            const FaceCache cache = draw == FaceDraw::Bake ? FaceCache::Store
                : draw == FaceDraw::Overlay                ? FaceCache::Load
                                                           : FaceCache::None;
            camera.setUserValue(sContentTag, static_cast<int>(content));
            camera.setUserValue(sCacheOpTag, static_cast<int>(cache));
            camera.setUserValue(sCacheTag, cube.mCache[queued.mFace]);
            if (camera.getNumChildren() != 1 || camera.getChild(0) != casters)
            {
                camera.removeChildren(0, camera.getNumChildren());
                camera.addChild(casters);
            }
        }
        updateWeights();
        mRecords = {};
        mStatus = {};
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            const Cube& cube = mCubes[index];
            if (cube.mLight == nullptr)
                continue;
            const std::uint32_t queued = cube.mQueued;
            // Receivers read only faces a draw filled.
            const bool here = cube.mDrawnOrigin == cube.mOrigin || queued != 0;
            const std::uint32_t drawn = cube.drawnHere() | queued;
            const float far = std::max(cube.mReach, sNearPlane * 2.f);
            Record& record = mRecords[index];
            record.mOrigin = here ? cube.mOrigin : cube.mDrawnOrigin;
            record.mDepthScale = far / (far - sNearPlane);
            record.mDepthBias = sNearPlane * far / (far - sNearPlane);
            record.mLayer = firstLayer(index) | (cube.mFine >= 0 ? sFineLayer : 0u);
            // A face holding moving casters is read.
            record.mOpen = here ? ((cube.mOpen & ~cube.mShown) | ~drawn) & sAllFaces : ~cube.mDrawn & sAllFaces;
            record.mWeight = cube.mWeight;
            record.mSource = lightSourceRadius(*cube.mLight, mSettings.mSourceRadius, mSettings.mCarriedSourceRadius);
            Status& status = mStatus[index];
            status.mScore = cube.mScore;
            status.mReach = cube.mReach;
            status.mLight = cube.mLight->getId();
            status.mValid = cube.mValid;
            status.mMoving = cube.mMoving;
            status.mFine = cube.mFine >= 0;
            cube.mLight->setShadowMask(frame,
                cube.mLight->getShadowMask(frame)
                    | ((static_cast<unsigned int>(index) + 1u) << Vulkan::Bindings::sShadowSlots));
        }
        mScene->setWorldRecords(frame,
            std::span(reinterpret_cast<const unsigned int*>(mRecords.data()),
                mRecords.size() * Vulkan::Bindings::sWorldWords));
    }

    void WorldShadowManager::updateWeights()
    {
        const float fade = static_cast<float>(mFrameTime) / sFade;
        const float handover = static_cast<float>(mFrameTime) / sHandover;
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            Cube& cube = mCubes[index];
            if (cube.mLight == nullptr)
                continue;
            // It fades in once every face has drawn or stands.
            cube.mFilled = cube.mFilled || (cube.mValid | cube.drawnHere() | cube.mQueued) == sAllFaces;
            if (cube.mLeaving && handsOver(index))
                continue;
            const float target = cube.mFilled && !cube.mLeaving ? 1.f : 0.f;
            const float step = cube.mArriving ? handover : fade;
            // A fill shows each cube at once.
            if (mFill != 0 && target == 1.f)
                cube.mWeight = 1.f;
            else
                cube.mWeight += std::clamp(target - cube.mWeight, -step, step);
            cube.mArriving = cube.mArriving && cube.mWeight < 1.f;
        }
        // A leaving light shows what its successor does not.
        for (std::size_t index = 0; index < mCubes.size(); ++index)
        {
            Cube& cube = mCubes[index];
            if (cube.mLight != nullptr && cube.mLeaving && handsOver(index))
                cube.mWeight = std::min(cube.mWeight, 1.f - mCubes[static_cast<std::size_t>(cube.mSuccessor)].mWeight);
        }
    }

    void WorldShadowManager::cullFaces(osgUtil::CullVisitor& cv, osg::StateSet& casting, osg::StateSet& bin)
    {
        const unsigned int frame = cv.getTraversalNumber();
        // One traversal a frame draws the queue.
        if (!mMode || frame != mUpdateFrame || frame == mCullFrame)
            return;
        // Nothing queued leaves nothing to fill.
        if (mQueued == 0)
        {
            mFill = 0;
            return;
        }
        mCullFrame = frame;
        // Frames in flight can still be dropped.
        constexpr unsigned int kept = 4;
        std::erase_if(mCulled, [&](const CulledFace& culled) { return culled.mFrame + kept < frame; });
        cv.pushStateSet(&casting);
        for (unsigned int view = 0; view < mQueued; ++view)
        {
            osg::Camera& camera = *mCameras[frame % 2][view];
            if (!camera.getCullCallback())
                camera.setCullCallback(new ShadowBinCallback(&bin));
            camera.accept(cv);
            // A face stands once a cull draws it.
            const Queued& queued = mQueue[view];
            Cube& cube = cubeAt(queued.mCube);
            const std::uint32_t bit = 1u << queued.mFace;
            // An overlay keeps the static depth it loads.
            if (queued.mDraw != FaceDraw::Overlay)
            {
                cube.mValid |= bit;
                cube.mDrift[queued.mFace] = 0.f;
            }
            if (cube.mDrawnOrigin != cube.mOrigin)
            {
                cube.mDrawnOrigin = cube.mOrigin;
                cube.mDrawn = 0;
            }
            cube.mDrawn |= bit;
            cube.mDrawnFrame[queued.mFace] = frame;
            if (queued.mDraw == FaceDraw::Bake)
                cube.mBaked |= bit;
            else if (queued.mDraw != FaceDraw::Overlay)
                cube.mBaked &= ~bit;
            if (queued.mDraw != FaceDraw::Bake)
            {
                const bool movers = queued.mDraw != FaceDraw::Static && (cube.mMovers & bit) != 0;
                if (movers)
                    scheduleMovers(cube, queued.mFace, (cube.mShown & bit) == 0);
                cube.mShown = movers ? cube.mShown | bit : cube.mShown & ~bit;
                cube.mPending &= ~bit;
                if (!movers)
                    dropCache(cube, queued.mFace);
            }
            mCulled.push_back({ frame, queued.mCube, queued.mFace, cube.mLight.get(), cube.mOrigin, cube.mFine });
        }
        cv.popStateSet();
        if (mFill != 0)
            mFill = waiting() ? mFill - 1 : 0;
    }

    void WorldShadowManager::discardFrame(unsigned int frame)
    {
        for (const CulledFace& culled : mCulled)
        {
            Cube& cube = cubeAt(culled.mCube);
            const bool redrawn = std::any_of(mCulled.begin(), mCulled.end(), [&](const CulledFace& later) {
                return later.mFrame > frame && later.mCube == culled.mCube && later.mFace == culled.mFace;
            });
            // A moved cube or a later draw keeps the face.
            if (culled.mFrame != frame || redrawn || cube.mLight != culled.mLight || cube.mDrawnOrigin != culled.mOrigin
                || cube.mFine != culled.mFine)
                continue;
            cube.mValid &= ~(1u << culled.mFace);
            cube.mDrawn &= ~(1u << culled.mFace);
            cube.mBaked &= ~(1u << culled.mFace);
            cube.mPending |= (cube.mMovers | cube.mShown) & (1u << culled.mFace);
        }
        std::erase_if(mCulled, [&](const CulledFace& culled) { return culled.mFrame == frame; });
    }
}
