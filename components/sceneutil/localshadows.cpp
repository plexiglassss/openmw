#include "localshadows.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include <osg/ComputeBoundsVisitor>
#include <osg/Vec2f>
#include <osgParticle/ParticleSystem>
#include <osgUtil/CullVisitor>

#include <components/misc/strings/algorithm.hpp>

#include "lightcontroller.hpp"
#include "riggeometry.hpp"
#include "worldshadows.hpp"

namespace
{
    // Nearer casters are clipped, wider ones cut.
    constexpr float sSlotNear = 8.f;
    constexpr float sSlotSlope = 1.75f;
    // Without a known limb, a held light clips the hand.
    constexpr float sHeldNear = 32.f;
    // World units per cell, by lattice.
    constexpr std::array<float, SceneUtil::LocalShadowManager::sFloorLevels> sFloorCell{ 64.f, 256.f };
    // Feet this close share a lattice.
    constexpr float sFloorLevel = 16.f;
    // Physics rays one frame may spend.
    constexpr int sFloorRays = 32;
    // Cells kept before the cache clears.
    constexpr std::size_t sFloorCache = 65536;
    // A challenger needs this score factor.
    constexpr float sSlotHold = 2.f;
    // Seconds a caster keeps a light it took.
    constexpr double sSlotHoldTime = 2.0;
    // Seconds a slot fades, and a hand-over crossfades.
    constexpr float sSlotFade = 0.25f;
    constexpr float sSlotHandover = 0.5f;
    // Probes of one cell, in cell sizes.
    constexpr std::array<std::array<float, 2>, 5> sFloorProbes{ { { 0.f, 0.f }, { 0.375f, 0.f }, { -0.375f, 0.f },
        { 0.f, 0.375f }, { 0.f, -0.375f } } };

    /// The multiplier extended reach applies.
    float reachFactor(const SceneUtil::LocalShadowManager::Settings& settings)
    {
        return settings.mExtendedReach ? std::max(settings.mReachMultiplier, 1.f) : 1.f;
    }

    // Skip particles and unbounded parts.
    struct CasterBoundsVisitor : osg::ComputeBoundsVisitor
    {
        CasterBoundsVisitor()
            : osg::ComputeBoundsVisitor(TRAVERSE_ACTIVE_CHILDREN)
        {
        }

        void apply(osg::Drawable& drawable) override
        {
            if (dynamic_cast<osgParticle::ParticleSystem*>(&drawable))
                return;
            const osg::BoundingBox& box = drawable.getBoundingBox();
            if (!box.valid() || !(box.radius() < 65536.f))
                return;
            osg::BoundingBox world;
            for (unsigned int corner = 0; corner < 8; ++corner)
            {
                const osg::Vec3f point = box.corner(corner);
                world.expandBy(_matrixStack.empty() ? point : point * _matrixStack.back());
            }
            if (std::isfinite(world.radius()))
                _bb.expandBy(world);
        }
    };

    osg::Matrixf viewAlong(const osg::Vec3f& eye, const osg::Vec3f& direction)
    {
        const osg::Vec3f up = std::abs(direction.z()) > 0.95f ? osg::Vec3f(0, 1, 0) : osg::Vec3f(0, 0, 1);
        return osg::Matrixf::lookAt(eye, eye + direction, up);
    }

    /// Aims between the box's outer corners, from its nearest point.
    osg::Vec3f centerAim(const osg::Vec3f& eye, const osg::Vec3f& direction, const osg::BoundingBox& box)
    {
        const osg::Matrixf view = viewAlong(eye, direction);
        osg::Vec2f low(osg::PI_2f, osg::PI_2f);
        osg::Vec2f high(-osg::PI_2f, -osg::PI_2f);
        for (unsigned int i = 0; i < 8; ++i)
        {
            // Every corner lies ahead of the nearest point.
            const osg::Vec3f corner = box.corner(i) * view;
            for (int axis = 0; axis < 2; ++axis)
            {
                const float angle = std::atan2(corner[axis], -corner.z());
                low[axis] = std::min(low[axis], angle);
                high[axis] = std::max(high[axis], angle);
            }
        }
        const osg::Vec2f middle = (low + high) * 0.5f;
        osg::Vec3f aim = osg::Matrixf::transform3x3(view, osg::Vec3f(std::tan(middle.x()), std::tan(middle.y()), -1.f));
        aim.normalize();
        return aim;
    }

