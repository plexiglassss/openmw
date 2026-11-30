#include "particlesystem.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>

#include <osg/Geometry>
#include <osgParticle/LinearInterpolator>
#include <osgUtil/CullVisitor>

#include "geometrybatch.hpp"
#include "particlesimulation.hpp"
#include "particleview.hpp"

namespace SceneUtil
{
    namespace
    {
        // Released OSG stores particles by value; newer OSG uses owned pointers.
        // Keep snapshot indices and the death stack tied to each container's
        // actual particle addresses without changing ownership on either ABI.
        template <class Stored>
        auto* particlePointer(Stored& stored)
        {
            if constexpr (std::is_pointer_v<Stored>)
                return stored;
            else
                return &stored;
        }

        template <class Particles>
        void clearParticleStorage(Particles& particles)
        {
            if constexpr (std::is_pointer_v<typename Particles::value_type>)
                for (auto* particle : particles)
                    delete particle;
            particles.clear();
        }

        template <class Particles>
        void appendRestoredParticle(Particles& particles,
            std::vector<std::unique_ptr<osgParticle::Particle>>& owners, osgParticle::Particle particle)
        {
            if constexpr (std::is_pointer_v<typename Particles::value_type>)
            {
                owners.push_back(std::make_unique<osgParticle::Particle>(std::move(particle)));
                particles.push_back(owners.back().get());
            }
            else
                particles.push_back(std::move(particle));
        }

        class ParticleCopy : public osgParticle::Particle
        {
        public:
            explicit ParticleCopy(const osgParticle::Particle& source)
                : osgParticle::Particle(source)
            {
            }

            ParticleState pack() const
            {
                ParticleState result;
                result.mPositionAge.set(_position.x(), _position.y(), _position.z(), static_cast<float>(_t0));
                result.mVelocityLife.set(_velocity.x(), _velocity.y(), _velocity.z(), static_cast<float>(_lifeTime));
                result.mAngleAlive.set(_angle.x(), _angle.y(), _angle.z(), _alive);
                result.mAngularVelocity.set(_angul_arvel.x(), _angul_arvel.y(), _angul_arvel.z(), _mustdie);
                result.mPreviousPosition.set(_prev_pos.x(), _prev_pos.y(), _prev_pos.z(), _radius);
                result.mPreviousAngle.set(_prev_angle.x(), _prev_angle.y(), _prev_angle.z(), _mass);
                result.mSizeAlpha.set(_sr.minimum, _sr.maximum, _ar.minimum, _ar.maximum);
                result.mColorStart = _cr.minimum;
                result.mColorEnd = _cr.maximum;
                result.mColor = _current_color;
                result.mCurrent.set(
                    _current_size, _current_alpha, static_cast<float>(_cur_tile), static_cast<float>(_depth));
                result.mTiles.set(_s_tile, _t_tile, static_cast<float>(_start_tile), static_cast<float>(_end_tile));
                result.mTexCoords.set(_s_coord, _t_coord, _s_tile, _t_tile);
                return result;
            }

            void restore(const ParticleState& state)
            {
                _position.set(state.mPositionAge.x(), state.mPositionAge.y(), state.mPositionAge.z());
                _prev_pos.set(state.mPreviousPosition.x(), state.mPreviousPosition.y(), state.mPreviousPosition.z());
                _radius = state.mPreviousPosition.w();
                _t0 = state.mPositionAge.w();
                _velocity.set(state.mVelocityLife.x(), state.mVelocityLife.y(), state.mVelocityLife.z());
                _lifeTime = state.mVelocityLife.w();
                _angle.set(state.mAngleAlive.x(), state.mAngleAlive.y(), state.mAngleAlive.z());
                _prev_angle.set(state.mPreviousAngle.x(), state.mPreviousAngle.y(), state.mPreviousAngle.z());
                setMass(state.mPreviousAngle.w());
                _alive = state.mAngleAlive.w();
                _angul_arvel.set(state.mAngularVelocity.x(), state.mAngularVelocity.y(), state.mAngularVelocity.z());
                _mustdie = state.mAngularVelocity.w() != 0.f;
                _sr = osgParticle::rangef(state.mSizeAlpha.x(), state.mSizeAlpha.y());
                _ar = osgParticle::rangef(state.mSizeAlpha.z(), state.mSizeAlpha.w());
                _cr = osgParticle::rangev4(state.mColorStart, state.mColorEnd);
                _current_color = state.mColor;
                _current_size = state.mCurrent.x();
                _current_alpha = state.mCurrent.y();
                _cur_tile = static_cast<int>(state.mCurrent.z());
                _depth = state.mCurrent.w();
                _s_tile = state.mTiles.x();
                _t_tile = state.mTiles.y();
                _start_tile = static_cast<int>(state.mTiles.z());
                _end_tile = static_cast<int>(state.mTiles.w());
                _s_coord = state.mTexCoords.x();
                _t_coord = state.mTexCoords.y();
            }
        };

