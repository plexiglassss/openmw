#include <bit>
#include <components/nifosg/particle.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/particlesimulation.hpp>
#include <components/sceneutil/particlesystem.hpp>
#include <limits>
#include <osg/FrameStamp>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osgParticle/ConstantRateCounter>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>

#include <osg/Array>
#include <osg/Geometry>
#include <osg/Matrix>
#include <osg/NodeVisitor>
#include <osg/Transform>
#include <osg/Viewport>
#include <osgParticle/LinearInterpolator>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <osgUtil/CullVisitor>

#include "../allocations.hpp"

namespace
{
    SceneUtil::ParticleSnapshot snapshotParticles(const SceneUtil::ParticleInitial& initial)
    {
        return { std::vector<SceneUtil::ParticleState>(
                     initial.mStates.begin(), initial.mStates.begin() + initial.mSlots.mUsed),
            std::vector<std::uint32_t>(initial.mFree.begin(), initial.mFree.begin() + initial.mSlots.mFreeCount) };
    }

    // Drawn alpha of one billboard at a depth and age.
    float drawnAlpha(float depth, double age, bool nearFade)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> particles = new SceneUtil::ParticleSystem;
        particles->setParticleAlignment(osgParticle::ParticleSystem::BILLBOARD);
        osgParticle::Particle& shape = particles->getDefaultParticleTemplate();
        shape.setSizeRange(osgParticle::rangef(400.f, 400.f));
        shape.setAlphaRange(osgParticle::rangef(1.f, 1.f));
        shape.setColorRange(osgParticle::rangev4(osg::Vec4(1.f, 1.f, 1.f, 1.f), osg::Vec4(1.f, 1.f, 1.f, 1.f)));
        shape.setLifeTime(10.0);
        if (nearFade)
            particles->setUserValue("nearFade", true);
        osgParticle::Particle* particle = particles->createParticle(nullptr);
        particle->setPosition(osg::Vec3(0.f, 0.f, -depth));
        particle->update(age, false);
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        if (!particles->buildGeometry(*geometry, osg::Matrix::identity(), 1))
            return -1.f;
        const auto* colours = dynamic_cast<const osg::Vec4Array*>(geometry->getColorArray());
        return colours != nullptr && !colours->empty() ? (*colours)[0].a() : -1.f;
    }

    TEST(SceneUtilParticleSystem, fades_a_flagged_quad_as_it_reaches_the_eye)
    {
        EXPECT_FLOAT_EQ(drawnAlpha(1000.f, 1.0, true), 1.f);
        EXPECT_FLOAT_EQ(drawnAlpha(100.f, 1.0, true), 0.5f);
        EXPECT_FLOAT_EQ(drawnAlpha(0.f, 1.0, true), 0.f);
    }

    TEST(SceneUtilParticleSystem, fades_a_flagged_quad_in_at_birth)
    {
        EXPECT_FLOAT_EQ(drawnAlpha(1000.f, 0.0, true), 0.f);
        EXPECT_FLOAT_EQ(drawnAlpha(1000.f, 0.15, true), 0.5f);
    }

    TEST(SceneUtilParticleSystem, leaves_unflagged_quads_as_they_are)
    {
        EXPECT_FLOAT_EQ(drawnAlpha(0.f, 0.0, false), 1.f);
    }
    TEST(SceneUtilParticleSystem, resets_each_particle_rotation)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        auto& shape = system->getDefaultParticleTemplate();
        shape.setSizeRange(osgParticle::rangef(1.f, 1.f));
        auto* rotated = system->createParticle(nullptr);
        rotated->setAngle(osg::Vec3f(0.f, 0.f, static_cast<float>(osg::PI_2)));
        rotated->update(0.1, false);
        system->createParticle(nullptr)->update(0.1, false);
        std::vector<SceneUtil::ParticleQuad> quads;
        system->appendQuads(quads, osg::Matrix::identity(), 1);
        ASSERT_EQ(quads.size(), 2u);
        EXPECT_NEAR((quads[0].mXAxis - osg::Vec3f(0.f, 1.f, 0.f)).length(), 0.f, 0.00001f);
        EXPECT_NEAR((quads[1].mXAxis - osg::Vec3f(1.f, 0.f, 0.f)).length(), 0.f, 0.00001f);
        EXPECT_NEAR((quads[1].mYAxis - osg::Vec3f(0.f, 1.f, 0.f)).length(), 0.f, 0.00001f);
    }

    TEST(SceneUtilParticleSystem, keeps_particles_when_storage_is_insufficient)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->createParticle(nullptr);
        system->createParticle(nullptr);
        // The host OSG stores particles by value; growing it can move them.
        const auto* first = system->getParticle(0);
        const auto* second = system->getParticle(1);
        std::array<SceneUtil::ParticleState, 1> states{};
        std::array<std::uint32_t, 1> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        states[0].mPositionAge.x() = 123.f;
        EXPECT_FALSE(system->startSimulation(storage));
        EXPECT_EQ(system->numParticles(), 2);
        EXPECT_EQ(system->getParticle(0), first);
        EXPECT_EQ(system->getParticle(1), second);
        EXPECT_EQ(system->getSimulation(), nullptr);
        EXPECT_FLOAT_EQ(states[0].mPositionAge.x(), 123.f);
    }

    TEST(SceneUtilParticleSystem, transfers_state_only_once)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->createParticle(nullptr)->setPosition(osg::Vec3f(7.f, 8.f, 9.f));
        std::array<SceneUtil::ParticleState, 2> states{};
        std::array<std::uint32_t, 2> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        ASSERT_TRUE(system->startSimulation(storage));
        EXPECT_EQ(system->numParticles(), 0);
        EXPECT_EQ(system->getSimulation()->getCapacity(), 2u);
        EXPECT_FLOAT_EQ(states[0].mPositionAge.x(), 7.f);
        EXPECT_GT(states[0].mAngleAlive.w(), 0.f);
        EXPECT_FLOAT_EQ(states[1].mAngleAlive.w(), 0.f);
        const auto owner = system->getSimulation();
        EXPECT_FALSE(system->startSimulation(storage));
        EXPECT_EQ(system->getSimulation(), owner);
        EXPECT_FLOAT_EQ(states[0].mPositionAge.x(), 7.f);
    }

    class Quadratic : public osgParticle::LinearInterpolator
    {
    public:
        float interpolate(float t, float first, float last) const override { return first + (last - first) * t * t; }
    };

    TEST(SceneUtilParticleSystem, retains_custom_interpolation_on_cpu)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        auto* particle = system->createParticle(nullptr);
        osg::ref_ptr<Quadratic> curve = new Quadratic;
        particle->setSizeInterpolator(curve);
        std::array<SceneUtil::ParticleState, 1> states{};
        std::array<std::uint32_t, 1> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        EXPECT_FALSE(system->startSimulation(storage));
        ASSERT_EQ(system->numParticles(), 1);
        EXPECT_EQ(system->getParticle(0), particle);
        EXPECT_EQ(particle->getSizeInterpolator(), curve.get());
        EXPECT_EQ(system->getSimulation(), nullptr);
    }

    TEST(SceneUtilParticleSystem, restores_state_and_bounds)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        auto* particle = system->createParticle(nullptr);
        particle->setPosition(osg::Vec3f());
        particle->setSizeRange(osgParticle::rangef(2.f, 2.f));
        particle->setLifeTime(10.f);
        osg::NodeVisitor visitor;
        system->update(0.5, visitor);
        EXPECT_FLOAT_EQ(system->getBoundingBox().xMax(), 2.f);
        std::array<SceneUtil::ParticleState, 2> states{};
        std::array<std::uint32_t, 2> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        ASSERT_TRUE(system->startSimulation(storage));
        states[0].mPositionAge.set(1000.f, 20.f, 30.f, 3.f);
        states[0].mVelocityLife.x() = 4.f;
        states[0].mPreviousPosition.set(996.f, 20.f, 30.f, 5.f);
        states[0].mPreviousAngle.w() = 3.f;
        system->stopSimulation(snapshotParticles(storage));
        ASSERT_EQ(system->numParticles(), 1);
        EXPECT_EQ(system->getSimulation(), nullptr);
        particle = system->getParticle(0);
        EXPECT_FLOAT_EQ(particle->getPosition().x(), 1000.f);
        EXPECT_FLOAT_EQ(particle->getPreviousPosition().x(), 996.f);
        EXPECT_DOUBLE_EQ(particle->getAge(), 3.0);
        EXPECT_FLOAT_EQ(particle->getRadius(), 5.f);
        EXPECT_FLOAT_EQ(particle->getMass(), 3.f);
        EXPECT_TRUE(system->getBoundingBox().contains(particle->getPosition()));
        EXPECT_FLOAT_EQ(system->getBoundingBox().xMax(), 1002.f);
        system->stopSimulation(snapshotParticles(storage));
        EXPECT_EQ(system->numParticles(), 1);
        system->update(0.5, visitor);
        EXPECT_FLOAT_EQ(particle->getPosition().x(), 1002.f);
        EXPECT_DOUBLE_EQ(particle->getAge(), 3.5);
    }

    TEST(SceneUtilParticleSystem, retains_commands_across_dropped_frames)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        std::array<SceneUtil::ParticleState, 1> states{};
        std::array<std::uint32_t, 1> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        ASSERT_TRUE(system->startSimulation(storage));
        const auto simulation = system->getSimulation();
        osg::NodeVisitor visitor;
        system->update(0.25, visitor);
        const auto dropped = system->sealSimulation();
        ASSERT_EQ(dropped.mSteps.size(), 1u);
        EXPECT_EQ(dropped.mFirst, 0u);
        system->update(0.5, visitor);
        const auto queued = system->sealSimulation();
        ASSERT_EQ(queued.mSteps.size(), 2u);
        EXPECT_EQ(queued.mFirst, 0u);
        EXPECT_FLOAT_EQ(queued.mSteps[0].mDt, 0.25f);
        EXPECT_FLOAT_EQ(queued.mSteps[1].mDt, 0.5f);
        EXPECT_EQ(dropped.mSteps.size(), 1u);
        EXPECT_FLOAT_EQ(dropped.mSteps[0].mDt, 0.25f);
        simulation->complete(1);
        const auto remaining = system->sealSimulation();
        ASSERT_EQ(remaining.mSteps.size(), 1u);
        EXPECT_EQ(remaining.mFirst, 1u);
        EXPECT_FLOAT_EQ(remaining.mSteps[0].mDt, 0.5f);
        EXPECT_EQ(queued.mSteps.size(), 2u);
        simulation->complete(2);
        const auto finished = system->sealSimulation();
        EXPECT_EQ(finished.mFirst, 2u);
        EXPECT_TRUE(finished.mSteps.empty());
        EXPECT_EQ(system->numParticles(), 0);
    }

    TEST(SceneUtilParticleSystem, rejects_reader_allocation_failure)
    {
        struct Reader
        {
            Reader() = default;
            Reader(Reader&&) = default;
            Reader(const Reader&) { throw std::bad_alloc(); }
            SceneUtil::ParticleSnapshot operator()() const { return {}; }
        };
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        auto* particle = system->createParticle(nullptr);
        particle->setPosition(osg::Vec3f(7.f, 8.f, 9.f));
        std::array<SceneUtil::ParticleState, 1> states{};
        std::array<std::uint32_t, 1> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        states[0].mPositionAge.x() = 42.f;
        const std::function<SceneUtil::ParticleSnapshot()> reader = Reader{};
        EXPECT_THROW(system->startSimulation(storage, reader), std::bad_alloc);
        EXPECT_EQ(system->getSimulation(), nullptr);
        ASSERT_EQ(system->numParticles(), 1);
        EXPECT_EQ(system->getParticle(0), particle);
        EXPECT_FLOAT_EQ(particle->getPosition().x(), 7.f);
        EXPECT_FLOAT_EQ(states[0].mPositionAge.x(), 42.f);
    }

    TEST(SceneUtilParticleSystem, installs_reader_before_transfer)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->createParticle(nullptr)->setPosition(osg::Vec3f(7.f, 8.f, 9.f));
        std::array<SceneUtil::ParticleState, 1> states{};
        std::array<std::uint32_t, 1> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        unsigned int reads = 0;
        ASSERT_TRUE(system->startSimulation(storage, [&] {
            ++reads;
            return snapshotParticles(storage);
        }));
        osg::ref_ptr<SceneUtil::ParticleSystem> cloned
            = new SceneUtil::ParticleSystem(*system, osg::CopyOp::SHALLOW_COPY);
        EXPECT_EQ(reads, 1u);
        EXPECT_EQ(system->numParticles(), 0);
        ASSERT_EQ(cloned->numParticles(), 1);
        EXPECT_FLOAT_EQ(cloned->getParticle(0)->getPosition().x(), 7.f);
        EXPECT_EQ(cloned->getSimulation(), nullptr);
    }

    TEST(SceneUtilParticleSystem, retains_sparse_particle_detail)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->setSortMode(osgParticle::ParticleSystem::NO_SORT);
        system->setLevelOfDetail(2);
        auto& shape = system->getDefaultParticleTemplate();
        shape.setShape(osgParticle::Particle::QUAD);
        shape.setLifeTime(10.f);
        shape.setSizeRange(osgParticle::rangef(1.f, 1.f));
        shape.setAlphaRange(osgParticle::rangef(1.f, 1.f));
        std::array<osgParticle::Particle*, 3> originals{};
        const std::array<osg::Vec4f, 3> colors{ osg::Vec4f(0.f, 0.f, 1.f, 1.f), osg::Vec4f(1.f, 0.f, 0.f, 1.f),
            osg::Vec4f(0.f, 1.f, 0.f, 1.f) };
        for (std::size_t i = 0; i < originals.size(); ++i)
        {
            originals[i] = system->createParticle(nullptr);
            ASSERT_NE(originals[i], nullptr);
            originals[i]->setPosition(osg::Vec3f(static_cast<float>(i) * 10.f, 0.f, 0.f));
            originals[i]->setVelocity(osg::Vec3f());
            originals[i]->setColorRange(osgParticle::rangev4(colors[i], colors[i]));
        }
        system->destroyParticle(0);
        osg::NodeVisitor visitor;
        system->update(0.25, visitor);
        ASSERT_EQ(system->numParticles(), 3);
        ASSERT_EQ(system->numDeadParticles(), 1);
        ASSERT_FALSE(system->getParticle(0)->isAlive());
        ASSERT_TRUE(system->supportsGpu());
        std::vector<SceneUtil::ParticleQuad> before;
        system->appendQuads(before, osg::Matrix::identity(), 1);
        ASSERT_EQ(before.size(), 1u);
        EXPECT_EQ(before[0].mPosition, osg::Vec3f(20.f, 0.f, 0.f));
        EXPECT_EQ(before[0].mColor, colors[2]);
        std::array<SceneUtil::ParticleState, 3> states{};
        std::array<std::uint32_t, 3> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        for (auto& state : states)
            state.mPositionAge.set(123.f, 456.f, 789.f, 10.f);
        ASSERT_TRUE(system->startSimulation(storage));
        ASSERT_NE(system->getSimulation(), nullptr);
        EXPECT_EQ(system->numParticles(), 0);
        EXPECT_EQ(storage.mSlots.mUsed, 3u);
        EXPECT_EQ(storage.mSlots.mFreeCount, 1u);
        EXPECT_EQ(free[0], 0u);
        system->stopSimulation(snapshotParticles(storage));
        EXPECT_EQ(system->getSimulation(), nullptr);
        ASSERT_EQ(system->numParticles(), 3);
        EXPECT_EQ(system->numDeadParticles(), 1);
        for (std::size_t i = 0; i < originals.size(); ++i)
            EXPECT_EQ(system->getParticle(static_cast<int>(i))->getPosition(),
                osg::Vec3f(static_cast<float>(i) * 10.f, 0.f, 0.f));
        ASSERT_TRUE(system->supportsGpu());
        std::vector<SceneUtil::ParticleQuad> after;
        system->appendQuads(after, osg::Matrix::identity(), 2);
        ASSERT_EQ(after.size(), 1u);
        EXPECT_EQ(after[0].mPosition, before[0].mPosition);
        EXPECT_EQ(after[0].mColor, before[0].mColor);
        EXPECT_EQ(after[0].mXAxis, before[0].mXAxis);
        EXPECT_EQ(after[0].mYAxis, before[0].mYAxis);
    }

    TEST(SceneUtilParticleSystem, accepts_sorted_particle_detail)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
        system->setLevelOfDetail(2);
        auto* particle = system->createParticle(nullptr);
        ASSERT_NE(particle, nullptr);
        particle->setPosition(osg::Vec3f(10.f, 20.f, 30.f));
        std::array<SceneUtil::ParticleState, 2> states{};
        std::array<std::uint32_t, 2> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        ASSERT_TRUE(system->startSimulation(storage));
        ASSERT_NE(system->getSimulation(), nullptr);
        EXPECT_EQ(system->numParticles(), 0);
        EXPECT_EQ(states[0].mPositionAge, osg::Vec4f(10.f, 20.f, 30.f, 0.f));
        EXPECT_FLOAT_EQ(states[0].mAngleAlive.w(), 1.f);
    }

    TEST(SceneUtilParticleSystem, preserves_freeze_on_cpu)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        auto* particle = system->createParticle(nullptr);
        particle->setPosition(osg::Vec3f(7.f, 8.f, 9.f));
        system->setFreezeOnCull(true);
        std::array<SceneUtil::ParticleState, 1> states{};
        std::array<std::uint32_t, 1> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        states[0].mPositionAge.x() = 42.f;
        EXPECT_TRUE(system->supportsGpu());
        EXPECT_FALSE(system->startSimulation(storage));
        EXPECT_EQ(system->getSimulation(), nullptr);
        ASSERT_EQ(system->numParticles(), 1);
        EXPECT_EQ(system->getParticle(0), particle);
        EXPECT_FLOAT_EQ(particle->getPosition().x(), 7.f);
        EXPECT_FLOAT_EQ(states[0].mPositionAge.x(), 42.f);
        EXPECT_TRUE(system->getCullingActive());
    }

    void checkParticleSlots(bool transfer)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->getDefaultParticleTemplate().setLifeTime(10.0);
        for (const float x : { 10.f, 20.f, 30.f })
            system->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        osg::NodeVisitor visitor;
        system->destroyParticle(2);
        system->update(0.0, visitor);
        system->destroyParticle(0);
        system->update(0.0, visitor);
        ASSERT_EQ(system->numParticles(), 3);
        ASSERT_EQ(system->numDeadParticles(), 2);
        if (transfer)
        {
            std::array<SceneUtil::ParticleState, 5> initial{};
            std::array<std::uint32_t, 5> free{};
            SceneUtil::ParticleInitial storage{ initial, free };
            ASSERT_TRUE(system->startSimulation(storage));
            EXPECT_EQ(system->numParticles(), 0);
            system->stopSimulation(snapshotParticles(storage));
            EXPECT_EQ(system->getSimulation(), nullptr);
        }
        EXPECT_EQ(system->numParticles(), 3);
        EXPECT_EQ(system->numDeadParticles(), 2);
        for (const float x : { 40.f, 50.f, 60.f })
            system->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        ASSERT_EQ(system->numParticles(), 4);
        EXPECT_EQ(system->numDeadParticles(), 0);
        const std::array<float, 4> expected{ 40.f, 20.f, 50.f, 60.f };
        for (std::size_t i = 0; i < expected.size(); ++i)
        {
            EXPECT_FLOAT_EQ(system->getParticle(static_cast<int>(i))->getPosition().x(), expected[i]);
            EXPECT_TRUE(system->getParticle(static_cast<int>(i))->isAlive());
        }
    }

    TEST(SceneUtilParticleSystem, retains_cpu_free_order)
    {
        checkParticleSlots(false);
    }

    TEST(SceneUtilParticleSystem, restores_particle_free_order)
    {
        checkParticleSlots(true);
    }

    TEST(SceneUtilParticleSystem, reuses_last_expired_slot)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->setSortMode(osgParticle::ParticleSystem::NO_SORT);
        auto& model = system->getDefaultParticleTemplate();
        model.setLifeTime(1.0);
        model.setPosition(osg::Vec3f(-40.f, 0.f, 0.f));
        model.setVelocity(osg::Vec3f(20.f, 0.f, 0.f));
        constexpr unsigned int capacity = 130;
        for (unsigned int i = 0; i < capacity; ++i)
            ASSERT_NE(system->createParticle(nullptr), nullptr);
        osg::NodeVisitor visitor;
        system->update(0.5, visitor);
        system->update(0.75, visitor);
        system->update(0.75, visitor);
        ASSERT_EQ(system->numParticles(), capacity);
        ASSERT_EQ(system->numDeadParticles(), capacity);
        ASSERT_FALSE(system->getParticle(0)->isAlive());
        ASSERT_FALSE(system->getParticle(capacity - 1)->isAlive());
        auto* born = system->createParticle(nullptr);
        ASSERT_EQ(born, system->getParticle(capacity - 1));
        system->update(0.25, visitor);
        EXPECT_FALSE(system->getParticle(0)->isAlive());
        EXPECT_TRUE(system->getParticle(capacity - 1)->isAlive());
        EXPECT_NEAR(born->getPosition().x(), -35.f, 0.0001f);
        EXPECT_EQ(system->numParticles(), capacity);
        EXPECT_EQ(system->numDeadParticles(), capacity - 1);
    }

    TEST(SceneUtilParticleSystem, rejects_short_slot_storage)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        for (const float x : { 10.f, 20.f, 30.f })
            system->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        system->destroyParticle(0);
        system->destroyParticle(2);
        osg::NodeVisitor visitor;
        system->update(0.0, visitor);
        std::array<osgParticle::Particle*, 3> originals{ system->getParticle(0), system->getParticle(1),
            system->getParticle(2) };
        std::array<SceneUtil::ParticleState, 3> states{};
        for (auto& state : states)
            state.mPositionAge.x() = 91.f;
        std::array<std::uint32_t, 3> free{ 71, 72, 73 };
        SceneUtil::ParticleInitial shortStates{ std::span<SceneUtil::ParticleState>(states).first(2), free,
            { 61, 62, { 63, 64 } } };
        SceneUtil::ParticleInitial shortFree{ states, std::span<std::uint32_t>(free).first(2), { 61, 62, { 63, 64 } } };
        for (auto* input : { &shortStates, &shortFree })
        {
            EXPECT_FALSE(system->startSimulation(*input));
            EXPECT_EQ(system->getSimulation(), nullptr);
            EXPECT_TRUE(system->getCullingActive());
            ASSERT_EQ(system->numParticles(), 3);
            EXPECT_EQ(system->numDeadParticles(), 2);
            for (std::size_t i = 0; i < originals.size(); ++i)
            {
                EXPECT_EQ(system->getParticle(static_cast<int>(i)), originals[i]);
                EXPECT_FLOAT_EQ(states[i].mPositionAge.x(), 91.f);
                EXPECT_EQ(free[i], 71u + i);
            }
            EXPECT_EQ(input->mSlots.mUsed, 61u);
            EXPECT_EQ(input->mSlots.mFreeCount, 62u);
            EXPECT_EQ(input->mSlots.mPadding[0], 63u);
            EXPECT_EQ(input->mSlots.mPadding[1], 64u);
        }
        EXPECT_EQ(system->createParticle(nullptr), originals[2]);
        EXPECT_EQ(system->createParticle(nullptr), originals[0]);
    }

    TEST(SceneUtilParticleSystem, retains_all_dead_slots)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->createParticle(nullptr)->setPosition(osg::Vec3f(10.f, 0.f, 0.f));
        system->createParticle(nullptr)->setPosition(osg::Vec3f(20.f, 0.f, 0.f));
        osgParticle::Particle dead;
        dead.kill();
        ASSERT_FALSE(dead.update(0.0, false));
        system->createParticle(&dead)->setPosition(osg::Vec3f(30.f, 0.f, 0.f));
        system->destroyParticle(0);
        system->destroyParticle(1);
        osg::NodeVisitor visitor;
        system->update(0.0, visitor);
        ASSERT_EQ(system->numParticles(), 3);
        ASSERT_EQ(system->numDeadParticles(), 2);
        std::array<SceneUtil::ParticleState, 5> states{};
        std::array<std::uint32_t, 5> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        ASSERT_TRUE(system->startSimulation(storage));
        EXPECT_EQ(storage.mSlots.mUsed, 3u);
        EXPECT_EQ(storage.mSlots.mFreeCount, 2u);
        EXPECT_EQ(free[0], 0u);
        EXPECT_EQ(free[1], 1u);
        const auto snapshot = snapshotParticles(storage);
        ASSERT_EQ(snapshot.mStates.size(), 3u);
        ASSERT_EQ(snapshot.mFree.size(), 2u);
        for (const auto& state : snapshot.mStates)
            EXPECT_FLOAT_EQ(state.mAngleAlive.w(), -1.f);
        system->stopSimulation(snapshot);
        ASSERT_EQ(system->numParticles(), 3);
        EXPECT_EQ(system->numDeadParticles(), 2);
        for (const float x : { 40.f, 50.f, 60.f })
            system->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        ASSERT_EQ(system->numParticles(), 4);
        EXPECT_EQ(system->numDeadParticles(), 0);
        const std::array<float, 4> positions{ 50.f, 40.f, 30.f, 60.f };
        for (std::size_t i = 0; i < positions.size(); ++i)
            EXPECT_FLOAT_EQ(system->getParticle(static_cast<int>(i))->getPosition().x(), positions[i]);
        EXPECT_FALSE(system->getParticle(2)->isAlive());
    }

    TEST(SceneUtilParticleSystem, retries_invalid_particle_snapshots)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        for (const float x : { 10.f, 20.f })
            system->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        system->destroyParticle(0);
        osg::NodeVisitor visitor;
        system->update(0.0, visitor);
        std::array<SceneUtil::ParticleState, 3> states{};
        std::array<std::uint32_t, 3> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        ASSERT_TRUE(system->startSimulation(storage));
        const auto owner = system->getSimulation();
        const auto valid = snapshotParticles(storage);
        ASSERT_EQ(valid.mStates.size(), 2u);
        ASSERT_EQ(valid.mFree, std::vector<std::uint32_t>{ 0 });
        system->update(0.25, visitor);
        const auto commands = system->sealSimulation();
        ASSERT_EQ(commands.mSteps.size(), 1u);
        std::array<SceneUtil::ParticleSnapshot, 4> invalid{ valid, valid, valid, valid };
        invalid[0].mFree = { 0, 0 };
        invalid[1].mFree = { 2 };
        invalid[2].mFree = { 1 };
        invalid[3].mStates.resize(4);
        for (std::size_t i = 0; i < invalid.size(); ++i)
        {
            SCOPED_TRACE(i);
            EXPECT_THROW(system->stopSimulation(invalid[i]), std::runtime_error);
            EXPECT_EQ(system->getSimulation(), owner);
            EXPECT_FALSE(system->getCullingActive());
            EXPECT_EQ(system->numParticles(), 0);
            EXPECT_EQ(system->numDeadParticles(), 0);
            const auto retained = system->sealSimulation();
            EXPECT_EQ(retained.mFirst, commands.mFirst);
            ASSERT_EQ(retained.mSteps.size(), 1u);
            EXPECT_FLOAT_EQ(retained.mSteps[0].mDt, 0.25f);
        }
        system->stopSimulation(valid);
        EXPECT_EQ(system->getSimulation(), nullptr);
        EXPECT_TRUE(system->getCullingActive());
        ASSERT_EQ(system->numParticles(), 2);
        EXPECT_EQ(system->numDeadParticles(), 1);
        auto* reused = system->createParticle(nullptr);
        EXPECT_EQ(reused, system->getParticle(0));
        EXPECT_FLOAT_EQ(system->getParticle(1)->getPosition().x(), 20.f);
    }

    TEST(SceneUtilParticleSystem, preserves_snapshot_clone_owner)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->getDefaultParticleTemplate().setLifeTime(10.0);
        for (const float x : { 10.f, 20.f, 30.f })
            system->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        system->destroyParticle(0);
        osg::NodeVisitor visitor;
        system->update(0.0, visitor);
        system->destroyParticle(1);
        std::array<SceneUtil::ParticleState, 5> states{};
        std::array<std::uint32_t, 5> free{};
        SceneUtil::ParticleInitial storage{ states, free };
        unsigned int reads = 0;
        bool fail = true;
        ASSERT_TRUE(system->startSimulation(storage, [&] {
            ++reads;
            if (fail)
                throw std::bad_alloc();
            return snapshotParticles(storage);
        }));
        const auto owner = system->getSimulation();
        EXPECT_THROW(
            {
                osg::ref_ptr<SceneUtil::ParticleSystem> copy
                    = new SceneUtil::ParticleSystem(*system, osg::CopyOp::SHALLOW_COPY);
            },
            std::bad_alloc);
        EXPECT_EQ(reads, 1u);
        EXPECT_EQ(system->getSimulation(), owner);
        EXPECT_EQ(system->numParticles(), 0);
        fail = false;
        osg::ref_ptr<SceneUtil::ParticleSystem> copy
            = new SceneUtil::ParticleSystem(*system, osg::CopyOp::SHALLOW_COPY);
        EXPECT_EQ(reads, 2u);
        EXPECT_EQ(system->getSimulation(), owner);
        EXPECT_EQ(copy->getSimulation(), nullptr);
        EXPECT_TRUE(copy->getCullingActive());
        ASSERT_EQ(copy->numParticles(), 3);
        EXPECT_EQ(copy->numDeadParticles(), 1);
        EXPECT_FALSE(copy->getParticle(0)->isAlive());
        EXPECT_TRUE(copy->getParticle(1)->isAlive());
        EXPECT_FLOAT_EQ(SceneUtil::packParticle(*copy->getParticle(1)).mAngularVelocity.w(), 1.f);
        copy->getParticle(2)->setPosition(osg::Vec3f(99.f, 0.f, 0.f));
        copy->update(0.0, visitor);
        ASSERT_EQ(copy->numDeadParticles(), 2);
        copy->createParticle(nullptr)->setPosition(osg::Vec3f(40.f, 0.f, 0.f));
        copy->createParticle(nullptr)->setPosition(osg::Vec3f(50.f, 0.f, 0.f));
        EXPECT_FLOAT_EQ(copy->getParticle(0)->getPosition().x(), 50.f);
        EXPECT_FLOAT_EQ(copy->getParticle(1)->getPosition().x(), 40.f);
        EXPECT_FLOAT_EQ(copy->getParticle(2)->getPosition().x(), 99.f);
        const auto source = owner->mReadback();
        EXPECT_EQ(reads, 3u);
        ASSERT_EQ(source.mStates.size(), 3u);
        ASSERT_EQ(source.mFree, std::vector<std::uint32_t>{ 0 });
        EXPECT_FLOAT_EQ(source.mStates[2].mPositionAge.x(), 30.f);
        system->stopSimulation(source);
        EXPECT_EQ(system->getSimulation(), nullptr);
        ASSERT_EQ(system->numParticles(), 3);
        EXPECT_EQ(system->numDeadParticles(), 1);
        EXPECT_TRUE(system->getParticle(1)->isAlive());
        EXPECT_FLOAT_EQ(SceneUtil::packParticle(*system->getParticle(1)).mAngularVelocity.w(), 1.f);
        EXPECT_FLOAT_EQ(system->getParticle(2)->getPosition().x(), 30.f);
    }

    TEST(SceneUtilParticleSystem, preserves_cpu_clone_behavior)
    {
        osg::ref_ptr<NifOsg::ParticleSystem> source = new NifOsg::ParticleSystem;
        source->setQuota(5);
        for (const float x : { 10.f, 20.f, 30.f })
            source->createParticle(nullptr)->setPosition(osg::Vec3f(x, 0.f, 0.f));
        source->destroyParticle(0);
        osg::NodeVisitor visitor;
        source->update(0.0, visitor);
        ASSERT_EQ(source->numParticles(), 3);
        ASSERT_EQ(source->numDeadParticles(), 1);
        osg::ref_ptr<SceneUtil::ParticleSystem> generic
            = new SceneUtil::ParticleSystem(*source, osg::CopyOp::SHALLOW_COPY);
        EXPECT_EQ(generic->numParticles(), 0);
        osg::ref_ptr<NifOsg::ParticleSystem> nif = new NifOsg::ParticleSystem(*source, osg::CopyOp::SHALLOW_COPY);
        ASSERT_EQ(nif->numParticles(), 2);
        EXPECT_EQ(nif->numDeadParticles(), 0);
        EXPECT_FALSE(nif->getParticle(0)->isAlive());
        EXPECT_FLOAT_EQ(nif->getParticle(0)->getPosition().x(), 10.f);
        EXPECT_TRUE(nif->getParticle(1)->isAlive());
        EXPECT_FLOAT_EQ(nif->getParticle(1)->getPosition().x(), 20.f);
        EXPECT_EQ(source->numParticles(), 3);
        EXPECT_EQ(source->numDeadParticles(), 1);
        EXPECT_FLOAT_EQ(source->getParticle(2)->getPosition().x(), 30.f);
    }

    TEST(SceneUtilParticleSystem, scaled_quota_remaps_free_slots_without_changing_reuse_order)
    {
        osg::ref_ptr<NifOsg::ParticleSystem> system = new NifOsg::ParticleSystem;
        system->setQuota(8);
        system->getDefaultParticleTemplate().setLifeTime(10.0);
        for (int i = 0; i < 8; ++i)
            system->createParticle(nullptr)->setPosition(osg::Vec3f(static_cast<float>(i), 0.f, 0.f));
        osg::NodeVisitor visitor;
        for (const int slot : { 7, 2, 1 })
        {
            system->destroyParticle(slot);
            system->update(0.0, visitor);
        }
        ASSERT_EQ(system->numDeadParticles(), 3);

        system->scaleQuota(0.5f);
        ASSERT_EQ(system->numParticles(), 4);
        ASSERT_EQ(system->numDeadParticles(), 2);
        for (int i = 0; i < 4; ++i)
            EXPECT_FLOAT_EQ(system->getParticle(i)->getPosition().x(), static_cast<float>(2 * i + 1));

        // Slots one and seven survived compaction; slot two did not. The most
        // recently expired surviving particle must still be reused first.
        osgParticle::Particle* first = system->createParticle(nullptr);
        ASSERT_EQ(first, system->getParticle(0));
        first->setPosition(osg::Vec3f(10.f, 0.f, 0.f));
        osgParticle::Particle* second = system->createParticle(nullptr);
        ASSERT_EQ(second, system->getParticle(3));
        second->setPosition(osg::Vec3f(20.f, 0.f, 0.f));
        EXPECT_EQ(system->numDeadParticles(), 0);
        EXPECT_EQ(system->createParticle(nullptr), nullptr);
        EXPECT_FLOAT_EQ(system->getParticle(1)->getPosition().x(), 3.f);
        EXPECT_FLOAT_EQ(system->getParticle(2)->getPosition().x(), 5.f);
    }

    void sortedParticleUpdate(SceneUtil::ParticleSystem& system, const osg::Matrix& matrix, double dt)
    {
        osg::ref_ptr<osgUtil::CullVisitor> visitor = new osgUtil::CullVisitor;
        visitor->pushViewport(new osg::Viewport(0, 0, 128, 128));
        visitor->pushProjectionMatrix(new osg::RefMatrix(osg::Matrix::ortho(-100, 100, -100, 100, 1, 1000)));
        visitor->pushModelViewMatrix(new osg::RefMatrix(matrix), osg::Transform::ABSOLUTE_RF);
        system.update(dt, *visitor);
        visitor->popModelViewMatrix();
        visitor->popProjectionMatrix();
        visitor->popViewport();
    }

    TEST(SceneUtilParticleSystem, preserves_cpu_update_order)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->getDefaultParticleTemplate().setLifeTime(10.f);
        system->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
        const std::array<osg::Vec3f, 3> positions{ osg::Vec3f(10.f, 0.f, -30.f), osg::Vec3f(20.f, 0.f, -10.f),
            osg::Vec3f(30.f, 0.f, -20.f) };
        for (const auto& position : positions)
        {
            auto* particle = system->createParticle(nullptr);
            ASSERT_NE(particle, nullptr);
            particle->setPosition(position);
            particle->setVelocity(osg::Vec3f());
        }
        const osg::Matrix first = osg::Matrix::identity();
        const osg::Matrix second = osg::Matrix::scale(-1.0, 1.0, -1.0) * osg::Matrix::translate(0.0, 0.0, -40.0);
        sortedParticleUpdate(*system, first, 0.25);
        const std::array<float, 3> firstOrder{ 20.f, 30.f, 10.f };
        for (std::size_t i = 0; i < firstOrder.size(); ++i)
        {
            EXPECT_FLOAT_EQ(system->getParticle(static_cast<int>(i))->getPosition().x(), firstOrder[i]);
            EXPECT_DOUBLE_EQ(system->getParticle(static_cast<int>(i))->getDepth(), 10.0 * (i + 1));
        }
        sortedParticleUpdate(*system, second, 0.5);
        const std::array<float, 3> secondOrder{ 10.f, 30.f, 20.f };
        for (std::size_t i = 0; i < secondOrder.size(); ++i)
        {
            EXPECT_FLOAT_EQ(system->getParticle(static_cast<int>(i))->getPosition().x(), secondOrder[i]);
            EXPECT_DOUBLE_EQ(system->getParticle(static_cast<int>(i))->getDepth(), 10.0 * (i + 1));
        }
        system->setSortMode(osgParticle::ParticleSystem::SORT_FRONT_TO_BACK);
        osg::NodeVisitor plain;
        system->update(0.0, plain);
        for (std::size_t i = 0; i < secondOrder.size(); ++i)
        {
            EXPECT_FLOAT_EQ(system->getParticle(static_cast<int>(i))->getPosition().x(), secondOrder[i]);
            EXPECT_DOUBLE_EQ(system->getParticle(static_cast<int>(i))->getDepth(), 10.0 * (i + 1));
        }
        sortedParticleUpdate(*system, first, 0.0);
        for (std::size_t i = 0; i < secondOrder.size(); ++i)
        {
            EXPECT_FLOAT_EQ(system->getParticle(static_cast<int>(i))->getPosition().x(), secondOrder[i]);
            EXPECT_DOUBLE_EQ(system->getParticle(static_cast<int>(i))->getDepth(), -30.0 + 10.0 * i);
        }
    }

    TEST(SceneUtilParticleSystem, records_equal_depth_order)
    {
#if defined(__GLIBCXX__)
        RecordProperty("stdlib", "libstdc++ " + std::to_string(__GLIBCXX__));
#elif defined(_MSVC_STL_VERSION)
        RecordProperty("stdlib", "MSVC " + std::to_string(_MSVC_STL_VERSION));
#elif defined(_LIBCPP_VERSION)
        RecordProperty("stdlib", "libc++ " + std::to_string(_LIBCPP_VERSION));
#endif
        for (const unsigned int count : { 17u, 33u })
        {
            SCOPED_TRACE(count);
            osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
            system->setSortMode(osgParticle::ParticleSystem::SORT_BACK_TO_FRONT);
            system->getDefaultParticleTemplate().setLifeTime(10.f);
            for (unsigned int i = 0; i < count; ++i)
            {
                auto* particle = system->createParticle(nullptr);
                ASSERT_NE(particle, nullptr);
                particle->setPosition(osg::Vec3f(static_cast<float>(i), 0.f, -20.f));
                particle->setVelocity(osg::Vec3f());
            }
            for (unsigned int pass = 0; pass < 2; ++pass)
            {
                SCOPED_TRACE(pass);
                sortedParticleUpdate(*system, osg::Matrix::identity(), 0.0);
                std::vector<bool> seen(count);
                std::string order;
                ASSERT_EQ(system->numParticles(), count);
                EXPECT_EQ(system->numDeadParticles(), 0);
                for (unsigned int rank = 0; rank < count; ++rank)
                {
                    const auto* particle = system->getParticle(rank);
                    // Track the particle's assigned identity, not a slot
                    // address: sorting moves values in the host OSG container.
                    const auto id = static_cast<unsigned int>(particle->getPosition().x());
                    ASSERT_LT(id, count);
                    EXPECT_FALSE(seen[id]);
                    seen[id] = true;
                    EXPECT_FLOAT_EQ(particle->getPosition().x(), static_cast<float>(id));
                    EXPECT_DOUBLE_EQ(particle->getDepth(), 20.0);
                    EXPECT_TRUE(particle->isAlive());
                    if (!order.empty())
                        order += ',';
                    order += std::to_string(id);
                }
                RecordProperty("ties_" + std::to_string(count) + "_" + std::to_string(pass), order);
            }
        }
    }

    TEST(SceneUtilParticleSystem, emits_explicit_particles)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem(3);
        system->getDefaultParticleTemplate().setLifeTime(10.f);
        const auto emit = [&](float x) { system->emitParticle(osg::Vec3f(x, 0.f, 0.f), osg::Vec3f(), 2); };
        emit(10.f);
        emit(20.f);
        emit(30.f);
        ASSERT_EQ(system->numParticles(), 3);
        EXPECT_EQ(system->numDeadParticles(), 0);
        emit(40.f);
        ASSERT_EQ(system->numParticles(), 3);
        EXPECT_FLOAT_EQ(system->getParticle(0)->getPosition().x(), 40.f);
        EXPECT_FLOAT_EQ(system->getParticle(1)->getPosition().x(), 20.f);
        EXPECT_FLOAT_EQ(system->getParticle(2)->getPosition().x(), 30.f);
        system->clearParticles();
        EXPECT_EQ(system->numDeadParticles(), 0);
        for (int i = 0; i < 3; ++i)
        {
            EXPECT_TRUE(system->getParticle(i)->isAlive());
            EXPECT_FLOAT_EQ(SceneUtil::packParticle(*system->getParticle(i)).mAngularVelocity.w(), 1.f);
        }
        emit(50.f);
        osg::NodeVisitor visitor;
        system->update(0.0, visitor);
        EXPECT_EQ(system->numDeadParticles(), 2);
        EXPECT_TRUE(system->getParticle(0)->isAlive());
        EXPECT_FLOAT_EQ(system->getParticle(0)->getPosition().x(), 50.f);
        emit(60.f);
        EXPECT_EQ(system->numDeadParticles(), 1);
        EXPECT_FLOAT_EQ(system->getParticle(2)->getPosition().x(), 60.f);
        const osg::ref_ptr<SceneUtil::ParticleSystem> clone
            = new SceneUtil::ParticleSystem(*system, osg::CopyOp::SHALLOW_COPY);
        EXPECT_EQ(clone->getEmissionCapacity(), 3u);
    }

    TEST(SceneUtilParticleSystem, records_explicit_births)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem(3);
        auto& shape = system->getDefaultParticleTemplate();
        shape.setLifeTime(10.f);
        shape.setVelocity(osg::Vec3f(2.f, 3.f, 4.f));
        shape.setAngularVelocity(osg::Vec3f(0.f, 0.f, 0.25f));
        ASSERT_TRUE(shape.update(0.5, false));
        const auto original = SceneUtil::packParticle(shape);
        std::array<SceneUtil::ParticleState, 3> states{};
        std::array<std::uint32_t, 3> free{};
        SceneUtil::ParticleInitial initial{ states, free };
        ASSERT_TRUE(system->startSimulation(initial));
        const auto simulation = system->getSimulation();
        system->emitParticle(osg::Vec3f(8.f, 9.f, 10.f), osg::Vec3f(0.f, 0.f, 1.f), 0);
        EXPECT_EQ(simulation->lastBirth(), 0u);
        system->emitParticle(osg::Vec3f(8.f, 9.f, 10.f), osg::Vec3f(0.f, 0.f, 1.f), 2);
        system->clearParticles();
        const auto batch = system->sealSimulation();
        ASSERT_EQ(batch.mSteps.size(), 2u);
        EXPECT_EQ(batch.mSteps[0].mAction, SceneUtil::ParticleAction::Emit);
        EXPECT_EQ(batch.mSteps[0].mCount, 2u);
        EXPECT_EQ(batch.mSteps[1].mAction, SceneUtil::ParticleAction::Clear);
        const auto& actual = batch.mSteps[0].mTemplate;
        EXPECT_EQ(actual.mPositionAge, osg::Vec4f(8.f, 9.f, 10.f, original.mPositionAge.w()));
        EXPECT_EQ(actual.mAngleAlive, osg::Vec4f(0.f, 0.f, 1.f, original.mAngleAlive.w()));
        EXPECT_EQ(actual.mPreviousPosition, original.mPreviousPosition);
        EXPECT_EQ(actual.mPreviousAngle, original.mPreviousAngle);
        EXPECT_EQ(actual.mCurrent, original.mCurrent);
        EXPECT_EQ(actual.mColor, original.mColor);
        EXPECT_EQ(actual.mAngularVelocity, original.mAngularVelocity);
        EXPECT_EQ(simulation->lastBirth(), 1u);
        EXPECT_EQ(system->numParticles(), 0);
        EXPECT_FALSE(system->retireSimulation(simulation, 0));
        EXPECT_THROW(system->emitParticle(osg::Vec3f(), osg::Vec3f(), 3), std::runtime_error);
        EXPECT_EQ(system->sealSimulation().mSteps.size(), 2u);
        EXPECT_EQ(system->getSimulation(), simulation);
        simulation->complete(2);
        EXPECT_TRUE(system->sealSimulation().mSteps.empty());
        EXPECT_TRUE(system->retireSimulation(simulation, 2));
    }

    struct VertexEmitterSource
    {
        osg::ref_ptr<osg::Group> mRoot = new osg::Group;
        osg::ref_ptr<NifOsg::ParticleSystem> mSystem = new NifOsg::ParticleSystem;
        osg::ref_ptr<NifOsg::Emitter> mEmitter = new NifOsg::Emitter;
        osg::ref_ptr<osg::Vec3Array> mVertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Geometry> mGeometry = new osg::Geometry;
        osg::ref_ptr<osg::MatrixTransform> mTarget = new osg::MatrixTransform;

        VertexEmitterSource()
        {
            mSystem->setQuota(32);
            mSystem->setSortMode(osgParticle::ParticleSystem::NO_SORT);
            mSystem->setFreezeOnCull(false);
            mSystem->getDefaultParticleTemplate().setShape(osgParticle::Particle::QUAD);
            osg::ref_ptr<osg::MatrixTransform> particles
                = new osg::MatrixTransform(osg::Matrix::translate(-3.0, 2.0, -5.0));
            particles->addChild(mSystem);
            mRoot->addChild(particles);
            osg::ref_ptr<osg::MatrixTransform> source = new osg::MatrixTransform(osg::Matrix::scale(2.0, 3.0, 4.0)
                * osg::Matrix::rotate(0.4, osg::Vec3d(0.0, 0.0, 1.0)) * osg::Matrix::translate(10.0, 20.0, 30.0));
            mEmitter->setParticleSystem(mSystem);
            mEmitter->setFlags(Nif::NiParticleSystemController::BSPArrayController_AtVertex);
            mEmitter->setGeometryEmitterTarget(42);
            mEmitter->setShooter(new NifOsg::ParticleShooter(4.f, 4.f, 0.1f, 0.f, 0.7f, 0.f, 9.f, 0.f));
            osg::ref_ptr<osgParticle::ConstantRateCounter> counter = new osgParticle::ConstantRateCounter;
            counter->setNumberOfParticlesPerSecondToCreate(1);
            mEmitter->setCounter(counter);
            source->addChild(mEmitter);
            mTarget->setUserValue("recordIndex", 42u);
            mTarget->setMatrix(
                osg::Matrix::rotate(0.2, osg::Vec3d(0.0, 1.0, 0.0)) * osg::Matrix::translate(1.0, 2.0, 3.0));
            mVertices->push_back(osg::Vec3f(2.f, 3.f, 4.f));
            mGeometry->setVertexArray(mVertices);
            mTarget->addChild(mGeometry);
            source->addChild(mTarget);
            mRoot->addChild(source);
        }

        void advance(unsigned int frame, double time)
        {
            osg::NodeVisitor visitor(osg::NodeVisitor::CULL_VISITOR, osg::NodeVisitor::TRAVERSE_ALL_CHILDREN);
            osg::ref_ptr<osg::FrameStamp> stamp = new osg::FrameStamp;
            stamp->setFrameNumber(frame);
            stamp->setSimulationTime(time);
            visitor.setFrameStamp(stamp);
            visitor.setTraversalNumber(frame);
            mRoot->accept(visitor);
        }
    };

    osg::Vec3f recordedVertex(const SceneUtil::ParticleBatch& batch, std::size_t header, std::size_t index)
    {
        const auto& data = batch.mSteps.at(header + 1 + index / 13).mTemplate;
        const std::array<osg::Vec4f, 13> fields{ data.mPositionAge, data.mVelocityLife, data.mAngleAlive,
            data.mAngularVelocity, data.mPreviousPosition, data.mPreviousAngle, data.mSizeAlpha, data.mColorStart,
            data.mColorEnd, data.mColor, data.mCurrent, data.mTiles, data.mTexCoords };
        const auto& point = fields[index % 13];
        return osg::Vec3f(point.x(), point.y(), point.z());
    }

    TEST(SceneUtilParticleSystem, records_vertex_emitters)
    {
        VertexEmitterSource cpu;
        VertexEmitterSource gpu;
        EXPECT_TRUE(NifOsg::supportsSimulation(*gpu.mEmitter));
        std::array<SceneUtil::ParticleState, 32> states{};
        std::array<std::uint32_t, 32> free{};
        SceneUtil::ParticleInitial initial{ states, free };
        ASSERT_TRUE(gpu.mSystem->startSimulation(initial));
        cpu.advance(1, 0.0);
        gpu.advance(1, 0.0);
        cpu.advance(2, 1.0);
        gpu.advance(2, 1.0);
        ASSERT_EQ(cpu.mSystem->numParticles(), 1);
        EXPECT_EQ(gpu.mSystem->numParticles(), 0);
        const auto first = gpu.mSystem->sealSimulation();
        ASSERT_EQ(first.mSteps.size(), 2u);
        const auto& header = first.mSteps.front();
        EXPECT_EQ(header.mAction, SceneUtil::ParticleAction::SpawnVertices);
        EXPECT_EQ(header.mCount, 1u);
        EXPECT_EQ(std::bit_cast<std::uint32_t>(header.mBoxMin.w()), 1u);
        EXPECT_EQ(recordedVertex(first, 0, 0), osg::Vec3f(2.f, 3.f, 4.f));
        osgParticle::Particle expected = gpu.mSystem->getDefaultParticleTemplate();
        expected.setPosition(recordedVertex(first, 0, 0));
        osg::ref_ptr<NifOsg::ParticleShooter> shooter
            = new NifOsg::ParticleShooter(4.f, 4.f, 0.1f, 0.f, 0.7f, 0.f, 9.f, 0.f);
        shooter->shoot(&expected);
        expected.transformPositionVelocity(header.mTransform);
        EXPECT_NEAR((expected.getPosition() - cpu.mSystem->getParticle(0)->getPosition()).length(), 0.f, 0.0001f);
        EXPECT_NEAR((expected.getVelocity() - cpu.mSystem->getParticle(0)->getVelocity()).length(), 0.f, 0.0001f);
        EXPECT_DOUBLE_EQ(expected.getLifeTime(), cpu.mSystem->getParticle(0)->getLifeTime());

        gpu.mVertices->clear();
        std::vector<osg::Vec3f> positions;
        for (unsigned int index = 0; index < 15; ++index)
        {
            positions.emplace_back(static_cast<float>(index + 20), static_cast<float>(index * 2), -7.f);
            gpu.mVertices->push_back(positions.back());
        }
        gpu.advance(3, 2.0);
        const auto second = gpu.mSystem->sealSimulation();
        ASSERT_EQ(second.mSteps.size(), 5u);
        EXPECT_EQ(std::bit_cast<std::uint32_t>(second.mSteps[2].mBoxMin.w()), 15u);
        EXPECT_EQ(gpu.mSystem->getSimulation()->lastBirth(), 5u);
        std::fill(gpu.mVertices->begin(), gpu.mVertices->end(), osg::Vec3f(1000.f, 1000.f, 1000.f));
        osg::observer_ptr<osg::Vec3Array> removed = gpu.mVertices;
        gpu.mGeometry->setVertexArray(nullptr);
        gpu.mVertices = nullptr;
        EXPECT_FALSE(removed.valid());
        EXPECT_EQ(recordedVertex(first, 0, 0), osg::Vec3f(2.f, 3.f, 4.f));
        for (std::size_t index = 0; index < positions.size(); ++index)
            EXPECT_EQ(recordedVertex(second, 2, index), positions[index]);
        gpu.advance(4, 3.0);
        EXPECT_EQ(gpu.mSystem->sealSimulation().mSteps.size(), 5u);
        gpu.mGeometry->setVertexArray(new osg::Vec3Array);
        gpu.advance(5, 4.0);
        EXPECT_EQ(gpu.mSystem->sealSimulation().mSteps.size(), 5u);
        gpu.mEmitter->setGeometryEmitterTarget(std::nullopt);
        gpu.advance(6, 5.0);
        EXPECT_EQ(gpu.mSystem->sealSimulation().mSteps.size(), 5u);
        gpu.mEmitter->setGeometryEmitterTarget(999);
        gpu.advance(7, 6.0);
        EXPECT_EQ(gpu.mSystem->sealSimulation().mSteps.size(), 5u);
        EXPECT_EQ(gpu.mSystem->getSimulation()->lastBirth(), 5u);
        SceneUtil::ParticleStep empty;
        empty.mCount = 0;
        gpu.mSystem->getSimulation()->addVertices(empty, positions);
        empty.mCount = 1;
        gpu.mSystem->getSimulation()->addVertices(empty, {});
        EXPECT_EQ(gpu.mSystem->sealSimulation().mSteps.size(), 5u);
        gpu.mSystem->getSimulation()->complete(2);
        const auto remaining = gpu.mSystem->sealSimulation();
        EXPECT_EQ(remaining.mFirst, 2u);
        ASSERT_EQ(remaining.mSteps.size(), 3u);
        EXPECT_EQ(recordedVertex(remaining, 0, 14), positions[14]);
        gpu.mSystem->discardSimulation();
    }

    TEST(SceneUtilParticleSystem, preserves_color_packet_failure)
    {
        auto keys = std::make_shared<Nif::Vector4KeyMap>();
        keys->mInterpolationType = Nif::InterpolationType_Quadratic;
        for (unsigned int index = 0; index < 5; ++index)
        {
            Nif::KeyT<osg::Vec4f> key;
            key.mValue.set(index * 0.1f, 1.f - index * 0.05f, 0.2f, 0.3f + index * 0.05f);
            key.mInTan.set(0.2f, 0.4f, -0.3f, -0.2f);
            key.mOutTan.set(-0.1f, 0.3f, 0.2f, 0.1f);
            keys->mKeys.emplace_back(index * 0.2f, key);
        }
        Nif::NiColorData color;
        color.mKeyMap = keys;
        osg::ref_ptr<NifOsg::ParticleColorAffector> affector = new NifOsg::ParticleColorAffector(&color);
        for (const std::size_t failure : { 0u, 1u, 2u, 3u })
        {
            SCOPED_TRACE(failure);
            osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
            std::array<SceneUtil::ParticleState, 1> states{};
            std::array<std::uint32_t, 1> free{};
            SceneUtil::ParticleInitial initial{ states, free };
            ASSERT_TRUE(system->startSimulation(initial));
            const auto owner = system->getSimulation();
            bool threw = false;
            {
                TestingOpenMW::AllocationFailure allocation(failure);
                try
                {
                    affector->operateParticles(system, 0.0);
                }
                catch (const std::bad_alloc&)
                {
                    threw = true;
                }
            }
            EXPECT_EQ(system->getSimulation(), owner);
            EXPECT_EQ(system->numParticles(), 0);
            EXPECT_EQ(owner->lastBirth(), 0u);
            auto batch = system->sealSimulation();
            if (failure == 0)
            {
                EXPECT_FALSE(threw);
            }
            if (failure == 1)
            {
                EXPECT_TRUE(threw);
            }
            if (threw)
            {
                EXPECT_TRUE(batch.mSteps.empty());
                if (!batch.mSteps.empty())
                    continue;
                affector->operateParticles(system, 0.0);
                batch = system->sealSimulation();
            }
            ASSERT_EQ(batch.mSteps.size(), 3u);
            EXPECT_EQ(batch.mFirst, 0u);
            EXPECT_EQ(batch.mSteps[0].mAction, SceneUtil::ParticleAction::Color);
            EXPECT_EQ(batch.mSteps[0].mCount, 5u);
            EXPECT_EQ(batch.mSteps[0].mSeed, Nif::InterpolationType_Quadratic);
            EXPECT_EQ(batch.mSteps[1].mTemplate.mPositionAge, keys->mKeys[0].second.mValue);
            EXPECT_EQ(batch.mSteps[1].mTemplate.mVelocityLife, keys->mKeys[0].second.mInTan);
            EXPECT_EQ(batch.mSteps[1].mTemplate.mAngleAlive, keys->mKeys[0].second.mOutTan);
            EXPECT_FLOAT_EQ(batch.mSteps[1].mTemplate.mTexCoords.x(), keys->mKeys[0].first);
            EXPECT_EQ(batch.mSteps[2].mTemplate.mPositionAge, keys->mKeys[4].second.mValue);
            EXPECT_EQ(batch.mSteps[2].mTemplate.mVelocityLife, keys->mKeys[4].second.mInTan);
            EXPECT_EQ(batch.mSteps[2].mTemplate.mAngleAlive, keys->mKeys[4].second.mOutTan);
            EXPECT_FLOAT_EQ(batch.mSteps[2].mTemplate.mTexCoords.x(), keys->mKeys[4].first);
            owner->complete(3);
            EXPECT_TRUE(system->sealSimulation().mSteps.empty());
            system->discardSimulation();
        }
    }

    TEST(SceneUtilParticleSystem, retains_blocked_particle_room)
    {
        osg::ref_ptr<SceneUtil::ParticleSystem> system = new SceneUtil::ParticleSystem;
        system->createParticle(nullptr);
        osgParticle::Particle dead;
        dead.kill();
        ASSERT_FALSE(dead.update(0.0, false));
        system->createParticle(&dead);
        system->createParticle(nullptr);
        system->destroyParticle(0);
        osg::NodeVisitor visitor;
        system->update(0.0, visitor);
        ASSERT_EQ(system->numParticles(), 3);
        ASSERT_EQ(system->numDeadParticles(), 1);
        ASSERT_FALSE(system->getParticle(1)->isAlive());
        std::array<SceneUtil::ParticleState, 5> states{};
        std::array<std::uint32_t, 5> free{};
        SceneUtil::ParticleInitial initial{ states, free };
        ASSERT_TRUE(system->startSimulation(initial));
        const auto owner = system->getSimulation();
        ASSERT_NE(owner, nullptr);
        EXPECT_TRUE(owner->canSpawn(3));
        EXPECT_FALSE(owner->canSpawn(4));
        EXPECT_EQ(initial.mSlots.mUsed, 3u);
        EXPECT_EQ(initial.mSlots.mFreeCount, 1u);
        EXPECT_EQ(free[0], 0u);
        system->setEmissionCapacity(19);
        EXPECT_EQ(system->getEmissionCapacity(), 19u);
        EXPECT_EQ(owner->getCapacity(), 5u);
        system->stopSimulation(snapshotParticles(initial));
        EXPECT_EQ(system->numParticles(), 3);
        EXPECT_EQ(system->numDeadParticles(), 1);
        EXPECT_FALSE(system->getParticle(1)->isAlive());
        EXPECT_EQ(system->createParticle(nullptr), system->getParticle(0));
    }

    TEST(SceneUtilParticleSystem, accounts_particle_birth_requests)
    {
        SceneUtil::ParticleSimulation simulation(10, 2);
        SceneUtil::ParticleStep spawn;
        spawn.mAction = SceneUtil::ParticleAction::Spawn;
        spawn.mCount = 3;
        simulation.addStep(spawn);
        EXPECT_TRUE(simulation.canSpawn(5));
        EXPECT_FALSE(simulation.canSpawn(6));
        spawn.mCount = 2;
        const std::array<osg::Vec3f, 1> vertices{ osg::Vec3f(1.f, 2.f, 3.f) };
        simulation.addVertices(spawn, vertices);
        SceneUtil::ParticleStep emit;
        emit.mAction = SceneUtil::ParticleAction::Emit;
        simulation.addStep(emit);
        std::array<SceneUtil::ParticleStep, 2> packet{};
        packet[0].mAction = SceneUtil::ParticleAction::Wrap;
        simulation.addPacket(packet);
        packet[0].mAction = SceneUtil::ParticleAction::SpawnRain;
        packet[0].mCount = 2;
        simulation.addPacket(packet, 2);
        const auto batch = simulation.seal();
        EXPECT_EQ(batch.mFirst, 0u);
        EXPECT_EQ(batch.mSteps.size(), 8u);
        EXPECT_EQ(batch.mBirths, 8u);
        EXPECT_EQ(simulation.lastBirth(), 8u);
        EXPECT_TRUE(simulation.canSpawn(0));
        EXPECT_FALSE(simulation.canSpawn(1));
        ASSERT_TRUE(simulation.setRoom(4, 6, 4));
        EXPECT_TRUE(simulation.canSpawn(4));
        EXPECT_FALSE(simulation.canSpawn(5));
        ASSERT_TRUE(simulation.setRoom(8, 8, 1));
        EXPECT_TRUE(simulation.canSpawn(9));
        EXPECT_FALSE(simulation.canSpawn(10));
        EXPECT_FALSE(simulation.setRoom(7, 7, 0));
        EXPECT_FALSE(simulation.setRoom(8, 7, 0));
        EXPECT_FALSE(simulation.setRoom(9, 8, 0));
        EXPECT_FALSE(simulation.setRoom(8, 9, 0));
        EXPECT_FALSE(simulation.setRoom(8, 8, 11));
        EXPECT_TRUE(simulation.canSpawn(9));
        simulation.complete(8);
        const auto completed = simulation.seal();
        EXPECT_EQ(completed.mFirst, 8u);
        EXPECT_TRUE(completed.mSteps.empty());
        EXPECT_EQ(completed.mBirths, 8u);
        emit.mTemplate.mAngleAlive.w() = -1.f;
        simulation.addStep(emit);
        ASSERT_TRUE(simulation.setRoom(9, 9, 2));
        EXPECT_TRUE(simulation.canSpawn(8));
        EXPECT_FALSE(simulation.canSpawn(9));
        EXPECT_EQ(simulation.lastBirth(), 9u);
    }

    TEST(SceneUtilParticleSystem, preserves_particle_packet_failure)
    {
        SceneUtil::ParticleSimulation simulation(8);
        SceneUtil::ParticleStep update;
        simulation.addStep(update);
        std::array<SceneUtil::ParticleStep, 2> packet{};
        packet[0].mAction = SceneUtil::ParticleAction::SpawnRain;
        packet[0].mCount = 3;
        bool failed = false;
        {
            TestingOpenMW::AllocationFailure allocation(1);
            try
            {
                simulation.addPacket(packet, 3);
            }
            catch (const std::bad_alloc&)
            {
                failed = true;
            }
        }
        ASSERT_TRUE(failed);
        const auto unchanged = simulation.seal();
        EXPECT_EQ(unchanged.mSteps.size(), 1u);
        EXPECT_EQ(unchanged.mBirths, 0u);
        EXPECT_EQ(simulation.lastBirth(), 0u);
        EXPECT_TRUE(simulation.canSpawn(8));
        simulation.addPacket(packet, 3);
        EXPECT_EQ(simulation.seal().mBirths, 3u);
        EXPECT_EQ(simulation.lastBirth(), 3u);
        EXPECT_TRUE(simulation.canSpawn(5));
        EXPECT_FALSE(simulation.canSpawn(6));

        SceneUtil::ParticleSimulation overflow(8);
        overflow.addPacket(packet, std::numeric_limits<std::uint64_t>::max());
        SceneUtil::ParticleStep spawn;
        spawn.mAction = SceneUtil::ParticleAction::Spawn;
        spawn.mCount = 1;
        const std::array<osg::Vec3f, 1> vertices{ osg::Vec3f() };
        EXPECT_THROW(overflow.addStep(spawn), std::length_error);
        EXPECT_THROW(overflow.addVertices(spawn, vertices), std::length_error);
        EXPECT_THROW(overflow.addPacket(packet, 1), std::length_error);
        const auto retained = overflow.seal();
        EXPECT_EQ(retained.mSteps.size(), 2u);
        EXPECT_EQ(retained.mBirths, std::numeric_limits<std::uint64_t>::max());
        EXPECT_EQ(overflow.lastBirth(), 2u);
        EXPECT_TRUE(overflow.canSpawn(0));
        EXPECT_FALSE(overflow.canSpawn(1));
    }
}
