#include "particle.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>
#include <vector>

#include <osg/Geometry>
#include <osg/LOD>
#include <osg/MatrixTransform>
#include <osg/ValueObject>
#include <osgParticle/BoxPlacer>
#include <osgParticle/ConstantRateCounter>
#include <osgParticle/ModularProgram>
#include <osgUtil/CullVisitor>

#include <components/debug/debuglog.hpp>
#include <components/misc/rng.hpp>
#include <components/nif/data.hpp>
#include <components/sceneutil/morphgeometry.hpp>
#include <components/sceneutil/particlesimulation.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/visitor.hpp>

namespace
{
    template <class Stored>
    auto* particlePointer(Stored& stored)
    {
        if constexpr (std::is_pointer_v<Stored>)
            return stored;
        else
            return &stored;
    }

    // OSG's particle storage may own values or pointers. Compact into a fresh
    // container, then remap the free stack before publishing it; value storage
    // changes addresses when compacted, while pointer storage needs deletion.
    template <class Particles, class DeathStack>
    bool scaleParticleStorage(Particles& particles, DeathStack& deadparts, float scale, std::size_t quota)
    {
        Particles kept;
        kept.reserve(std::min(particles.size(), quota));
        std::unordered_map<const osgParticle::Particle*, osgParticle::Particle*> retained;
        retained.reserve(kept.capacity());
        float share = 0.f;
        for (auto& particle : particles)
        {
            share += scale;
            if (share >= 1.f && kept.size() < quota)
            {
                share -= 1.f;
                kept.push_back(particle);
                retained.emplace(particlePointer(particle), particlePointer(kept.back()));
            }
        }
        if (kept.size() == particles.size())
            return false;

        std::vector<osgParticle::Particle*> dead;
        DeathStack oldDead(deadparts);
        while (!oldDead.empty())
        {
            if (const auto found = retained.find(oldDead.top()); found != retained.end())
                dead.push_back(found->second);
            oldDead.pop();
        }
        DeathStack rebuilt;
        for (auto it = dead.rbegin(); it != dead.rend(); ++it)
            rebuilt.push(*it);

        if constexpr (std::is_pointer_v<typename Particles::value_type>)
            for (auto* particle : particles)
                if (!retained.contains(particle))
                    delete particle;
        particles.swap(kept);
        deadparts.swap(rebuilt);
        return true;
    }

    SceneUtil::ParticleSimulation* getSimulation(osgParticle::ParticleSystem* particles)
    {
        auto* system = dynamic_cast<SceneUtil::ParticleSystem*>(particles);
        return system ? system->getSimulation().get() : nullptr;
    }

    /// The GPU simulation; without one the operator runs here.
    SceneUtil::ParticleSimulation* simulationFor(
        osgParticle::Operator& op, osgParticle::ParticleSystem* particles, double dt)
    {
        if (!op.isEnabled())
            return nullptr;
        SceneUtil::ParticleSimulation* const simulation = getSimulation(particles);
        if (simulation == nullptr)
            op.osgParticle::Operator::operateParticles(particles, dt);
        return simulation;
    }

    bool hasLod(const osg::NodePath& path)
    {
        return std::any_of(path.begin(), path.end(),
            [](const osg::Node* node) { return dynamic_cast<const osg::LOD*>(node) != nullptr; });
    }

    bool visiblePath(const osg::NodePath& path, osg::NodeVisitor& visitor, const osg::Matrix& emitterWorld)
    {
        const auto* cull = visitor.asCullVisitor();
        if (cull == nullptr)
            return true;
        const osg::Vec3d worldView = visitor.getViewPoint() * emitterWorld;
        osg::Matrix worldToLocal;
        for (std::size_t i = 0; i + 1 < path.size(); ++i)
        {
            if (const auto* camera = path[i]->asCamera(); camera != nullptr
                && (camera->getReferenceFrame() != osg::Transform::RELATIVE_RF || camera->getParents().empty()))
            {
                worldToLocal.makeIdentity();
                continue;
            }
            if (const auto* transform = path[i]->asTransform())
                transform->computeWorldToLocalMatrix(worldToLocal, &visitor);
            const auto* lod = dynamic_cast<const osg::LOD*>(path[i]);
            if (lod == nullptr || lod->getRangeMode() != osg::LOD::DISTANCE_FROM_EYE_POINT)
                continue;
            const unsigned int child = lod->getChildIndex(path[i + 1]);
            const float distance = (lod->getCenter() - worldView * worldToLocal).length() * cull->getLODScale();
            if (child >= lod->getNumRanges() || distance < lod->getMinRange(child)
                || distance >= lod->getMaxRange(child))
                return false;
        }
        return true;
    }

    class FindFirstGeometry : public osg::NodeVisitor
    {
    public:
        FindFirstGeometry()
            : osg::NodeVisitor(osg::NodeVisitor::TRAVERSE_ALL_CHILDREN)
            , mGeometry(nullptr)
        {
        }

        void apply(osg::Node& node) override
        {
            if (mGeometry)
                return;

            traverse(node);
        }

        void apply(osg::Drawable& drawable) override
        {
            if (auto morph = dynamic_cast<SceneUtil::MorphGeometry*>(&drawable))
            {
                mGeometry = morph->getSourceGeometry();
                return;
            }
            else if (auto rig = dynamic_cast<SceneUtil::RigGeometry*>(&drawable))
            {
                mGeometry = rig->getSourceGeometry();
                return;
            }

            traverse(drawable);
        }

