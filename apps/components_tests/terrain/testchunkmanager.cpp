#include <components/esm/refid.hpp>
#include <components/files/configurationmanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/shadow.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/terrain/buffercache.hpp>
#include <components/terrain/chunkmanager.hpp>
#include <components/terrain/compositemaprenderer.hpp>
#include <components/terrain/defs.hpp>
#include <components/terrain/morph.hpp>
#include <components/terrain/storage.hpp>
#include <components/terrain/terraindrawable.hpp>
#include <components/terrain/texturemanager.hpp>
#include <components/toutf8/toutf8.hpp>
#include <components/vfs/manager.hpp>

#include <osg/Group>
#include <osg/Texture2D>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>

namespace
{
    constexpr int sCellVertices = 65;

    struct FlatStorage : Terrain::Storage
    {
        void getBounds(float& minX, float& maxX, float& minY, float& maxY, ESM::RefId) override
        {
            minX = minY = -1.f;
            maxX = maxY = 1.f;
        }

        bool getMinMaxHeights(float, const osg::Vec2f&, ESM::RefId, float& min, float& max) override
        {
            min = max = 0.f;
            return true;
        }

        void fillVertexBuffers(int lodLevel, float size, const osg::Vec2f&, ESM::RefId, osg::Vec3Array& positions,
            osg::Vec3Array& normals, osg::Vec4ubArray& colours) override
        {
            const std::size_t side = static_cast<std::size_t>((sCellVertices - 1) * size / (1 << lodLevel) + 1);
            positions.resize(side * side);
            normals.resize(side * side, osg::Vec3f(0, 0, 1));
            colours.resize(side * side, osg::Vec4ub(255, 255, 255, 255));
        }

        void getBlendmaps(float, const osg::Vec2f&, ImageVector&, std::vector<Terrain::LayerInfo>&, ESM::RefId) override
        {
        }

        float getHeightAt(const osg::Vec3f&, ESM::RefId) override { return 0.f; }

        float getCellWorldSize(ESM::RefId) override { return 8192.f; }

        int getCellVertices(ESM::RefId) override { return sCellVertices; }

        int getTextureTileCount(float, ESM::RefId) override { return 1; }
    };

    /// Differs at every land vertex.
    float landHeight(int x, int y)
    {
        const unsigned int hash = static_cast<unsigned int>(x) * 73856093u ^ static_cast<unsigned int>(y) * 19349663u;
        return static_cast<float>(hash % 997u);
    }

    struct GridStorage : FlatStorage
    {
        void fillVertexBuffers(int lodLevel, float size, const osg::Vec2f& center, ESM::RefId,
            osg::Vec3Array& positions, osg::Vec3Array& normals, osg::Vec4ubArray& colours) override
        {
            const int step = 1 << lodLevel;
            const std::size_t side = static_cast<std::size_t>((sCellVertices - 1) * size / step + 1);
            const int originX = static_cast<int>((center.x() - size / 2) * (sCellVertices - 1));
            const int originY = static_cast<int>((center.y() - size / 2) * (sCellVertices - 1));
            positions.resize(side * side);
            normals.resize(side * side, osg::Vec3f(0, 0, 1));
            colours.resize(side * side, osg::Vec4ub(255, 255, 255, 255));
            for (std::size_t col = 0; col < side; ++col)
                for (std::size_t row = 0; row < side; ++row)
                    positions[col * side + row]
                        = osg::Vec3f((col / static_cast<float>(side - 1) - 0.5f) * size * 8192.f,
                            (row / static_cast<float>(side - 1) - 0.5f) * size * 8192.f,
                            landHeight(originX + static_cast<int>(col) * step, originY + static_cast<int>(row) * step));
        }
    };

    /// Wraps each chunk as a Vulkan session does.
    struct GroupFactory : Terrain::GpuChunkFactory
    {
        osg::ref_ptr<osg::Node> createTerrainChunk(Terrain::TerrainDrawable&, const osg::Vec3d&, bool) override
        {
            return new osg::Group;
        }
    };