        // Fade depth near the eye, in quad sizes.
        constexpr float sNearFadeSizes = 0.5f;
        // Seconds over which a near-faded particle fades in at birth.
        constexpr double sBirthFade = 0.3;
    }

    ParticleState packParticle(const osgParticle::Particle& particle)
    {
        return ParticleCopy(particle).pack();
    }

    osgParticle::Particle unpackParticle(const ParticleState& state, const osgParticle::Particle& source)
    {
        ParticleCopy result(source);
        result.restore(state);
        return result;
    }

    ParticleSystem::ParticleSystem(unsigned int emissionCapacity)
        : osgParticle::ParticleSystem()
        , mEmissionCapacity(emissionCapacity)
    {
        mNormalArray = new osg::Vec3Array(1);
        mNormalArray->setBinding(osg::Array::BIND_OVERALL);
        (*mNormalArray)[0] = osg::Vec3(0.f, 0.f, 1.f);
    }

    ParticleSystem::ParticleSystem(const ParticleSystem& copy, const osg::CopyOp& copyop)
        : osgParticle::ParticleSystem(copy, copyop)
        , mNormalArray(new osg::Vec3Array(*copy.mNormalArray, copyop))
        , mEmissionCapacity(copy.mEmissionCapacity)
    {
        if (const auto simulation = copy.mSimulation; simulation != nullptr && simulation->mReadback)
        {
            restoreSnapshot(simulation->mReadback(), simulation->getCapacity());
            setCullingActive(copy.mSimulationCulling);
        }
    }

    bool ParticleSimulation::canSpawn(std::uint64_t count) const
    {
        if (count == 0)
            return true;
        if (mRoomOccupied > mCapacity || count > std::numeric_limits<std::uint64_t>::max() - mBirths)
            return false;
        const std::uint64_t room = mCapacity - mRoomOccupied;
        const std::uint64_t pending = mBirths - mRoomBirths;
        return pending <= room && count <= room - pending;
    }

    bool ParticleSimulation::setRoom(std::uint64_t end, std::uint64_t births, unsigned int occupied)
    {
        if (end < mRoomEnd || end > mFirst + mSteps.size() || births < mRoomBirths || births > mBirths
            || occupied > mCapacity)
            return false;
        mRoomEnd = end;
        mRoomBirths = births;
        mRoomOccupied = occupied;
        return true;
    }

    void ParticleSimulation::reserveSteps(std::size_t count)
    {
        if (count > mSteps.max_size() - mSteps.size()
            || count > std::numeric_limits<std::uint64_t>::max() - mFirst - mSteps.size())
            throw std::length_error("Particle command count exceeds storage limit");
        const std::size_t required = mSteps.size() + count;
        if (required > mSteps.capacity())
            mSteps.reserve(std::max(
                required, mSteps.capacity() + std::min(mSteps.capacity(), mSteps.max_size() - mSteps.capacity())));
    }

    void ParticleSimulation::addPacket(std::span<const ParticleStep> rows, std::uint64_t births)
    {
        if (births > std::numeric_limits<std::uint64_t>::max() - mBirths)
            throw std::length_error("Particle birth count exceeds command limit");
        assert(!rows.empty() || births == 0);
        reserveSteps(rows.size());
        mSteps.insert(mSteps.end(), rows.begin(), rows.end());
        mBirths += births;
        if (births != 0)
            mLastBirth = mFirst + mSteps.size();
    }

    void ParticleSimulation::addStep(const ParticleStep& step)
    {
        std::uint64_t births = 0;
        if (step.mAction == ParticleAction::Spawn || step.mAction == ParticleAction::SpawnVertices
            || step.mAction == ParticleAction::SpawnRain)
            births = step.mCount;
        else if (step.mAction == ParticleAction::Emit)
            births = 1;
        addPacket(std::span(&step, 1), births);
    }

