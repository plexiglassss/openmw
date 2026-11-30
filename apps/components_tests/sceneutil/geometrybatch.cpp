#include <components/sceneutil/geometrybatch.hpp>

#include <osg/Geometry>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace SceneUtil;

    osg::ref_ptr<osg::Vec2Array> makeCoords(float value)
    {
        osg::ref_ptr<osg::Vec2Array> coords = new osg::Vec2Array;
        coords->push_back(osg::Vec2f(value, value));
        return coords;
    }

    TEST(GeometryBatchSharedUvTest, accepts_repeated_sets)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        const osg::ref_ptr<osg::Vec2Array> first = makeCoords(1.f);
        geometry->setTexCoordArray(0, first, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(1, first, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(2, makeCoords(1.f), osg::Array::BIND_PER_VERTEX);
        EXPECT_TRUE(sharesFirstUv(*geometry));
    }

    TEST(GeometryBatchSharedUvTest, rejects_separate_sets)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setTexCoordArray(0, makeCoords(1.f), osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(1, makeCoords(2.f), osg::Array::BIND_PER_VERTEX);
        EXPECT_FALSE(sharesFirstUv(*geometry));
    }

    TEST(GeometryBatchSharedUvTest, rejects_missing_first_set)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setTexCoordArray(1, makeCoords(1.f), osg::Array::BIND_PER_VERTEX);
        EXPECT_FALSE(sharesFirstUv(*geometry));
    }

    TEST(GeometryBatchSharedUvTest, ignores_tangent_slot)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        osg::ref_ptr<osg::Vec4Array> tangents = new osg::Vec4Array;
        tangents->push_back(osg::Vec4f(1.f, 0.f, 0.f, 1.f));
        geometry->setTexCoordArray(0, makeCoords(1.f), osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(7, tangents, osg::Array::BIND_PER_VERTEX);
        EXPECT_TRUE(sharesFirstUv(*geometry));
    }

    TEST(GeometryBatchColorTest, packs_rgb_colors)
    {
        osg::ref_ptr<osg::Geometry> perVertex = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->push_back(osg::Vec3f(0.f, 0.f, 0.f));
        vertices->push_back(osg::Vec3f(1.f, 0.f, 0.f));
        vertices->push_back(osg::Vec3f(0.f, 1.f, 0.f));
        perVertex->setVertexArray(vertices);
        osg::ref_ptr<osg::Vec3Array> colors = new osg::Vec3Array;
        colors->push_back(osg::Vec3f(-0.2f, 0.25f, 1.2f));
        colors->push_back(osg::Vec3f(0.5f, 0.f, 0.1f));
        colors->push_back(osg::Vec3f(1.f, 1.f, 1.f));
        perVertex->setColorArray(colors, osg::Array::BIND_PER_VERTEX);
        perVertex->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));

        osg::ref_ptr<osg::Geometry> overall = new osg::Geometry;
        overall->setVertexArray(new osg::Vec3Array(*vertices));
        osg::ref_ptr<osg::Vec3Array> overallColor = new osg::Vec3Array;
        overallColor->push_back(osg::Vec3f(0.2f, 0.4f, 0.6f));
        overall->setColorArray(overallColor, osg::Array::BIND_OVERALL);
        overall->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));

        GeometryBatch batch;
        ASSERT_TRUE(batch.add(*perVertex, 7, false));
        ASSERT_TRUE(batch.add(*overall, 9, false));
        const auto& packed = *static_cast<const osg::Vec4ubArray*>(batch.mGeometry->getColorArray());
        ASSERT_EQ(packed.size(), 6u);
        EXPECT_EQ(packed[0], osg::Vec4ub(0, 64, 255, 255));
        EXPECT_EQ(packed[1], osg::Vec4ub(128, 0, 26, 255));
        EXPECT_EQ(packed[2], osg::Vec4ub(255, 255, 255, 255));
        for (std::size_t i = 3; i < packed.size(); ++i)
            EXPECT_EQ(packed[i], osg::Vec4ub(51, 102, 153, 255));
    }

    osg::ref_ptr<osg::Geometry> makeTriangles(const std::vector<unsigned short>& elements)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        vertices->push_back(osg::Vec3f(0.f, 0.f, 0.f));
        vertices->push_back(osg::Vec3f(1.f, 0.f, 0.f));
        vertices->push_back(osg::Vec3f(0.f, 1.f, 0.f));
        geometry->setVertexArray(vertices);
        osg::ref_ptr<osg::DrawElementsUShort> primitives = new osg::DrawElementsUShort(GL_TRIANGLES);
        for (const unsigned short element : elements)
            primitives->push_back(element);
        geometry->addPrimitiveSet(primitives);
        return geometry;
    }

    TEST(GeometryBatchIndexTest, refuses_indices_past_the_vertices)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        EXPECT_FALSE(packGeometry(*makeTriangles({ 0, 1, 5 }), bytes, indices));
    }

    /// Smooth-shaded triangles, normals averaged over their faces.
    std::uint32_t packedPalette(const std::vector<osg::Vec3f>& corners, const std::vector<unsigned short>& elements)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(new osg::Vec3Array(corners.begin(), corners.end()));
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(static_cast<unsigned int>(corners.size()));
        for (std::size_t index = 0; index + 2 < elements.size(); index += 3)
        {
            const osg::Vec3f& a = corners[elements[index]];
            const osg::Vec3f face = (corners[elements[index + 1]] - a) ^ (corners[elements[index + 2]] - a);
            for (std::size_t corner = 0; corner < 3; ++corner)
                (*normals)[elements[index + corner]] += face;
        }
        for (osg::Vec3f& normal : *normals)
            normal.normalize();
        geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        osg::ref_ptr<osg::DrawElementsUShort> primitives = new osg::DrawElementsUShort(GL_TRIANGLES);
        primitives->insert(primitives->end(), elements.begin(), elements.end());
        geometry->addPrimitiveSet(primitives);
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        EXPECT_TRUE(packGeometry(*geometry, bytes, indices));
        return reinterpret_cast<const PackedVertex*>(bytes.data())->mPalette;
    }

    TEST(GeometryBatchFacetTest, marks_only_flat_faces_across_creases)
    {
        constexpr std::uint32_t faceted = 1u << sFacetedBit;
        // A block: flat faces, corner normals 55 degrees off each.
        const std::vector<osg::Vec3f> cube{ { -1.f, -1.f, -1.f }, { 1.f, -1.f, -1.f }, { 1.f, 1.f, -1.f },
            { -1.f, 1.f, -1.f }, { -1.f, -1.f, 1.f }, { 1.f, -1.f, 1.f }, { 1.f, 1.f, 1.f }, { -1.f, 1.f, 1.f } };
        EXPECT_EQ(packedPalette(cube,
                      { 0, 2, 1, 0, 3, 2, 4, 5, 6, 4, 6, 7, 0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6, 1, 2, 6, 1, 6, 5, 0, 4,
                          7, 0, 7, 3 }),
            faceted);
        // A mound: no two triangles share a plane.
        EXPECT_EQ(packedPalette({ { -1.f, -1.f, 0.f }, { 1.f, -1.f, 0.f }, { 1.f, 1.f, 0.f }, { -1.f, 1.f, 0.f },
                                    { 0.f, 0.f, 1.f } },
                      { 0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 0, 4 }),
            0u);
        // Flat strips 50 degrees apart lean only 25 degrees.
        const float drop = std::tan(osg::DegreesToRadians(50.f));
        EXPECT_EQ(packedPalette({ { -2.f, -1.f, -drop }, { -2.f, 1.f, -drop }, { -1.f, -1.f, 0.f }, { -1.f, 1.f, 0.f },
                                    { 1.f, -1.f, 0.f }, { 1.f, 1.f, 0.f }, { 2.f, -1.f, -drop }, { 2.f, 1.f, -drop } },
                      { 0, 2, 1, 1, 2, 3, 2, 4, 3, 3, 4, 5, 4, 6, 5, 5, 6, 7 }),
            0u);
    }

    /// Each vertex's facet bit, given its normal.
    std::vector<bool> packedFacets(const std::vector<osg::Vec3f>& corners, const std::vector<osg::Vec3f>& normals,
        const std::vector<unsigned short>& elements)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(new osg::Vec3Array(corners.begin(), corners.end()));
        geometry->setNormalArray(new osg::Vec3Array(normals.begin(), normals.end()), osg::Array::BIND_PER_VERTEX);
        osg::ref_ptr<osg::DrawElementsUShort> primitives = new osg::DrawElementsUShort(GL_TRIANGLES);
        primitives->insert(primitives->end(), elements.begin(), elements.end());
        geometry->addPrimitiveSet(primitives);
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        std::vector<bool> facets;
        if (!packGeometry(*geometry, bytes, indices))
            return facets;
        const auto* packed = reinterpret_cast<const PackedVertex*>(bytes.data());
        for (std::size_t vertex = 0; vertex < corners.size(); ++vertex)
            facets.push_back(((packed[vertex].mPalette >> sFacetedBit) & 1u) != 0);
        return facets;
    }

    osg::Vec3f unit(osg::Vec3f vector)
    {
        vector.normalize();
        return vector;
    }

    TEST(GeometryBatchFacetTest, keeps_soft_edges_smooth)
    {
        // An octagonal pot: sides 45 degrees apart, rims averaged in.
        std::vector<osg::Vec3f> corners;
        std::vector<osg::Vec3f> normals;
        // The ninth column repeats the first: a texture seam.
        for (int column = 0; column < 9; ++column)
        {
            const float angle = osg::DegreesToRadians(45.f * (column % 8));
            const osg::Vec3f radial(std::cos(angle), std::sin(angle), 0.f);
            for (const float height : { -1.f, 1.f })
            {
                corners.push_back(radial + osg::Vec3f(0.f, 0.f, height));
                normals.push_back(unit(corners.back()));
            }
        }
        const unsigned short bottom = 18;
        const unsigned short top = 19;
        corners.push_back(osg::Vec3f(0.f, 0.f, -1.f));
        normals.push_back(osg::Vec3f(0.f, 0.f, -1.f));
        corners.push_back(osg::Vec3f(0.f, 0.f, 1.f));
        normals.push_back(osg::Vec3f(0.f, 0.f, 1.f));
        std::vector<unsigned short> elements;
        for (unsigned short column = 0; column < 8; ++column)
        {
            const auto low = static_cast<unsigned short>(column * 2);
            const auto next = static_cast<unsigned short>(low + 2);
            const auto rim = static_cast<unsigned short>((column + 1) % 8 * 2);
            elements.insert(elements.end(),
                { low, next, static_cast<unsigned short>(low + 1), static_cast<unsigned short>(low + 1), next,
                    static_cast<unsigned short>(next + 1), bottom, rim, low, top, static_cast<unsigned short>(low + 1),
                    static_cast<unsigned short>(rim + 1) });
        }
        const std::vector<bool> pot = packedFacets(corners, normals, elements);
        ASSERT_EQ(pot.size(), corners.size());
        for (std::size_t vertex = 0; vertex < 18; ++vertex)
            EXPECT_FALSE(pot[vertex]) << "pot side vertex " << vertex;

        // A block whose top folds 3 degrees along its diagonal.
        const float rise = std::sqrt(2.f) * std::tan(osg::DegreesToRadians(3.f));
        const std::vector<osg::Vec3f> block{ { -1.f, -1.f, -1.f }, { 1.f, -1.f, -1.f }, { 1.f, 1.f, -1.f },
            { -1.f, 1.f, -1.f }, { -1.f, -1.f, 1.f }, { 1.f, -1.f, 1.f }, { 1.f, 1.f, 1.f }, { -1.f, 1.f, 1.f },
            { -1.f, -1.f, 1.f }, { 1.f, -1.f, 1.f + rise }, { 1.f, 1.f, 1.f }, { -1.f, 1.f, 1.f } };
        std::vector<osg::Vec3f> blockNormals(block.size());
        std::transform(block.begin(), block.end(), blockNormals.begin(), unit);
        const std::vector<bool> fold = packedFacets(block, blockNormals,
            { 0, 2, 1, 0, 3, 2, 8, 9, 10, 8, 10, 11, 0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6, 1, 2, 6, 1, 6, 5, 0, 4, 7, 0,
                7, 3 });
        ASSERT_EQ(fold.size(), block.size());
        EXPECT_FALSE(fold[8]) << "fold end";
        EXPECT_FALSE(fold[10]) << "fold end";
    }

    TEST(GeometryBatchFacetTest, matches_split_flat_tops)
    {
        // A table: block normals, a fan for its top.
        const std::vector<osg::Vec3f> corners{ { -1.f, -1.f, -1.f }, { 1.f, -1.f, -1.f }, { 1.f, 1.f, -1.f },
            { -1.f, 1.f, -1.f }, { -1.f, -1.f, 1.f }, { 1.f, -1.f, 1.f }, { 1.f, 1.f, 1.f }, { -1.f, 1.f, 1.f },
            { 0.f, 0.f, 1.f } };
        std::vector<osg::Vec3f> normals(corners.size());
        std::transform(corners.begin(), corners.end(), normals.begin(), unit);
        // Its own one-triangle shape fills the missing sector.
        const std::vector<bool> table = packedFacets(corners, normals,
            { 0, 2, 1, 0, 3, 2, 4, 5, 8, 5, 6, 8, 6, 7, 8, 0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6, 1, 2, 6, 1, 6, 5, 0, 4,
                7, 0, 7, 3 });
        const std::vector<bool> sector
            = packedFacets({ corners[7], corners[4], corners[8] }, { normals[7], normals[4], normals[8] }, { 0, 1, 2 });
        ASSERT_EQ(table.size(), corners.size());
        ASSERT_EQ(sector.size(), 3u);
        EXPECT_TRUE(table[4]) << "table top corner";
        EXPECT_EQ(sector[0], table[7]) << "sector corner";
        EXPECT_EQ(sector[1], table[4]) << "sector corner";
        EXPECT_EQ(sector[2], table[8]) << "sector centre";
    }

    struct GeometryFacetCacheTest : testing::Test
    {
        osg::ref_ptr<osg::Geometry> mGeometry = new osg::Geometry;
        GeometryFacets mFacets;
        GeometryFacets mPackFacets;
        PackedGeometry mPack;

        GeometryFacetCacheTest()
        {
            const std::vector<osg::Vec3f> corners{ { 0.f, 0.f, 0.f }, { 1.f, 0.f, 0.f }, { 1.f, 1.f, 0.f },
                { 0.f, 1.f, 0.f } };
            mGeometry->setVertexArray(new osg::Vec3Array(corners.begin(), corners.end()));
            osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(4);
            std::fill(normals->begin(), normals->end(), osg::Vec3f(1.f, 0.f, 0.f));
            mGeometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
            const std::vector<unsigned short> indices{ 0, 1, 2, 0, 2, 3 };
            mGeometry->addPrimitiveSet(new osg::DrawElementsUShort(GL_TRIANGLES, indices.begin(), indices.end()));
        }

        void compare(std::uint32_t palette)
        {
            std::vector<std::uint8_t> cachedBytes, freshBytes;
            std::vector<std::uint32_t> cachedIndices, freshIndices;
            ASSERT_TRUE(packGeometry(*mGeometry, cachedBytes, cachedIndices, &mFacets));
            ASSERT_TRUE(packGeometry(*mGeometry, freshBytes, freshIndices));
            EXPECT_EQ(cachedBytes, freshBytes);
            EXPECT_EQ(cachedIndices, freshIndices);
            EXPECT_EQ(reinterpret_cast<const PackedVertex*>(freshBytes.data())->mPalette, palette);
            comparePack();
        }

        void comparePack()
        {
            std::vector<std::uint8_t> freshBytes;
            std::vector<std::uint32_t> freshIndices;
            const bool fresh = packGeometry(*mGeometry, freshBytes, freshIndices);
            ASSERT_EQ(mPack.pack(*mGeometry, &mPackFacets), fresh);
            if (!fresh)
                return;
            EXPECT_EQ(mPack.getVertices(), freshBytes);
            EXPECT_EQ(mPack.getIndices(), freshIndices);
        }
    };

    TEST_F(GeometryFacetCacheTest, pack_reuses_unchanged_inputs)
    {
        compare(1u << sFacetedBit);
        const std::uint8_t* const packed = mPack.getVertices().data();
        compare(1u << sFacetedBit);
        EXPECT_EQ(mPack.getVertices().data(), packed);
    }

    TEST_F(GeometryFacetCacheTest, pack_detects_attribute_changes)
    {
        osg::ref_ptr<osg::Vec2Array> coords = new osg::Vec2Array(4);
        mGeometry->setTexCoordArray(0, coords, osg::Array::BIND_PER_VERTEX);
        comparePack();
        (*coords)[2] = osg::Vec2f(0.5f, 0.25f);
        comparePack();
        osg::ref_ptr<osg::Vec4ubArray> colors = new osg::Vec4ubArray;
        colors->assign(4, osg::Vec4ub(255, 255, 255, 255));
        mGeometry->setColorArray(colors, osg::Array::BIND_PER_VERTEX);
        comparePack();
        (*colors)[1] = osg::Vec4ub(10, 20, 30, 40);
        comparePack();
        mGeometry->setPrimitiveSetList({ new osg::DrawArrays(GL_TRIANGLES, 1, 3) });
        comparePack();
        static_cast<osg::DrawArrays*>(mGeometry->getPrimitiveSet(0))->setFirst(0);
        comparePack();
    }

    TEST_F(GeometryFacetCacheTest, pack_alternates_buffers)
    {
        osg::ref_ptr<osg::Geometry> first = mGeometry;
        osg::ref_ptr<osg::Geometry> second = new osg::Geometry(*first, osg::CopyOp::DEEP_COPY_ALL);
        (*static_cast<osg::Vec3Array*>(second->getVertexArray()))[3].z() = 3.f;
        for (int frame = 0; frame < 4; ++frame)
        {
            mGeometry = frame % 2 == 0 ? first : second;
            compare(frame % 2 == 0 ? 1u << sFacetedBit : 0u);
        }
    }

    TEST_F(GeometryFacetCacheTest, repeats_identical_geometry)
    {
        compare(1u << sFacetedBit);
        compare(1u << sFacetedBit);
        mGeometry = new osg::Geometry(*mGeometry, osg::CopyOp::DEEP_COPY_ALL);
        compare(1u << sFacetedBit);
        const osg::Vec4f color(0.f, 1.f, 0.f, 1.f);
        mGeometry->setColorArray(new osg::Vec4Array(1, &color), osg::Array::BIND_OVERALL);
        compare(1u << sFacetedBit);
    }

    TEST_F(GeometryFacetCacheTest, detects_position_changes)
    {
        compare(1u << sFacetedBit);
        auto& positions = *static_cast<osg::Vec3Array*>(mGeometry->getVertexArray());
        const unsigned int revision = positions.getModifiedCount();
        positions[3].z() = 3.f;
        EXPECT_EQ(positions.getModifiedCount(), revision);
        compare(0u);
        positions[3].z() = 0.f;
        compare(1u << sFacetedBit);
    }

    TEST_F(GeometryFacetCacheTest, detects_normal_changes)
    {
        compare(1u << sFacetedBit);
        auto& normals = *static_cast<osg::Vec3Array*>(mGeometry->getNormalArray());
        const unsigned int revision = normals.getModifiedCount();
        std::fill(normals.begin(), normals.end(), osg::Vec3f(0.f, 0.f, 1.f));
        EXPECT_EQ(normals.getModifiedCount(), revision);
        compare(0u);
    }

    TEST_F(GeometryFacetCacheTest, detects_topology_changes)
    {
        compare(1u << sFacetedBit);
        auto& indices = *static_cast<osg::DrawElementsUShort*>(mGeometry->getPrimitiveSet(0));
        const unsigned int revision = indices.getModifiedCount();
        indices[4] = indices[5] = 0;
        EXPECT_EQ(indices.getModifiedCount(), revision);
        compare(0u);
        indices.push_back(0);
        indices.push_back(1);
        indices.push_back(20);
        compare(0u);
    }

    TEST_F(GeometryFacetCacheTest, detects_overall_normals)
    {
        compare(1u << sFacetedBit);
        const osg::ref_ptr<osg::Array> perVertex = mGeometry->getNormalArray();
        const osg::Vec3f normal(1.f, 0.f, 0.f);
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(1, &normal);
        mGeometry->setNormalArray(normals, osg::Array::BIND_OVERALL);
        compare(1u << sFacetedBit);
        (*normals)[0] = osg::Vec3f(0.f, 0.f, 1.f);
        compare(0u);
        mGeometry->setNormalArray(nullptr);
        compare(0u);
        mGeometry->setNormalArray(perVertex, osg::Array::BIND_PER_VERTEX);
        compare(1u << sFacetedBit);
    }

    /// A grid of quads, its triangles in a fixed shuffle.
    void makeShuffledGrid(std::size_t side, std::vector<std::uint8_t>& bytes, std::vector<std::uint32_t>& indices)
    {
        const std::size_t corners = side + 1;
        bytes.assign(corners * corners * sizeof(PackedVertex), 0);
        auto* vertices = reinterpret_cast<PackedVertex*>(bytes.data());
        for (std::size_t y = 0; y < corners; ++y)
            for (std::size_t x = 0; x < corners; ++x)
            {
                PackedVertex& vertex = vertices[y * corners + x];
                vertex.mPosition[0] = static_cast<float>(x);
                vertex.mPosition[1] = static_cast<float>(y);
                vertex.mUv[0] = static_cast<float>(y * corners + x);
            }
        std::vector<std::array<std::uint32_t, 3>> triangles;
        for (std::uint32_t y = 0; y < side; ++y)
            for (std::uint32_t x = 0; x < side; ++x)
            {
                const std::uint32_t row = static_cast<std::uint32_t>(corners);
                const std::uint32_t corner = y * row + x;
                triangles.push_back({ corner, corner + 1, corner + row });
                triangles.push_back({ corner + 1, corner + row + 1, corner + row });
            }
        std::uint32_t state = 12345;
        for (std::size_t i = triangles.size() - 1; i > 0; --i)
        {
            state = state * 1664525u + 1013904223u;
            std::swap(triangles[i], triangles[state % (i + 1)]);
        }
        indices.clear();
        for (const auto& triangle : triangles)
            indices.insert(indices.end(), triangle.begin(), triangle.end());
    }

    /// Each triangle's source ids, rotated to start lowest.
    std::vector<std::array<float, 3>> triangleIds(
        const std::vector<std::uint8_t>& bytes, const std::vector<std::uint32_t>& indices)
    {
        const auto* vertices = reinterpret_cast<const PackedVertex*>(bytes.data());
        std::vector<std::array<float, 3>> result;
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            std::array<float, 3> ids
                = { vertices[indices[i]].mUv[0], vertices[indices[i + 1]].mUv[0], vertices[indices[i + 2]].mUv[0] };
            std::rotate(ids.begin(), std::min_element(ids.begin(), ids.end()), ids.end());
            result.push_back(ids);
        }
        return result;
    }

    TEST(GeometryBatchReuseTest, counts_shared_corners_once)
    {
        EXPECT_EQ(countVertexRuns({ 0, 1, 2 }, 3), 3u);
        EXPECT_EQ(countVertexRuns({ 0, 1, 2, 2, 1, 3 }, 4), 4u);
    }

    TEST(GeometryBatchReuseTest, keeps_every_triangle_and_its_winding)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        makeShuffledGrid(24, bytes, indices);
        std::vector<std::array<float, 3>> before = triangleIds(bytes, indices);
        const std::size_t vertexCount = bytes.size() / sizeof(PackedVertex);
        optimizeVertexReuse(bytes, indices);
        ASSERT_EQ(bytes.size(), vertexCount * sizeof(PackedVertex));
        ASSERT_EQ(indices.size(), before.size() * 3);
        for (const std::uint32_t index : indices)
            ASSERT_LT(index, vertexCount);
        std::vector<std::array<float, 3>> after = triangleIds(bytes, indices);
        std::sort(before.begin(), before.end());
        std::sort(after.begin(), after.end());
        EXPECT_EQ(before, after);
    }

    TEST(GeometryBatchReuseTest, runs_fewer_vertex_shaders)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        makeShuffledGrid(24, bytes, indices);
        const std::size_t vertexCount = bytes.size() / sizeof(PackedVertex);
        const std::size_t triangles = indices.size() / 3;
        const std::size_t before = countVertexRuns(indices, vertexCount);
        optimizeVertexReuse(bytes, indices);
        const std::size_t after = countVertexRuns(indices, vertexCount);
        EXPECT_GT(before, 2 * triangles);
        EXPECT_LT(after, triangles);
        // First use orders the vertices.
        std::uint32_t highest = 0;
        for (const std::uint32_t index : indices)
        {
            EXPECT_LE(index, highest + 1);
            highest = std::max(highest, index);
        }
    }

    /// Per coincident group, its copies' rounds in list order.
    std::map<std::array<float, 3>, std::vector<float>> coincidentRounds(
        const std::vector<std::uint8_t>& bytes, const std::vector<std::uint32_t>& indices)
    {
        const auto* vertices = reinterpret_cast<const PackedVertex*>(bytes.data());
        std::map<std::array<float, 3>, std::vector<float>> groups;
        for (std::size_t i = 0; i + 2 < indices.size(); i += 3)
        {
            std::array<float, 3> key
                = { vertices[indices[i]].mUv[0], vertices[indices[i + 1]].mUv[0], vertices[indices[i + 2]].mUv[0] };
            std::sort(key.begin(), key.end());
            groups[key].push_back(vertices[indices[i]].mUv[1]);
        }
        std::erase_if(groups, [](const auto& group) { return group.second.size() < 2; });
        return groups;
    }

    TEST(GeometryBatchReuseTest, keeps_coincident_triangles_in_order)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        makeShuffledGrid(12, bytes, indices);
        const std::vector<std::uint32_t> grid = indices;
        const std::size_t gridVertices = bytes.size() / sizeof(PackedVertex);
        // Three copies each of three triangles, over their own vertices.
        const std::array<std::size_t, 3> copied = { 5, 40, 200 };
        for (std::size_t round = 1; round <= 3; ++round)
            for (std::size_t pick = 0; pick < copied.size(); ++pick)
            {
                const std::size_t triangle = copied[pick];
                const auto first = static_cast<std::uint32_t>(bytes.size() / sizeof(PackedVertex));
                for (std::size_t corner = 0; corner < 3; ++corner)
                {
                    PackedVertex vertex
                        = reinterpret_cast<const PackedVertex*>(bytes.data())[grid[triangle * 3 + corner]];
                    vertex.mUv[1] = static_cast<float>(round);
                    const auto* raw = reinterpret_cast<const std::uint8_t*>(&vertex);
                    bytes.insert(bytes.end(), raw, raw + sizeof(PackedVertex));
                }
                // The second round faces the other way.
                const std::array<std::uint32_t, 3> copy = round == 2
                    ? std::array<std::uint32_t, 3>{ first, first + 2, first + 1 }
                    : std::array<std::uint32_t, 3>{ first, first + 1, first + 2 };
                const std::size_t at = ((round - 1) * 3 + pick + 1) * (indices.size() / 3) / 10 * 3;
                indices.insert(indices.begin() + static_cast<std::ptrdiff_t>(at), copy.begin(), copy.end());
            }
        ASSERT_GT(bytes.size() / sizeof(PackedVertex), gridVertices);
        const auto before = coincidentRounds(bytes, indices);
        ASSERT_EQ(before.size(), 3u);
        optimizeVertexReuse(bytes, indices);
        EXPECT_EQ(coincidentRounds(bytes, indices), before);
    }

    /// A triangle with UV units 0 and 1.
    osg::ref_ptr<osg::Geometry> makeUvTriangle(bool distinct)
    {
        osg::ref_ptr<osg::Geometry> geometry = makeTriangles({ 0, 1, 2 });
        osg::ref_ptr<osg::Vec2Array> first = new osg::Vec2Array;
        osg::ref_ptr<osg::Vec2Array> second = new osg::Vec2Array;
        for (int i = 0; i < 3; ++i)
        {
            first->push_back(osg::Vec2f(static_cast<float>(i), 0.5f));
            second->push_back(osg::Vec2f(static_cast<float>(i) + 10.f, 0.25f));
        }
        geometry->setTexCoordArray(0, first, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(1, distinct ? second.get() : first.get(), osg::Array::BIND_PER_VERTEX);
        return geometry;
    }

    TEST(GeometryBatchWidthTest, packs_shared_sets_narrow)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        const osg::ref_ptr<osg::Geometry> geometry = makeUvTriangle(false);
        ASSERT_TRUE(packGeometry(*geometry, bytes, indices));
        ASSERT_EQ(bytes.size(), 3 * sizeof(PackedVertex));
        EXPECT_FALSE(isWidePack(*geometry, bytes.size()));
        EXPECT_EQ(indices, (std::vector<std::uint32_t>{ 0, 1, 2 }));
        const auto* vertices = reinterpret_cast<const PackedVertex*>(bytes.data());
        EXPECT_EQ(vertices[2].mUv[0], 2.f);
        EXPECT_EQ(vertices[2].mUv[1], 0.5f);
        EXPECT_EQ(vertices[1].mPosition[0], 1.f);
    }

    TEST(GeometryBatchWidthTest, pairs_separate_sets)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        const osg::ref_ptr<osg::Geometry> geometry = makeUvTriangle(true);
        ASSERT_TRUE(packGeometry(*geometry, bytes, indices));
        ASSERT_EQ(bytes.size(), 6 * sizeof(PackedVertex));
        EXPECT_TRUE(isWidePack(*geometry, bytes.size()));
        EXPECT_EQ(indices, (std::vector<std::uint32_t>{ 0, 2, 4 }));
        const auto* vertices = reinterpret_cast<const PackedVertex*>(bytes.data());
        for (std::size_t i = 0; i < 3; ++i)
        {
            EXPECT_EQ(vertices[i * 2].mUv[0], static_cast<float>(i));
            const auto& sets = reinterpret_cast<const PackedUvs&>(vertices[i * 2 + 1]);
            EXPECT_EQ(sets.mUv[0][0], static_cast<float>(i) + 10.f);
            EXPECT_EQ(sets.mUv[0][1], 0.25f);
            EXPECT_EQ(sets.mUv[1][0], 0.f);
        }
        EXPECT_EQ(vertices[2].mPosition[0], 1.f);
    }

    TEST(GeometryBatchWidthTest, widens_shared_sets_on_request)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        const osg::ref_ptr<osg::Geometry> geometry = makeUvTriangle(false);
        ASSERT_TRUE(packGeometry(*geometry, bytes, indices, nullptr, true));
        ASSERT_EQ(bytes.size(), 6 * sizeof(PackedVertex));
        const auto& sets = reinterpret_cast<const PackedUvs&>(reinterpret_cast<const PackedVertex*>(bytes.data())[5]);
        EXPECT_EQ(sets.mUv[0][0], 2.f);
        EXPECT_EQ(sets.mUv[0][1], 0.5f);
    }

    TEST(GeometryBatchWidthTest, batch_repeats_first_set_for_narrow_parts)
    {
        GeometryBatch batch;
        ASSERT_TRUE(batch.add(*makeUvTriangle(false), 1, false));
        ASSERT_TRUE(batch.add(*makeUvTriangle(true), 2, false));
        const auto& second = *static_cast<const osg::Vec2Array*>(batch.mGeometry->getTexCoordArray(1));
        const auto& third = *static_cast<const osg::Vec2Array*>(batch.mGeometry->getTexCoordArray(2));
        ASSERT_EQ(second.size(), 6u);
        EXPECT_EQ(second[1], osg::Vec2f(1.f, 0.5f));
        EXPECT_EQ(third[1], osg::Vec2f(1.f, 0.5f));
        EXPECT_EQ(second[4], osg::Vec2f(11.f, 0.25f));
        EXPECT_EQ(third[4], osg::Vec2f(0.f, 0.f));
        const auto& elements = *static_cast<const osg::DrawElementsUInt*>(batch.mGeometry->getPrimitiveSet(0));
        EXPECT_EQ(std::vector<std::uint32_t>(elements.begin(), elements.end()),
            (std::vector<std::uint32_t>{ 0, 1, 2, 3, 4, 5 }));
    }

    TEST(GeometryBatchWidthTest, reuse_moves_record_pairs)
    {
        std::vector<std::uint8_t> narrow;
        std::vector<std::uint32_t> indices;
        makeShuffledGrid(12, narrow, indices);
        const auto* source = reinterpret_cast<const PackedVertex*>(narrow.data());
        const std::size_t count = narrow.size() / sizeof(PackedVertex);
        // Each extension record carries its vertex id.
        std::vector<std::uint8_t> bytes(count * 2 * sizeof(PackedVertex), 0);
        auto* paired = reinterpret_cast<PackedVertex*>(bytes.data());
        for (std::size_t i = 0; i < count; ++i)
        {
            paired[i * 2] = source[i];
            reinterpret_cast<PackedUvs&>(paired[i * 2 + 1]).mUv[5][1] = source[i].mUv[0];
        }
        std::vector<std::uint32_t> doubled = indices;
        for (std::uint32_t& index : doubled)
            index *= 2;
        optimizeVertexReuse(narrow, indices);
        optimizeVertexReuse(bytes, doubled, true);
        ASSERT_EQ(bytes.size(), count * 2 * sizeof(PackedVertex));
        ASSERT_EQ(doubled.size(), indices.size());
        for (std::size_t i = 0; i < indices.size(); ++i)
            ASSERT_EQ(doubled[i], indices[i] * 2);
        const auto* ordered = reinterpret_cast<const PackedVertex*>(narrow.data());
        paired = reinterpret_cast<PackedVertex*>(bytes.data());
        for (std::size_t i = 0; i < count; ++i)
        {
            EXPECT_EQ(std::memcmp(&paired[i * 2], &ordered[i], sizeof(PackedVertex)), 0);
            EXPECT_EQ(reinterpret_cast<const PackedUvs&>(paired[i * 2 + 1]).mUv[5][1], ordered[i].mUv[0]);
        }
    }

    TEST(GeometryBatchIndexTest, drops_only_the_bad_triangles)
    {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint32_t> indices;
        ASSERT_TRUE(packGeometry(*makeTriangles({ 0, 1, 2, 2, 1, 3 }), bytes, indices));
        EXPECT_EQ(indices, (std::vector<std::uint32_t>{ 0, 1, 2 }));

        GeometryBatch batch;
        ASSERT_TRUE(batch.add(*makeTriangles({ 0, 1, 2 }), 1, false));
        EXPECT_FALSE(batch.add(*makeTriangles({ 3, 1, 2 }), 1, false));
        EXPECT_EQ(batch.mGeometry->getPrimitiveSet(0)->getNumIndices(), 3u);
    }
}
