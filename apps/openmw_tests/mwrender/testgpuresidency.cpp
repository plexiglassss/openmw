#include <apps/openmw/mwrender/animation.hpp>
#include <apps/openmw/mwrender/chunkfades.hpp>
#include <apps/openmw/mwrender/gpusceneinternal.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/misc/constants.hpp>
#include <components/sceneutil/lightcontroller.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>

#include <gtest/gtest.h>

#include <osg/Camera>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/NodeCallback>
#include <osg/StateSet>
#include <osg/Switch>
#include <osg/Uniform>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace
{
    using MWRender::hasGeometryUpdaters;

    class NoopCallback : public osg::NodeCallback
    {
    public:
        void operator()(osg::Node* node, osg::NodeVisitor* nv) override { traverse(node, nv); }
    };

    class NoopUniformCallback : public osg::UniformCallback
    {
    public:
        void operator()(osg::Uniform*, osg::NodeVisitor*) override {}
    };

    osg::ref_ptr<osg::Group> makeStatic()
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::MatrixTransform> transform = new osg::MatrixTransform;
        transform->addChild(new osg::Geometry);
        root->addChild(transform);
        return root;
    }

    TEST(MWRenderGpuResidency, staticGeometryIsSafe)
    {
        EXPECT_FALSE(hasGeometryUpdaters(*makeStatic()));
    }

    TEST(MWRenderGpuResidency, holderWorldMatchesFullPath)
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->setPosition(osg::Vec3f(1031.25f, -2047.5f, 311.75f));
        actor->setAttitude(osg::Quat(0.7, osg::Vec3f(0.f, 0.f, 1.f)));
        actor->setScale(osg::Vec3f(1.25f, 1.25f, 1.25f));
        osg::ref_ptr<osg::MatrixTransform> part = new osg::MatrixTransform(
            osg::Matrix::rotate(0.3, osg::Vec3f(1.f, 0.f, 0.f)) * osg::Matrix::translate(3.f, 4.f, 5.f));
        osg::ref_ptr<osg::MatrixTransform> holder = new osg::MatrixTransform(
            osg::Matrix::rotate(1.1, osg::Vec3f(0.f, 1.f, 0.f)) * osg::Matrix::translate(-512.5f, 77.25f, 9.f));
        holder->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
        osg::ref_ptr<osg::MatrixTransform> below = new osg::MatrixTransform(osg::Matrix::translate(0.5f, 0.25f, 2.f));
        osg::ref_ptr<osg::Group> leaf = new osg::Group;
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
        camera->setViewMatrix(osg::Matrix::translate(7.f, 8.f, 9.f));
        struct Derived : osg::MatrixTransform
        {
        };
        osg::ref_ptr<Derived> derived = new Derived;
        derived->setMatrix(osg::Matrix::translate(2.f, 0.f, 0.f));
        derived->setReferenceFrame(osg::Transform::ABSOLUTE_RF);
        osg::ref_ptr<osg::MatrixTransform> hidden = new osg::MatrixTransform(*holder, osg::CopyOp::SHALLOW_COPY);
        hidden->setNodeMask(0);
        osg::ref_ptr<osg::Camera> relative = new osg::Camera;
        relative->setViewMatrix(osg::Matrix::translate(1.f, 2.f, 3.f));
        root->addChild(relative);
        osg::ref_ptr<osg::Group> deeper = new osg::Group;
        const std::vector<osg::NodePath> paths = {
            { root, actor, part, holder, below, leaf },
            { root, actor, holder, leaf },
            { root, actor, holder, leaf, deeper },
            { root, actor, hidden, leaf },
            { root, actor, hidden, below, leaf },
            { root, holder, relative, leaf },
            { root, actor, part, below, leaf },
            { root, holder, actor, camera, part, leaf },
            { root, actor, derived, part, leaf },
            { holder, part, leaf },
        };
        for (const osg::NodePath& path : paths)
        {
            const osg::Matrix expected = osg::computeLocalToWorld(path);
            const osg::Matrix world = MWRender::holderLocalToWorld(path);
            EXPECT_EQ(std::memcmp(world.ptr(), expected.ptr(), sizeof(osg::Matrix::value_type) * 16), 0);
        }
    }

    TEST(MWRenderGpuResidency, rigGeometryBlocksResidency)
    {
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->addChild(new SceneUtil::RigGeometry);
        skeleton->addChild(bone);
        EXPECT_TRUE(hasGeometryUpdaters(*skeleton));
    }

    TEST(MWRenderGpuResidency, boneControllerBlocksResidency)
    {
        osg::ref_ptr<osg::Group> root = makeStatic();
        root->getChild(0)->addUpdateCallback(new NoopCallback);
        EXPECT_TRUE(hasGeometryUpdaters(*root));
    }

    TEST(MWRenderGpuResidency, updatingStateBlocksResidency)
    {
        osg::ref_ptr<osg::Group> root = makeStatic();
        osg::ref_ptr<osg::Uniform> uniform = new osg::Uniform("value", 0.f);
        uniform->setUpdateCallback(new NoopUniformCallback);
        root->getChild(0)->getOrCreateStateSet()->addUniform(uniform);
        EXPECT_TRUE(hasGeometryUpdaters(*root));
    }

    TEST(MWRenderGpuResidency, lightControllerAllowsResidency)
    {
        osg::ref_ptr<osg::Group> root = makeStatic();
        osg::ref_ptr<SceneUtil::LightSource> light = new SceneUtil::LightSource;
        light->addUpdateCallback(new SceneUtil::LightController);
        root->addChild(light);
        EXPECT_FALSE(hasGeometryUpdaters(*root));
    }

    TEST(MWRenderGpuResidency, trackedSwitchAllowsResidency)
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Switch> sw = new osg::Switch;
        sw->setName(Constants::NightDayLabel);
        sw->addChild(new osg::Geometry);
        sw->addUpdateCallback(new NoopCallback);
        root->addChild(sw);
        EXPECT_FALSE(hasGeometryUpdaters(*root));
    }

    TEST(MWRenderGpuResidency, otherSwitchBlocksResidency)
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Switch> sw = new osg::Switch;
        sw->addChild(new osg::Geometry);
        sw->addUpdateCallback(new NoopCallback);
        root->addChild(sw);
        EXPECT_TRUE(hasGeometryUpdaters(*root));
    }

    TEST(MWRenderGpuResidency, trackedRigBlocksResidency)
    {
        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Switch> sw = new osg::Switch;
        sw->setName(Constants::NightDayLabel);
        sw->addUpdateCallback(new NoopCallback);
        sw->addChild(new SceneUtil::RigGeometry);
        root->addChild(sw);
        EXPECT_TRUE(hasGeometryUpdaters(*root));
    }

    osg::ref_ptr<osg::Group> makeEmitterObject(osg::Node::NodeMask particleMask)
    {
        osg::ref_ptr<osg::Group> root = makeStatic();
        osg::ref_ptr<osg::MatrixTransform> particles = new osg::MatrixTransform;
        particles->addUpdateCallback(new NoopCallback);
        particles->setNodeMask(particleMask);
        root->addChild(particles);
        return root;
    }

    TEST(MWRenderGpuResidency, particleBranchAllowsResidency)
    {
        EXPECT_FALSE(hasGeometryUpdaters(*makeEmitterObject(MWRender::Mask_ParticleSystem)));
    }

    TEST(MWRenderGpuResidency, unmaskedParticleBranchBlocksResidency)
    {
        EXPECT_TRUE(hasGeometryUpdaters(*makeEmitterObject(~0u)));
    }

    TEST(MWRenderChunkFades, crossfades_swapped_chunks)
    {
        using Fades = MWRender::ChunkFades;
        using Keys = std::vector<Fades::Key>;
        Fades fades;
        const Fades::Key a{ 0, 1 };
        const Fades::Key b{ 1, 2 };
        const auto visible = [](const Fades::Key&) { return true; };
        const auto hidden = [](const Fades::Key&) { return false; };
        // The first frame draws whole.
        fades.advance(0.0, Keys{ a }, visible, hidden);
        EXPECT_EQ(fades.transparency(a, 0.0), 0.f);

        // b replaces a: a retires, b is born.
        fades.advance(1.0, Keys{ b }, visible, visible);
        EXPECT_TRUE(fades.holds(a));
        EXPECT_EQ(fades.transparency(a, 1.0), 0.f);
        EXPECT_EQ(fades.transparency(b, 1.0), -1.f);
        // Halfway the pair adds up to one whole.
        const double mid = 1.0 + Fades::sDuration / 2;
        const float out = fades.transparency(a, mid);
        const float in = fades.transparency(b, mid);
        EXPECT_GT(out, 0.f);
        EXPECT_LT(in, 0.f);
        EXPECT_FLOAT_EQ(out - in, 1.f);
        EXPECT_FLOAT_EQ(out * 127.f, std::round(out * 127.f));

        // After the fade both settle and a is released.
        const double done = 2.0;
        fades.advance(done, Keys{ b }, visible, visible);
        EXPECT_FALSE(fades.holds(a));
        EXPECT_EQ(fades.transparency(a, done), 0.f);
        EXPECT_EQ(fades.transparency(b, done), 0.f);

        // Leaving the frustum is no swap; coming back draws whole.
        fades.advance(done + 0.1, Keys{}, hidden, visible);
        EXPECT_FALSE(fades.holds(b));
        fades.advance(done + 0.2, Keys{ b }, visible, hidden);
        EXPECT_EQ(fades.transparency(b, done + 0.2), 0.f);
        // An unseen chunk entering the frustum draws whole.
        const Fades::Key c{ 2, 3 };
        fades.advance(done + 0.25, Keys{ b, c }, visible, hidden);
        EXPECT_EQ(fades.transparency(c, done + 0.25), 0.f);

        // A swapped out chunk fades in when drawn again.
        fades.advance(done + 0.3, Keys{ a }, visible, visible);
        EXPECT_EQ(fades.transparency(a, done + 0.3), -1.f);
        EXPECT_TRUE(fades.holds(b));
        // Drawn again mid-fade, b fades back from its share.
        const double back = done + 0.3 + Fades::sDuration / 4;
        const float leaving = fades.transparency(b, back);
        EXPECT_GT(leaving, 0.f);
        fades.advance(back, Keys{ a, b }, visible, visible);
        EXPECT_FALSE(fades.holds(b));
        EXPECT_NEAR(-fades.transparency(b, back), leaving, 1.f / 127.f);

        // The retiring list stays bounded.
        Keys many;
        for (std::uint32_t slot = 10; slot < 10 + 2 * Fades::sMaxRetiring; ++slot)
            many.emplace_back(slot, 1);
        fades.advance(5.0, many, visible, visible);
        fades.advance(5.1, Keys{}, visible, visible);
        EXPECT_EQ(fades.retiring().size(), Fades::sMaxRetiring);
        fades.forget(many.front());
        EXPECT_FALSE(fades.holds(many.front()));
    }

    TEST(MWRenderChunkFades, reverses_incoming_chunks)
    {
        using Fades = MWRender::ChunkFades;
        using Keys = std::vector<Fades::Key>;
        const Fades::Key a{ 0, 1 };
        const Fades::Key b{ 1, 1 };
        const auto visible = [](const Fades::Key&) { return true; };
        const auto hidden = [](const Fades::Key&) { return false; };
        for (const double share : { 0.25, 0.5, 0.75 })
        {
            SCOPED_TRACE(share);
            Fades fades;
            fades.advance(0.0, Keys{ a }, visible, hidden);
            fades.advance(1.0, Keys{ b }, visible, visible);
            const double back = 1.0 + Fades::sDuration * share;
            const float before = fades.transparency(b, back);
            ASSERT_LT(before, 0.f);
            fades.advance(back, Keys{ a }, visible, visible);
            EXPECT_TRUE(fades.holds(b));
            EXPECT_NEAR(fades.transparency(b, back), -before, 1.f / 127.f);
            const double halfway = back + Fades::sDuration * share / 2;
            fades.advance(halfway, Keys{ a }, visible, visible);
            EXPECT_GT(fades.transparency(b, halfway), -before);
            EXPECT_NEAR(fades.transparency(b, halfway) - fades.transparency(a, halfway), 1.f, 1.f / 127.f);
            fades.advance(back + Fades::sDuration * share + 0.001, Keys{ a }, visible, visible);
            EXPECT_FALSE(fades.holds(b));
            EXPECT_EQ(fades.transparency(a, back + Fades::sDuration), 0.f);
        }
    }

    TEST(MWRenderChunkFades, draws_whole_after_a_reset)
    {
        using Fades = MWRender::ChunkFades;
        using Keys = std::vector<Fades::Key>;
        Fades fades;
        const Fades::Key a{ 0, 1 };
        const Fades::Key b{ 1, 1 };
        const Fades::Key c{ 2, 1 };
        const auto visible = [](const Fades::Key&) { return true; };
        fades.advance(0.0, Keys{ a }, visible, visible);
        fades.advance(1.0, Keys{ b }, visible, visible);
        ASSERT_TRUE(fades.holds(a));
        ASSERT_TRUE(fades.retains(b));

        // A jump drops the swap and its retiring chunk.
        fades.reset();
        EXPECT_FALSE(fades.holds(a));
        EXPECT_FALSE(fades.retains(a));
        EXPECT_FALSE(fades.retains(b));
        EXPECT_EQ(fades.transparency(a, 1.1), 0.f);
        EXPECT_EQ(fades.transparency(b, 1.1), 0.f);
        // Chunks born in the prior frustum draw whole.
        fades.advance(1.1, Keys{ c }, visible, visible);
        EXPECT_FALSE(fades.holds(b));
        EXPECT_EQ(fades.transparency(c, 1.1), 0.f);
        EXPECT_EQ(fades.transparency(c, 1.2), 0.f);
        // The frame after fades swaps again.
        fades.advance(2.0, Keys{ a }, visible, visible);
        EXPECT_TRUE(fades.holds(c));
        EXPECT_EQ(fades.transparency(a, 2.0), -1.f);
    }

    TEST(MWRenderChunkFades, retains_only_current_and_retiring_generations)
    {
        using Fades = MWRender::ChunkFades;
        using Keys = std::vector<Fades::Key>;
        Fades fades;
        const Fades::Key a{ 0, 1 };
        const Fades::Key b{ 1, 1 };
        const auto visible = [](const Fades::Key&) { return true; };
        const auto hidden = [](const Fades::Key&) { return false; };
        fades.advance(0.0, Keys{ a }, visible, hidden);
        EXPECT_TRUE(fades.retains(a));
        EXPECT_FALSE(fades.holds(a));
        EXPECT_FALSE(fades.retains({ a.first, a.second + 1 }));

        fades.advance(1.0, Keys{ b }, visible, visible);
        EXPECT_TRUE(fades.retains(a));
        EXPECT_TRUE(fades.retains(b));
        fades.advance(2.0, Keys{ b }, visible, visible);
        EXPECT_FALSE(fades.retains(a));
        EXPECT_TRUE(fades.retains(b));
        // A real view that leaves the frustum releases the last-view hold.
        fades.advance(2.1, Keys{}, hidden, visible);
        EXPECT_FALSE(fades.retains(b));

        fades.advance(3.0, Keys{ a, b }, visible, hidden);
        fades.forget(a);
        EXPECT_FALSE(fades.retains(a));
        EXPECT_TRUE(fades.retains(b));
        fades.advance(3.1, Keys{}, visible, visible);
        EXPECT_FALSE(fades.retains(a));
        EXPECT_TRUE(fades.retains(b));
        fades.forget(b);
        EXPECT_FALSE(fades.retains(b));
    }
}
