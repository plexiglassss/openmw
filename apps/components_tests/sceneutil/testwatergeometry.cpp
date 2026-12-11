#include <gtest/gtest.h>

#include <osg/Geometry>

#include <components/sceneutil/waterutil.hpp>
#include <components/sceneutil/watershore.hpp>

#include <map>
#include <utility>

namespace
{
    TEST(WaterShore, ConservativeDepthPreservesOceanAndProtectsSharedBorders)
    {
        using Field = SceneUtil::WaterShoreField;
        const auto depth = [](const auto& encoded, int x, int y) {
            return (static_cast<int>(encoded[(y * Field::Size + x) * Field::Channels]) - 128) * 2;
        };
        Field field;
        EXPECT_EQ(depth(field.encode(0.f), 0, 0), 0);
        std::vector<float> ocean(Field::CellSamples * Field::CellSamples, -512.f);
        for (int y = 0; y < Field::Cells; ++y)
            for (int x = 0; x < Field::Cells; ++x)
                field.mergeCell(x, y, ocean, 0.f);
        auto deep = field.encode(0.f);
        ASSERT_EQ(deep.size(), Field::Size * Field::Size * Field::Channels);
        for (std::size_t i = 0; i < deep.size(); i += Field::Channels)
        {
            EXPECT_EQ(deep[i], 255);
            EXPECT_EQ(deep[i + 1], Field::SignatureG);
            EXPECT_EQ(deep[i + 2], Field::SignatureB);
            EXPECT_EQ(deep[i + 3], 255);
        }
        // Mismatching shared border still takes the higher terrain corner.
        // Unlike the earlier one-ring dilation, adjacent underwater points
        // keep their real clearance, rather than inheriting the dry point.
        ocean[32 * Field::CellSamples + 64] = 32.f;
        field.mergeCell(1, 1, ocean, 0.f);
        auto shore = field.encode(0.f);
        EXPECT_EQ(depth(shore, 128, 96), -32);
        EXPECT_EQ(depth(shore, 127, 96), 254);
        EXPECT_EQ(depth(shore, 129, 96), 254);
    }

    TEST(WaterShore, ShallowAndMalformedHeightsRespectTheActualWaterLevel)
    {
        using Field = SceneUtil::WaterShoreField;
        const auto depth = [](const auto& encoded, int x, int y) {
            return (static_cast<int>(encoded[(y * Field::Size + x) * Field::Channels]) - 128) * 2;
        };
        Field field;
        std::vector<float> heights(Field::CellSamples * Field::CellSamples, -60.f);
        field.mergeCell(1, 1, heights, 0.f);
        EXPECT_EQ(depth(field.encode(0.f), 96, 96), 60);
        EXPECT_EQ(depth(field.encode(-60.f), 96, 96), 0);
        EXPECT_EQ(depth(field.encode(-61.f), 96, 96), -2);
        EXPECT_EQ(depth(field.encode(-59.f), 96, 96), 0);
        heights[32 * Field::CellSamples + 32] = std::numeric_limits<float>::quiet_NaN();
        field.mergeCell(1, 1, heights, 0.f);
        EXPECT_EQ(depth(field.encode(0.f), 96, 96), 0);
        Field empty;
        for (int y = 0; y < Field::Cells; ++y)
            for (int x = 0; x < Field::Cells; ++x)
                empty.mergeCell(x, y, {}, 0.f);
        EXPECT_EQ(depth(empty.encode(0.f), 0, 0), 254);
        Field malformed;
        std::vector<float> invalid(2, -512.f);
        malformed.mergeCell(1, 1, invalid, 0.f);
        EXPECT_EQ(depth(malformed.encode(0.f), 96, 96), 0);
        EXPECT_EQ(depth(field.encode(std::numeric_limits<float>::quiet_NaN()), 96, 96), 0);
    }

    TEST(WaterGeometry, OriginalFlatMeshRemainsUnchanged)
    {
        auto geometry = SceneUtil::createWaterGeometry(1228800.f, 40, 900.f);
        ASSERT_TRUE(geometry.valid());
        ASSERT_EQ(geometry->getVertexArray()->getNumElements(), 6400u);
        ASSERT_EQ(geometry->getNumPrimitiveSets(), 1u);
        EXPECT_EQ(geometry->getPrimitiveSet(0)->getMode(), osg::PrimitiveSet::QUADS);
        EXPECT_NE(geometry->getTexCoordArray(0), nullptr);
    }

    TEST(WaterGeometry, DisplacedMeshHasSharedSeamAndConsistentWinding)
    {
        for (int quality = 1; quality <= 3; ++quality)
        {
            constexpr float radius = 901120.f;
            auto geometry = SceneUtil::createDisplacedWaterGeometry(radius, quality);
            ASSERT_TRUE(geometry.valid());
            const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry->getVertexArray());
            ASSERT_NE(vertices, nullptr);
            ASSERT_EQ(geometry->getNumPrimitiveSets(), 1u);
            const auto* indices = dynamic_cast<const osg::DrawElementsUInt*>(geometry->getPrimitiveSet(0));
            ASSERT_NE(indices, nullptr);
            ASSERT_EQ(indices->size() % 3, 0u);
            ASSERT_GT(vertices->size(), 1000u);
            ASSERT_LT(vertices->size(), 70000u);
            EXPECT_EQ(vertices->front(), osg::Vec3f(0.f, 0.f, 0.f));
            const unsigned int sectors = 64u * static_cast<unsigned int>(quality);
            ASSERT_EQ((vertices->size() - 1u) % sectors, 0u);
            std::map<std::pair<unsigned int, unsigned int>, int> edges;
            for (std::size_t i = 0; i < indices->size(); i += 3)
            {
                const unsigned int a = (*indices)[i], b = (*indices)[i + 1], c = (*indices)[i + 2];
                ASSERT_LT(a, vertices->size());
                ASSERT_LT(b, vertices->size());
                ASSERT_LT(c, vertices->size());
                EXPECT_GT((((*vertices)[b] - (*vertices)[a]) ^ ((*vertices)[c] - (*vertices)[a])).z(), 0.f);
                for (auto [x, y] : { std::pair{ a, b }, std::pair{ b, c }, std::pair{ c, a } })
                {
                    if (x > y)
                        std::swap(x, y);
                    ++edges[{ x, y }];
                }
            }
            unsigned int boundary = 0;
            for (const auto& [edge, count] : edges)
            {
                EXPECT_TRUE(count == 1 || count == 2);
                if (count == 1)
                {
                    ++boundary;
                    EXPECT_GE(edge.first, vertices->size() - sectors);
                    EXPECT_GE(edge.second, vertices->size() - sectors);
                }
            }
            EXPECT_EQ(boundary, sectors);
            EXPECT_NEAR(vertices->back().length(), radius, 1.f);
            EXPECT_TRUE(geometry->getUseVertexBufferObjects());
        }
    }
}
