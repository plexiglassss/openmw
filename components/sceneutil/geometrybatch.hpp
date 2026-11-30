#ifndef OPENMW_COMPONENTS_SCENEUTIL_GEOMETRYBATCH_H
#define OPENMW_COMPONENTS_SCENEUTIL_GEOMETRYBATCH_H

#include <osg/Geometry>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace SceneUtil
{
    /// One cache line per vertex; UV sets 1-6 live apart.
    struct PackedVertex
    {
        float mPosition[3];
        float mNormal[3];
        unsigned char mColor[4];
        float mUv[2];
        float mTexCoord7[4];
        std::uint32_t mMaterial;
        std::uint32_t mPalette;
        std::uint32_t mGroup;
    };
    static_assert(sizeof(PackedVertex) == 64);

    /// Follows each vertex record of a wide mesh.
    struct PackedUvs
    {
        float mUv[6][2];
        std::uint32_t mSpare[4];
    };
    static_assert(sizeof(PackedUvs) == sizeof(PackedVertex));

    /// Bytes per vertex that mesh and particle budgets count.
    constexpr std::size_t sBudgetVertexBytes = 112;

    struct ParticleQuad
    {
        osg::Vec3f mPosition;
        osg::Vec3f mXAxis;
        osg::Vec3f mYAxis;
        osg::Vec3f mNormal;
        osg::Vec4f mColor;
        osg::Vec4f mTexCoords;
    };
    static_assert(sizeof(ParticleQuad) == 80);

    /// Palette bit: flat faces meet only at creases here.
    constexpr std::uint32_t sFacetedBit = 26;

    class GeometryFacets
    {
    public:
        const std::vector<std::uint8_t>& get(const osg::Vec3Array& positions, const osg::Vec3Array* normals,
            const osg::Vec3f& overallNormal, const std::vector<std::uint32_t>& indices);

    private:
        std::vector<osg::Vec3f> mPositions;
        std::vector<osg::Vec3f> mNormals;
        osg::Vec3f mOverallNormal;
        std::vector<std::uint32_t> mIndices;
        std::vector<std::uint8_t> mFaceted;
    };

    /// Wide packs pair each vertex with its UV sets 1-6.
    bool packGeometry(const osg::Geometry& geometry, std::vector<std::uint8_t>& vertices,
        std::vector<std::uint32_t>& indices, GeometryFacets* facets = nullptr, bool wide = false);

    /// True when the packed bytes hold record pairs.
    bool isWidePack(const osg::Geometry& geometry, std::size_t vertexBytes);

    /// Vertex shader runs a small reuse window predicts.
    std::size_t countVertexRuns(const std::vector<std::uint32_t>& indices, std::size_t vertexCount);

    /// Orders packed triangles and vertices for vertex reuse.
    void optimizeVertexReuse(
        std::vector<std::uint8_t>& vertices, std::vector<std::uint32_t>& indices, bool wide = false);

    /// Repacks a geometry only when its packed inputs change.
    class PackedGeometry
    {
    public:
        bool pack(const osg::Geometry& geometry, GeometryFacets* facets = nullptr);
        const std::vector<std::uint8_t>& getVertices() const { return mVertices; }
        const std::vector<std::uint32_t>& getIndices() const { return mIndices; }
        /// Differs between any two packed results.
        std::uint64_t getVersion() const { return mVersion; }
        /// One past the largest index.
        std::uint32_t getIndexEnd() const { return mIndexEnd; }

    private:
        std::vector<std::uint8_t> mInputs;
        bool mKnown = false;
        bool mPacked = false;
        std::vector<std::uint8_t> mVertices;
        std::vector<std::uint32_t> mIndices;
        std::uint64_t mVersion = 0;
        std::uint32_t mIndexEnd = 0;
    };

    /// True when every texture unit reads the first UV set.
    bool sharesFirstUv(const osg::Geometry& geometry);

    struct GeometryBatch
    {
        osg::ref_ptr<osg::Geometry> mGeometry = new osg::Geometry;

        GeometryBatch();
        bool add(const osg::Geometry& geometry, std::uint32_t material, bool clockwise);
    };
}

#endif
