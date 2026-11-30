// Real existing head-only NPC attachment transitions; no player/device-switch claim.
#include <apps/openmw/mwbase/environment.hpp>
#include <apps/openmw/mwclass/npc.hpp>
#include <apps/openmw/mwmechanics/npcstats.hpp>
#include <apps/openmw/mwrender/npcanimation.hpp>
#include <apps/openmw/mwworld/class.hpp>
#include <apps/openmw/mwworld/esmstore.hpp>
#include <apps/openmw/mwworld/inventorystore.hpp>
#include <apps/openmw/mwworld/livecellref.hpp>
#include <apps/openmw/mwworld/worldimp.hpp>

#include <components/esm3/loadbody.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/misc/nativejobpool.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/settings/values.hpp>
#include <components/testing/util.hpp>

#include <gtest/gtest.h>
#include <osg/Geometry>
#include <osg/NodeCallback>
#include <osg/Program>
#include <osg/Uniform>
#include <osgAnimation/Bone>
#include <osgDB/ReaderWriter>
#include <osgDB/Registry>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace
{
    constexpr const char* sMarker = "review_inherited_head_marker";

    // The reader's unique extension cannot replace an installed reader.
    class ReviewNpcReader final : public osgDB::ReaderWriter
    {
    public:
        ReviewNpcReader() { supportsExtension("omwreviewnpc", "isolated NPC transition fixture"); }

        ReadResult readNode(std::istream& input, const Options*) const override
        {
            std::string kind;
            input >> kind;
            osg::ref_ptr<SceneUtil::Skeleton> root = new SceneUtil::Skeleton;
            if (kind == "skeleton")
            {
                osg::ref_ptr<osgAnimation::Bone> head = new osgAnimation::Bone;
                head->setName("Head");
                root->addChild(head);
                return root.release();
            }
            if (kind != "head")
                return ReadResult::ERROR_IN_READING_FILE;

            osg::ref_ptr<osg::Group> owner = new osg::Group;
            owner->setName("Discarded ancestor");
            owner->getOrCreateStateSet()->addUniform(new osg::Uniform(sMarker, 37.f));
            root->addChild(owner);
            osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
            const std::array points{ osg::Vec3f(-1, 0, 0), osg::Vec3f(1, 0, 0), osg::Vec3f(0, 0, 2) };
            geometry->setVertexArray(new osg::Vec3Array(points.begin(), points.end()));
            geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
            osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
            rig->setName("Tri Head");
            rig->setSourceGeometry(geometry);
            std::vector<SceneUtil::RigGeometry::BoneInfo> bones(1);
            bones[0].mName = "Head";
            bones[0].mInvBindMatrix.makeIdentity();
            bones[0].mBoundSphere = osg::BoundingSpheref(osg::Vec3f(), 4.f);
            rig->setBoneInfo(std::move(bones));
            rig->setInfluences({ { { 0, 1.f } }, { { 0, 1.f } }, { { 0, 1.f } } });
            owner->addChild(rig);
            return root.release();
        }
    };

    struct ReviewReaderRegistration
    {
        osg::ref_ptr<ReviewNpcReader> mReader = new ReviewNpcReader;
        ReviewReaderRegistration() { osgDB::Registry::instance()->addReaderWriter(mReader); }
        ~ReviewReaderRegistration() { osgDB::Registry::instance()->removeReaderWriter(mReader); }
    };

    // As in testmagicbindings.cpp, only the actor's service/data boundary is
    // controlled. Use the native NpcStats and InventoryStore implementations.
    class ReviewNpcClass final : public MWWorld::Class
    {
        MWMechanics::NpcStats& mStats;
        MWWorld::InventoryStore& mInventory;

    public:
        ReviewNpcClass(MWMechanics::NpcStats& stats, MWWorld::InventoryStore& inventory)
            : Class(ESM::NPC::sRecordId), mStats(stats), mInventory(inventory) {}
        bool isActor() const override { return true; }
        bool isNpc() const override { return true; }
        std::string_view getName(const MWWorld::ConstPtr&) const override { return "head transition fixture"; }
        MWMechanics::NpcStats& getNpcStats(const MWWorld::Ptr&) const override { return mStats; }
        MWMechanics::CreatureStats& getCreatureStats(const MWWorld::Ptr&) const override { return mStats; }
        MWWorld::ContainerStore& getContainerStore(const MWWorld::Ptr&) const override { return mInventory; }
        MWWorld::InventoryStore& getInventoryStore(const MWWorld::Ptr&) const override { return mInventory; }
        bool hasInventoryStore(const MWWorld::ConstPtr&) const override { return true; }
    };

    class ReviewNpcAnimation : public MWRender::NpcAnimation
    {
    public:
        using NpcAnimation::NpcAnimation;
        osg::MatrixTransform* headBone() { return getNodeMap().at("Head"); }

        // Seed native state and a registered callback, without pretending that
        // a real animation clip was evaluated. A full rebuild would clear these.
        void seedRetainedState(osg::NodeCallback* callback)
        {
            auto& state = mStates["review-state"];
            state.setTime(3.25f);
            state.mPlaying = true;
            mAnimationTimePtr[0]->setTimePtr(state.mTime);
            headBone()->addUpdateCallback(callback);
            mActiveControllers.emplace_back(headBone(), callback);
        }
        const void* clockSource() const { return mAnimationTimePtr[0].get(); }
        const void* clockStorage() const { return mAnimationTimePtr[0]->getTimePtr().get(); }
        float retainedTime() const { return mStates.at("review-state").getTime(); }
        bool retainedController(const osg::Callback* callback) const
        {
            return std::any_of(mActiveControllers.begin(), mActiveControllers.end(),
                [callback](const auto& item) { return item.second == callback; });
        }
    };

    osg::ref_ptr<SceneUtil::RigGeometry> reviewHead(osg::Node& root)
    {
        struct Find final : osg::NodeVisitor
        {
            osg::ref_ptr<SceneUtil::RigGeometry> mRig;
            unsigned mCount = 0;
            Find() : NodeVisitor(TRAVERSE_ALL_CHILDREN) { setNodeMaskOverride(~0u); }
            void apply(osg::Drawable& drawable) override
            {
                if (auto* rig = dynamic_cast<SceneUtil::RigGeometry*>(&drawable))
                {
                    mRig = rig;
                    ++mCount;
                }
            }
        } find;
        root.accept(find);
        EXPECT_EQ(find.mCount, 1u);
        return find.mRig;
    }

    bool reviewHasMarker(const osg::Node& node)
    {
        const auto paths = node.getParentalNodePaths();
        if (paths.size() != 1)
            return false;
        for (const osg::Node* ancestor : paths.front())
            if (const auto* state = ancestor->getStateSet())
                if (const auto* marker = state->getUniform(sMarker))
                {
                    float value = 0;
                    return marker->get(value) && value == 37.f;
                }
        return false;
    }

    bool reviewHasCallback(const osg::Node& node, const osg::Callback* expected)
    {
        for (const osg::Callback* callback = node.getUpdateCallback(); callback;
             callback = callback->getNestedCallback())
            if (callback == expected)
                return true;
        return false;
    }

    TEST(AttachmentShaderRegression, ExistingHeadOnlyNpcRefreshKeepsSkeletonAndNativeState)
    {
        MWBase::Environment environment;
        Misc::NativeJobPool jobs{ 0, 1 };
        environment.setNativeJobPool(jobs);
        // Only PRNG/store services are used; do not call init/setupPlayer.
        MWWorld::World world{ nullptr, -1, {}, {} };
        environment.setWorld(world);
        environment.setESMStore(world.getStore());
        environment.setWorldModel(world.getWorldModel());
        MWClass::Npc::registerSelf();

        struct RestoreSettings
        {
            bool mAdditional = Settings::game().mUseAdditionalAnimSources.get();
            VFS::Path::Normalized mBase = Settings::models().mBaseanim.get();
            VFS::Path::Normalized mXBase = Settings::models().mXbaseanim.get();
            ~RestoreSettings()
            {
                Settings::game().mUseAdditionalAnimSources.set(mAdditional);
                Settings::models().mBaseanim.set(mBase);
                Settings::models().mXbaseanim.set(mXBase);
            }
        } restore;
        Settings::game().mUseAdditionalAnimSources.set(false);
        Settings::models().mBaseanim.set(VFS::Path::Normalized("meshes/review_skeleton.omwreviewnpc"));
        Settings::models().mXbaseanim.set(VFS::Path::Normalized());

        TestingOpenMW::VFSTestFile skeletonFile("skeleton"), headFile("head");
        auto vfs = TestingOpenMW::createTestVFS({
            { VFS::Path::Normalized("meshes/review_skeleton.omwreviewnpc"), &skeletonFile },
            { VFS::Path::Normalized("meshes/review_head.omwreviewnpc"), &headFile },
        });
        ReviewReaderRegistration reader;
        Resource::ResourceSystem resources(vfs.get(), 0, nullptr);
        auto& scenes = *resources.getSceneManager();
        scenes.setRetainRigState(false);
        const auto directory = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(directory / "compatibility");
        for (const char* extension : { ".vert", ".frag" })
            std::ofstream(directory / "compatibility" / (std::string("objects") + extension))
                << "#version 120\nvoid main() {}\n";
        scenes.setShaderPath(directory);

        ESM::Race race;
        race.blank();
        race.mId = ESM::RefId::stringRefId("review-head-race");
        world.getStore().insertStatic(race);
        ESM::BodyPart head;
        head.blank();
        head.mId = ESM::RefId::stringRefId("review-head-part");
        head.mRace = race.mId;
        head.mData.mPart = ESM::BodyPart::MP_Head;
        head.mData.mType = ESM::BodyPart::MT_Skin;
        head.mModel = "review_head.omwreviewnpc";
        world.getStore().insertStatic(head);
        ESM::NPC npc;
        npc.blank();
        npc.mId = ESM::RefId::stringRefId("review-head-npc");
        npc.mRace = race.mId;
        npc.mHead = head.mId;
        npc.mFlags &= ~ESM::NPC::Female;
        const ESM::NPC* base = world.getStore().insertStatic(npc);
        ESM::CellRef cellRef;
        cellRef.blank();
        cellRef.mRefID = npc.mId;
        MWWorld::LiveCellRef<ESM::NPC> live(cellRef, base);
        MWMechanics::NpcStats stats;
        MWWorld::InventoryStore inventory;
        ReviewNpcClass actorClass(stats, inventory);
        live.mClass = &actorClass;
        osg::ref_ptr<osg::Group> parent = new osg::Group;
        ReviewNpcAnimation animation(MWWorld::Ptr(&live), parent, &resources, true,
            MWRender::NpcAnimation::VM_HeadOnly, 60.f);

        osg::ref_ptr<osg::Group> root = animation.getObjectRoot();
        osg::ref_ptr<osg::MatrixTransform> bone = animation.headBone();
        osg::ref_ptr<osg::NodeCallback> controller = new osg::NodeCallback;
        animation.seedRetainedState(controller);
        osg::ref_ptr<osg::Group> boneEffect = new osg::Group;
        boneEffect->setName("retained bone-attached sentinel");
        bone->addChild(boneEffect);
        const void* source = animation.clockSource();
        const void* storage = animation.clockStorage();
        auto previous = reviewHead(*root); // Own old node; prevent address reuse.
        ASSERT_NE(previous, nullptr);
        EXPECT_FALSE(reviewHasMarker(*previous));

        for (bool retain : { true, false, true })
        {
            scenes.setRetainRigState(retain);
            // Real transition hook, without a Vulkan device or fake GpuScene.
            animation.setGpuScene(nullptr);
            EXPECT_EQ(animation.getObjectRoot(), root);
            EXPECT_EQ(animation.headBone(), bone);
            EXPECT_TRUE(bone->containsNode(boneEffect));
            EXPECT_TRUE(reviewHasCallback(*bone, controller));
            EXPECT_TRUE(animation.retainedController(controller));
            EXPECT_EQ(animation.clockSource(), source);
            EXPECT_EQ(animation.clockStorage(), storage);
            EXPECT_FLOAT_EQ(animation.retainedTime(), 3.25f);
            auto current = reviewHead(*root);
            ASSERT_NE(current, nullptr);
            EXPECT_NE(current, previous);
            EXPECT_EQ(reviewHasMarker(*current), retain);
            animation.setGpuScene(nullptr); // Same policy must not churn parts.
            EXPECT_EQ(reviewHead(*root), current);
            previous = current;
        }
    }
}