    float smoothWeight(float value)
    {
        value = std::clamp(value, 0.f, 1.f);
        return value * value * (3.f - 2.f * value);
    }

}

namespace SceneUtil
{
    float lightLuminance(const LightSource& source, const Light& light)
    {
        osg::Vec4f colour = light.getDiffuse();
        for (const osg::Callback* callback = source.getUpdateCallback(); callback;
             callback = callback->getNestedCallback())
            if (const auto* controller = dynamic_cast<const LightController*>(callback))
            {
                colour = controller->getDiffuse() * source.getActorFade();
                break;
            }
        if (source.getActorFade() <= 0.f || colour.r() < 0.f || colour.g() < 0.f || colour.b() < 0.f)
            return -1.f;
        return 0.2126f * colour.r() + 0.7152f * colour.g() + 0.0722f * colour.b();
    }

    bool withinLimb(const osg::Node* node, const osg::Node& limb)
    {
        for (; node != nullptr; node = node->getNumParents() != 0 ? node->getParent(0) : nullptr)
            if (node == &limb)
                return true;
        return false;
    }

    bool withinLimb(const RigGeometry& rig, const osg::Node& limb)
    {
        if (withinLimb(static_cast<const osg::Node*>(&rig), limb))
            return true;
        const std::size_t bones = rig.getBoneCount();
        for (std::size_t bone = 0; bone < bones; ++bone)
            if (!withinLimb(rig.getBoneNode(bone), limb))
                return false;
        return bones != 0;
    }

    LocalShadowManager::LocalShadowManager(LightManager& scene, unsigned int worldMask)
        : mScene(&scene)
        , mBlockerMask(worldMask)
    {
        mScene->setShadowMasks(true);
    }

    int LocalShadowManager::getAtlasRows() const
    {
        return (std::max(mSlotCount, 1) + static_cast<int>(sColumns) - 1) / static_cast<int>(sColumns);
    }

    void LocalShadowManager::configure(const Settings& settings)
    {
        // Each caster keeps a spare slot for hand-overs.
        const int slots = std::min<int>(settings.mCasters * (settings.mLights + 1), sMaxSlots);
        if (settings.mMapSize != mSettings.mMapSize || slots != mSlotCount || settings.mBlockers != mSettings.mBlockers)
            mFrames = {};
        mSettings = settings;
        mSlotCount = slots;
        for (unsigned int i = mSlotCount; i < sMaxSlots; ++i)
            mSlots[i] = {};
    }

    void LocalShadowManager::prepare(bool mode, const osg::Vec3f& eye, unsigned int casterMask, bool outdoors)
    {
        mMode = mode;
        mOutdoors = outdoors;
        mEye = eye;
        mCasterMask = casterMask;
    }

    void LocalShadowManager::limitToLight(const LightSource* light)
    {
        mOnlyLight = light;
    }

    void LocalShadowManager::clearCasters()
    {
        mCasters.clear();
    }

    void LocalShadowManager::addCaster(PositionAttitudeTransform* caster, bool player)
    {
        if (caster && (caster->getNodeMask() & mCasterMask))
            mCasters.push_back({ caster, (caster->getPosition() - mEye).length(), player });
    }

    void LocalShadowManager::setGpuNode(osg::Node* node)
    {
        mGpuNode = node;
    }

    void LocalShadowManager::setBlockerScene(osg::Node* node)
    {
        mBlockerScene = node;
    }

    void LocalShadowManager::setBlockerMask(unsigned int mask)
    {
        mBlockerMask = mask;
    }

    void LocalShadowManager::clearFloors()
    {
        mFloors.clear();
        for (Slot& slot : mSlots)
            slot.mFloorKnown = {};
    }

    void LocalShadowManager::setVisibilityTest(VisibilityTest test)
    {
        mVisible = std::move(test);
        mSights.clear();
        clearFloors();
    }

    void LocalShadowManager::setWorldShadows(const WorldShadowManager* world)
    {
        mWorldShadows = world;
    }

    void LocalShadowManager::setLimbRoots(std::vector<std::string> names)
    {
        mLimbRoots = std::move(names);
    }