    void ParticleSimulation::addVertices(const ParticleStep& step, std::span<const osg::Vec3f> vertices)
    {
        if (step.mCount == 0 || vertices.empty())
            return;
        if (vertices.size() > std::numeric_limits<std::uint32_t>::max())
            throw std::length_error("Particle vertex count exceeds command limit");
        if (step.mCount > std::numeric_limits<std::uint64_t>::max() - mBirths)
            throw std::length_error("Particle birth count exceeds command limit");
        const std::size_t rows = vertices.size() / 13 + (vertices.size() % 13 != 0);
        reserveSteps(1 + rows);
        mSteps.push_back(step);
        mSteps.back().mAction = ParticleAction::SpawnVertices;
        mSteps.back().mBoxMin.w() = std::bit_cast<float>(static_cast<std::uint32_t>(vertices.size()));
        for (std::size_t row = 0; row < rows; ++row)
        {
            const std::size_t first = row * 13;
            const std::size_t count = std::min<std::size_t>(13, vertices.size() - first);
            auto& packed = mSteps.emplace_back().mTemplate;
            const std::array<osg::Vec4f*, 13> fields{ &packed.mPositionAge, &packed.mVelocityLife, &packed.mAngleAlive,
                &packed.mAngularVelocity, &packed.mPreviousPosition, &packed.mPreviousAngle, &packed.mSizeAlpha,
                &packed.mColorStart, &packed.mColorEnd, &packed.mColor, &packed.mCurrent, &packed.mTiles,
                &packed.mTexCoords };
            for (std::size_t vertex = 0; vertex < count; ++vertex)
                *fields[vertex] = osg::Vec4f(vertices[first + vertex], 0.f);
        }
        mBirths += step.mCount;
        mLastBirth = mFirst + mSteps.size();
    }

    ParticleBatch ParticleSimulation::seal()
    {
        const std::uint64_t completed = mCompleted.load(std::memory_order_acquire);
        assert(completed >= mFirst && completed - mFirst <= mSteps.size());
        mSteps.erase(mSteps.begin(), mSteps.begin() + (completed - mFirst));
        mFirst = completed;
        return ParticleBatch{ mFirst, mSteps, mBirths };
    }

    void ParticleSimulation::complete(std::uint64_t end)
    {
        assert(end >= mCompleted.load(std::memory_order_relaxed));
        mCompleted.store(end, std::memory_order_release);
    }

    void ParticleSystem::setEmissionCapacity(unsigned int capacity)
    {
        ScopedWriteLock lock(_readWriteMutex);
        mEmissionCapacity = capacity;
    }

    void ParticleSystem::emitParticle(const osg::Vec3f& position, const osg::Vec3f& angle, unsigned int maximum)
    {
        if (maximum == 0)
            return;
        ScopedWriteLock lock(_readWriteMutex);
        if (mSimulation != nullptr)
        {
            if (mEmissionCapacity == 0 || maximum >= mSimulation->getCapacity())
                throw std::runtime_error("Particle emission requires CPU handoff");
            ParticleStep step;
            step.mAction = ParticleAction::Emit;
            step.mCount = maximum;
            step.mTemplate = packParticle(_def_ptemp);
            step.mTemplate.mPositionAge = osg::Vec4f(position, step.mTemplate.mPositionAge.w());
            step.mTemplate.mAngleAlive = osg::Vec4f(angle, step.mTemplate.mAngleAlive.w());
            mSimulation->addStep(step);
            return;
        }
        if (_particles.size() - _deadparts.size() > maximum)
        {
            int oldest = -1;
            double oldestAge = 0.0;
            for (int i = 0; i < numParticles(); ++i)
            {
                const osgParticle::Particle* particle = getParticle(i);
                if (!particle->isAlive())
                    continue;
                const double age = particle->getAge();
                if (oldest == -1 || age > oldestAge)
                {
                    oldest = i;
                    oldestAge = age;
                }
            }
            if (oldest != -1)
                reuseParticle(oldest);
        }
        if (osgParticle::Particle* particle = createParticle(nullptr))
        {
            particle->setPosition(position);
            particle->setAngle(angle);
        }
    }

    void ParticleSystem::clearParticles()
    {
        ScopedWriteLock lock(_readWriteMutex);
        if (mSimulation != nullptr)
        {
            ParticleStep step;
            step.mAction = ParticleAction::Clear;
            mSimulation->addStep(step);
            return;
        }
        for (int i = 0; i < numParticles(); ++i)
            destroyParticle(i);
    }

