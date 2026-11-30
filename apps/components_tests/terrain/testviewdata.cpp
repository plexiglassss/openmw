#include <components/terrain/quadtreenode.hpp>
#include <components/terrain/viewdata.hpp>

#include <gtest/gtest.h>

#include <vector>

namespace
{
    using namespace Terrain;

    struct TerrainViewDataTest : ::testing::Test
    {
        osg::ref_ptr<QuadTreeNode> mParent = new QuadTreeNode(nullptr, Root, 2.f, osg::Vec2f(1.f, 1.f));
        std::vector<osg::ref_ptr<QuadTreeNode>> mChildren{
            new QuadTreeNode(mParent, SW, 1.f, osg::Vec2f(0.5f, 0.5f)),
            new QuadTreeNode(mParent, SE, 1.f, osg::Vec2f(1.5f, 0.5f)),
            new QuadTreeNode(mParent, NW, 1.f, osg::Vec2f(0.5f, 1.5f)),
            new QuadTreeNode(mParent, NE, 1.f, osg::Vec2f(1.5f, 1.5f)),
        };
        osg::ref_ptr<QuadTreeNode> mOther = new QuadTreeNode(nullptr, Root, 2.f, osg::Vec2f(3.f, 1.f));
        ViewData mView;

        void add(QuadTreeNode& node, bool pending)
        {
            mView.add(&node);
            ViewDataEntry& entry = mView.getEntry(mView.getNumEntries() - 1);
            entry.mRenderingNode = new osg::Group;
            entry.mPending = pending;
        }

        std::vector<osg::Node*> select()
        {
            std::vector<osg::Node*> out;
            mView.selectDrawn(out);
            return out;
        }
    };

    TEST_F(TerrainViewDataTest, keeps_the_parent_until_every_child_is_ready)
    {
        add(*mParent, false);
        add(*mOther, false);
        osg::ref_ptr<osg::Node> parent = mView.getEntry(0).mRenderingNode;
        osg::ref_ptr<osg::Node> other = mView.getEntry(1).mRenderingNode;
        ASSERT_EQ(select().size(), 2u);

        mView.reset();
        for (std::size_t i = 0; i < mChildren.size(); ++i)
            add(*mChildren[i], i == 0);
        add(*mOther, false);
        mView.getEntry(4).mRenderingNode = other;
        const std::vector<osg::Node*> held = select();
        ASSERT_EQ(held.size(), 2u);
        EXPECT_EQ(held[0], parent.get());
        EXPECT_EQ(held[1], other.get());
        EXPECT_EQ(mView.getNumKept(), 2u);

        // A repeat cull keeps the parent while the retry waits.
        EXPECT_EQ(select().size(), 2u);

        mView.getEntry(0).mPending = false;
        const std::vector<osg::Node*> replaced = select();
        ASSERT_EQ(replaced.size(), 5u);
        for (std::size_t i = 0; i < mChildren.size(); ++i)
            EXPECT_EQ(replaced[i], mView.getEntry(static_cast<unsigned>(i)).mRenderingNode.get());
        EXPECT_EQ(mView.getNumKept(), 0u);
        EXPECT_EQ(parent->referenceCount(), 1);
    }

    TEST_F(TerrainViewDataTest, keeps_the_children_under_a_pending_parent)
    {
        for (std::size_t i = 0; i < mChildren.size(); ++i)
            add(*mChildren[i], false);
        std::vector<osg::Node*> children = select();
        ASSERT_EQ(children.size(), 4u);

        mView.reset();
        add(*mParent, true);
        EXPECT_EQ(select(), children);

        mView.getEntry(0).mPending = false;
        const std::vector<osg::Node*> replaced = select();
        ASSERT_EQ(replaced.size(), 1u);
        EXPECT_EQ(replaced[0], mView.getEntry(0).mRenderingNode.get());
    }

    TEST_F(TerrainViewDataTest, leaves_a_new_pending_area_empty)
    {
        add(*mParent, true);
        EXPECT_TRUE(select().empty());
        EXPECT_EQ(mView.getNumKept(), 0u);
    }
}