    /// The nearest named limb between the light and its caster.
    const osg::Node* LocalShadowManager::carryingLimb(const LightSource& light, const osg::Node& caster) const
    {
        const auto named = [this](const osg::Node& node) {
            return std::any_of(mLimbRoots.begin(), mLimbRoots.end(),
                [&](const std::string& name) { return Misc::StringUtils::ciEqual(node.getName(), name); });
        };
        const osg::Node* limb = nullptr;
        for (const osg::Node* node = &light; node != nullptr;
             node = node->getNumParents() != 0 ? node->getParent(0) : nullptr)
        {
            if (node == &caster)
                return limb;
            if (limb == nullptr && named(*node))
                limb = node;
        }
        return nullptr;
    }

    bool LocalShadowManager::testSight(const osg::Vec3f& from, const osg::BoundingBox& caster) const
    {
        const osg::Vec3f centre = caster.center();
        // A fixture rim may hide the centre, not the head.
        for (const osg::Vec3f& to : { centre, osg::Vec3f(centre.x(), centre.y(), caster.zMax()) })
        {
            osg::Vec3f direction = to - from;
            const float length = direction.normalize();
            // Start past the fixture holding the light.
            if (length <= 32.f || mVisible(from + direction * 16.f, to))
                return true;
        }
        return false;
    }

    bool LocalShadowManager::lightSees(const LightSource& light, const osg::Vec3f& from, const osg::Node& caster,
        const osg::BoundingBox& bounds, unsigned int frame)
    {
        if (!mVisible)
            return true;
        for (Sight& sight : mSights)
        {
            if (sight.mLight != &light || sight.mCaster != &caster)
                continue;
            if (frame - sight.mFrame < 15)
                return sight.mVisible;
            sight.mFrame = frame;
            sight.mVisible = testSight(from, bounds);
            return sight.mVisible;
        }
        mSights.push_back({ &light, &caster, frame, testSight(from, bounds) });
        return mSights.back().mVisible;
    }

    void LocalShadowManager::collectCandidates(unsigned int frame)
    {
        mCandidates.clear();
        for (const LightManager::LightSourceBound& light : mLights)
        {
            LightSource* source = light.mLightSource;
            if (mOnlyLight != nullptr && source != mOnlyLight)
                continue;
            const Light& data = *source->getLight(frame);
            const float radius = light.mWorldBound.radius() * mScene->getLightRadiusMultiplier(*source);
            const float luminance = lightLuminance(*source, data);
            if (luminance < 0.f || radius <= 0.f)
                continue;
            const osg::Vec4f& position = data.getPosition();
            mCandidates.push_back({ source, osg::Vec3f(position.x(), position.y(), position.z()), radius, luminance,
                data.getConstantAttenuation(), data.getLinearAttenuation(), data.getQuadraticAttenuation() });
        }
    }

    /// Brightness at the caster box.
    float LocalShadowManager::candidateScore(const LightCandidate& light, const osg::BoundingBox& caster) const
    {
        osg::Vec3f closest;
        for (int axis = 0; axis < 3; ++axis)
            closest[axis] = std::clamp(light.mPosition[axis], caster._min[axis], caster._max[axis]);
        const float distance = (light.mPosition - closest).length();
        if (distance >= light.mRadius || (light.mPosition - caster.center()).length2() < 1.f)
            return 0.f;
        const float divisor = light.mConstant + distance * light.mLinear + distance * distance * light.mQuadratic;
        float score = light.mLuminance / std::max(divisor, 0.0001f);
        float fade = std::clamp((distance / light.mRadius - 0.75f) / 0.25f, 0.f, 1.f);
        fade = 1.f - fade * fade;
        score *= fade * fade;
        return score;
    }