    bool ParticleSystem::startSimulation(
        ParticleInitial& initial, std::function<ParticleSnapshot()> reader, std::function<void()> handoff)
    {
        ScopedWriteLock lock(_readWriteMutex);
        const std::size_t capacity = initial.mStates.size();
        if (mSimulation != nullptr || capacity == 0 || capacity > std::numeric_limits<unsigned int>::max()
            || initial.mFree.size() < capacity || _particles.size() > capacity || !supportsGpuLocked()
            || _freeze_on_cull)
            return false;
        const auto supported = [&](const osgParticle::Particle& particle) {
            return particle.getShape() == _def_ptemp.getShape()
                && typeid(*particle.getSizeInterpolator()) == typeid(osgParticle::LinearInterpolator)
                && typeid(*particle.getAlphaInterpolator()) == typeid(osgParticle::LinearInterpolator)
                && typeid(*particle.getColorInterpolator()) == typeid(osgParticle::LinearInterpolator);
        };
        if (!supported(_def_ptemp))
            return false;
        for (const auto& stored : _particles)
        {
            const osgParticle::Particle* particle = particlePointer(stored);
            if (particle->isAlive() && !supported(*particle))
                return false;
        }
        std::vector<std::uint32_t> free;
        free.reserve(_deadparts.size());
        if (!_deadparts.empty())
        {
            std::unordered_map<const osgParticle::Particle*, std::uint32_t> indices;
            indices.reserve(_particles.size());
            for (std::size_t i = 0; i < _particles.size(); ++i)
                indices.emplace(particlePointer(_particles[i]), static_cast<std::uint32_t>(i));
            std::vector<bool> seen(_particles.size());
            Death_stack dead(_deadparts);
            while (!dead.empty())
            {
                const auto found = indices.find(dead.top());
                if (found == indices.end() || seen[found->second] || dead.top()->isAlive())
                    return false;
                seen[found->second] = true;
                free.push_back(found->second);
                dead.pop();
            }
            std::reverse(free.begin(), free.end());
        }
        auto simulation = std::make_shared<ParticleSimulation>(
            static_cast<unsigned int>(capacity), static_cast<unsigned int>(_particles.size() - free.size()));
        simulation->mReadback = std::move(reader);
        simulation->mHandoff = std::move(handoff);
        Death_stack empty;
        std::fill(initial.mStates.begin(), initial.mStates.end(), ParticleState{});
        for (std::size_t i = 0; i < _particles.size(); ++i)
            initial.mStates[i] = packParticle(*particlePointer(_particles[i]));
        std::fill(initial.mFree.begin(), initial.mFree.end(), 0);
        std::copy(free.begin(), free.end(), initial.mFree.begin());
        initial.mSlots = { static_cast<std::uint32_t>(_particles.size()), static_cast<std::uint32_t>(free.size()), {} };
        clearParticleStorage(_particles);
        _deadparts.swap(empty);
        mSimulationCulling = getCullingActive();
        setCullingActive(false);
        mSimulation = std::move(simulation);
        return true;
    }

    ParticleBatch ParticleSystem::sealSimulation()
    {
        ScopedWriteLock lock(_readWriteMutex);
        assert(mSimulation != nullptr);
        return mSimulation->seal();
    }

    void ParticleSystem::setSimulationBounds(const std::shared_ptr<ParticleSimulation>& simulation,
        const osg::BoundingBox& bounds, std::uint64_t end, std::uint64_t births, unsigned int occupied)
    {
        ScopedWriteLock lock(_readWriteMutex);
        if (mSimulation != simulation || simulation == nullptr || !simulation->setRoom(end, births, occupied))
            return;
        _bmin = bounds.valid() ? bounds._min : osg::Vec3f();
        _bmax = bounds.valid() ? bounds._max : osg::Vec3f();
        _bounds_computed = true;
        _reset_bounds_flag = false;
        dirtyBound();
    }

    bool ParticleSystem::retireSimulation(const std::shared_ptr<ParticleSimulation>& simulation, std::uint64_t end)
    {
        ScopedWriteLock lock(_readWriteMutex);
        if (mSimulation != simulation || mSimulation == nullptr || mSimulation->lastBirth() > end)
            return false;
        mSimulation.reset();
        _bounds_computed = false;
        _reset_bounds_flag = true;
        setCullingActive(mSimulationCulling);
        dirtyBound();
        return true;
    }