        void apply(osg::Geometry& geometry) override { mGeometry = &geometry; }

        osg::Geometry* mGeometry;
    };

    class LocalToWorldAccumulator : public osg::NodeVisitor
    {
    public:
        LocalToWorldAccumulator(osg::Matrix& matrix)
            : osg::NodeVisitor()
            , mMatrix(matrix)
        {
        }

        virtual void apply(osg::Transform& transform)
        {
            if (&transform != mLastAppliedTransform)
            {
                mLastAppliedTransform = &transform;
                mLastMatrix = mMatrix;
            }
            transform.computeLocalToWorldMatrix(mMatrix, this);
        }

        void accumulate(const osg::NodePath& path)
        {
            if (path.empty())
                return;

            size_t i = path.size();

            for (auto rit = path.rbegin(); rit != path.rend(); rit++, --i)
            {
                const osg::Camera* camera = (*rit)->asCamera();
                if (camera
                    && (camera->getReferenceFrame() != osg::Transform::RELATIVE_RF || camera->getParents().empty()))
                    break;
            }

            for (; i < path.size(); ++i)
                path[i]->accept(*this);
        }

        osg::Matrix& mMatrix;
        std::optional<osg::Matrix> mLastMatrix;
        osg::Transform* mLastAppliedTransform = nullptr;
    };
}

namespace NifOsg
{
    void ParticleProgram::execute(double dt)
    {
        if (_frameNumber + 1 < _current_nodevisitor->getFrameStamp()->getFrameNumber()
            && hasLod(_current_nodevisitor->getNodePath()))
        {
            _first_ltw_compute = true;
            _first_wtl_compute = true;
            return;
        }
        osgParticle::ModularProgram::execute(dt);
    }

    void ParticleSystem::update(double dt, osg::NodeVisitor& visitor)
    {
        if (const osg::FrameStamp* stamp = visitor.getFrameStamp())
        {
            // Freeze-on-cull pauses systems while their updaters keep ticking.
            if (mUpdatedFrame != ~0u && mUpdatedFrame + 1 < stamp->getFrameNumber()
                && dt == stamp->getSimulationTime() - mUpdatedTime && hasLod(visitor.getNodePath()))
            {
                dt = 0.0;
                mResumedFrame = stamp->getFrameNumber();
            }
            mUpdatedFrame = stamp->getFrameNumber();
            mUpdatedTime = stamp->getSimulationTime();
        }
        SceneUtil::ParticleSystem::update(dt, visitor);
    }

    bool supportsSimulation(const osgParticle::ParticleProcessor& processor)
    {
        if (typeid(processor) == typeid(Emitter))
            return static_cast<const Emitter&>(processor).supportsSimulation();
        if (typeid(processor) != typeid(osgParticle::ModularProgram) && typeid(processor) != typeid(ParticleProgram))
            return false;
        const auto& program = static_cast<const osgParticle::ModularProgram&>(processor);
        for (int i = 0; i < program.numOperators(); ++i)
        {
            const auto& type = typeid(*program.getOperator(i));
            if (type != typeid(GrowFadeAffector) && type != typeid(GravityAffector)
                && type != typeid(ParticleColorAffector) && type != typeid(ParticleBomb)
                && type != typeid(PlanarCollider) && type != typeid(SphericalCollider))
                return false;
        }
        return true;
    }

    ParticleSystem::ParticleSystem()
        : SceneUtil::ParticleSystem()
        , mQuota(std::numeric_limits<int>::max())
    {
        (*mNormalArray)[0] = osg::Vec3(0.3f, 0.3f, 0.3f);
    }

    ParticleSystem::ParticleSystem(const ParticleSystem& copy, const osg::CopyOp& copyop)
        : SceneUtil::ParticleSystem(copy, copyop)
        , mQuota(copy.mQuota)
    {
        (*mNormalArray)[0] = osg::Vec3(0.3f, 0.3f, 0.3f);

        // For some reason the osgParticle constructor doesn't copy the particles
        for (int i = 0; i < copy.numParticles() - copy.numDeadParticles(); ++i)
            ParticleSystem::createParticle(copy.getParticle(i));
    }

    void ParticleSystem::setQuota(int quota)
    {
        mQuota = quota;
    }

    void ParticleSystem::scaleQuota(float scale)
    {
        if (mQuota == std::numeric_limits<int>::max())
            return;
        ScopedWriteLock lock(_readWriteMutex);
        mQuota = std::max(1, static_cast<int>(std::lround(static_cast<float>(mQuota) * scale)));
        // An even share keeps the initial ages spread.
        if (scaleParticleStorage(_particles, _deadparts, scale, static_cast<std::size_t>(mQuota)))
            dirtyBound();
    }

    osgParticle::Particle* ParticleSystem::createParticle(const osgParticle::Particle* ptemplate)
    {
        if (numParticles() - numDeadParticles() < mQuota)
            return SceneUtil::ParticleSystem::createParticle(ptemplate);
        return nullptr;
    }

