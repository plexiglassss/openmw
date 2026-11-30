#include <components/myguiplatform/guibatch.hpp>

#include <array>
#include <vector>

#include <osg/BlendFunc>
#include <osg/StateSet>
#include <osg/Texture2D>

#include <gtest/gtest.h>

namespace
{
    using namespace MyGUIPlatform;

    osg::ref_ptr<osg::StateSet> blendState(osg::BlendFunc::BlendFuncMode source, osg::BlendFunc::BlendFuncMode target)
    {
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setAttributeAndModes(new osg::BlendFunc(source, target));
        return state;
    }

    GuiVertex makeVertex(float x)
    {
        GuiVertex vertex{};
        vertex.mPosition[0] = x;
        return vertex;
    }

    TEST(MyGUIPlatformGuiBatch, reads_the_blend_key_from_a_state_set)
    {
        EXPECT_EQ(guiBlend(nullptr), GuiBlend::Over);
        EXPECT_EQ(guiBlend(osg::ref_ptr<osg::StateSet>(new osg::StateSet)), GuiBlend::Over);
        EXPECT_EQ(guiBlend(blendState(osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ONE)), GuiBlend::Additive);
        EXPECT_EQ(
            guiBlend(blendState(osg::BlendFunc::ONE, osg::BlendFunc::ONE_MINUS_SRC_ALPHA)), GuiBlend::Premultiplied);
        EXPECT_EQ(guiBlend(blendState(osg::BlendFunc::SRC_ALPHA, osg::BlendFunc::ONE_MINUS_SRC_ALPHA)), GuiBlend::Over);
        // An unknown function falls back on over.
        EXPECT_EQ(guiBlend(blendState(osg::BlendFunc::DST_COLOR, osg::BlendFunc::ZERO)), GuiBlend::Over);
    }

    TEST(MyGUIPlatformGuiBatch, merges_neighbours_that_share_a_draw)
    {
        osg::ref_ptr<osg::Texture2D> first = new osg::Texture2D;
        osg::ref_ptr<osg::Texture2D> second = new osg::Texture2D;
        const std::array<GuiVertex, 3> source{ makeVertex(1.f), makeVertex(2.f), makeVertex(3.f) };

        std::vector<GuiBatch> batches;
        batches.push_back({ first, source.data(), 2, GuiBlend::Over });
        batches.push_back({ first, source.data(), 3, GuiBlend::Over });
        batches.push_back({ first, source.data(), 1, GuiBlend::Additive });
        batches.push_back({ second, source.data(), 1, GuiBlend::Additive });
        batches.push_back({ second, source.data(), 2, GuiBlend::Additive });
        EXPECT_EQ(guiVertexCount(batches), 9u);

        std::vector<GuiVertex> vertices(guiVertexCount(batches));
        std::vector<GuiDraw> draws;
        EXPECT_EQ(copyGuiBatches(batches, vertices, draws), 9u);
        ASSERT_EQ(draws.size(), 3u);
        EXPECT_EQ(draws[0].mTexture, first);
        EXPECT_EQ(draws[0].mBlend, GuiBlend::Over);
        EXPECT_EQ(draws[0].mFirst, 0u);
        EXPECT_EQ(draws[0].mCount, 5u);
        EXPECT_EQ(draws[1].mTexture, first);
        EXPECT_EQ(draws[1].mBlend, GuiBlend::Additive);
        EXPECT_EQ(draws[1].mFirst, 5u);
        EXPECT_EQ(draws[1].mCount, 1u);
        EXPECT_EQ(draws[2].mTexture, second);
        EXPECT_EQ(draws[2].mFirst, 6u);
        EXPECT_EQ(draws[2].mCount, 3u);
        // The copy follows the batch order.
        EXPECT_EQ(vertices[0].mPosition[0], 1.f);
        EXPECT_EQ(vertices[2].mPosition[0], 1.f);
        EXPECT_EQ(vertices[6].mPosition[0], 1.f);
        EXPECT_EQ(vertices[8].mPosition[0], 2.f);
    }

    TEST(MyGUIPlatformGuiBatch, skips_a_batch_without_vertices)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        const std::array<GuiVertex, 2> source{ makeVertex(1.f), makeVertex(2.f) };

        std::vector<GuiBatch> batches;
        batches.push_back({ texture, nullptr, 4, GuiBlend::Over });
        batches.push_back({ texture, source.data(), 2, GuiBlend::Over });
        EXPECT_EQ(guiVertexCount(batches), 2u);

        std::vector<GuiVertex> vertices(2);
        std::vector<GuiDraw> draws;
        EXPECT_EQ(copyGuiBatches(batches, vertices, draws), 2u);
        ASSERT_EQ(draws.size(), 1u);
        EXPECT_EQ(draws[0].mFirst, 0u);
        EXPECT_EQ(draws[0].mCount, 2u);
    }

    TEST(MyGUIPlatformGuiBatch, stops_at_the_end_of_the_buffer)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        const std::array<GuiVertex, 3> source{ makeVertex(1.f), makeVertex(2.f), makeVertex(3.f) };

        std::vector<GuiBatch> batches;
        batches.push_back({ texture, source.data(), 3, GuiBlend::Over });
        batches.push_back({ texture, source.data(), 3, GuiBlend::Over });

        std::vector<GuiVertex> vertices(4);
        std::vector<GuiDraw> draws;
        EXPECT_EQ(copyGuiBatches(batches, vertices, draws), 4u);
        ASSERT_EQ(draws.size(), 1u);
        EXPECT_EQ(draws[0].mCount, 4u);
    }

    TEST(MyGUIPlatformGuiBatchRing, draws_the_list_its_cull_wrote_after_vulkan_frames)
    {
        for (std::size_t vulkanFrames = 0; vulkanFrames <= GuiBatchRing::sSize; ++vulkanFrames)
        {
            GuiBatchRing ring;
            const std::size_t first = ring.write();
            EXPECT_EQ(ring.read(), first);
            for (std::size_t frame = 0; frame < vulkanFrames; ++frame)
            {
                ring.write();
                ring.collect();
            }
            // A lagging draw reads a list the next cull rewrites.
            const std::size_t written = ring.write();
            EXPECT_EQ(ring.read(), written) << vulkanFrames << " Vulkan frames";
        }
    }
}