    void ParticleSystem::restoreSnapshot(const ParticleSnapshot& snapshot, unsigned int capacity)
    {
        const std::size_t used = snapshot.mStates.size();
        if (used > capacity || snapshot.mFree.size() > used || !_particles.empty() || !_deadparts.empty())
            throw std::runtime_error("Invalid particle snapshot");
        std::vector<bool> seen(used);
        for (const std::uint32_t slot : snapshot.mFree)
        {
            if (slot >= used || seen[slot] || snapshot.mStates[slot].mAngleAlive.w() > 0.f)
                throw std::runtime_error("Invalid particle free slot");
            seen[slot] = true;
        }
        std::vector<std::unique_ptr<osgParticle::Particle>> restored;
        Particle_vector particles;
        Death_stack dead;
        restored.reserve(used);
        particles.reserve(used);
        for (const ParticleState& state : snapshot.mStates)
            appendRestoredParticle(particles, restored, unpackParticle(state, _def_ptemp));
        for (const std::uint32_t slot : snapshot.mFree)
            dead.push(particlePointer(particles[slot]));
        _particles.swap(particles);
        _deadparts.swap(dead);
        for (auto& particle : restored)
            particle.release();
        _reset_bounds_flag = true;
        _bounds_computed = false;
        for (const auto& stored : _particles)
        {
            const osgParticle::Particle* particle = particlePointer(stored);
            if (particle->isAlive())
                update_bounds(particle->getPosition(), particle->getCurrentSize());
        }
        dirtyBound();
    }

    void ParticleSystem::stopSimulation(const ParticleSnapshot& snapshot)
    {
        ScopedWriteLock lock(_readWriteMutex);
        if (mSimulation == nullptr)
            return;
        restoreSnapshot(snapshot, mSimulation->getCapacity());
        mSimulation.reset();
        setCullingActive(mSimulationCulling);
    }

    void ParticleSystem::discardSimulation()
    {
        ScopedWriteLock lock(_readWriteMutex);
        if (mSimulation == nullptr)
            return;
        mSimulation.reset();
        setCullingActive(mSimulationCulling);
        _reset_bounds_flag = true;
        _bounds_computed = false;
        dirtyBound();
    }

    void ParticleSystem::update(double dt, osg::NodeVisitor& visitor)
    {
        if (mSimulation == nullptr)
        {
            osgParticle::ParticleSystem::update(dt, visitor);
            return;
        }
        ParticleStep step;
        step.mDt = static_cast<float>(dt);
        if (_sortMode != NO_SORT)
            if (const osgUtil::CullVisitor* cull = visitor.asCullVisitor())
            {
                step.mCount = _sortMode;
                step.mTransform = *cull->getModelViewMatrix();
            }
        mSimulation->addStep(step);
    }

    bool ParticleSystem::supportsGpuLocked() const
    {
        const auto supported = [](const osgParticle::Particle& particle) {
            switch (particle.getShape())
            {
                case osgParticle::Particle::QUAD:
                case osgParticle::Particle::QUAD_TRIANGLESTRIP:
                case osgParticle::Particle::HEXAGON:
                case osgParticle::Particle::USER:
                    return true;
                default:
                    return false;
            }
        };
        return !_useVertexArray && !_useShaders && !_doublepass && _detail > 0 && supported(_def_ptemp)
            && std::all_of(_particles.begin(), _particles.end(),
                [&](const auto& particle) { return supported(*particlePointer(particle)); });
    }

    bool ParticleSystem::supportsGpu() const
    {
        ScopedReadLock lock(_readWriteMutex);
        return supportsGpuLocked();
    }