    void ParticleSystem::drawImplementation(osg::RenderInfo& renderInfo) const
    {
        osg::State& state = *renderInfo.getState();
        if (state.useVertexArrayObject(getUseVertexArrayObject()))
        {
            state.getCurrentVertexArrayState()->assignNormalArrayDispatcher();
            state.getCurrentVertexArrayState()->setNormalArray(state, mNormalArray);
        }
        else
        {
            state.getAttributeDispatchers().activateNormalArray(mNormalArray);
        }
        osgParticle::ParticleSystem::drawImplementation(renderInfo);
    }

    void InverseWorldMatrix::operator()(osg::MatrixTransform* node, osg::NodeVisitor* nv)
    {
        osg::NodePath path = nv->getNodePath();
        path.pop_back();

        osg::Matrix mat = osg::computeLocalToWorld(path);
        mat.orthoNormalize(mat); // don't undo the scale
        mat.invert(mat);
        node->setMatrix(mat);

        traverse(node, nv);
    }

    ParticleShooter::ParticleShooter(float minSpeed, float maxSpeed, float horizontalDir, float horizontalAngle,
        float verticalDir, float verticalAngle, float lifetime, float lifetimeRandom)
        : mMinSpeed(minSpeed)
        , mMaxSpeed(maxSpeed)
        , mHorizontalDir(horizontalDir)
        , mHorizontalAngle(horizontalAngle)
        , mVerticalDir(verticalDir)
        , mVerticalAngle(verticalAngle)
        , mLifetime(lifetime)
        , mLifetimeRandom(lifetimeRandom)
    {
    }

    ParticleShooter::ParticleShooter()
        : mMinSpeed(0.f)
        , mMaxSpeed(0.f)
        , mHorizontalDir(0.f)
        , mHorizontalAngle(0.f)
        , mVerticalDir(0.f)
        , mVerticalAngle(0.f)
        , mLifetime(0.f)
        , mLifetimeRandom(0.f)
    {
    }

    ParticleShooter::ParticleShooter(const ParticleShooter& copy, const osg::CopyOp& copyop)
        : osgParticle::Shooter(copy, copyop)
    {
        mMinSpeed = copy.mMinSpeed;
        mMaxSpeed = copy.mMaxSpeed;
        mHorizontalDir = copy.mHorizontalDir;
        mHorizontalAngle = copy.mHorizontalAngle;
        mVerticalDir = copy.mVerticalDir;
        mVerticalAngle = copy.mVerticalAngle;
        mLifetime = copy.mLifetime;
        mLifetimeRandom = copy.mLifetimeRandom;
    }

    void ParticleShooter::fillStep(SceneUtil::ParticleStep& step) const
    {
        step.mDirection.set(mHorizontalDir, mHorizontalAngle, mVerticalDir, mVerticalAngle);
        step.mSpeedLife.set(mMinSpeed, mMaxSpeed, mLifetime, mLifetimeRandom);
    }

    void ParticleShooter::setSpread(float horizontal, float vertical)
    {
        mHorizontalAngle = std::max(mHorizontalAngle, horizontal);
        mVerticalAngle = std::max(mVerticalAngle, vertical);
    }

    void ParticleShooter::shoot(osgParticle::Particle* particle) const
    {
        float hdir = mHorizontalDir + mHorizontalAngle * (2.f * Misc::Rng::rollClosedProbability() - 1.f);
        float vdir = mVerticalDir + mVerticalAngle * (2.f * Misc::Rng::rollClosedProbability() - 1.f);

        osg::Vec3f dir
            = (osg::Quat(vdir, osg::Vec3f(0, 1, 0)) * osg::Quat(hdir, osg::Vec3f(0, 0, 1))) * osg::Vec3f(0, 0, 1);

        float vel = mMinSpeed + (mMaxSpeed - mMinSpeed) * Misc::Rng::rollClosedProbability();
        particle->setVelocity(dir * vel);

        // Not supposed to set this here, but there doesn't seem to be a better way of doing it
        particle->setLifeTime(std::max(
            std::numeric_limits<float>::epsilon(), mLifetime + mLifetimeRandom * Misc::Rng::rollClosedProbability()));
    }

    GrowFadeAffector::GrowFadeAffector(float growTime, float fadeTime)
        : mGrowTime(growTime)
        , mFadeTime(fadeTime)
        , mCachedDefaultSize(0.f)
    {
    }

    GrowFadeAffector::GrowFadeAffector()
        : mGrowTime(0.f)
        , mFadeTime(0.f)
        , mCachedDefaultSize(0.f)
    {
    }

    GrowFadeAffector::GrowFadeAffector(const GrowFadeAffector& copy, const osg::CopyOp& copyop)
        : osgParticle::Operator(copy, copyop)
    {
        mGrowTime = copy.mGrowTime;
        mFadeTime = copy.mFadeTime;
        mCachedDefaultSize = copy.mCachedDefaultSize;
    }

    void GrowFadeAffector::beginOperate(osgParticle::Program* program)
    {
        mCachedDefaultSize = program->getParticleSystem()->getDefaultParticleTemplate().getSizeRange().minimum;
    }

    void GrowFadeAffector::operateParticles(osgParticle::ParticleSystem* particles, double dt)
    {
        auto* simulation = simulationFor(*this, particles, dt);
        if (simulation == nullptr)
            return;
        SceneUtil::ParticleStep step;
        step.mAction = SceneUtil::ParticleAction::GrowFade;
        step.mBoxMin.set(mGrowTime, mFadeTime, mCachedDefaultSize, 0.f);
        simulation->addStep(step);
    }