    void LocalShadowManager::update(unsigned int frame, double time)
    {
        const float elapsed = static_cast<float>(std::clamp(time - mTime, 0., 0.1));
        const float fade = elapsed / sSlotFade;
        const float handover = elapsed / sSlotHandover;
        mTime = time;
        mFloorRays = sFloorRays;
        if (mFloors.size() > sFloorCache)
            clearFloors();
        mSights.erase(std::remove_if(mSights.begin(), mSights.end(),
                          [&](const Sight& sight) { return frame - sight.mFrame > 120; }),
            mSights.end());
        if (mMode)
            mScene->getShadowLights(frame, osg::BoundingSphere(mEye, mSettings.mDistance), mLights);
        else
            mLights.clear();
        collectCandidates(frame);
        for (Slot& slot : mSlots)
        {
            slot.mHeld = slot.mTarget > 0.f;
            slot.mTarget = 0.f;
            if (!mMode || std::none_of(mCasters.begin(), mCasters.end(), [&](const Caster& caster) {
                    return caster.mNode == slot.mCaster;
                }))
                slot = {};
        }
        std::stable_sort(mCasters.begin(), mCasters.end(), [](const Caster& lhs, const Caster& rhs) {
            if (lhs.mPlayer != rhs.mPlayer)
                return lhs.mPlayer;
            return lhs.mDistance < rhs.mDistance;
        });
        float boundary = mSettings.mDistance;
        if (mCasters.size() > static_cast<std::size_t>(mSettings.mCasters))
            boundary = std::min(boundary, mCasters[mSettings.mCasters].mDistance);
        for (std::size_t c = 0; mMode && c < mCasters.size() && c < static_cast<std::size_t>(mSettings.mCasters); ++c)
        {
            const Caster& caster = mCasters[c];
            const osg::BoundingSphere& bound = caster.mNode->getBound();
            const float weight
                = caster.mPlayer ? 1.f : smoothWeight((boundary - caster.mDistance) / std::max(boundary * 0.15f, 1.f));
            if (weight == 0.f || !bound.valid())
                continue;
            CasterBoundsVisitor visitor;
            caster.mNode->accept(visitor);
            const osg::BoundingBox& bounds = visitor.getBoundingBox();
            if (!bounds.valid())
                continue;
            std::array<LightSource*, 2> chosen{};
            // Outdoors, later lights are those other actors carry.
            const auto allowed = [&](const LightSource& light, int rank) {
                return rank == 0 || !mOutdoors || (light.getCarried() && !withinLimb(&light, *caster.mNode));
            };
            for (int l = 0; l < mSettings.mLights; ++l)
            {
                // The light this rank held last frame, else the strongest.
                Slot* current = nullptr;
                for (Slot& slot : mSlots)
                    if (slot.mCaster == caster.mNode && slot.mHeld && slot.mLight != chosen[0]
                        && (current == nullptr
                            || std::pair(slot.mRank == l, slot.mWeight)
                                > std::pair(current->mRank == l, current->mWeight))
                        && allowed(*slot.mLight, l))
                        current = &slot;
                LightSource* best = nullptr;
                float bestScore = 0.f;
                float currentScore = 0.f;
                for (const LightCandidate& light : mCandidates)
                {
                    LightSource* source = light.mSource;
                    if (source == chosen[0] || !allowed(*source, l))
                        continue;
                    float score = candidateScore(light, bounds);
                    if (score <= 0.f)
                        continue;
                    const bool held = current != nullptr && source == current->mLight;
                    if ((held || score > bestScore)
                        && !lightSees(*source, light.mPosition, *caster.mNode, bounds, frame))
                        score = 0.f;
                    if (held)
                        currentScore = score;
                    if (score > bestScore)
                    {
                        bestScore = score;
                        best = source;
                    }
                }
                // A light keeps its rank a while, then until beaten.
                if (currentScore > 0.f
                    && (time - current->mSince < sSlotHoldTime || bestScore < currentScore * sSlotHold))
                    best = current->mLight;
                if (!best)
                    break;
                auto end = mSlots.begin() + mSlotCount;
                auto slot = std::find_if(mSlots.begin(), end,
                    [&](const Slot& value) { return value.mCaster == caster.mNode && value.mLight == best; });
                if (slot == end)
                    slot = std::find_if(mSlots.begin(), end, [](const Slot& value) { return !value.mCaster; });
                // Without a free slot the held light stays.
                if (slot == end && current != nullptr)
                {
                    best = current->mLight;
                    slot = mSlots.begin() + (current - mSlots.data());
                }
                chosen[l] = best;
                if (slot != end)
                {
                    if (!slot->mHeld)
                        slot->mSince = time;
                    // The light it replaces fades out as it fades in.
                    if (current != nullptr && current->mLight != best)
                    {
                        slot->mHandover = true;
                        current->mHandover = true;
                    }
                    slot->mCaster = caster.mNode;
                    slot->mLight = best;
                    slot->mRank = l;
                    slot->mLimb = carryingLimb(*best, *caster.mNode);
                    slot->mBounds = bounds;
                    slot->mTarget = weight;
                }
            }
        }
        Frame& data = mFrames[frame % 2];
        data.mFitFrame = frame;
        if (mMode && !data.mBuilt)
            createFrame(data);
        for (int i = 0; i < mSlotCount; ++i)
        {
            Slot& slot = mSlots[i];
            const float step = slot.mHandover ? handover : fade;
            slot.mWeight += std::clamp(slot.mTarget - slot.mWeight, -step, step);
            // An arriving light's hand-over ends at its weight.
            if (slot.mTarget > 0.f && slot.mWeight >= slot.mTarget)
                slot.mHandover = false;
            if (slot.mWeight <= 0.f)
                slot = {};
            if (slot.mCaster)
            {
                slot.mLight->setShadowMask(frame, slot.mLight->getShadowMask(frame) | (1u << i));
                // A mapped light needs no blocker.
                slot.mMapped
                    = mWorldShadows != nullptr && !mSettings.mExtendedReach && mWorldShadows->mapsLight(*slot.mLight);
                fitSlot(data, i);
                fitFloor(slot, data.mData[i]);
                // The world pass wrote this frame's record bits first.
                const unsigned int record
                    = (slot.mLight->getShadowMask(frame) >> Vulkan::Bindings::sShadowSlots) & 0x3fu;
                data.mData[i].mWorld = osg::Vec4f(static_cast<float>(record), 0.f, 0.f, 0.f);
            }
            data.mData[i].mWeight.x() = slot.mWeight;
            data.mData[i].mWeight.y() = slot.mMapped ? 1.f : 0.f;
            if (data.mBuilt && !slot.mCaster)
            {
                osg::Camera& camera = *data.mCameras[i][0];
                camera.removeChildren(0, camera.getNumChildren());
                SlotCaster& caster = static_cast<SlotCaster&>(*camera.getUserData());
                caster.mCaster = nullptr;
                caster.mLimb = nullptr;
            }
        }
    }