    bool ParticleSystem::buildGeometry(osg::Geometry& geometry, const osg::Matrix& modelView, unsigned int frame) const
    {
        thread_local std::vector<ParticleQuad> quads;
        quads.clear();
        appendQuads(quads, modelView, frame);

        auto* vertices = dynamic_cast<osg::Vec3Array*>(geometry.getVertexArray());
        if (vertices == nullptr)
        {
            vertices = new osg::Vec3Array;
            geometry.setVertexArray(vertices);
        }
        auto* colors = dynamic_cast<osg::Vec4Array*>(geometry.getColorArray());
        if (colors == nullptr)
        {
            colors = new osg::Vec4Array;
            geometry.setColorArray(colors, osg::Array::BIND_PER_VERTEX);
        }
        auto* texCoords = dynamic_cast<osg::Vec2Array*>(geometry.getTexCoordArray(0));
        if (texCoords == nullptr)
        {
            texCoords = new osg::Vec2Array;
            geometry.setTexCoordArray(0, texCoords, osg::Array::BIND_PER_VERTEX);
        }
        // A copy, so placeholder resets never touch the system.
        auto* normals = dynamic_cast<osg::Vec3Array*>(geometry.getNormalArray());
        if (normals == nullptr)
        {
            normals = new osg::Vec3Array;
            geometry.setNormalArray(normals, osg::Array::BIND_OVERALL);
        }
        osg::DrawArrays* draw = geometry.getNumPrimitiveSets() == 1
            ? dynamic_cast<osg::DrawArrays*>(geometry.getPrimitiveSet(0))
            : nullptr;
        if (draw == nullptr)
        {
            geometry.removePrimitiveSet(0, geometry.getNumPrimitiveSets());
            draw = new osg::DrawArrays(GL_QUADS, 0, 0);
            geometry.addPrimitiveSet(draw);
        }
        vertices->clear();
        colors->clear();
        texCoords->clear();
        draw->setMode(GL_QUADS);
        draw->setFirst(0);
        draw->setCount(0);
        normals->assign(1, (*mNormalArray)[0]);
        normals->dirty();
        geometry.dirtyBound();

        vertices->reserve(quads.size() * 4);
        colors->reserve(quads.size() * 4);
        texCoords->reserve(quads.size() * 4);
        for (const ParticleQuad& quad : quads)
        {
            vertices->push_back(quad.mPosition - quad.mXAxis - quad.mYAxis);
            vertices->push_back(quad.mPosition + quad.mXAxis - quad.mYAxis);
            vertices->push_back(quad.mPosition + quad.mXAxis + quad.mYAxis);
            vertices->push_back(quad.mPosition - quad.mXAxis + quad.mYAxis);
            colors->insert(colors->end(), 4, quad.mColor);
            const osg::Vec4f& uv = quad.mTexCoords;
            texCoords->push_back(osg::Vec2f(uv.x(), uv.y()));
            texCoords->push_back(osg::Vec2f(uv.x() + uv.z(), uv.y()));
            texCoords->push_back(osg::Vec2f(uv.x() + uv.z(), uv.y() + uv.w()));
            texCoords->push_back(osg::Vec2f(uv.x(), uv.y() + uv.w()));
        }
        draw->setCount(static_cast<GLsizei>(vertices->size()));
        vertices->dirty();
        colors->dirty();
        texCoords->dirty();
        draw->dirty();
        geometry.dirtyBound();
        return !vertices->empty();
    }

    ParticleView ParticleSystem::particleView(const osg::Matrix& modelView, unsigned int frame) const
    {
        ScopedReadLock lock(_readWriteMutex);
        _last_frame = frame;
        _dirty_dt = true;
        ParticleView result;
        result.mModelView = modelView;
        result.mXAxis.set(_align_X_axis.x(), _align_X_axis.y(), _align_X_axis.z(), 1.f);
        result.mYAxis.set(_align_Y_axis.x(), _align_Y_axis.y(), _align_Y_axis.z(), 1.f);
        if (_alignment == BILLBOARD)
        {
            const float lengthX = osg::Matrix::transform3x3(modelView, _align_X_axis).length2();
            const float lengthY = osg::Matrix::transform3x3(modelView, _align_Y_axis).length2();
            result.mXAxis.w()
                = _particleScaleReferenceFrame == LOCAL_COORDINATES ? 1.f / std::sqrt(lengthX) : 1.f / lengthX;
            result.mYAxis.w()
                = _particleScaleReferenceFrame == LOCAL_COORDINATES ? 1.f / std::sqrt(lengthY) : 1.f / lengthY;
        }
        const osg::Vec3f& normal = (*mNormalArray)[0];
        result.mNormal.set(normal.x(), normal.y(), normal.z(), 0.f);
        bool nearFade = false;
        getUserValue("nearFade", nearFade);
        result.mOptions.set(std::sqrt(static_cast<float>(_detail)), static_cast<float>(_visibilityDistance), nearFade,
            static_cast<float>(osg::Vec3d(modelView(0, 0), modelView(0, 1), modelView(0, 2)).length()));
        result.mDetail = _detail;
        result.mAlignment = _alignment;
        result.mSort = _sortMode;
        return result;
    }