    void GrowFadeAffector::operate(osgParticle::Particle* particle, double /* dt */)
    {
        float size = mCachedDefaultSize;
        if (particle->getAge() < mGrowTime && mGrowTime != 0.f)
            size *= static_cast<float>(particle->getAge() / mGrowTime);
        if (particle->getLifeTime() - particle->getAge() < mFadeTime && mFadeTime != 0.f)
            size *= static_cast<float>(particle->getLifeTime() - particle->getAge()) / mFadeTime;
        particle->setSizeRange(osgParticle::rangef(size, size));
    }

    ParticleColorAffector::ParticleColorAffector(const Nif::NiColorData* clrdata)
        : mData(clrdata->mKeyMap, osg::Vec4f(1, 1, 1, 1))
    {
    }

    ParticleColorAffector::ParticleColorAffector() {}

    ParticleColorAffector::ParticleColorAffector(const ParticleColorAffector& copy, const osg::CopyOp& copyop)
        : osgParticle::Operator(copy, copyop)
    {
        mData = copy.mData;
    }

    void ParticleColorAffector::operateParticles(osgParticle::ParticleSystem* particles, double dt)
    {
        auto* simulation = simulationFor(*this, particles, dt);
        if (simulation == nullptr)
            return;
        SceneUtil::ParticleStep step;
        step.mAction = SceneUtil::ParticleAction::Color;
        if (mData.empty())
        {
            step.mBoxMin = mData.interpKey(0.f);
            simulation->addStep(step);
            return;
        }
        const auto& keys = mData.getKeys()->mKeys;
        if (keys.size() > std::numeric_limits<std::uint32_t>::max())
            throw std::length_error("Particle color count exceeds command limit");
        const std::size_t rows = keys.size() / 4 + (keys.size() % 4 != 0);
        simulation->reserveSteps(1 + rows);
        step.mCount = static_cast<std::uint32_t>(keys.size());
        step.mSeed = mData.getKeys()->mInterpolationType;
        simulation->addStep(step);
        for (std::size_t row = 0; row < rows; ++row)
        {
            const std::size_t first = row * 4;
            const std::size_t count = std::min<std::size_t>(4, keys.size() - first);
            SceneUtil::ParticleStep data;
            auto& packed = data.mTemplate;
            const std::array<osg::Vec4f*, 12> fields{ &packed.mPositionAge, &packed.mVelocityLife, &packed.mAngleAlive,
                &packed.mAngularVelocity, &packed.mPreviousPosition, &packed.mPreviousAngle, &packed.mSizeAlpha,
                &packed.mColorStart, &packed.mColorEnd, &packed.mColor, &packed.mCurrent, &packed.mTiles };
            for (std::size_t offset = 0; offset < count; ++offset)
            {
                const std::size_t key = first + offset;
                packed.mTexCoords[static_cast<unsigned int>(offset)] = keys[key].first;
                *fields[offset * 3] = keys[key].second.mValue;
                *fields[offset * 3 + 1] = keys[key].second.mInTan;
                *fields[offset * 3 + 2] = keys[key].second.mOutTan;
            }
            simulation->addStep(data);
        }
    }

    void ParticleColorAffector::operate(osgParticle::Particle* particle, double /* dt */)
    {
        assert(particle->getLifeTime() > 0);
        float time = static_cast<float>(particle->getAge() / particle->getLifeTime());
        osg::Vec4f color = mData.interpKey(time);
        float alpha = color.a();
        color.a() = 1.0f;

        particle->setColorRange(osgParticle::rangev4(color, color));
        particle->setAlphaRange(osgParticle::rangef(alpha, alpha));
    }

    GravityAffector::GravityAffector(const Nif::NiGravity* gravity)
        : mForce(gravity->mForce)
        , mType(gravity->mType)
        , mPosition(gravity->mPosition)
        , mDirection(gravity->mDirection)
        , mDecay(gravity->mDecay)
    {
    }

    GravityAffector::GravityAffector(const GravityAffector& copy, const osg::CopyOp& copyop)
        : osgParticle::Operator(copy, copyop)
    {
        mForce = copy.mForce;
        mType = copy.mType;
        mPosition = copy.mPosition;
        mDirection = copy.mDirection;
        mDecay = copy.mDecay;
        mCachedWorldPosition = copy.mCachedWorldPosition;
        mCachedWorldDirection = copy.mCachedWorldDirection;
    }

    void GravityAffector::beginOperate(osgParticle::Program* program)
    {
        bool absolute = (program->getReferenceFrame() == osgParticle::ParticleProcessor::ABSOLUTE_RF);

        // We don't need the position for Wind gravity, except if decay is being applied
        if (mType == Nif::ForceType::Point || mDecay != 0.f)
            mCachedWorldPosition = absolute ? program->transformLocalToWorld(mPosition) : mPosition;

        mCachedWorldDirection = absolute ? program->rotateLocalToWorld(mDirection) : mDirection;
        mCachedWorldDirection.normalize();
    }

    void GravityAffector::operateParticles(osgParticle::ParticleSystem* particles, double dt)
    {
        auto* simulation = simulationFor(*this, particles, dt);
        if (simulation == nullptr)
            return;
        SceneUtil::ParticleStep step;
        step.mAction = SceneUtil::ParticleAction::Gravity;
        step.mCount = static_cast<std::uint32_t>(mType);
        step.mDt = static_cast<float>(dt);
        step.mBoxMin = osg::Vec4f(mCachedWorldPosition, mDecay);
        step.mDirection = osg::Vec4f(mCachedWorldDirection, mForce);
        simulation->addStep(step);
    }