    /// Marks floor cells at the feet plane.
    void LocalShadowManager::fitFloor(Slot& slot, SlotData& data)
    {
        const osg::Vec3f feet = slot.mCaster->getPosition();
        const osg::Vec3f reach(0.f, 0.f, mSettings.mFloorMargin);
        for (int level = 0; level < sFloorLevels; ++level)
        {
            const float size = sFloorCell[level];
            const std::array<int, 3> key{ static_cast<int>(std::floor(feet.x() / size)) - sFloorCells / 2,
                static_cast<int>(std::floor(feet.y() / size)) - sFloorCells / 2,
                static_cast<int>(std::lround(feet.z() / sFloorLevel)) };
            data.mFloor[level] = osg::Vec4f(key[0] * size, key[1] * size, 1.f / size, 0.f);
            FloorCells& cells = slot.mFloorCells[level];
            if (mVisible && (key != slot.mFloorKey[level] || !slot.mFloorKnown[level]))
            {
                slot.mFloorKey[level] = key;
                slot.mFloorKnown[level] = true;
                cells.fill(0);
                for (int cell = 0; cell < sFloorCells * sFloorCells; ++cell)
                {
                    const int x = key[0] + cell % sFloorCells;
                    const int y = key[1] + cell / sFloorCells;
                    const std::uint64_t id = (static_cast<std::uint64_t>(level) << 63)
                        | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x) & 0x1fffffu) << 42)
                        | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(y) & 0x1fffffu) << 21)
                        | (static_cast<std::uint32_t>(key[2]) & 0x1fffffu);
                    auto found = mFloors.find(id);
                    if (found == mFloors.end() && mFloorRays > 0)
                    {
                        const osg::Vec3f centre((x + 0.5f) * size, (y + 0.5f) * size, key[2] * sFloorLevel);
                        // Rays inside walls meet no floor.
                        bool floor = false;
                        for (const auto& [stepX, stepY] : sFloorProbes)
                        {
                            const osg::Vec3f at = centre + osg::Vec3f(stepX, stepY, 0.f) * size;
                            --mFloorRays;
                            floor = !mVisible(at + reach, at - reach);
                            if (floor)
                                break;
                        }
                        found = mFloors.emplace(id, floor).first;
                    }
                    // Untested ground counts as floor.
                    slot.mFloorKnown[level] = slot.mFloorKnown[level] && found != mFloors.end();
                    if (found == mFloors.end() || found->second)
                        cells[cell / 32] |= 1u << (cell % 32);
                }
            }
            data.mFloorCells[level] = cells;
        }
    }

    void LocalShadowManager::createFrame(Frame& frame)
    {
        frame.mBuilt = true;
        const float width = static_cast<float>(getAtlasWidth());
        const float height = static_cast<float>(getAtlasHeight());
        for (unsigned int pass = 0; pass < sPasses; ++pass)
        {
            for (int i = 0; i < mSlotCount; ++i)
            {
                osg::ref_ptr<osg::Camera> camera = new osg::Camera;
                camera->setName("ShadowCamera");
                camera->setUserValue("clockworkShadowSlot", i);
                camera->setUserValue("clockworkShadowPass", static_cast<int>(pass));
                camera->setUserValue("clockworkShadowRows", getAtlasRows());
                camera->setReferenceFrame(osg::Camera::ABSOLUTE_RF);
                camera->setRenderOrder(osg::Camera::PRE_RENDER, static_cast<int>(pass));
                camera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
                camera->setImplicitBufferAttachmentMask(0, 0);
                camera->setClearMask(0);
                camera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
                camera->setCullingMode(osg::CullSettings::VIEW_FRUSTUM_CULLING);
                const int x = (i % static_cast<int>(sColumns)) * mSettings.mMapSize;
                const int y = (i / static_cast<int>(sColumns)) * mSettings.mMapSize;
                camera->setViewport(x, y, mSettings.mMapSize, mSettings.mMapSize);
                if (pass == 1)
                    camera->setCullMask(mBlockerMask | mScene->getNodeMask());
                else
                    camera->setUserData(new SlotCaster);
                frame.mCameras[i][pass] = camera;
                const osg::Vec4f rect((x + 1.f) / width, (y + 1.f) / height, (x + mSettings.mMapSize - 1.f) / width,
                    (y + mSettings.mMapSize - 1.f) / height);
                frame.mData[i].mRect = rect;
            }
        }
    }

    /// Lights stop at their radius.
    float LocalShadowManager::slotReach(const Slot& slot) const
    {
        const float scale = reachFactor(mSettings);
        return std::min(
            mSettings.mReach, slot.mLight->getRadius() * mScene->getLightRadiusMultiplier(*slot.mLight) * scale);
    }

    void LocalShadowManager::fitSlot(Frame& frame, unsigned int index)
    {
        const Slot& slot = mSlots[index];
        const osg::BoundingSphere& bound = slot.mCaster->getBound();
        const unsigned int parity = &frame == &mFrames[0] ? 0 : 1;
        const osg::Vec4f& position = slot.mLight->getLight(parity)->getPosition();
        const osg::Vec3f eye(position.x(), position.y(), position.z());
        osg::Vec3f target;
        for (int axis = 0; axis < 3; ++axis)
            target[axis] = std::clamp(eye[axis], slot.mBounds._min[axis], slot.mBounds._max[axis]);
        const bool held = (target - eye).length2() < 1.f;
        // A carried light looks at the whole body.
        if (held || slot.mLimb != nullptr)
            target = slot.mBounds.center();
        osg::Vec3f direction = target - eye;
        if (direction.normalize() < 1.f)
            return;
        // Centered, a close caster fits the slope limit.
        if (!held && slot.mLimb == nullptr)
            direction = centerAim(eye, direction, slot.mBounds);
        const float radius = std::max(bound.radius(), 1.f);
        const float reach = slotReach(slot);
        const osg::Matrixf view = viewAlong(eye, direction);
        float near = std::numeric_limits<float>::max();
        float far = 0.f;
        osg::BoundingBox slopes;
        for (int i = 0; i < 8; ++i)
        {
            const osg::Vec3f corner = slot.mBounds.corner(i) * view;
            // An eye inside the box needs limits.
            const float depth = std::max(-corner.z(), held && slot.mLimb == nullptr ? sHeldNear : sSlotNear);
            near = std::min(near, depth);
            far = std::max(far, depth);
            slopes.expandBy(osg::Vec3f(std::clamp(corner.x() / depth, -sSlotSlope, sSlotSlope),
                std::clamp(corner.y() / depth, -sSlotSlope, sSlotSlope), 0.f));
        }
        const float margin = std::max(slopes.xMax() - slopes.xMin(), slopes.yMax() - slopes.yMin()) * 0.02f;
        // Depth covers the reach and its descent.
        const float extent = reach * 1.2f + mSettings.mFloorMargin;
        const float depth = far + extent;
        const osg::Matrixf projection
            = osg::Matrixf::frustum((slopes.xMin() - margin) * near, (slopes.xMax() + margin) * near,
                (slopes.yMin() - margin) * near, (slopes.yMax() + margin) * near, near, depth);
        const float rows = static_cast<float>(getAtlasRows());
        const float columns = static_cast<float>(sColumns);
        // Clip space to the slot's atlas cell.
        osg::Matrixf toTexture = osg::Matrixf::scale(0.5f, -0.5f, 1.f) * osg::Matrixf::translate(0.5f, 0.5f, 0.f);
        toTexture(2, 2) = 0.5f;
        toTexture(3, 2) = 0.5f;
        const osg::Matrixf cell = osg::Matrixf::scale(1.f / columns, 1.f / rows, 1.f)
            * osg::Matrixf::translate((index % sColumns) / columns, (index / sColumns) / rows, 0.f);
        SlotData& data = frame.mData[index];
        data.mMatrix = view * projection * toTexture * cell;
        const osg::Vec3f& feet = slot.mCaster->getPosition();
        data.mAnchor = osg::Vec4f(feet, reach);
        data.mVolume = osg::Vec4f(bound.center(), radius + extent);
        // The body its own shadow may lighten.
        const osg::Vec2f across(std::max(feet.x() - slot.mBounds.xMin(), slot.mBounds.xMax() - feet.x()),
            std::max(feet.y() - slot.mBounds.yMin(), slot.mBounds.yMax() - feet.y()));
        data.mWeight.z() = across.length();
        data.mWeight.w() = slot.mBounds.zMax() - feet.z();
        const auto& light = *slot.mLight->getLight(parity);
        data.mLight = osg::Vec4f(eye, slot.mLight->getRadius() * mScene->getLightRadiusMultiplier(*slot.mLight));
        const float source = lightSourceRadius(*slot.mLight, mSettings.mSourceRadius, mSettings.mCarriedSourceRadius);
        data.mAttenuation = osg::Vec4f(
            light.getConstantAttenuation(), light.getLinearAttenuation(), light.getQuadraticAttenuation(), source);
        const osg::Vec4f& diffuse = light.getDiffuse();
        data.mColor = osg::Vec4f(diffuse.x(), diffuse.y(), diffuse.z(), static_cast<float>(slot.mLight->getId()));
        data.mProjection = osg::Vec4f(depth / (depth - near), near * depth / (depth - near),
            projection(0, 0) * 0.5f / columns, projection(1, 1) * 0.5f / rows);
        for (unsigned int pass = 0; pass < sPasses; ++pass)
        {
            osg::Camera& camera = *frame.mCameras[index][pass];
            camera.setViewMatrix(view);
            camera.setProjectionMatrix(projection);
            if (pass == 0)
            {
                camera.setCullMask(mCasterMask);
                SlotCaster& caster = static_cast<SlotCaster&>(*camera.getUserData());
                caster.mCaster = slot.mCaster.get();
                caster.mLimb = slot.mLimb;
                camera.removeChildren(0, camera.getNumChildren());
                // The dispatcher registers the camera before captures.
                if (mGpuNode)
                    camera.addChild(mGpuNode);
                camera.addChild(slot.mCaster);
            }
            else
            {
                osg::Node* blockers = mBlockerScene ? mBlockerScene.get() : mScene.get();
                if (camera.getNumChildren() != 1 || camera.getChild(0) != blockers)
                {
                    camera.removeChildren(0, camera.getNumChildren());
                    camera.addChild(blockers);
                }
            }
        }
    }

    void LocalShadowManager::cullSlots(osgUtil::CullVisitor& cv, osg::StateSet& casting, osg::StateSet& bin)
    {
        const unsigned int number = cv.getTraversalNumber();
        Frame& frame = mFrames[number % 2];
        if (!frame.mBuilt)
            createFrame(frame);
        if (!mMode || frame.mCullFrame == number)
            return;
        frame.mCullFrame = number;
        cv.pushStateSet(&casting);
        for (unsigned int pass = 0; pass < (mSettings.mBlockers ? sPasses : 1u); ++pass)
            for (int i = 0; i < mSlotCount; ++i)
                if (mSlots[i].mCaster && (pass == 0 || !mSlots[i].mMapped))
                {
                    osg::Camera& camera = *frame.mCameras[i][pass];
                    if (!camera.getCullCallback())
                        camera.setCullCallback(new ShadowBinCallback(&bin));
                    camera.accept(cv);
                }
        cv.popStateSet();
    }

    std::array<osg::Vec4f, sSlotPlanes> slotPlanes(const LocalShadowManager::SlotData& slot, float slack)
    {
        const osg::Matrixf& matrix = slot.mMatrix;
        // A row dots with the world position.
        const auto row = [&matrix](int index) {
            return osg::Vec4f(matrix(0, index), matrix(1, index), matrix(2, index), matrix(3, index));
        };
        const osg::Vec4f x = row(0);
        const osg::Vec4f y = row(1);
        const osg::Vec4f z = row(2);
        const osg::Vec4f w = row(3);
        // The search disc widens the cell.
        const float search
            = slot.mProjection.y() > 0.f ? slot.mAttenuation.w() * slot.mProjection.x() / slot.mProjection.y() : 0.f;
        const float left = slot.mRect.x() - slot.mProjection.z() * search;
        const float right = slot.mRect.z() + slot.mProjection.z() * search;
        const float bottom = slot.mRect.y() - slot.mProjection.w() * search;
        const float top = slot.mRect.w() + slot.mProjection.w() * search;
        std::array<osg::Vec4f, sSlotPlanes> planes{ x - w * left, w * right - x, y - w * bottom, w * top - y, z,
            w - z };
        for (osg::Vec4f& plane : planes)
        {
            const float length = osg::Vec3f(plane.x(), plane.y(), plane.z()).length();
            // A degenerate plane bounds nothing.
            plane = length > 0.f ? plane / length + osg::Vec4f(0.f, 0.f, 0.f, slack) : osg::Vec4f(0.f, 0.f, 0.f, 1.f);
        }
        return planes;
    }

    std::array<ActorCapsule, sActorCapsules> actorCapsules(
        const osg::Vec3f& feet, const osg::Quat& facing, const osg::Vec3f& halfExtents, float weight)
    {
        std::array<ActorCapsule, sActorCapsules> capsules{};
        const float half = std::max(halfExtents.z(), 1.f);
        const float girth
            = std::max(std::sqrt(halfExtents.x() * halfExtents.x() + halfExtents.y() * halfExtents.y()), 1.f);
        const auto capsule = [weight](const osg::Vec3f& from, const osg::Vec3f& to, float radius) {
            return ActorCapsule{ osg::Vec4f(from.x(), from.y(), from.z(), radius),
                osg::Vec4f(to.x(), to.y(), to.z(), weight) };
        };
        const osg::Vec3f up(0.f, 0.f, 1.f);
        if (half >= girth)
        {
            const osg::Vec3f apart = facing * osg::Vec3f(girth * 0.4f, 0.f, 0.f);
            // Hips to head, then two legs.
            capsules[0] = capsule(feet + up * (half * 0.7f), feet + up * (half * 1.8f), girth * 0.5f);
            capsules[1] = capsule(feet + apart + up * (girth * 0.3f), feet + apart + up * (half * 0.7f), girth * 0.3f);
            capsules[2] = capsule(feet - apart + up * (girth * 0.3f), feet - apart + up * (half * 0.7f), girth * 0.3f);
            return capsules;
        }
        // A low body lies along its facing.
        const osg::Vec3f body = facing * osg::Vec3f(0.f, girth * 0.5f, 0.f);
        const osg::Vec3f spine = feet + up * (half * 1.3f);
        capsules[0] = capsule(spine - body, spine + body, half * 0.7f);
        capsules[1] = capsule(feet + body + up * (half * 0.3f), spine + body, half * 0.35f);
        capsules[2] = capsule(feet - body + up * (half * 0.3f), spine - body, half * 0.35f);
        return capsules;
    }
}