    TEST(TerrainChunkManager, filtersTheCompositeOfAGroupedChunk)
    {
        const VFS::Manager vfs;
        const ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(&vfs, 1.0, &encoder.getStatelessEncoder());
        Resource::SceneManager& scene = *resources.getSceneManager();
        const Files::ConfigurationManager configuration;
        const char* const shaders = std::getenv("OPENMW_TEST_SHADER_DIR");
        scene.setShaderPath(
            shaders != nullptr ? std::filesystem::path(shaders) : configuration.getLocalPath() / "resources/shaders");
        Shader::ShaderManager::DefineMap defines = Shader::getDefaultDefines();
        defines["glslVersion"] = "120";
        for (const auto& [name, value] : SceneUtil::ShadowManager::getShadowsDisabledDefines())
            defines[name] = value;
        const osg::ref_ptr<SceneUtil::LightManager> lights
            = new SceneUtil::LightManager(SceneUtil::LightSettings{}, &resources);
        for (const auto& [name, value] : lights->getLightDefines())
            defines[name] = value;
        scene.getShaderManager().setGlobalDefines(defines);
        Terrain::TextureManager textures(&scene, 1.0);
        const osg::ref_ptr<Terrain::CompositeMapRenderer> renderer = new Terrain::CompositeMapRenderer;
        FlatStorage storage;
        GroupFactory factory;
        Terrain::ChunkManager chunks(&storage, &scene, &textures, renderer, ESM::RefId(), 1.0);
        chunks.setGpuChunkFactory(&factory, 1);

        const osg::ref_ptr<osg::Node> chunk = chunks.getChunk(1.f, osg::Vec2f(0.5f, 0.5f), 0, 0, false, {}, false);
        const osg::Group* const group = chunk->asGroup();
        ASSERT_NE(group, nullptr);
        ASSERT_EQ(group->getNumChildren(), 2u);
        const auto* const drawable = dynamic_cast<const Terrain::TerrainDrawable*>(group->getChild(0));
        ASSERT_NE(drawable, nullptr);
        ASSERT_NE(drawable->getCompositeMap(), nullptr);
        osg::Texture2D* const composite = drawable->getCompositeMap()->mTexture.get();
        ASSERT_NE(composite, nullptr);

        scene.setFilterSettings("nearest", "nearest", "none", 4.f);
        chunks.updateTextureFiltering();
        EXPECT_EQ(composite->getFilter(osg::Texture::MAG_FILTER), osg::Texture::NEAREST);
        EXPECT_EQ(composite->getFilter(osg::Texture::MIN_FILTER), osg::Texture::NEAREST);
        EXPECT_EQ(composite->getMaxAnisotropy(), 4.f);
    }

    TEST(TerrainChunkManager, buildsClusterCullDataForClassicChunksOnly)
    {
        const VFS::Manager vfs;
        const ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(&vfs, 1.0, &encoder.getStatelessEncoder());
        Resource::SceneManager& scene = *resources.getSceneManager();
        const Files::ConfigurationManager configuration;
        const char* const shaders = std::getenv("OPENMW_TEST_SHADER_DIR");
        scene.setShaderPath(
            shaders != nullptr ? std::filesystem::path(shaders) : configuration.getLocalPath() / "resources/shaders");
        Shader::ShaderManager::DefineMap defines = Shader::getDefaultDefines();
        defines["glslVersion"] = "120";
        for (const auto& [name, value] : SceneUtil::ShadowManager::getShadowsDisabledDefines())
            defines[name] = value;
        const osg::ref_ptr<SceneUtil::LightManager> lights
            = new SceneUtil::LightManager(SceneUtil::LightSettings{}, &resources);
        for (const auto& [name, value] : lights->getLightDefines())
            defines[name] = value;
        scene.getShaderManager().setGlobalDefines(defines);
        Terrain::TextureManager textures(&scene, 1.0);
        const osg::ref_ptr<Terrain::CompositeMapRenderer> renderer = new Terrain::CompositeMapRenderer;
        GridStorage storage;
        Terrain::ChunkManager chunks(&storage, &scene, &textures, renderer, ESM::RefId(), 1.0);

        const osg::ref_ptr<osg::Node> classic = chunks.getChunk(1.f, osg::Vec2f(0.5f, 0.5f), 0, 0, false, {}, false);
        const Terrain::TerrainDrawable* const classicDrawable = Terrain::findTerrainDrawable(classic.get());
        ASSERT_NE(classicDrawable, nullptr);
        EXPECT_EQ(classic.get(), classicDrawable);
        EXPECT_NE(classicDrawable->getClusterCullingCallback(), nullptr);

        GroupFactory factory;
        chunks.setGpuChunkFactory(&factory, 1);
        chunks.clearCache();
        const osg::ref_ptr<osg::Node> gpu = chunks.getChunk(1.f, osg::Vec2f(0.5f, 0.5f), 0, 0, false, {}, false);
        const Terrain::TerrainDrawable* const proxy = Terrain::findTerrainDrawable(gpu.get());
        ASSERT_NE(proxy, nullptr);
        EXPECT_NE(gpu.get(), proxy);
        EXPECT_EQ(proxy->getClusterCullingCallback(), nullptr);
    }