    void GravityAffector::operate(osgParticle::Particle* particle, double dt)
    {
        const float magic = 1.6f;
        switch (mType)
        {
            case Nif::ForceType::Wind:
            {
                float decayFactor = 1.f;
                if (mDecay != 0.f)
                {
                    osg::Plane gravityPlane(mCachedWorldDirection, mCachedWorldPosition);
                    float distance = std::abs(gravityPlane.distance(particle->getPosition()));
                    decayFactor = std::exp(-1.f * mDecay * distance);
                }

                particle->addVelocity(mCachedWorldDirection * mForce * static_cast<float>(dt) * decayFactor * magic);

                break;
            }
            case Nif::ForceType::Point:
            {
                osg::Vec3f diff = mCachedWorldPosition - particle->getPosition();

                float decayFactor = 1.f;
                if (mDecay != 0.f)
                    decayFactor = std::exp(-1.f * mDecay * diff.length());

                diff.normalize();

                particle->addVelocity(diff * mForce * static_cast<float>(dt) * decayFactor * magic);
                break;
            }
        }
    }

    ParticleBomb::ParticleBomb(const Nif::NiParticleBomb* bomb)
        : mRange(bomb->mRange)
        , mStrength(bomb->mStrength)
        , mDecayType(bomb->mDecayType)
        , mSymmetryType(bomb->mSymmetryType)
        , mPosition(bomb->mPosition)
        , mDirection(bomb->mDirection)
    {
    }

    ParticleBomb::ParticleBomb(const ParticleBomb& copy, const osg::CopyOp& copyop)
        : osgParticle::Operator(copy, copyop)
    {
        mRange = copy.mRange;
        mStrength = copy.mStrength;
        mDecayType = copy.mDecayType;
        mSymmetryType = copy.mSymmetryType;
        mPosition = copy.mPosition;
        mDirection = copy.mDirection;
        mCachedWorldPosition = copy.mCachedWorldPosition;
        mCachedWorldDirection = copy.mCachedWorldDirection;
    }

    void ParticleBomb::beginOperate(osgParticle::Program* program)
    {
        bool absolute = (program->getReferenceFrame() == osgParticle::ParticleProcessor::ABSOLUTE_RF);

        mCachedWorldPosition = absolute ? program->transformLocalToWorld(mPosition) : mPosition;

        // We don't need the direction for Spherical bomb
        if (mSymmetryType != Nif::SymmetryType::Spherical)
        {
            mCachedWorldDirection = absolute ? program->rotateLocalToWorld(mDirection) : mDirection;
            mCachedWorldDirection.normalize();
        }
    }

    void ParticleBomb::operateParticles(osgParticle::ParticleSystem* particles, double dt)
    {
        auto* simulation = simulationFor(*this, particles, dt);
        if (simulation == nullptr)
            return;
        SceneUtil::ParticleStep step;
        step.mAction = SceneUtil::ParticleAction::Bomb;
        step.mCount = static_cast<std::uint32_t>(mDecayType);
        step.mSeed = static_cast<std::uint32_t>(mSymmetryType);
        step.mDt = static_cast<float>(dt);
        step.mBoxMin = osg::Vec4f(mCachedWorldPosition, mRange);
        step.mDirection = osg::Vec4f(mCachedWorldDirection, mStrength);
        simulation->addStep(step);
    }

    void ParticleBomb::operate(osgParticle::Particle* particle, double dt)
    {
        float decay = 1.f;
        osg::Vec3f explosionDir;

        osg::Vec3f particleDir = particle->getPosition() - mCachedWorldPosition;
        float distance = particleDir.length();
        particleDir.normalize();

        switch (mDecayType)
        {
            case Nif::DecayType::None:
                break;
            case Nif::DecayType::Linear:
                decay = 1.f - distance / mRange;
                break;
            case Nif::DecayType::Exponential:
                decay = std::exp(-distance / mRange);
                break;
        }

        if (decay <= 0.f)
            return;

        switch (mSymmetryType)
        {
            case Nif::SymmetryType::Spherical:
                explosionDir = particleDir;
                break;
            case Nif::SymmetryType::Cylindrical:
                explosionDir = particleDir - mCachedWorldDirection * (mCachedWorldDirection * particleDir);
                explosionDir.normalize();
                break;
            case Nif::SymmetryType::Planar:
                explosionDir = mCachedWorldDirection;
                if (explosionDir * particleDir < 0)
                    explosionDir = -explosionDir;
                break;
        }

        particle->addVelocity(explosionDir * mStrength * decay * static_cast<float>(dt));
    }

    Emitter::Emitter()
        : osgParticle::Emitter()
        , mFlags(0)
        , mGeometryEmitterTarget(std::nullopt)
    {
    }

    Emitter::Emitter(const Emitter& copy, const osg::CopyOp& copyop)
        : osgParticle::Emitter(copy, copyop)
        , mTargets(copy.mTargets)
        , mPlacer(copy.mPlacer)
        , mShooter(copy.mShooter)
        // need a deep copy because the remainder is stored in the object
        , mCounter(static_cast<osgParticle::Counter*>(copy.mCounter->clone(osg::CopyOp::DEEP_COPY_ALL)))
        , mFlags(copy.mFlags)
        , mGeometryEmitterTarget(copy.mGeometryEmitterTarget)
        , mCachedGeometryEmitter(copy.mCachedGeometryEmitter)
    {
    }

