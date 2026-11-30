#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/animation.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/scene/gpuscenevk.hpp>
#include <apps/openmw/mwrender/vismask.hpp>

#include <components/sceneutil/clusteredlighting.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <osg/BlendFunc>
#include <osg/FrameStamp>
#include <osg/FrontFace>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osg/PositionAttitudeTransform>
#include <osg/Program>
#include <osg/Switch>
#include <osg/observer_ptr>
#include <osgAnimation/MorphGeometry>
#include <osgUtil/SceneView>
#include <osgUtil/UpdateVisitor>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    TEST_F(MWRenderGpuSceneVk, captures_ordered_rigs)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);

        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> opaqueActor = new SceneUtil::PositionAttitudeTransform;
        osg::ref_ptr<SceneUtil::RigGeometry> opaqueRig = makeRig(*program, false);
        opaqueActor->addChild(opaqueRig);
        scene.mScene->captureActor(*opaqueActor, *opaqueActor);
        EXPECT_EQ(opaqueRig->getOuterCull(), nullptr);
        EXPECT_EQ(opaqueRig->getNodeMask(), Mask_GpuProxy);

        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<SceneUtil::RigGeometry> objectRig = makeRig(*program, true);
        root->addChild(objectRig);
        scene.mScene->capture(*root, GpuProducer::Animation);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(objectRig->getOuterCull()), nullptr);
        EXPECT_EQ(objectRig->getNodeMask(), ~0u);

        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        osg::ref_ptr<SceneUtil::RigGeometry> actorRig = makeRig(*program, true);
        actor->addChild(actorRig);
        scene.mScene->captureActor(*actor, *actor);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(actorRig->getOuterCull()), nullptr);
        EXPECT_EQ(actorRig->getNodeMask(), ~0u);
    }

    TEST_F(MWRenderGpuSceneVk, skips_flat_stateless_rigs)
    {
        Device& value = shared();

        Scene scene(value);
        const auto makeBare = [](const std::vector<osg::Vec3f>& points, const std::vector<std::size_t>& bones) {
            osg::ref_ptr<osg::Geometry> source = new osg::Geometry;
            source->setVertexArray(new osg::Vec3Array(points.begin(), points.end()));
            osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(static_cast<unsigned int>(points.size()));
            std::fill(normals->begin(), normals->end(), osg::Vec3f(0.f, 0.f, 1.f));
            source->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
            source->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
            osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
            rig->setSourceGeometry(source);
            std::vector<SceneUtil::RigGeometry::BoneInfo> info(2);
            info[0].mName = "pelvis";
            info[1].mName = "spine";
            for (SceneUtil::RigGeometry::BoneInfo& bone : info)
            {
                bone.mBoundSphere = osg::BoundingSpheref(osg::Vec3f(), 20.f);
                bone.mInvBindMatrix.makeIdentity();
            }
            rig->setBoneInfo(std::move(info));
            std::vector<SceneUtil::RigGeometry::BoneWeights> influences;
            influences.reserve(bones.size());
            for (const std::size_t bone : bones)
                influences.push_back({ { bone, 1.f } });
            rig->setInfluences(influences);
            return rig;
        };
        std::vector<osg::ref_ptr<SceneUtil::PositionAttitudeTransform>> actors;
        const auto capture = [&](SceneUtil::RigGeometry& rig) {
            actors.push_back(new SceneUtil::PositionAttitudeTransform);
            actors.back()->addChild(&rig);
            scene.mScene->captureActor(*actors.back(), *actors.back());
        };
        // "Tri chest 0" of a_wolf2_skin.nif, the BM wolf cuirass.
        const std::vector<osg::Vec3f> line{ { -4.813033f, 8.666827f, -15.348687f },
            { -1.191831f, 8.666821f, -15.348681f }, { 0.f, 8.666821f, -15.348687f } };
        osg::ref_ptr<SceneUtil::RigGeometry> placeholder = makeBare(line, { 0, 0, 0 });
        capture(*placeholder);
        EXPECT_EQ(placeholder->getOuterCull(), nullptr);
        EXPECT_EQ(GpuSceneVkFixture::skinMeshes(*scene.mScene), 0u);
        EXPECT_EQ(GpuSceneVkFixture::failedSurfaces(*scene.mScene), 0u);

        // Two bone groups can bend the line into a triangle.
        osg::ref_ptr<SceneUtil::RigGeometry> bending = makeBare(line, { 0, 0, 1 });
        capture(*bending);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(bending->getOuterCull()), nullptr);
        EXPECT_EQ(GpuSceneVkFixture::failedSurfaces(*scene.mScene), 1u);

        osg::ref_ptr<SceneUtil::RigGeometry> sliver
            = makeBare({ { 0.f, 0.f, 0.f }, { 10.f, 0.f, 0.f }, { 0.f, 0.01f, 0.f } }, { 0, 0, 0 });
        capture(*sliver);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(sliver->getOuterCull()), nullptr);
    }

    TEST_F(MWRenderGpuSceneVk, records_actor_rigs_the_full_pool_refused)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        // Twelve MiB of textures cap mesh inserts at 3 MiB.
        GpuSceneVkFixture::resolveTextures(*scene.mScene, std::size_t{ 16 } << 20);
        GpuSceneVkFixture::update(*scene.mScene, 1);
        const auto filler = GpuSceneVkFixture::fillMeshPool(*scene.mScene);
        ASSERT_NE(filler.first, GpuScene::sInvalid);

        // Opaque and translucent actors take different capture paths.
        osg::Group* const world = scene.mScene->getNode();
        for (const bool opaque : { true, false })
        {
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
            bone->setName("bone");
            osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
            skeleton->addChild(bone);
            osg::ref_ptr<osg::Group> shape = new osg::Group;
            shape->addChild(makeRig(*program, false));
            skeleton->addChild(shape);
            actor->addChild(skeleton);
            actor->setPosition({ opaque ? 3.f : -3.f, 0.f, 0.f });
            if (opaque)
                scene.mScene->captureActor(*actor, *actor);
            else
                scene.mScene->capture(*actor, GpuProducer::Actor);
            world->addChild(actor);
        }
        EXPECT_EQ(GpuSceneVkFixture::skinMeshes(*scene.mScene), 0u);

        // Once the pool has room, the next cull records both.
        GpuSceneVkFixture::freeMeshPool(*scene.mScene, filler);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*world);
        cullFrame(*world, *view, 5);
        std::vector<float> skinned;
        for (const auto& instance : GpuSceneVkFixture::viewDynamics(*scene.mScene, 5, view->getCamera()))
            if (instance.mKind == GpuKind::Skinned)
                skinned.push_back(static_cast<float>(instance.mWorld.getTrans().x()));
        std::sort(skinned.begin(), skinned.end());
        EXPECT_EQ(skinned, (std::vector<float>{ -3.f, 3.f }));
        EXPECT_EQ(GpuSceneVkFixture::skinMeshes(*scene.mScene), 2u);
    }

    TEST_F(MWRenderGpuSceneVk, excludes_actor_morphs)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(*program, false);
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        osg::ref_ptr<osg::Switch> conditional = new osg::Switch;
        conditional->addChild(rig);
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(bone);
        skeleton->addChild(conditional);
        actor->addChild(skeleton);

        osg::ref_ptr<SceneUtil::MorphGeometry> nifMorph = new SceneUtil::MorphGeometry;
        osg::ref_ptr<osg::Geometry> nifSource = makeTriangles(3, 0.f);
        nifMorph->setSourceGeometry(nifSource);
        osg::ref_ptr<osg::Vec3Array> nifBase
            = new osg::Vec3Array(*static_cast<osg::Vec3Array*>(nifSource->getVertexArray()));
        osg::ref_ptr<osg::Vec3Array> nifOffset = new osg::Vec3Array(3);
        std::fill(nifOffset->begin(), nifOffset->end(), osg::Vec3f(2.f, 0.f, 0.f));
        nifMorph->addMorphTarget(nifBase, 1.f);
        nifMorph->addMorphTarget(nifOffset, 0.f);
        nifMorph->getOrCreateStateSet()->setAttributeAndModes(program, osg::StateAttribute::ON);
        actor->addChild(nifMorph);

        osg::ref_ptr<osg::Geometry> base = makeTriangles(3, 4.f);
        osg::ref_ptr<osgAnimation::MorphGeometry> osgMorph = new osgAnimation::MorphGeometry(*base);
        osgMorph->setDataVariance(osg::Object::STATIC);
        osgMorph->getOrCreateStateSet()->setAttributeAndModes(program, osg::StateAttribute::ON);
        actor->addChild(osgMorph);

        scene.mScene->captureActor(*actor, *actor);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(nifMorph->getInnerCull()), nullptr);
        EXPECT_NE(dynamic_cast<GpuCaptureCallback*>(osgMorph->getCullCallback()), nullptr);
        EXPECT_EQ(nifMorph->getNodeMask(), ~0u);
        EXPECT_EQ(osgMorph->getNodeMask(), ~0u);
        EXPECT_FALSE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *nifMorph));
        EXPECT_FALSE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *osgMorph));
        EXPECT_FALSE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *rig));
        EXPECT_EQ(rig->getNodeMask(), Mask_GpuProxy);

        osg::Group* root = scene.mScene->getNode();
        root->addChild(actor);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto cull = [&](unsigned int frame) { cullFrame(*root, *view, frame); };
        const auto findMutable = [](const auto& dynamic, const osg::Geometry* geometry) {
            return std::find_if(dynamic.begin(), dynamic.end(), [&](const auto& instance) {
                return instance.mKind == GpuKind::Mesh && instance.mGeometry.get() == geometry;
            });
        };

        actor->setPosition({ 3.f, 0.f, 0.f });
        cull(20);
        auto firstLive = GpuSceneVkFixture::dynamics(*scene.mScene, 20);
        ASSERT_EQ(std::count_if(firstLive.begin(), firstLive.end(),
                      [](const auto& instance) { return instance.mKind == GpuKind::Skinned; }),
            1);
        ASSERT_EQ(std::count_if(firstLive.begin(), firstLive.end(),
                      [](const auto& instance) { return instance.mKind == GpuKind::Mesh; }),
            2);
        const auto firstOsg = findMutable(firstLive, osgMorph);
        ASSERT_NE(firstOsg, firstLive.end());
        const auto firstNif = std::find_if(firstLive.begin(), firstLive.end(), [&](const auto& instance) {
            return instance.mKind == GpuKind::Mesh && instance.mGeometry.get() != osgMorph.get();
        });
        ASSERT_NE(firstNif, firstLive.end());
        EXPECT_DOUBLE_EQ(firstOsg->mWorld.getTrans().x(), 3.0);
        EXPECT_DOUBLE_EQ(firstNif->mWorld.getTrans().x(), 3.0);
        scene.mScene->sealFrame(20);
        const auto firstSealed = GpuSceneVkFixture::sealed(*scene.mScene, 20);
        ASSERT_EQ(firstSealed.size(), 1u);
        ASSERT_NE(firstSealed[0], nullptr);
        const auto firstRecorded = GpuSceneVkFixture::dynamics(*scene.mScene, 20);
        const std::size_t firstOsgIndex = static_cast<std::size_t>(firstOsg - firstLive.begin());
        const std::size_t firstNifIndex = static_cast<std::size_t>(firstNif - firstLive.begin());
        ASSERT_LT(firstRecorded[firstOsgIndex].mSnapshot, firstSealed[0]->mRanges.size());
        ASSERT_LT(firstRecorded[firstNifIndex].mSnapshot, firstSealed[0]->mRanges.size());
        const auto firstOsgVertex
            = GpuSceneVkFixture::snapshotVertex(*firstSealed[0], firstRecorded[firstOsgIndex].mSnapshot);
        const auto firstNifVertex
            = GpuSceneVkFixture::snapshotVertex(*firstSealed[0], firstRecorded[firstNifIndex].mSnapshot);

        nifMorph->getMorphTarget(1).setWeight(1.f);
        nifMorph->dirty();
        auto& osgPositions = *static_cast<osg::Vec3Array*>(osgMorph->getVertexArray());
        auto& osgNormals = *static_cast<osg::Vec3Array*>(osgMorph->getNormalArray());
        osgPositions[0].x() += 6.f;
        osgNormals[0] = { 0.f, 1.f, 0.f };
        osgPositions.dirty();
        osgNormals.dirty();
        osgMorph->dirtyBound();
        actor->setPosition({ 7.f, 0.f, 0.f });
        cull(21);
        auto secondLive = GpuSceneVkFixture::dynamics(*scene.mScene, 21);
        ASSERT_EQ(std::count_if(secondLive.begin(), secondLive.end(),
                      [](const auto& instance) { return instance.mKind == GpuKind::Skinned; }),
            1);
        ASSERT_EQ(std::count_if(secondLive.begin(), secondLive.end(),
                      [](const auto& instance) { return instance.mKind == GpuKind::Mesh; }),
            2);
        const auto secondOsg = findMutable(secondLive, osgMorph);
        ASSERT_NE(secondOsg, secondLive.end());
        const auto secondNif = std::find_if(secondLive.begin(), secondLive.end(), [&](const auto& instance) {
            return instance.mKind == GpuKind::Mesh && instance.mGeometry.get() != osgMorph.get();
        });
        ASSERT_NE(secondNif, secondLive.end());
        EXPECT_DOUBLE_EQ(secondOsg->mWorld.getTrans().x(), 7.0);
        EXPECT_DOUBLE_EQ(secondNif->mWorld.getTrans().x(), 7.0);
        scene.mScene->sealFrame(21);
        const auto secondSealed = GpuSceneVkFixture::sealed(*scene.mScene, 21);
        ASSERT_EQ(secondSealed.size(), 1u);
        ASSERT_NE(secondSealed[0], nullptr);
        const auto secondRecorded = GpuSceneVkFixture::dynamics(*scene.mScene, 21);
        const std::size_t secondOsgIndex = static_cast<std::size_t>(secondOsg - secondLive.begin());
        const std::size_t secondNifIndex = static_cast<std::size_t>(secondNif - secondLive.begin());
        ASSERT_LT(secondRecorded[secondOsgIndex].mSnapshot, secondSealed[0]->mRanges.size());
        ASSERT_LT(secondRecorded[secondNifIndex].mSnapshot, secondSealed[0]->mRanges.size());
        const auto secondOsgVertex
            = GpuSceneVkFixture::snapshotVertex(*secondSealed[0], secondRecorded[secondOsgIndex].mSnapshot);
        const auto secondNifVertex
            = GpuSceneVkFixture::snapshotVertex(*secondSealed[0], secondRecorded[secondNifIndex].mSnapshot);
        EXPECT_NE(firstOsgVertex.mPosition[0], secondOsgVertex.mPosition[0]);
        EXPECT_NE(firstOsgVertex.mNormal[1], secondOsgVertex.mNormal[1]);
        EXPECT_NE(firstNifVertex.mPosition[0], secondNifVertex.mPosition[0]);

        osg::observer_ptr<const osg::Geometry> heldRig = rig->getGpuGeometry();
        osg::observer_ptr<const osg::Geometry> heldNif = firstLive[firstNifIndex].mGeometry;
        osg::observer_ptr<const osg::Geometry> heldOsg = osgMorph.get();
        ASSERT_TRUE(heldRig.valid());
        ASSERT_TRUE(heldNif.valid());
        ASSERT_TRUE(heldOsg.valid());
        firstLive.clear();
        secondLive.clear();
        ASSERT_TRUE(root->removeChild(actor));
        scene.mScene->removeActor(*actor);
        nifMorph->setInnerCull(nullptr);
        osgMorph->setCullCallback(nullptr);
        actor->removeChildren(0, actor->getNumChildren());
        rig = nullptr;
        bone = nullptr;
        conditional = nullptr;
        skeleton = nullptr;
        nifMorph = nullptr;
        nifSource = nullptr;
        nifBase = nullptr;
        nifOffset = nullptr;
        osgMorph = nullptr;
        base = nullptr;
        actor = nullptr;

        scene.mScene->discardFrame(20);
        scene.mScene->discardFrame(21);
        const GpuState retained = scene.mScene->state();
        EXPECT_EQ(retained.mCaptureBatchCount, 2u);
        EXPECT_GE(retained.mCaptureBatchCapacity, retained.mCaptureBatchCount);
        EXPECT_GE(retained.mCaptureEntryCapacity, 6u);
        EXPECT_TRUE(heldRig.valid());
        EXPECT_TRUE(heldNif.valid());
        EXPECT_TRUE(heldOsg.valid());

        GpuSceneVkFixture::update(*scene.mScene, 22);
        const GpuState released = scene.mScene->state();
        EXPECT_EQ(released.mCaptureBatchCount, 0u);
        EXPECT_EQ(released.mCaptureEntryCapacity, 0u);
        EXPECT_FALSE(heldRig.valid());
        EXPECT_FALSE(heldNif.valid());
        EXPECT_FALSE(heldOsg.valid());
    }

    /// A registered rig and a morph drawn part by part.
    osg::ref_ptr<SceneUtil::PositionAttitudeTransform> makePartedActor(osg::Program& program, float x)
    {
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        osg::ref_ptr<osg::Switch> conditional = new osg::Switch;
        conditional->addChild(makeRig(program, false));
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(bone);
        skeleton->addChild(conditional);
        actor->addChild(skeleton);
        osg::ref_ptr<SceneUtil::MorphGeometry> morph = new SceneUtil::MorphGeometry;
        osg::ref_ptr<osg::Geometry> source = makeTriangles(3, 0.f);
        morph->setSourceGeometry(source);
        morph->addMorphTarget(new osg::Vec3Array(*static_cast<osg::Vec3Array*>(source->getVertexArray())), 1.f);
        morph->getOrCreateStateSet()->setAttributeAndModes(&program, osg::StateAttribute::ON);
        actor->addChild(morph);
        actor->setPosition({ x, 0.f, 0.f });
        return actor;
    }

    TEST_F(MWRenderGpuSceneVk, fades_every_part_of_an_actor_alike)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> fading = makePartedActor(*program, 3.f);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> steady = makePartedActor(*program, -3.f);
        fading->setNodeMask(Mask_Actor);
        steady->setNodeMask(Mask_Actor);
        scene.mScene->captureActor(*fading, *fading);
        scene.mScene->captureActor(*steady, *steady);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(fading);
        root->addChild(steady);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        scene.mScene->setActorFade(*fading, 0.25f);
        cullFrame(*root, *view, 20);
        const auto faded = GpuSceneVkFixture::dynamics(*scene.mScene, 20);
        // Each actor records its rig and its morph.
        ASSERT_EQ(faded.size(), 4u);
        std::uint32_t group = 0;
        std::array<std::uint32_t, 2> receivers{};
        osg::Vec3f centre;
        for (const auto& instance : faded)
        {
            const bool mine = instance.mWorld.getTrans().x() > 0.f;
            EXPECT_NE(instance.mReceiver, 0u);
            auto& receiver = receivers[mine ? 1 : 0];
            if (receiver == 0)
                receiver = instance.mReceiver;
            EXPECT_EQ(instance.mReceiver, receiver);
            EXPECT_EQ(instance.mFade, mine ? 0.25f : 1.f);
            EXPECT_EQ(GpuSceneVkFixture::fades(*scene.mScene, instance.mBucket), mine);
            EXPECT_FALSE(GpuSceneVkFixture::dithers(*scene.mScene, instance.mBucket));
            // Every part sorts in one group at the actor's centre.
            EXPECT_EQ(instance.mFadeGroup != 0, mine);
            if (!mine)
                continue;
            if (group == 0)
            {
                group = instance.mFadeGroup;
                centre = instance.mCenter;
            }
            EXPECT_EQ(instance.mFadeGroup, group);
            EXPECT_EQ(instance.mCenter, centre);
        }
        const auto count = [&](GpuKind kind) {
            return std::count_if(faded.begin(), faded.end(),
                [&](const auto& instance) { return instance.mKind == kind && instance.mWorld.getTrans().x() > 0.f; });
        };
        EXPECT_EQ(count(GpuKind::Skinned), 1);
        EXPECT_EQ(count(GpuKind::Mesh), 1);
        EXPECT_NE(receivers[0], receivers[1]);

        scene.mScene->setActorFade(*fading, 1.f);
        cullFrame(*root, *view, 21);
        const auto shown = GpuSceneVkFixture::dynamics(*scene.mScene, 21);
        ASSERT_EQ(shown.size(), 4u);
        receivers.fill(0);
        for (const auto& instance : shown)
        {
            EXPECT_NE(instance.mReceiver, 0u);
            auto& receiver = receivers[instance.mWorld.getTrans().x() > 0.f ? 1 : 0];
            if (receiver == 0)
                receiver = instance.mReceiver;
            EXPECT_EQ(instance.mReceiver, receiver);
            EXPECT_EQ(instance.mFade, 1.f);
            EXPECT_FALSE(GpuSceneVkFixture::fades(*scene.mScene, instance.mBucket));
            EXPECT_EQ(instance.mFadeGroup, 0u);
        }
    }

    class OpacityAnimation : public Animation
    {
    public:
        OpacityAnimation(osg::Group& insert, osg::Group& root)
            : Animation(MWWorld::Ptr{}, &insert, nullptr)
        {
            mObjectRoot = &root;
            insert.addChild(&root);
        }
    };

    TEST_F(MWRenderGpuSceneVk, groups_opaque_actor_receivers)
    {
        Device& value = shared();
        Scene scene(value);
        auto program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        auto shared = makeTriangles(3, 0.f);
        shared->getOrCreateStateSet()->setAttributeAndModes(program, osg::StateAttribute::ON);
        std::array<std::unique_ptr<OpacityAnimation>, 2> animations;
        for (std::size_t index = 0; index < animations.size(); ++index)
        {
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            actor->setNodeMask(Mask_Actor);
            actor->setPosition({ index == 0 ? -3.f : 3.f, 0.f, 0.f });
            osg::ref_ptr<osg::Group> parts = new osg::Group;
            animations[index] = std::make_unique<OpacityAnimation>(*actor, *parts);
            parts->addChild(shared);
            auto glass = makeTriangles(3, 0.f);
            glass->getOrCreateStateSet()->setAttributeAndModes(program, osg::StateAttribute::ON);
            glass->getOrCreateStateSet()->setAttributeAndModes(new osg::BlendFunc, osg::StateAttribute::ON);
            parts->addChild(glass);
            for (const auto mask : { Mask_Effect, Mask_FirstPerson })
            {
                osg::ref_ptr<osg::Group> branch = new osg::Group;
                branch->setNodeMask(mask);
                branch->addChild(shared);
                parts->addChild(branch);
            }
            scene.mScene->capture(*actor, GpuProducer::Actor);
            scene.mScene->getNode()->addChild(actor);
        }
        osg::Group* root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        unsigned int frame = 30;
        for (const float alpha : { 1.f, 0.5f, 1.f })
        {
            SCOPED_TRACE(alpha);
            for (const auto& animation : animations)
                animation->setAlpha(1.f, alpha, 1.f);
            cullFrame(*root, *view, frame);
            const auto instances = GpuSceneVkFixture::viewDynamics(*scene.mScene, frame++, view->getCamera());
            ASSERT_EQ(instances.size(), 8u);
            std::array<std::uint32_t, 2> receivers{};
            std::size_t eligible = 0;
            for (const auto& instance : instances)
                if (instance.mReceiver != 0)
                {
                    auto& receiver = receivers[instance.mWorld.getTrans().x() > 0.f ? 1 : 0];
                    EXPECT_EQ(receiver, 0u);
                    receiver = instance.mReceiver;
                    ++eligible;
                }
            EXPECT_EQ(eligible, 2u);
            EXPECT_NE(receivers[0], 0u);
            EXPECT_NE(receivers[1], 0u);
            EXPECT_NE(receivers[0], receivers[1]);
        }
    }

    TEST_F(MWRenderGpuSceneVk, excludes_blended_actor_receivers)
    {
        Device& value = shared();
        for (const bool batched : { false, true })
        {
            SCOPED_TRACE(batched);
            Scene scene(value);
            auto program = makeReceiverProgram(scene, false);
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            actor->setNodeMask(Mask_Actor);
            osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
            bone->setName("bone");
            osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
            skeleton->addChild(bone);
            auto rig = makeRig(*program, false);
            rig->setName("rig");
            rig->getOrCreateStateSet()->setAttributeAndModes(new osg::BlendFunc, osg::StateAttribute::ON);
            if (batched)
                skeleton->addChild(rig);
            else
            {
                osg::ref_ptr<osg::Switch> conditional = new osg::Switch;
                conditional->addChild(rig);
                skeleton->addChild(conditional);
            }
            actor->addChild(skeleton);
            scene.mScene->captureActor(*skeleton, *actor);
            ASSERT_EQ(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *rig), batched);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(actor);
            auto view = makeCullView(*root);
            cullFrame(*root, *view, 30);
            const auto instances = GpuSceneVkFixture::viewDynamics(*scene.mScene, 30, view->getCamera());
            ASSERT_EQ(instances.size(), 1u);
            EXPECT_EQ(instances.front().mKind, GpuKind::Skinned);
            EXPECT_EQ(instances.front().mReceiver, 0u);
        }
    }

    TEST_F(MWRenderGpuSceneVk, fades_chameleon_separately)
    {
        Device& value = shared();
        Scene scene(value);
        auto program = makeReceiverProgram(scene, false);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> insert = new osg::Group;
        osg::ref_ptr<osg::Group> parts = new osg::Group;
        auto animation = std::make_unique<OpacityAnimation>(*insert, *parts);
        for (const float left : { -85.f, -50.f })
        {
            auto part
                = makeSurface(*program, nullptr, left, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f, false);
            setUnitAlpha(part);
            auto* state = part.mGeometry->getStateSet();
            state->removeUniform("alpha");
            state->removeUniform("actorFade");
            state->removeMode(GL_BLEND);
            parts->addChild(part.mRoot);
        }
        animation->setGpuScene(scene.mScene.get(), 0);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(insert);
        auto reference = makeSurface(*program, nullptr, 20.f, 1.f, SceneUtil::VertexColorModes::None, 1.f, 1.f, 0.f);
        setUnitAlpha(reference);
        reference.mGeometry->getStateSet()->removeUniform("alpha");
        reference.mGeometry->getStateSet()->removeUniform("actorFade");
        reference.mGeometry->getStateSet()->setMode(GL_BLEND, osg::StateAttribute::ON);
        reference.mGeometry->getStateSet()->setAttributeAndModes(
            new osg::BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA), osg::StateAttribute::ON);
        root->addChild(reference.mRoot);
        scene.mScene->capture(*reference.mRoot, GpuProducer::Animation);
        auto view = makeCullView(*root);
        struct Sample
        {
            float mDuration;
            float mDistance;
            float mInvisible;
            float mChameleon;
            float mExpected;
        };
        const Sample samples[] = {
            { 0.f, 1.f, 1.f, 1.f, 1.f },
            { 0.f, 1.f, 1.f, 0.25f, 1.f },
            { 0.05f, 1.f, 1.f, 0.25f, 0.8125f },
            { 0.05f, 1.f, 1.f, 0.25f, 0.625f },
            { 0.f, 1.f, 0.05f, 0.25f, 0.03125f },
            { 0.f, 0.4f, 0.05f, 0.25f, 0.0125f },
            { 0.f, 1.f, 1.f, 0.25f, 0.625f },
            { 0.f, 1.f, 1.f, 0.75f, 0.625f },
            { 0.1f, 1.f, 1.f, 0.75f, 0.6875f },
            { 0.f, 1.f, 1.f, 1.f, 0.6875f },
            { 0.1f, 1.f, 1.f, 1.f, 0.84375f },
            { 0.f, 1.f, 1.f, 1.f, 0.84375f },
            { 0.1f, 1.f, 1.f, 1.f, 1.f },
            { 0.2f, 1.f, 1.f, 0.5f, 0.5f },
            { 0.2f, 1.f, 1.f, 1.f, 1.f },
        };
        unsigned int frame = 0;
        double time = 0.1;
        for (const Sample& sample : samples)
        {
            SCOPED_TRACE(frame);
            animation->setAlpha(sample.mDistance, sample.mInvisible, sample.mChameleon);
            animation->updateAlpha(sample.mDuration);
            animation->runAnimation(0.f);
            EXPECT_NEAR(animation->getOpacity(), sample.mExpected, 0.00001f);
            reference.mUpdater->setValues(sample.mExpected, 1.f);
            time += sample.mDuration;
            cullFrame(*root, *view, ++frame, time);
            scene.mScene->sealFrame(frame);
            const auto image = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            const auto pixel = [&](float x) {
                const auto column = static_cast<std::size_t>((x + 100.f) / 200.f * sTransparencyWidth);
                return (static_cast<std::size_t>(sTransparencyHeight) / 2 * sTransparencyWidth + column) * 4;
            };
            const auto expected = pixel(32.f);
            ASSERT_GT(std::to_integer<int>(image.mPixels[expected]), 0);
            for (const float x : { -73.f, -38.f })
                for (std::size_t channel = 0; channel < 4; ++channel)
                    EXPECT_NEAR(std::to_integer<int>(image.mPixels[pixel(x) + channel]),
                        std::to_integer<int>(image.mPixels[expected + channel]), 1);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_loaded_chameleon)
    {
        osg::ref_ptr<osg::Group> insert = new osg::Group;
        osg::ref_ptr<osg::Group> root = new osg::Group;
        auto animation = std::make_unique<OpacityAnimation>(*insert, *root);
        animation->setAlpha(0.4f, 0.05f, 0.25f);
        EXPECT_FLOAT_EQ(animation->getOpacity(), 0.005f);
        animation->updateAlpha(0.1f);
        animation->runAnimation(0.f);
        EXPECT_FLOAT_EQ(animation->getOpacity(), 0.005f);
        animation->setAlpha(0.4f, 1.f, 0.25f);
        EXPECT_FLOAT_EQ(animation->getOpacity(), 0.1f);
    }

    TEST_F(MWRenderGpuSceneVk, addresses_skin_and_ray)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        using Vertex = GpuSceneVkFixture::Vertex;
        using SkinTask = GpuSceneVkFixture::SkinTask;
        using SkinMatrix = GpuSceneVkFixture::SkinMatrix;
        using SkinGroup = GpuSceneVkFixture::SkinGroup;
        using SkinInfluence = GpuSceneVkFixture::SkinInfluence;
        using RayBatch = GpuSceneVkFixture::RayBatch;
        constexpr VkDeviceSize storageLimit = VkDeviceSize{ 96 } * 1024;
        constexpr std::uint32_t vertexOffset = static_cast<std::uint32_t>(storageLimit / sizeof(Vertex)) + 1;
        constexpr std::uint32_t indexOffset = static_cast<std::uint32_t>(storageLimit / sizeof(std::uint32_t)) + 1;
        device.mStorageLimit = storageLimit;

        std::array<Vertex, 3> vertices{};
        vertices[0].mPosition[0] = -1;
        vertices[0].mPosition[1] = -1;
        vertices[1].mPosition[0] = 1;
        vertices[1].mPosition[1] = -1;
        vertices[2].mPosition[1] = 1;
        const std::array<std::uint32_t, 3> indices{ 0, 1, 2 };
        const std::array<std::uint32_t, 3> groups{};
        const SkinGroup range{ 0, 1 };
        const SkinInfluence influence{ 0, 1.f };

        value.mRing->begin(0);
        ASSERT_TRUE(device.grow(device.mVertex, VkDeviceSize{ 64 } * 1024));
        ASSERT_TRUE(device.grow(device.mIndex, VkDeviceSize{ 64 } * 1024));
        const VkDeviceAddress firstVertex = device.mVertex.mAddress;
        const VkDeviceAddress firstIndex = device.mIndex.mAddress;
        ASSERT_TRUE(device.grow(device.mVertex, VkDeviceSize{ vertexOffset + vertices.size() } * sizeof(Vertex)));
        ASSERT_TRUE(device.grow(device.mIndex, VkDeviceSize{ indexOffset + indices.size() } * sizeof(std::uint32_t)));
        EXPECT_NE(device.mVertex.mAddress, firstVertex);
        EXPECT_NE(device.mIndex.mAddress, firstIndex);
        device.upload(
            device.mIndex, VkDeviceSize{ indexOffset } * sizeof(std::uint32_t), indices.data(), sizeof(indices));
        ASSERT_NE(device.stream(device.mSkinSource, vertices.data(), sizeof(vertices)), 0u);
        ASSERT_NE(device.stream(device.mSkinGroup, groups.data(), sizeof(groups)), 0u);
        ASSERT_NE(device.stream(device.mSkinRange, &range, sizeof(range)), 0u);
        ASSERT_NE(device.stream(device.mSkinInfluence, &influence, sizeof(influence)), 0u);

        SkinMatrix rootMatrix{};
        rootMatrix.mCols[0][0] = 1;
        rootMatrix.mCols[0][3] = 10;
        rootMatrix.mCols[1][1] = 1;
        rootMatrix.mCols[2][2] = 1;
        SkinMatrix boneMatrix{};
        boneMatrix.mCols[0][0] = 1;
        boneMatrix.mCols[1][1] = 1;
        boneMatrix.mCols[2][2] = 1;
        const std::vector<SkinTask> tasks{ { 0, vertexOffset, 3, 0, 0 } };
        const std::vector<SkinMatrix> matrices{ rootMatrix, boneMatrix };
        ASSERT_TRUE(GpuSceneVkFixture::skin(*scene.mScene, tasks, matrices));
        ASSERT_TRUE(device.grow(device.mHit, sizeof(vertices)));
        VkBufferCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2;
        region.srcOffset = VkDeviceSize{ vertexOffset } * sizeof(Vertex);
        region.size = sizeof(vertices);
        VkCopyBufferInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2;
        copy.srcBuffer = device.mVertex.mBuffer;
        copy.dstBuffer = device.mHit.mBuffer;
        copy.regionCount = 1;
        copy.pRegions = &region;
        value.mDevice->commands().copyBuffer(value.mRing->commands(), &copy);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        Vulkan::check(vmaInvalidateAllocation(value.mDevice->allocator(), device.mHit.mMemory, 0, sizeof(vertices)),
            "vmaInvalidateAllocation");
        std::array<Vertex, 3> skinned{};
        std::memcpy(skinned.data(), device.mHit.mMapped, sizeof(skinned));
        EXPECT_FLOAT_EQ(skinned[0].mPosition[0], 9.f);
        EXPECT_FLOAT_EQ(skinned[0].mPosition[1], -1.f);
        EXPECT_FLOAT_EQ(skinned[1].mPosition[0], 11.f);
        EXPECT_FLOAT_EQ(skinned[1].mPosition[1], -1.f);
        EXPECT_FLOAT_EQ(skinned[2].mPosition[0], 10.f);
        EXPECT_FLOAT_EQ(skinned[2].mPosition[1], 1.f);

        value.mRing->begin(1);
        std::shared_ptr<RayBatch> batch = std::make_shared<RayBatch>();
        batch->mRequests.resize(1);
        batch->mRays.resize(1);
        batch->mRays[0].mOrigin[0] = 10;
        batch->mRays[0].mOrigin[2] = 1;
        batch->mRays[0].mDelta[2] = -2;
        RayBatch::GpuTask rayTask{};
        rayTask.mMeta[0] = 0;
        rayTask.mMeta[1] = indexOffset;
        rayTask.mMeta[2] = vertexOffset;
        rayTask.mMeta[3] = 1;
        rayTask.mRows[0][0] = 1;
        rayTask.mRows[1][1] = 1;
        rayTask.mRows[2][2] = 1;
        batch->mTasks.push_back(rayTask);
        batch->mMaxTriangles = 1;
        ASSERT_TRUE(GpuSceneVkFixture::ray(*scene.mScene, batch));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        Vulkan::check(
            vmaInvalidateAllocation(value.mDevice->allocator(), device.mHit.mMemory, 0, sizeof(RayBatch::GpuHit)),
            "vmaInvalidateAllocation");
        ASSERT_NE(device.mHit.mMapped, nullptr);
        const auto& hit = *static_cast<const RayBatch::GpuHit*>(device.mHit.mMapped);
        EXPECT_EQ(hit.mTask, 0u);
        EXPECT_EQ(hit.mTriangle, 0u);
        EXPECT_NEAR(static_cast<float>(hit.mRatio) / 4294967040.f, 0.5f, 0.0001f);
        const float baryX = std::bit_cast<float>(hit.mBaryX);
        const float baryY = std::bit_cast<float>(hit.mBaryY);
        EXPECT_NEAR(baryX, 0.25f, 0.0001f);
        EXPECT_NEAR(baryY, 0.5f, 0.0001f);
        EXPECT_NEAR(std::bit_cast<float>(hit.mNormalX), 0.f, 0.0001f);
        EXPECT_NEAR(std::bit_cast<float>(hit.mNormalY), 0.f, 0.0001f);
        EXPECT_NEAR(std::bit_cast<float>(hit.mNormalZ), 1.f, 0.0001f);
    }

    TEST_F(MWRenderGpuSceneVk, releases_an_unrecorded_callback_rig)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(makeRig(*program, true));
        scene.mScene->capture(*root, GpuProducer::Animation);
        ASSERT_EQ(GpuSceneVkFixture::skinMeshes(*scene.mScene), 1u);

        // The rig leaves before any view records it.
        root = nullptr;
        GpuSceneVkFixture::update(*scene.mScene, 1);
        EXPECT_EQ(GpuSceneVkFixture::skinMeshes(*scene.mScene), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, owns_placement_and_poses)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(makeRig(*program, false));
        scene.mScene->capture(*root, GpuProducer::Object);
        std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*root, ~0u, false);
        ASSERT_NE(tmpl, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*tmpl, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 1u);
        osg::ref_ptr<osg::Node> node = scene.mScene->createChunk(
            std::move(instances), osg::BoundingSphere(osg::Vec3f(), 1.f), false, GpuProducer::Animation);
        auto* chunk = dynamic_cast<GpuChunkNode*>(node.get());
        ASSERT_NE(chunk, nullptr);
        ASSERT_TRUE(GpuSceneVkFixture::preparePlacement(*scene.mScene, 0, *chunk));
        GpuSceneVkFixture::overwritePoses(*scene.mScene, 0, 0, 7.f);
        const auto [skinVertex, skinCount] = GpuSceneVkFixture::skinRange(*scene.mScene);
        ASSERT_GE(skinVertex, 0);
        ASSERT_EQ(skinCount, 3u);

        GpuSceneVkFixture::Placement wrong{};
        device.mVertex.mHost = true;
        value.mRing->begin(0);
        device.mBatchCount = 1;
        device.mSlotCount = 1;
        device.mCommandCount = 1;
        ASSERT_TRUE(device.resizeViews(1, 1, 0));
        ASSERT_TRUE(device.grow(device.mView, sizeof(GpuSceneVkFixture::View)));
        ASSERT_TRUE(device.grow(device.mPlacements[0], sizeof(wrong)));
        ASSERT_TRUE(device.grow(device.mPlacements[1], sizeof(wrong)));
        device.stream(device.mPlacements[0], &wrong, sizeof(wrong));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        ASSERT_EQ(device.mPlacementIndex, 0u);
        value.mRing->begin(1);
        scene.mScene->sealFrame(0);
        const auto sealed = GpuSceneVkFixture::sealed(*scene.mScene, 0);
        ASSERT_EQ(sealed.size(), 1u);
        ASSERT_NE(sealed[0], nullptr);
        ASSERT_FALSE(sealed[0]->mPoses.mMatrices.empty());
        EXPECT_FLOAT_EQ(sealed[0]->mPoses.mMatrices[0].mCols[0][3], 7.f);
        GpuSceneVkFixture::overwritePoses(*scene.mScene, 0, 4, 50.f);
        scene.mScene->recordFrame(0, 1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::vector<std::uint32_t> counts;
        device.readCounts(counts);
        ASSERT_EQ(counts.size(), 1u);
        EXPECT_EQ(counts[0], 1u);
        const std::span<const GpuSceneVkFixture::Vertex> vertices
            = mapArena<GpuSceneVkFixture::Vertex>(value, device.mVertex, skinVertex, skinCount);
        EXPECT_FLOAT_EQ(vertices[0].mPosition[0], 7.f);
        EXPECT_FLOAT_EQ(vertices[1].mPosition[0], 8.f);
    }

    /// One bone and a rig; an ordered rig draws part by part.
    osg::ref_ptr<SceneUtil::PositionAttitudeTransform> makeBonedActor(
        osg::Program& program, float x, bool ordered, osg::ref_ptr<osg::MatrixTransform>& bone)
    {
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        bone = new osg::MatrixTransform;
        bone->setName("bone");
        bone->setMatrix(osg::Matrixf::translate(10.f, 0.f, 0.f));
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(bone);
        osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(program, ordered);
        // The skin path ends at the rig's own name.
        rig->setName("rig");
        skeleton->addChild(rig);
        actor->addChild(skeleton);
        actor->setPosition({ x, 0.f, 0.f });
        return actor;
    }

    TEST_F(MWRenderGpuSceneVk, uploads_only_latest_rig)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        using SkinMatrix = GpuSceneVkFixture::SkinMatrix;
        value.mRing->begin(0);
        device.mSkinMatrix.mHost = true;
        ASSERT_TRUE(device.grow(device.mSkinMatrix, VkDeviceSize{ 128 } * 1024, 0, false));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        bone->setMatrix(osg::Matrixf::translate(10.f, 0.f, 0.f));
        osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(*program, false);
        rig->setName("rig");
        SceneUtil::RigGeometry::BoneInfo info;
        info.mName = "bone";
        info.mBoundSphere = osg::BoundingSpheref({ 0.f, 0.f, 0.f }, 1.f);
        info.mInvBindMatrix = osg::Matrixf::translate(-4.f, 0.f, 0.f);
        rig->setBoneInfo({ info });
        rig->setTransform(osg::Matrixf::translate(2.f, 0.f, 0.f));
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(bone);
        skeleton->addChild(rig);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(skeleton);
        scene.mScene->captureActor(*actor, *actor);
        osg::Group* const root = scene.mScene->getNode();
        root->addChild(actor);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        cullFrame(*root, *view, 20);
        scene.mScene->sealFrame(20);
        rig->setTransform(osg::Matrixf::translate(7.f, 0.f, 0.f));
        cullFrame(*root, *view, 21);
        GpuSceneVkFixture::Pose pose;
        for (const auto& instance : GpuSceneVkFixture::dynamics(*scene.mScene, 21))
            if (instance.mKind == GpuKind::Skinned && instance.mBatch != nullptr)
                pose = instance.mPose;
        ASSERT_EQ(pose.mFrame, 21u);
        unsigned int captured = 0;
        std::vector<osg::Matrixf> expected;
        ASSERT_TRUE(rig->getLatestPalette(captured, expected));
        ASSERT_EQ(expected.size(), 2u);
        EXPECT_EQ(expected[0].getTrans(), osg::Vec3f(7.f, 0.f, 0.f));
        EXPECT_EQ(expected[1].getTrans(), osg::Vec3f(6.f, 0.f, 0.f));

        value.mRing->begin(1);
        scene.mScene->sealFrame(21);
        scene.mScene->recordFrame(21, 1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const std::span<const SkinMatrix> formed
            = mapArena<SkinMatrix>(value, device.mSkinMatrix, pose.mFirst, pose.mCount);
        ASSERT_EQ(formed.size(), expected.size() + 1);
        for (std::size_t entry = 0; entry < expected.size(); ++entry)
            for (int col = 0; col < 3; ++col)
                for (int row = 0; row < 4; ++row)
                    EXPECT_NEAR(formed[entry].mCols[col][row], expected[entry](row, col), 1e-4f);
    }

    TEST_F(MWRenderGpuSceneVk, forgets_dropped_mesh_rigs)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::FrameStamp> stamp = new osg::FrameStamp;
        stamp->setFrameNumber(1);
        // One bone each, with a different inverse bind.
        const auto makeActor = [&](float bind) {
            osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
            bone->setName("bone");
            osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(*program, false);
            rig->setName("rig");
            SceneUtil::RigGeometry::BoneInfo info;
            info.mName = "bone";
            info.mBoundSphere = osg::BoundingSpheref({ 0.f, 0.f, 0.f }, 1.f);
            info.mInvBindMatrix = osg::Matrixf::translate(bind, 0.f, 0.f);
            rig->setBoneInfo({ info });
            osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
            skeleton->addChild(bone);
            skeleton->addChild(rig);
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            actor->addChild(skeleton);
            scene.mScene->captureActor(*actor, *actor);
            osgUtil::UpdateVisitor update;
            update.setFrameStamp(stamp);
            update.setTraversalNumber(1);
            actor->accept(update);
            return actor;
        };
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> dropped = makeActor(-4.f);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> taker = makeActor(-9.f);

        // A batch pose failing on a later part queues this.
        ASSERT_TRUE(GpuSceneVkFixture::poseActor(*scene.mScene, 1, *dropped));
        scene.mScene->removeActor(*dropped);
        GpuSceneVkFixture::update(*scene.mScene, 1);
        ASSERT_EQ(GpuSceneVkFixture::skinMeshes(*scene.mScene), 1u);
        // The next rig gets the freed record and bones.
        ASSERT_TRUE(GpuSceneVkFixture::poseActor(*scene.mScene, 1, *taker));

        const GpuSceneVkFixture::Work work = GpuSceneVkFixture::takeWork(*scene.mScene, 1);
        std::size_t boneUploads = 0;
        for (const auto& rig : work.mRigs)
        {
            if (rig.mBones.empty())
                continue;
            ++boneUploads;
            EXPECT_FLOAT_EQ(rig.mBones[0].mCols[0][3], -9.f);
        }
        EXPECT_EQ(boneUploads, 1u);
    }

    TEST_F(MWRenderGpuSceneVk, forms_moved_palettes_on_the_gpu)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        using SkinMatrix = GpuSceneVkFixture::SkinMatrix;
        // The pose arena regrows host visible for the read back.
        value.mRing->begin(0);
        device.mSkinMatrix.mHost = true;
        ASSERT_TRUE(device.grow(device.mSkinMatrix, VkDeviceSize{ 128 } * 1024, 0, false));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> batchedBone;
        osg::ref_ptr<osg::MatrixTransform> lonebone;
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> batched = makeBonedActor(*program, 3.f, false, batchedBone);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> lone = makeBonedActor(*program, -3.f, true, lonebone);
        scene.mScene->captureActor(*batched, *batched);
        scene.mScene->captureActor(*lone, *lone);
        osg::Group* const root = scene.mScene->getNode();
        root->addChild(batched);
        root->addChild(lone);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        // Culls, seals and records one frame; returns each actor's pose.
        const auto poses = [&](unsigned int frame, std::size_t slot) {
            cullFrame(*root, *view, frame);
            std::array<GpuSceneVkFixture::Pose, 2> found{};
            // The batch carries its pose; the ordered rig skins in place.
            for (const auto& instance : GpuSceneVkFixture::dynamics(*scene.mScene, frame))
                if (instance.mKind == GpuKind::Skinned && instance.mBatch != nullptr)
                    found[0] = instance.mPose;
            const auto skins = GpuSceneVkFixture::skins(*scene.mScene, frame);
            EXPECT_EQ(skins.size(), 1u);
            if (!skins.empty())
                found[1] = skins.front().mPose;
            value.mRing->begin(slot);
            scene.mScene->sealFrame(frame);
            scene.mScene->recordFrame(frame, slot);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            std::array<std::vector<SkinMatrix>, 2> result;
            for (std::size_t i = 0; i < found.size(); ++i)
            {
                EXPECT_EQ(found[i].mFrame, frame);
                const std::span<const SkinMatrix> matrices
                    = mapArena<SkinMatrix>(value, device.mSkinMatrix, found[i].mFirst, found[i].mCount);
                result[i].assign(matrices.begin(), matrices.end());
            }
            return result;
        };
        const auto translation = [](const SkinMatrix& matrix) {
            return osg::Vec3f(matrix.mCols[0][3], matrix.mCols[1][3], matrix.mCols[2][3]);
        };

        const auto first = poses(20, 1);
        // The batch: the rig's transform and bone, then an identity.
        ASSERT_EQ(first[0].size(), 3u);
        EXPECT_EQ(translation(first[0][0]), osg::Vec3f());
        EXPECT_FLOAT_EQ(first[0][0].mCols[1][1], 1.f);
        EXPECT_EQ(translation(first[0][1]), osg::Vec3f(10.f, 0.f, 0.f));
        EXPECT_FLOAT_EQ(first[0][1].mCols[2][2], 1.f);
        EXPECT_EQ(translation(first[0][2]), osg::Vec3f());
        EXPECT_FLOAT_EQ(first[0][2].mCols[0][0], 1.f);
        ASSERT_EQ(first[1].size(), 2u);
        EXPECT_EQ(translation(first[1][1]), osg::Vec3f(10.f, 0.f, 0.f));

        batchedBone->setMatrix(osg::Matrixf::translate(20.f, 0.f, 0.f));
        lonebone->setMatrix(osg::Matrixf::translate(0.f, 30.f, 0.f));
        const auto second = poses(21, 0);
        ASSERT_EQ(second[0].size(), 3u);
        EXPECT_EQ(translation(second[0][1]), osg::Vec3f(20.f, 0.f, 0.f));
        EXPECT_EQ(translation(second[0][2]), osg::Vec3f());
        ASSERT_EQ(second[1].size(), 2u);
        EXPECT_EQ(translation(second[1][1]), osg::Vec3f(0.f, 30.f, 0.f));
    }

    TEST_F(MWRenderGpuSceneVk, grows_the_light_masks_before_the_pose_pass)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        using SkinMatrix = GpuSceneVkFixture::SkinMatrix;
        // The pose arena regrows host visible for the read back.
        value.mRing->begin(0);
        device.mSkinMatrix.mHost = true;
        ASSERT_TRUE(device.grow(device.mSkinMatrix, VkDeviceSize{ 128 } * 1024, 0, false));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> bone;
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = makeBonedActor(*program, 3.f, false, bone);
        scene.mScene->captureActor(*actor, *actor);
        osg::Group* const root = scene.mScene->getNode();
        root->addChild(actor);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        // One frame whose view carries this many light mask words.
        const auto record = [&](unsigned int frame, std::size_t slot, std::size_t masks) {
            cullFrame(*root, *view, frame);
            GpuSceneVkFixture::Pose pose{};
            for (const auto& instance : GpuSceneVkFixture::dynamics(*scene.mScene, frame))
                if (instance.mKind == GpuKind::Skinned && instance.mBatch != nullptr)
                    pose = instance.mPose;
            scene.mScene->sealFrame(frame);
            GpuSceneVkFixture::Cluster cluster;
            cluster.mMasks.assign(masks, 0u);
            EXPECT_TRUE(GpuSceneVkFixture::setCluster(*scene.mScene, frame, view->getCamera(), cluster));
            // An arena grown earlier this frame leaves it stale.
            device.mSetStale = true;
            value.mRing->begin(slot);
            scene.mScene->recordFrame(frame, slot);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            return pose;
        };
        // The mask arena starts at its first size.
        record(40, 1, 1);
        const VkDeviceSize first = device.mLightMask.mCapacity;
        const std::size_t words = static_cast<std::size_t>(first / sizeof(std::uint32_t)) * 2;
        bone->setMatrix(osg::Matrixf::translate(20.f, 0.f, 0.f));
        const GpuSceneVkFixture::Pose pose = record(41, 0, words);
        EXPECT_GE(device.mLightMask.mCapacity, VkDeviceSize{ words } * sizeof(std::uint32_t));

        // The pose pass still formed this frame's palette.
        ASSERT_EQ(pose.mFrame, 41u);
        const std::span<const SkinMatrix> matrices
            = mapArena<SkinMatrix>(value, device.mSkinMatrix, pose.mFirst, pose.mCount);
        ASSERT_EQ(matrices.size(), 3u);
        EXPECT_EQ(osg::Vec3f(matrices[1].mCols[0][3], matrices[1].mCols[1][3], matrices[1].mCols[2][3]),
            osg::Vec3f(20.f, 0.f, 0.f));
    }

    TEST_F(MWRenderGpuSceneVk, binds_uploaded_light_range)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::MatrixTransform> bone;
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = makeBonedActor(*program, 3.f, false, bone);
        scene.mScene->captureActor(*actor, *actor);
        osg::Group* const root = scene.mScene->getNode();
        root->addChild(actor);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        scene.mScene->setPrepassCamera(view->getCamera());

        // The actor's pose pass binds the frame set.
        const auto record = [&](unsigned int frame, std::size_t lights) {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            GpuSceneVkFixture::Cluster cluster;
            cluster.mProjection = osg::Matrixd::perspective(60.0, 1.0, 1.0, 100.0);
            cluster.mScreenRes = osg::Vec2f(64.f, 64.f);
            cluster.mFar = 1000.f;
            cluster.mGrid = osg::Vec3i(2, 2, 2);
            cluster.mWorkGroup = GpuSceneVkFixture::Device::sClusterWorkGroup;
            cluster.mPerCluster = GpuSceneVkFixture::Device::sClusterLights;
            SceneUtil::PointLight light{};
            light.mPosition = osg::Vec4f(0.f, 0.f, -2.f, 1.f);
            light.mRadius = 1.f;
            cluster.mLights.assign(lights, light);
            EXPECT_TRUE(GpuSceneVkFixture::setCluster(*scene.mScene, frame, view->getCamera(), cluster));
            value.mRing->begin(frame % 2);
            scene.mScene->recordFrame(frame, frame % 2);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
        };
        // Unlit frames bind one dummy light and grow all placements.
        for (unsigned int frame = 40; frame < 44; ++frame)
            record(frame, 0);
        record(44, 2);
        ASSERT_TRUE(device.mClusterReady);
        // GPU-assisted validation flags out-of-range reads.
    }

    /// A rig over named bones with its own inverse binds.
    osg::ref_ptr<SceneUtil::RigGeometry> makeBoneRig(
        osg::Program& program, const char* name, std::vector<SceneUtil::RigGeometry::BoneInfo> bones)
    {
        osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(program, false);
        rig->setName(name);
        const std::size_t count = bones.size();
        rig->setBoneInfo(std::move(bones));
        std::vector<SceneUtil::RigGeometry::BoneWeights> influences(3);
        for (std::size_t vertex = 0; vertex < influences.size(); ++vertex)
            influences[vertex].emplace_back(vertex % count, 1.f);
        rig->setInfluences(influences);
        return rig;
    }

    TEST_F(MWRenderGpuSceneVk, forms_palettes_from_a_bone_hierarchy)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        using SkinMatrix = GpuSceneVkFixture::SkinMatrix;
        value.mRing->begin(0);
        device.mSkinMatrix.mHost = true;
        ASSERT_TRUE(device.grow(device.mSkinMatrix, VkDeviceSize{ 128 } * 1024, 0, false));
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);

        // Three bones in a chain, rotated and offset.
        osg::ref_ptr<osg::MatrixTransform> root = new osg::MatrixTransform;
        root->setName("root");
        root->setMatrix(osg::Matrixf::rotate(0.3f, 0.f, 0.f, 1.f) * osg::Matrixf::translate(0.f, 0.f, 10.f));
        osg::ref_ptr<osg::MatrixTransform> arm = new osg::MatrixTransform;
        arm->setName("arm");
        arm->setMatrix(osg::Matrixf::rotate(1.2f, 1.f, 0.f, 0.f) * osg::Matrixf::translate(5.f, 0.f, 0.f));
        osg::ref_ptr<osg::MatrixTransform> hand = new osg::MatrixTransform;
        hand->setName("hand");
        hand->setMatrix(osg::Matrixf::translate(3.f, 1.f, 0.f));
        arm->addChild(hand);
        root->addChild(arm);
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(root);
        const auto bone = [](const char* name, const osg::Matrixf& inverseBind) {
            SceneUtil::RigGeometry::BoneInfo info;
            info.mName = name;
            info.mBoundSphere = osg::BoundingSpheref({ 0.f, 0.f, 0.f }, 1.f);
            info.mInvBindMatrix = inverseBind;
            return info;
        };
        // The first rig lists its bones out of tree order.
        skeleton->addChild(makeBoneRig(*program, "first",
            { bone("hand", osg::Matrixf::translate(-8.f, 0.f, -10.f)),
                bone("root", osg::Matrixf::rotate(0.7f, 0.f, 1.f, 0.f) * osg::Matrixf::translate(1.f, 2.f, 3.f)) }));
        skeleton->addChild(makeBoneRig(*program, "second",
            { bone("arm", osg::Matrixf::rotate(-0.4f, 0.f, 0.f, 1.f) * osg::Matrixf::translate(0.f, -5.f, 0.f)) }));
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(skeleton);
        scene.mScene->captureActor(*actor, *actor);
        osg::Group* const sceneRoot = scene.mScene->getNode();
        sceneRoot->addChild(actor);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*sceneRoot);

        const auto check = [&](unsigned int frame, std::size_t slot) {
            cullFrame(*sceneRoot, *view, frame);
            std::shared_ptr<const GpuSceneVkFixture::ActorBatch> batch;
            GpuSceneVkFixture::Pose pose;
            for (const auto& instance : GpuSceneVkFixture::dynamics(*scene.mScene, frame))
                if (instance.mKind == GpuKind::Skinned && instance.mBatch != nullptr)
                {
                    batch = instance.mBatch;
                    pose = instance.mPose;
                }
            ASSERT_NE(batch, nullptr);
            ASSERT_EQ(pose.mFrame, frame);
            value.mRing->begin(slot);
            scene.mScene->sealFrame(frame);
            scene.mScene->recordFrame(frame, slot);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            const std::span<const SkinMatrix> formed
                = mapArena<SkinMatrix>(value, device.mSkinMatrix, pose.mFirst, pose.mCount);
            std::size_t rigs = 0;
            for (const GpuSceneVkFixture::ActorPart& part : batch->mParts)
            {
                if (part.mRig == nullptr)
                    continue;
                ++rigs;
                unsigned int captured = 0;
                std::vector<osg::Matrixf> palette;
                ASSERT_TRUE(part.mRig->getLatestPalette(captured, palette));
                ASSERT_EQ(palette.size(), part.mMatrixCount);
                const std::uint32_t base = part.mPalette & 0xffffffu;
                for (std::size_t entry = 0; entry < palette.size(); ++entry)
                    for (int col = 0; col < 3; ++col)
                        for (int row = 0; row < 4; ++row)
                            EXPECT_NEAR(formed[base + entry].mCols[col][row], palette[entry](row, col), 1e-4f)
                                << part.mRig->getName() << " entry " << entry << " col " << col << " row " << row;
            }
            EXPECT_EQ(rigs, 2u);
        };
        check(30, 1);
        arm->setMatrix(osg::Matrixf::rotate(-0.9f, 0.f, 1.f, 0.f) * osg::Matrixf::translate(4.f, 2.f, 1.f));
        check(31, 0);
    }

    TEST_F(MWRenderGpuSceneVk, records_the_rigs_of_a_view_s_root_alone)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);

        // The world and a second root, one registered actor each.
        osg::Group* const world = scene.mScene->getNode();
        osg::ref_ptr<osg::Group> other = new osg::Group;
        other->addChild(scene.mScene->addRoot());
        const std::array<float, 2> placed{ 3.f, -3.f };
        for (std::size_t root = 0; root < placed.size(); ++root)
        {
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
            osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
            bone->setName("bone");
            osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
            skeleton->addChild(bone);
            osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(*program, false);
            osg::ref_ptr<osg::Switch> conditional = new osg::Switch;
            conditional->addChild(rig);
            skeleton->addChild(conditional);
            actor->addChild(skeleton);
            actor->setPosition({ placed[root], 0.f, 0.f });
            scene.mScene->captureActor(*actor, *actor, static_cast<GpuScene::Root>(root));
            ASSERT_EQ(rig->getNodeMask(), Mask_GpuProxy);
            (root == 0 ? world : other.get())->addChild(actor);
        }

        osg::ref_ptr<osgUtil::SceneView> worldView = makeCullView(*world);
        osg::ref_ptr<osgUtil::SceneView> otherView = makeCullView(*other);
        cullFrame(*world, *worldView, 5);
        cullFrame(*other, *otherView, 5);

        const auto skinnedAt = [&](const osg::Camera* camera) {
            std::vector<float> result;
            for (const auto& instance : GpuSceneVkFixture::viewDynamics(*scene.mScene, 5, camera))
                if (instance.mKind == GpuKind::Skinned)
                    result.push_back(static_cast<float>(instance.mWorld.getTrans().x()));
            return result;
        };
        EXPECT_EQ(skinnedAt(worldView->getCamera()), std::vector<float>{ 3.f });
        EXPECT_EQ(skinnedAt(otherView->getCamera()), std::vector<float>{ -3.f });
    }

    /// SceneUtil::attach's layout for a part on a left bone.
    osg::ref_ptr<osg::PositionAttitudeTransform> mirrorPart(osg::Node& part)
    {
        osg::ref_ptr<osg::PositionAttitudeTransform> mirror = new osg::PositionAttitudeTransform;
        mirror->setScale({ -1.f, 1.f, 1.f });
        mirror->getOrCreateStateSet()->setAttributeAndModes(
            new osg::FrontFace(osg::FrontFace::CLOCKWISE), osg::StateAttribute::ON);
        mirror->addChild(&part);
        return mirror;
    }

    TEST_F(MWRenderGpuSceneVk, keeps_mirrored_part_faces)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> cold = makeColdProgram(scene);
        ASSERT_NE(cold, nullptr);
        const auto culled = [&](float left, float alpha) {
            TransparencySurface part = makeColdSurface(*cold, left, alpha);
            part.mGeometry->getOrCreateStateSet()->setMode(
                GL_CULL_FACE, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
            return part;
        };
        // Mirrored, they cover columns 83-96 and 47-60.
        TransparencySurface glowing = culled(-72.f, 0.5f);
        TransparencySurface inner = culled(-8.f, 0.5f);
        // Its outer face looks away from the camera.
        auto& corners = *static_cast<osg::Vec3Array*>(inner.mGeometry->getVertexArray());
        std::reverse(corners.begin(), corners.end());
        corners.dirty();
        // Unmirrored at columns 16 to 29.
        TransparencySurface upright = culled(-72.f, 0.25f);

        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        skeleton->addChild(bone);
        osg::ref_ptr<SceneUtil::RigGeometry> rig = makeRig(*cold, false);
        // The skin path ends at the rig's own name.
        rig->setName("rig");
        skeleton->addChild(rig);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(skeleton);
        // Enchanted parts glow through an updater, off the batch.
        const std::array<osg::ref_ptr<osg::Node>, 3> enchanted{ mirrorPart(*glowing.mRoot), mirrorPart(*inner.mRoot),
            upright.mRoot };
        for (const osg::ref_ptr<osg::Node>& part : enchanted)
        {
            part->addUpdateCallback(new TestTransparencyUpdater(1.f, 1.f));
            bone->addChild(part);
        }
        scene.mScene->captureActor(*actor, *actor);
        EXPECT_FALSE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *glowing.mGeometry));
        EXPECT_FALSE(GpuSceneVkFixture::actorBatched(*scene.mScene, *actor, *inner.mGeometry));
        osg::Group* root = scene.mScene->getNode();
        root->addChild(actor);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto render = [&](unsigned int frame) {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            return renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
        };
        constexpr float clear = 0.73f;
        constexpr std::size_t row = 8;

        const RenderedScene facing = render(0);
        ASSERT_EQ(facing.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(facing, 90, row, 0.5f);
        expectAlpha(facing, 54, row, clear);
        expectAlpha(facing, 22, row, 0.25f);

        // Turning makes only the inner face face the camera.
        actor->setAttitude(osg::Quat(osg::PI, osg::Y_AXIS));
        const RenderedScene turned = render(1);
        ASSERT_EQ(turned.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        for (const std::size_t column : { 22u, 90u })
        {
            SCOPED_TRACE(column);
            expectAlpha(turned, column, row, clear);
        }
        expectAlpha(turned, 58, row, 0.5f);
    }
}