    TEST(TerrainDrawable, boundsMatchTheGenericFunctor)
    {
        Terrain::BufferCache buffers;
        // Stitched edges leave vertices out of the index buffer.
        for (const unsigned int side : { 65u, 257u })
            for (const unsigned int lodFlags : { 0u, 1u << (4 * Terrain::East), 0x2222u })
            {
                const osg::ref_ptr<Terrain::TerrainDrawable> drawable = new Terrain::TerrainDrawable;
                const osg::ref_ptr<osg::Vec3Array> positions = new osg::Vec3Array;
                for (unsigned int col = 0; col < side; ++col)
                    for (unsigned int row = 0; row < side; ++row)
                        positions->push_back(osg::Vec3f(static_cast<float>(col), static_cast<float>(row),
                            landHeight(static_cast<int>(col), static_cast<int>(row))));
                drawable->setVertexArray(positions);
                drawable->addPrimitiveSet(buffers.getIndexBuffer(side, lodFlags));
                const osg::BoundingBox fast = drawable->computeBoundingBox();
                const osg::BoundingBox generic = drawable->osg::Geometry::computeBoundingBox();
                ASSERT_TRUE(fast.valid());
                EXPECT_EQ(fast._min, generic._min) << side << ' ' << lodFlags;
                EXPECT_EQ(fast._max, generic._max) << side << ' ' << lodFlags;
            }
    }

    /// A chunk's heights and morph targets.
    struct Surface
    {
        osg::ref_ptr<osg::Node> mChunk;
        const osg::Vec3Array& mPositions;
        const osg::Vec4Array& mMorph;
        std::size_t mSide;

        float height(std::size_t index, float distance) const
        {
            const float z = mPositions[index].z();
            const osg::Vec4f& target = mMorph[index];
            return z + (target.x() - z) * Terrain::Morph::weight(distance, target.y());
        }
    };

    Surface surface(Terrain::ChunkManager& chunks, float size, const osg::Vec2f& center, unsigned int lodFlags)
    {
        osg::ref_ptr<osg::Node> chunk = chunks.getChunk(size, center, 0, lodFlags, false, {}, false);
        const Terrain::TerrainDrawable* drawable = Terrain::findTerrainDrawable(chunk.get());
        const auto& positions = static_cast<const osg::Vec3Array&>(*drawable->getVertexArray());
        const auto& morph = static_cast<const osg::Vec4Array&>(*drawable->getTexCoordArray(7));
        return Surface{ chunk, positions, morph, static_cast<std::size_t>(std::lround(std::sqrt(positions.size()))) };
    }

    struct Neighbours
    {
        const char* mName;
        int mVertexLodMod;
        float mFineSize;
        osg::Vec2f mFineCenter;
        unsigned int mFineFlags;
        float mCoarseSize;
        osg::Vec2f mCoarseCenter;
        unsigned int mCoarseFlags;
    };