    Emitter::Emitter(const std::vector<int>& targets)
        : mTargets(targets)
        , mFlags(0)
        , mGeometryEmitterTarget(std::nullopt)
    {
    }

    void Emitter::scaleRate(float scale)
    {
        if (auto* counter = dynamic_cast<osgParticle::ConstantRateCounter*>(mCounter.get()))
            counter->setNumberOfParticlesPerSecondToCreate(counter->getNumberOfParticlesPerSecondToCreate() * scale);
    }

    void Emitter::setSpread(float horizontal, float vertical)
    {
        const auto* shooter = dynamic_cast<const ParticleShooter*>(mShooter.get());
        if (shooter == nullptr || typeid(*shooter) != typeid(ParticleShooter))
            return;
        osg::ref_ptr<ParticleShooter> copy = new ParticleShooter(*shooter);
        copy->setSpread(horizontal, vertical);
        mShooter = copy;
    }

    bool Emitter::supportsSimulation() const
    {
        return mCounter && mShooter && typeid(*mShooter) == typeid(ParticleShooter)
            && ((mFlags & Nif::NiParticleSystemController::BSPArrayController_AtVertex)
                || (mPlacer && typeid(*mPlacer) == typeid(osgParticle::BoxPlacer)));
    }

    void Emitter::emitParticles(double dt)
    {
        if (_frameNumber + 1 < _current_nodevisitor->getFrameStamp()->getFrameNumber()
            && hasLod(_current_nodevisitor->getNodePath()))
        {
            _first_ltw_compute = true;
            _first_wtl_compute = true;
            return;
        }
        auto* simulation = getSimulation(getParticleSystem());
        if (simulation != nullptr && !supportsSimulation())
            throw std::runtime_error("Particle emitter requires CPU handoff");
        int n = mCounter->numParticlesToCreate(dt);
        if (n == 0)
            return;

        osg::Matrix worldToPs;

        // maybe this could be optimized by halting at the lowest common ancestor of the particle and emitter nodes
        thread_local osg::NodePath partsysNodePath;
        if (mSystemInverse != nullptr)
            worldToPs = *mSystemInverse;
        else if (SceneUtil::findParentalPath(*getParticleSystem(), nullptr, partsysNodePath))
        {
            if (hasLod(partsysNodePath))
            {
                const auto* system = dynamic_cast<const ParticleSystem*>(getParticleSystem());
                const osg::FrameStamp* stamp = _current_nodevisitor->getFrameStamp();
                if ((system != nullptr && system->resumes(stamp->getFrameNumber()))
                    || !visiblePath(partsysNodePath, *_current_nodevisitor, getLocalToWorldMatrix()))
                    return;
            }
            osg::Matrix psToWorld = osg::computeLocalToWorld(partsysNodePath);
            worldToPs = osg::Matrix::inverse(psToWorld);
        }

        const osg::Matrix& ltw = getLocalToWorldMatrix();
        osg::Matrix emitterToPs = ltw * worldToPs;

        osg::ref_ptr<osg::Vec3Array> geometryVertices = nullptr;

        const bool useGeometryEmitter = mFlags & Nif::NiParticleSystemController::BSPArrayController_AtVertex;

        if (useGeometryEmitter || !mTargets.empty())
        {
            int recordIndex;

            if (useGeometryEmitter)
            {
                if (!mGeometryEmitterTarget.has_value())
                    return;

                recordIndex = mGeometryEmitterTarget.value();
            }
            else
            {
                size_t randomIndex = Misc::Rng::rollDice(mTargets.size());
                recordIndex = mTargets[randomIndex];
            }

            // we could use a map here for faster lookup
            FindGroupByRecordIndex visitor(recordIndex);
            getParent(0)->accept(visitor);

            if (!visitor.mFound)
            {
                Log(Debug::Info) << "Can't find emitter node" << recordIndex;
                return;
            }

            if (useGeometryEmitter)
            {
                if (!mCachedGeometryEmitter.lock(geometryVertices))
                {
                    FindFirstGeometry geometryVisitor;
                    visitor.mFound->accept(geometryVisitor);

                    if (geometryVisitor.mGeometry)
                    {
                        if (auto* vertices = dynamic_cast<osg::Vec3Array*>(geometryVisitor.mGeometry->getVertexArray()))
                        {
                            mCachedGeometryEmitter = osg::observer_ptr<osg::Vec3Array>(vertices);
                            geometryVertices = vertices;
                        }
                    }
                }
            }

            osg::NodePath path = visitor.mFoundPath;
            path.erase(path.begin());
            if (!useGeometryEmitter && (mFlags & Nif::NiParticleSystemController::BSPArrayController_AtNode)
                && path.size())
            {
                osg::Matrix current;

                LocalToWorldAccumulator accum(current);
                accum.accumulate(path);

                osg::Matrix parent = accum.mLastMatrix.value_or(current);

                auto p1 = parent.getTrans();
                auto p2 = current.getTrans();
                current.setTrans((p2 - p1) * Misc::Rng::rollClosedProbability() + p1);

                emitterToPs = current * emitterToPs;
            }
            else
            {
                emitterToPs = osg::computeLocalToWorld(path) * emitterToPs;
            }
        }

        emitterToPs.orthoNormalize(emitterToPs);

        if (useGeometryEmitter && (!geometryVertices.valid() || geometryVertices->empty()))
            return;

        if (simulation != nullptr)
        {
            SceneUtil::ParticleStep step;
            step.mAction = SceneUtil::ParticleAction::Spawn;
            step.mCount = static_cast<std::uint32_t>(n);
            step.mSeed = static_cast<std::uint32_t>(Misc::Rng::rollDice(std::numeric_limits<int>::max()));
            step.mTransform = emitterToPs;
            static_cast<const ParticleShooter*>(mShooter.get())->fillStep(step);
            step.mTemplate = SceneUtil::packParticle(getParticleSystem()->getDefaultParticleTemplate());
            if (useGeometryEmitter)
                simulation->addVertices(step, std::span(&(*geometryVertices)[0], geometryVertices->size()));
            else
            {
                const auto& box = *static_cast<const osgParticle::BoxPlacer*>(mPlacer.get());
                const osg::Vec3f& center = box.getCenter();
                step.mBoxMin.set(center.x() + box.getXRange().minimum, center.y() + box.getYRange().minimum,
                    center.z() + box.getZRange().minimum, 0.f);
                step.mBoxMax.set(center.x() + box.getXRange().maximum, center.y() + box.getYRange().maximum,
                    center.z() + box.getZRange().maximum, 0.f);
                simulation->addStep(step);
            }
            return;
        }

        for (int i = 0; i < n; ++i)
        {
            osgParticle::Particle* const particle = getParticleSystem()->createParticle(nullptr);
            if (particle)
            {
                if (useGeometryEmitter)
                    particle->setPosition((*geometryVertices)[Misc::Rng::rollDice(geometryVertices->getNumElements())]);
                else if (mPlacer)
                    mPlacer->place(particle);

                mShooter->shoot(particle);

                particle->transformPositionVelocity(emitterToPs);
            }
        }
    }