    void ParticleSystem::appendQuads(
        std::vector<ParticleQuad>& quads, const osg::Matrix& modelView, unsigned int frame) const
    {
        ScopedReadLock lock(_readWriteMutex);
        _last_frame = frame;
        if (_particles.empty())
            return;
        _dirty_dt = true;
        if (!supportsGpuLocked())
            return;

        const float scale = std::sqrt(static_cast<float>(_detail));
        osg::Vec3 baseXAxis = _align_X_axis;
        osg::Vec3 baseYAxis = _align_Y_axis;
        osg::Vec3 scaledXAxis = _align_X_axis;
        osg::Vec3 scaledYAxis = _align_Y_axis;
        if (_alignment == BILLBOARD)
        {
            baseXAxis = osg::Matrix::transform3x3(modelView, _align_X_axis);
            baseYAxis = osg::Matrix::transform3x3(modelView, _align_Y_axis);
            const float lengthX = baseXAxis.length2();
            const float lengthY = baseYAxis.length2();
            const float xScale
                = _particleScaleReferenceFrame == LOCAL_COORDINATES ? 1.f / std::sqrt(lengthX) : 1.f / lengthX;
            const float yScale
                = _particleScaleReferenceFrame == LOCAL_COORDINATES ? 1.f / std::sqrt(lengthY) : 1.f / lengthY;
            scaledXAxis *= xScale;
            scaledYAxis *= yScale;
            baseXAxis *= xScale;
            baseYAxis *= yScale;
        }

        // Screen-aligned quads crossing the eye would pop; they fade.
        bool nearFade = false;
        getUserValue("nearFade", nearFade);
        const float viewScale
            = static_cast<float>(osg::Vec3d(modelView(0, 0), modelView(0, 1), modelView(0, 2)).length());
        for (std::size_t i = 0; i < _particles.size(); i += _detail)
        {
            const osgParticle::Particle& particle = *particlePointer(_particles[i]);
            const bool visible = _sortMode == NO_SORT || _visibilityDistance <= 0.0
                || (particle.getDepth() >= 0.0 && particle.getDepth() <= _visibilityDistance);
            if (!particle.isAlive() || !visible)
                continue;

            osg::Vec3 xAxis = baseXAxis;
            osg::Vec3 yAxis = baseYAxis;
            const osg::Vec3& angle = particle.getAngle();
            if (angle.x() != 0.f || angle.y() != 0.f || angle.z() != 0.f)
            {
                osg::Matrix rotation;
                rotation.makeRotate(
                    angle.x(), osg::Vec3(1, 0, 0), angle.y(), osg::Vec3(0, 1, 0), angle.z(), osg::Vec3(0, 0, 1));
                xAxis = osg::Matrix::transform3x3(scaledXAxis, rotation);
                yAxis = osg::Matrix::transform3x3(scaledYAxis, rotation);
                if (_alignment == BILLBOARD)
                {
                    xAxis = osg::Matrix::transform3x3(modelView, xAxis);
                    yAxis = osg::Matrix::transform3x3(modelView, yAxis);
                }
            }

            osg::Vec4 color = particle.getCurrentColor();
            color.a() *= particle.getCurrentAlpha();
            const osg::Vec3& position = particle.getPosition();
            if (nearFade)
            {
                const float depth = static_cast<float>(-(position.x() * modelView(0, 2) + position.y() * modelView(1, 2)
                    + position.z() * modelView(2, 2) + modelView(3, 2)));
                const float reach = sNearFadeSizes * particle.getCurrentSize() * scale * viewScale;
                const float near = reach > 0.f ? std::clamp(depth / reach, 0.f, 1.f) : 1.f;
                const float born = static_cast<float>(std::clamp(particle.getAge() / sBirthFade, 0.0, 1.0));
                color.a() *= near * near * (3.f - 2.f * near) * born * born * (3.f - 2.f * born);
            }
            const osg::Vec3 first = xAxis * particle.getCurrentSize() * scale;
            const osg::Vec3 second = yAxis * particle.getCurrentSize() * scale;
            quads.push_back(ParticleQuad{ position, first, second, (*mNormalArray)[0], color,
                osg::Vec4f(particle.getSTexCoord(), particle.getTTexCoord(), particle.getSTexTile(),
                    particle.getTTexTile()) });
        }
    }
}