    TEST(TerrainChunkManager, sharedEdgesMatchAcrossLevels)
    {
        const VFS::Manager vfs;
        const ToUTF8::Utf8Encoder encoder(ToUTF8::WINDOWS_1252);
        Resource::ResourceSystem resources(&vfs, 1.0, &encoder.getStatelessEncoder());
        Resource::SceneManager& scene = *resources.getSceneManager();
        const Files::ConfigurationManager configuration;
        const char* const shaders = std::getenv("OPENMW_TEST_SHADER_DIR");
        scene.setShaderPath(
            shaders != nullptr ? std::filesystem::path(shaders) : configuration.getLocalPath() / "resources/shaders");
        Shader::ShaderManager::DefineMap defines = Shader::getDefaultDefines();
        defines["glslVersion"] = "120";
        for (const auto& [name, value] : SceneUtil::ShadowManager::getShadowsDisabledDefines())
            defines[name] = value;
        const osg::ref_ptr<SceneUtil::LightManager> lights
            = new SceneUtil::LightManager(SceneUtil::LightSettings{}, &resources);
        for (const auto& [name, value] : lights->getLightDefines())
            defines[name] = value;
        scene.getShaderManager().setGlobalDefines(defines);
        Terrain::TextureManager textures(&scene, 1.0);
        const osg::ref_ptr<Terrain::CompositeMapRenderer> renderer = new Terrain::CompositeMapRenderer;
        GridStorage storage;
        GroupFactory factory;
        Terrain::ChunkManager chunks(&storage, &scene, &textures, renderer, ESM::RefId(), 1.0);
        chunks.setGpuChunkFactory(&factory, 1);

        // Fine east edges meet coarse west edges; quad tree flags.
        constexpr unsigned int stitched = 1u << (4 * Terrain::East);
        constexpr unsigned int coarseLod = 1u << 16;
        const Neighbours cases[] = {
            { "half cell beside a cell", 0, 0.5f, { 0.75f, 0.25f }, 0, 1.f, { 1.5f, 0.5f }, 0 },
            { "cell beside two cells", 0, 1.f, { 1.5f, 0.5f }, stitched, 2.f, { 3.f, 1.f }, coarseLod },
            { "half cell beside two cells", 0, 0.5f, { 1.75f, 0.25f }, stitched, 2.f, { 3.f, 1.f }, coarseLod },
            { "finer mod, cell beside two cells", 1, 1.f, { 1.5f, 0.5f }, 0, 2.f, { 3.f, 1.f }, 0 },
            { "finer mod, two cells beside four", 1, 2.f, { 3.f, 1.f }, stitched, 4.f, { 6.f, 2.f }, coarseLod },
            { "coarser mod, quarter beside half", -2, 0.25f, { 0.875f, 0.125f }, stitched, 0.5f, { 1.25f, 0.25f },
                coarseLod },
        };
        for (const Neighbours& pair : cases)
        {
            chunks.setVertexLodMod(pair.mVertexLodMod);
            chunks.clearCache();
            const Surface fine = surface(chunks, pair.mFineSize, pair.mFineCenter, pair.mFineFlags);
            const Surface coarse = surface(chunks, pair.mCoarseSize, pair.mCoarseCenter, pair.mCoarseFlags);
            const float fineSpacing = pair.mFineSize / static_cast<float>(fine.mSide - 1);
            const float coarseSpacing = pair.mCoarseSize / static_cast<float>(coarse.mSide - 1);
            const float fineBottom = pair.mFineCenter.y() - pair.mFineSize / 2;
            const float coarseBottom = pair.mCoarseCenter.y() - pair.mCoarseSize / 2;
            const float reach = std::max(fine.mMorph.front().y(), coarse.mMorph.front().y()) * 1.5f;
            float worst = 0.f;
            std::size_t shared = 0;
            for (std::size_t coarseRow = 0; coarseRow < coarse.mSide; ++coarseRow)
            {
                const float fineRow
                    = (coarseBottom + coarseSpacing * static_cast<float>(coarseRow) - fineBottom) / fineSpacing;
                if (fineRow < 0 || fineRow > static_cast<float>(fine.mSide - 1))
                    continue;
                const std::size_t fineIndex
                    = (fine.mSide - 1) * fine.mSide + static_cast<std::size_t>(std::lround(fineRow));
                ASSERT_EQ(fine.mPositions[fineIndex].z(), coarse.mPositions[coarseRow].z()) << pair.mName;
                ++shared;
                for (int step = 0; step <= 128; ++step)
                {
                    const float distance = reach * static_cast<float>(step) / 128;
                    worst = std::max(
                        worst, std::abs(fine.height(fineIndex, distance) - coarse.height(coarseRow, distance)));
                }
            }
            EXPECT_GT(shared, 2u) << pair.mName;
            EXPECT_LT(worst, 1e-3f) << pair.mName;
        }
    }
}