    FindGroupByRecordIndex::FindGroupByRecordIndex(unsigned int recordIndex)
        : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        , mFound(nullptr)
        , mRecordIndex(recordIndex)
    {
    }

    void FindGroupByRecordIndex::apply(osg::Node& node)
    {
        applyNode(node);
    }

    void FindGroupByRecordIndex::apply(osg::MatrixTransform& node)
    {
        applyNode(node);
    }

    void FindGroupByRecordIndex::apply(osg::Geometry& node)
    {
        applyNode(node);
    }

    void FindGroupByRecordIndex::applyNode(osg::Node& searchNode)
    {
        unsigned int recordIndex;
        if (searchNode.getUserValue("recordIndex", recordIndex) && mRecordIndex == recordIndex)
        {
            osg::Group* group = searchNode.asGroup();
            if (!group)
                group = searchNode.getParent(0);

            mFound = group;
            mFoundPath = getNodePath();
            return;
        }
        traverse(searchNode);
    }

    PlanarCollider::PlanarCollider(const Nif::NiPlanarCollider* collider)
        : mBounceFactor(collider->mBounceFactor)
        , mExtents(collider->mExtents)
        , mPosition(collider->mPosition)
        , mXVector(collider->mXVector)
        , mYVector(collider->mYVector)
        , mPlane(-collider->mPlaneNormal, collider->mPlaneDistance)
    {
    }

    PlanarCollider::PlanarCollider(const PlanarCollider& copy, const osg::CopyOp& copyop)
        : osgParticle::Operator(copy, copyop)
        , mBounceFactor(copy.mBounceFactor)
        , mExtents(copy.mExtents)
        , mPosition(copy.mPosition)
        , mPositionInParticleSpace(copy.mPositionInParticleSpace)
        , mXVector(copy.mXVector)
        , mXVectorInParticleSpace(copy.mXVectorInParticleSpace)
        , mYVector(copy.mYVector)
        , mYVectorInParticleSpace(copy.mYVectorInParticleSpace)
        , mPlane(copy.mPlane)
        , mPlaneInParticleSpace(copy.mPlaneInParticleSpace)
    {
    }

    void PlanarCollider::beginOperate(osgParticle::Program* program)
    {
        mPositionInParticleSpace = mPosition;
        mPlaneInParticleSpace = mPlane;
        mXVectorInParticleSpace = mXVector;
        mYVectorInParticleSpace = mYVector;
        if (program->getReferenceFrame() == osgParticle::ParticleProcessor::ABSOLUTE_RF)
        {
            mPositionInParticleSpace = program->transformLocalToWorld(mPosition);
            mPlaneInParticleSpace.transform(program->getLocalToWorldMatrix());
            mXVectorInParticleSpace = program->rotateLocalToWorld(mXVector);
            mYVectorInParticleSpace = program->rotateLocalToWorld(mYVector);
        }
    }

