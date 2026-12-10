#include <gtest/gtest.h>

#include <osg/Geometry>

#include <components/sceneutil/waterutil.hpp>

#include <map>
#include <utility>

namespace
{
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