    void PlanarCollider::operateParticles(osgParticle::ParticleSystem* particles, double dt)
    {
        auto* simulation = simulationFor(*this, particles, dt);
        if (simulation == nullptr)
            return;
        SceneUtil::ParticleStep step;
        step.mAction = SceneUtil::ParticleAction::PlanarCollision;
        step.mDt = static_cast<float>(dt);
        step.mBoxMin = osg::Vec4f(mPositionInParticleSpace, mBounceFactor);
        step.mBoxMax = osg::Vec4f(mXVectorInParticleSpace, mExtents.y() * 0.5f);
        step.mDirection = osg::Vec4f(mYVectorInParticleSpace, mExtents.x() * 0.5f);
        step.mSpeedLife.set(static_cast<float>(mPlaneInParticleSpace[0]), static_cast<float>(mPlaneInParticleSpace[1]),
            static_cast<float>(mPlaneInParticleSpace[2]), static_cast<float>(mPlaneInParticleSpace[3]));
        simulation->addStep(step);
    }

    void PlanarCollider::operate(osgParticle::Particle* particle, double dt)
    {
        const osg::Vec3 normal = mPlaneInParticleSpace.getNormal();

        // Does the particle in question move towards the collider?
        float distToPlane = mPlaneInParticleSpace.distance(particle->getPosition());
        float velDotProduct = particle->getVelocity() * normal;
        if (distToPlane * velDotProduct >= 0.0f)
            return;

        // Would it cross the collider?
        float nextDistToPlane = distToPlane + velDotProduct * static_cast<float>(dt);
        if (distToPlane * nextDistToPlane > 0.0f)
            return;

        // Is it inside the collider's bounds?
        osg::Vec3f relativePos = particle->getPosition() - mPositionInParticleSpace;
        float xDotProduct = relativePos * mXVectorInParticleSpace;
        float yDotProduct = relativePos * mYVectorInParticleSpace;
        // NB: extent components are intentionally swapped
        if (-mExtents.y() * 0.5f > xDotProduct || mExtents.y() * 0.5f < xDotProduct)
            return;
        if (-mExtents.x() * 0.5f > yDotProduct || mExtents.x() * 0.5f < yDotProduct)
            return;

        // Deflect the particle
        osg::Vec3 reflectedVelocity = particle->getVelocity() - normal * (2 * velDotProduct);
        reflectedVelocity *= mBounceFactor;
        particle->setVelocity(reflectedVelocity);
    }

    SphericalCollider::SphericalCollider(const Nif::NiSphericalCollider* collider)
        : mBounceFactor(collider->mBounceFactor)
        , mSphere(collider->mCenter, collider->mRadius)
    {
    }

    SphericalCollider::SphericalCollider()
        : mBounceFactor(1.0f)
    {
    }

    SphericalCollider::SphericalCollider(const SphericalCollider& copy, const osg::CopyOp& copyop)
        : osgParticle::Operator(copy, copyop)
        , mBounceFactor(copy.mBounceFactor)
        , mSphere(copy.mSphere)
        , mSphereInParticleSpace(copy.mSphereInParticleSpace)
    {
    }

    void SphericalCollider::beginOperate(osgParticle::Program* program)
    {
        mSphereInParticleSpace = mSphere;
        if (program->getReferenceFrame() == osgParticle::ParticleProcessor::ABSOLUTE_RF)
            mSphereInParticleSpace.center() = program->transformLocalToWorld(mSphereInParticleSpace.center());
    }

    void SphericalCollider::operateParticles(osgParticle::ParticleSystem* particles, double dt)
    {
        auto* simulation = simulationFor(*this, particles, dt);
        if (simulation == nullptr)
            return;
        SceneUtil::ParticleStep step;
        step.mAction = SceneUtil::ParticleAction::SphereCollision;
        step.mDt = static_cast<float>(dt);
        step.mBoxMin = osg::Vec4f(mSphereInParticleSpace.center(), mSphereInParticleSpace.radius2());
        step.mDirection.w() = mBounceFactor;
        simulation->addStep(step);
    }

    void SphericalCollider::operate(osgParticle::Particle* particle, double dt)
    {
        osg::Vec3f cent
            = (particle->getPosition() - mSphereInParticleSpace.center()); // vector from sphere center to particle

        bool insideSphere = cent.length2() <= mSphereInParticleSpace.radius2();

        if (insideSphere
            || (cent * particle->getVelocity()
                < 0.0f)) // if outside, make sure the particle is flying towards the sphere
        {
            // Collision test (finding point of contact) is performed by solving a quadratic equation:
            // ||vec(cent) + vec(vel)*k|| = R      /^2
            // k^2 + 2*k*(vec(cent)*vec(vel))/||vec(vel)||^2 + (||vec(cent)||^2 - R^2)/||vec(vel)||^2 = 0

            float b = -(cent * particle->getVelocity()) / particle->getVelocity().length2();

            osg::Vec3f u = cent + particle->getVelocity() * b;

            if (insideSphere || (u.length2() < mSphereInParticleSpace.radius2()))
            {
                float d = (mSphereInParticleSpace.radius2() - u.length2()) / particle->getVelocity().length2();
                float k = insideSphere ? (std::sqrt(d) + b) : (b - std::sqrt(d));

                if (k < dt)
                {
                    // collision detected; reflect off the tangent plane
                    osg::Vec3f contact = particle->getPosition() + particle->getVelocity() * k;

                    osg::Vec3 normal = (contact - mSphereInParticleSpace.center());
                    normal.normalize();

                    float dotproduct = particle->getVelocity() * normal;

                    osg::Vec3 reflectedVelocity = particle->getVelocity() - normal * (2 * dotproduct);
                    reflectedVelocity *= mBounceFactor;
                    particle->setVelocity(reflectedVelocity);
                }
            }
        }
    }

}
