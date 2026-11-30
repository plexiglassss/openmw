#include <components/diagnostics/loading.hpp>
#include "chunkmanager.hpp"

#include <components/diagnostics/timing.hpp>
#include <components/misc/combinedperformance.hpp>

#include <osg/KdTree>

#include <cmath>
#include <utility>

#include <osg/Group>
#include <osg/Image>
#include <osg/Texture2D>

#include <osgUtil/IncrementalCompileOperation>
#include <components/sceneutil/compilepriority.hpp>

#include <components/esm/util.hpp>
#include <components/resource/objectcache.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/material.hpp>

#include "compositemaprenderer.hpp"
#include "material.hpp"
#include "morph.hpp"
#include "storage.hpp"
#include "terraindrawable.hpp"
#include "texturemanager.hpp"

namespace Terrain
{

    const TerrainDrawable* findTerrainDrawable(const osg::Node* node)
    {
        // A retry still building has no child.
        while (node != nullptr && node->asGroup() != nullptr)
        {
            const osg::Group* group = node->asGroup();
            node = group->getNumChildren() != 0 ? group->getChild(0) : nullptr;
        }
        return dynamic_cast<const TerrainDrawable*>(node);
    }

    namespace
    {
        /// Coarse height, switch distance and coarse normal xy.
        osg::ref_ptr<osg::Vec4Array> morphTargets(
            const osg::Geometry& geometry, unsigned int verts, unsigned int lodFlags, float switchDistance)
        {
            const auto& positions = static_cast<const osg::Vec3Array&>(*geometry.getVertexArray());
            const auto& normals = static_cast<const osg::Vec3Array&>(*geometry.getNormalArray());
            std::vector<float> heights(positions.size());
            std::vector<float> normalX(normals.size());
            std::vector<float> normalY(normals.size());
            for (std::size_t i = 0; i < positions.size(); ++i)
            {
                heights[i] = positions[i].z();
                normalX[i] = normals[i].x();
                normalY[i] = normals[i].y();
            }
            const std::vector<osg::Vec2f> height = Morph::targets(heights, verts, lodFlags);
            const std::vector<osg::Vec2f> x = Morph::targets(normalX, verts, lodFlags);
            const std::vector<osg::Vec2f> y = Morph::targets(normalY, verts, lodFlags);
            osg::ref_ptr<osg::Vec4Array> out = new osg::Vec4Array(osg::Array::BIND_PER_VERTEX);
            out->reserve(height.size());
            for (std::size_t i = 0; i < height.size(); ++i)
                out->push_back({ height[i].x(), switchDistance * height[i].y(), x[i].x(), y[i].x() });
            return out;
        }
    }

    struct UpdateTextureFilteringFunctor
    {
        UpdateTextureFilteringFunctor(Resource::SceneManager* sceneMgr)
            : mSceneManager(sceneMgr)
        {
        }
        Resource::SceneManager* mSceneManager;

        void operator()(ChunkKey, osg::Object* obj)
        {
            const TerrainDrawable* drawable = findTerrainDrawable(static_cast<osg::Node*>(obj));
            if (drawable == nullptr)
                return;
            const CompositeMap* composite = drawable->getCompositeMap().get();
            if (composite && composite->mTexture)
                mSceneManager->applyFilterSettings(composite->mTexture);
        }
    };

    ChunkManager::ChunkManager(Storage* storage, Resource::SceneManager* sceneMgr, TextureManager* textureManager,
        CompositeMapRenderer* renderer, ESM::RefId worldspace, double expiryDelay)
        : Resource::NodeResourceManager<ChunkKey>(nullptr, expiryDelay)
        , QuadTreeWorld::ChunkManager(worldspace)
        , mStorage(storage)
        , mSceneManager(sceneMgr)
        , mTextureManager(textureManager)
        , mCompositeMapRenderer(renderer)
        , mVertexCache(*storage, worldspace)
        , mNodeMask(0)
        , mCompositeMapSize(512)
        , mCompositeMapLevel(1.f)
        , mMaxCompGeometrySize(1.f)
    {
        mMultiPassRoot = new osg::StateSet;
        mMultiPassRoot->setRenderingHint(osg::StateSet::OPAQUE_BIN);
        osg::ref_ptr<SceneUtil::Material> material(
            new SceneUtil::Material({ .mVertexColorMode = SceneUtil::VertexColorModes::AmbientAndDiffuse }));
        material->setVertexColorMode(SceneUtil::VertexColorModes::AmbientAndDiffuse);
        material->updateStateSet(mMultiPassRoot);
        mMultiPassRoot->setAttributeAndModes(material, osg::StateAttribute::ON);
    }

    std::vector<osg::ref_ptr<osg::StateSet>> ChunkManager::getMaterialStates() const
    {
        osg::ref_ptr<osg::Texture2D> diffuse = new osg::Texture2D;
        const auto normal = [](GLenum format) {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->setPixelFormat(format);
            return osg::ref_ptr<osg::Texture2D>(new osg::Texture2D(image));
        };
        const osg::ref_ptr<osg::Texture2D> rgba = normal(GL_RGBA);
        const osg::ref_ptr<osg::Texture2D> rg = normal(GL_RG);
        std::vector<osg::ref_ptr<osg::StateSet>> result;
        const auto append = [&](const TextureLayer& layer, const DetailFade& fade, bool blend) {
            const std::vector<TextureLayer> layers(blend ? 2 : 1, layer);
            const std::vector<osg::ref_ptr<osg::Texture2D>> blends(blend ? 2 : 0, diffuse);
            auto states = ::Terrain::createPasses(
                mSceneManager, layers, blends, 1, 1.f, false, ESM::isEsm4Ext(mWorldspace), fade);
            for (std::size_t i = 0; i < states.size(); ++i)
            {
                osg::ref_ptr<osg::StateSet> state = new osg::StateSet(*mMultiPassRoot, osg::CopyOp::SHALLOW_COPY);
                state->merge(*states[i]);
                state->setRenderBinDetails(static_cast<int>(i), "RenderBin");
                result.push_back(std::move(state));
            }
        };
        for (const bool specular : { false, true })
            for (const auto& shape : { std::pair{ osg::ref_ptr<osg::Texture2D>{}, false }, std::pair{ rg, false },
                     std::pair{ rgba, false }, std::pair{ rgba, true } })
            {
                const TextureLayer layer{ diffuse, shape.first, shape.second, specular };
                append(layer, mDetailFade, false);
                append(layer, mDetailFade, true);
            }
        append(TextureLayer{ diffuse, nullptr, false, false }, {}, false);
        return result;
    }

    osg::ref_ptr<osg::Node> ChunkManager::getChunk(float size, const osg::Vec2f& center, unsigned char lod,
        unsigned int lodFlags, bool activeGrid, const osg::Vec3f& viewPoint, bool compile, const std::atomic_bool*)
    {
        Diagnostics::Loading::Timer loadingTimer(Diagnostics::Loading::Stage::TerrainChunks);
        Diagnostics::Scope chunkTiming("terrain", "ground", "getChunk");
        // Override lod with the vertexLodMod adjusted value.
        // TODO: maybe we can refactor this code by moving all vertexLodMod code into this class.
        lod = static_cast<unsigned char>(lodFlags >> (4 * 4));

        const std::shared_lock buildLock(mBuildMutex);
        const ChunkKey key{ .mCenter = center, .mLod = lod, .mSize = size, .mLodFlags = lodFlags };
        if (osg::ref_ptr<osg::Object> obj = mCache->getRefFromObjectCache(key))
            return static_cast<osg::Node*>(obj.get());

        const auto build = [&]() -> osg::ref_ptr<osg::Node> {
            if (auto node = mCache->getRefFromObjectCache(key))
                return node;
            // Pin the template while another thread updates/evicts cache entries.
            const TemplateKey templateKey{ .mCenter = center, .mLod = lod, .mSize = size };
            const auto pair = mCache->lowerBound(templateKey);
            const TerrainDrawable* templateGeometry = nullptr;
            if (pair.has_value() && templateKey == TemplateKey{
                    .mCenter = pair->first.mCenter, .mLod = pair->first.mLod, .mSize = pair->first.mSize })
                templateGeometry = findTerrainDrawable(static_cast<const osg::Node*>(pair->second.get()));
            auto node = createChunk(size, center, lod, lodFlags, compile, templateGeometry);
            mCache->addEntryToObjectCache(key, node);
            return node;
        };
        if (!Misc::useTerrainPreparation())
            return build();
        return mPending.get(key, build, [](const auto& future) { return future.get(); });
    }

    void ChunkManager::prepareVertices(std::span<const QuadTreeWorld::ChunkRequest> chunks,
        Misc::NativeJobPool& jobs, const std::atomic_bool& abort)
    {
        std::vector<VertexBufferKey> keys;
        keys.reserve(chunks.size());
        for (const auto& chunk : chunks)
            keys.push_back({ chunk.mCenter, chunk.mSize, static_cast<unsigned char>(chunk.mLodFlags >> 16) });
        mVertexCache.prepare(keys, jobs, abort);
    }

    void ChunkManager::updateTextureFiltering()
    {
        UpdateTextureFilteringFunctor f(mSceneManager);
        mCache->call(f);
    }

    void ChunkManager::reportStats(unsigned int frameNumber, osg::Stats* stats) const
    {
        Resource::reportStats("Terrain Chunk", frameNumber, mCache->getStats(), *stats);
        Resource::reportStats("Terrain Vertices", frameNumber, mVertexCache.getStats(), *stats);
    }

    void ChunkManager::updateCache(double referenceTime)
    {
        Resource::NodeResourceManager<ChunkKey>::updateCache(referenceTime);
        mVertexCache.update(referenceTime, mExpiryDelay);
    }

    void ChunkManager::clearCache()
    {
        const std::unique_lock buildLock(mBuildMutex);
        Resource::NodeResourceManager<ChunkKey>::clearCache();
        mVertexCache.clear();
        mBufferCache.clearCache();
    }

    void ChunkManager::releaseGLObjects(osg::State* state)
    {
        const std::unique_lock buildLock(mBuildMutex);
        Resource::NodeResourceManager<ChunkKey>::releaseGLObjects(state);
        mVertexCache.releaseGLObjects(state);
        mBufferCache.releaseGLObjects(state);
    }

    osg::ref_ptr<osg::Texture2D> ChunkManager::createCompositeMapRTT()
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        texture->setTextureWidth(mCompositeMapSize);
        texture->setTextureHeight(mCompositeMapSize);
        texture->setInternalFormat(GL_RGB);
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        mSceneManager->applyFilterSettings(texture);

        return texture;
    }

    void ChunkManager::createCompositeMapGeometry(
        float chunkSize, const osg::Vec2f& chunkCenter, const osg::Vec4f& texCoords, CompositeMap& compositeMap)
    {
        Diagnostics::Scope compositeTiming("terrain", "ground", "createCompositeMapGeometry");
        if (chunkSize > mMaxCompGeometrySize)
        {
            createCompositeMapGeometry(chunkSize / 2.f, chunkCenter + osg::Vec2f(chunkSize / 4.f, chunkSize / 4.f),
                osg::Vec4f(texCoords.x() + texCoords.z() / 2.f, texCoords.y() + texCoords.w() / 2.f,
                    texCoords.z() / 2.f, texCoords.w() / 2.f),
                compositeMap);
            createCompositeMapGeometry(chunkSize / 2.f, chunkCenter + osg::Vec2f(-chunkSize / 4.f, chunkSize / 4.f),
                osg::Vec4f(
                    texCoords.x(), texCoords.y() + texCoords.w() / 2.f, texCoords.z() / 2.f, texCoords.w() / 2.f),
                compositeMap);
            createCompositeMapGeometry(chunkSize / 2.f, chunkCenter + osg::Vec2f(chunkSize / 4.f, -chunkSize / 4.f),
                osg::Vec4f(
                    texCoords.x() + texCoords.z() / 2.f, texCoords.y(), texCoords.z() / 2.f, texCoords.w() / 2.f),
                compositeMap);
            createCompositeMapGeometry(chunkSize / 2.f, chunkCenter + osg::Vec2f(-chunkSize / 4.f, -chunkSize / 4.f),
                osg::Vec4f(texCoords.x(), texCoords.y(), texCoords.z() / 2.f, texCoords.w() / 2.f), compositeMap);
        }
        else
        {
            float left = texCoords.x() * 2.f - 1;
            float top = texCoords.y() * 2.f - 1;
            float width = texCoords.z() * 2.f;
            float height = texCoords.w() * 2.f;

            std::vector<osg::ref_ptr<osg::StateSet>> passes = createPasses(chunkSize, chunkCenter, true);
            for (std::vector<osg::ref_ptr<osg::StateSet>>::iterator it = passes.begin(); it != passes.end(); ++it)
            {
                osg::ref_ptr<osg::Geometry> geom = osg::createTexturedQuadGeometry(
                    osg::Vec3(left, top, 0), osg::Vec3(width, 0, 0), osg::Vec3(0, height, 0));
                geom->setUseDisplayList(
                    false); // don't bother making a display list for an object that is just rendered once.
                geom->setUseVertexBufferObjects(false);
                geom->setTexCoordArray(1, geom->getTexCoordArray(0), osg::Array::BIND_PER_VERTEX);

                geom->setStateSet(*it);

                compositeMap.mDrawables.emplace_back(geom);
            }
        }
    }

    std::vector<osg::ref_ptr<osg::StateSet>> ChunkManager::createPasses(
        float chunkSize, const osg::Vec2f& chunkCenter, bool forCompositeMap)
    {
        std::vector<LayerInfo> layerList;
        std::vector<osg::ref_ptr<osg::Image>> blendmaps;
        mStorage->getBlendmaps(chunkSize, chunkCenter, blendmaps, layerList, mWorldspace);

        std::vector<TextureLayer> layers;
        {
            for (std::vector<LayerInfo>::const_iterator it = layerList.begin(); it != layerList.end(); ++it)
            {
                TextureLayer textureLayer;
                textureLayer.mParallax = it->mParallax;
                textureLayer.mSpecular = it->mSpecular;

                textureLayer.mDiffuseMap = mTextureManager->getTexture(it->mDiffuseMap);

                if (!forCompositeMap && !it->mNormalMap.empty())
                    textureLayer.mNormalMap = mTextureManager->getTexture(it->mNormalMap);

                layers.push_back(textureLayer);
            }
        }

        std::vector<osg::ref_ptr<osg::Texture2D>> blendmapTextures;
        for (std::vector<osg::ref_ptr<osg::Image>>::const_iterator it = blendmaps.begin(); it != blendmaps.end(); ++it)
        {
            osg::ref_ptr<osg::Texture2D> texture(new osg::Texture2D);
            texture->setImage(*it);
            texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
            texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
            texture->setResizeNonPowerOfTwoHint(false);
            blendmapTextures.push_back(texture);
        }

        int tileCount = mStorage->getTextureTileCount(chunkSize, mWorldspace);

        return ::Terrain::createPasses(mSceneManager, layers, blendmapTextures, tileCount,
            static_cast<float>(tileCount), forCompositeMap, ESM::isEsm4Ext(mWorldspace), mDetailFade);
    }

    osg::ref_ptr<osg::Node> ChunkManager::createChunk(float chunkSize, const osg::Vec2f& chunkCenter, unsigned char lod,
        unsigned int lodFlags, bool compile, const TerrainDrawable* templateGeometry)
    {
        Diagnostics::Scope createTiming("terrain", "ground", "createChunk");
        osg::ref_ptr<TerrainDrawable> geometry(new TerrainDrawable);

        if (Misc::useTerrainPreparation())
        {
            geometry->setVertexBuffer(mVertexCache.get({ chunkCenter, chunkSize, lod }));
        }
        else if (!templateGeometry)
        {
            osg::ref_ptr<osg::Vec3Array> positions(new osg::Vec3Array);
            osg::ref_ptr<osg::Vec3Array> normals(new osg::Vec3Array);
            osg::ref_ptr<osg::Vec4ubArray> colors(new osg::Vec4ubArray);
            colors->setNormalize(true);

            mStorage->fillVertexBuffers(lod, chunkSize, chunkCenter, mWorldspace, *positions, *normals, *colors);

            osg::ref_ptr<osg::VertexBufferObject> vbo(new osg::VertexBufferObject);
            positions->setVertexBufferObject(vbo);
            normals->setVertexBufferObject(vbo);
            colors->setVertexBufferObject(vbo);

            geometry->setVertexArray(positions);
            geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
            geometry->setColorArray(colors, osg::Array::BIND_PER_VERTEX);
        }
        else
        {
            // Unfortunately we need to copy vertex data because of poor coupling with VertexBufferObject.
            osg::ref_ptr<osg::Array> positions
                = static_cast<osg::Array*>(templateGeometry->getVertexArray()->clone(osg::CopyOp::DEEP_COPY_ALL));
            osg::ref_ptr<osg::Array> normals
                = static_cast<osg::Array*>(templateGeometry->getNormalArray()->clone(osg::CopyOp::DEEP_COPY_ALL));
            osg::ref_ptr<osg::Array> colors
                = static_cast<osg::Array*>(templateGeometry->getColorArray()->clone(osg::CopyOp::DEEP_COPY_ALL));

            osg::ref_ptr<osg::VertexBufferObject> vbo(new osg::VertexBufferObject);
            positions->setVertexBufferObject(vbo);
            normals->setVertexBufferObject(vbo);
            colors->setVertexBufferObject(vbo);

            geometry->setVertexArray(positions);
            geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
            geometry->setColorArray(colors, osg::Array::BIND_PER_VERTEX);
        }

        geometry->setUseDisplayList(false);
        geometry->setUseVertexBufferObjects(true);

        if (chunkSize <= 1.f)
            geometry->setLightListCallback(new SceneUtil::LightListCallback);

        unsigned int numVerts
            = static_cast<unsigned>((mStorage->getCellVertices(mWorldspace) - 1) * chunkSize / (1 << lod) + 1);

        geometry->addPrimitiveSet(mBufferCache.getIndexBuffer(numVerts, lodFlags));

        // Each LOD/stitching variant has its own topology. Build before publication;
        // never reuse a tree from templateGeometry with a different index buffer.
        {
            Diagnostics::Scope treeTiming("terrain", "ground", "buildRayIndex");
            osg::ref_ptr<osg::KdTree> rayTree = new osg::KdTree;
            osg::KdTree::BuildOptions rayOptions;
            if (rayTree->build(rayOptions, geometry))
                geometry->setShape(rayTree);
        }

        bool useCompositeMap = chunkSize >= mCompositeMapLevel;
        unsigned int numUvSets = useCompositeMap ? 1 : 2;

        geometry->setTexCoordArrayList(osg::Geometry::ArrayList(numUvSets, mBufferCache.getUVBuffer(numVerts)));

        geometry->setStateSet(mMultiPassRoot);

        if (templateGeometry)
        {
            if (templateGeometry->getCompositeMap())
            {
                geometry->setCompositeMap(templateGeometry->getCompositeMap());
                geometry->setCompositeMapRenderer(mCompositeMapRenderer);
            }
            geometry->setPasses(templateGeometry->getPasses());
        }
        else
        {
            if (useCompositeMap)
            {
                auto compositeMap = std::make_shared<CompositeMap>();
                compositeMap->mTexture = createCompositeMapRTT();

                createCompositeMapGeometry(chunkSize, chunkCenter, osg::Vec4f(0, 0, 1, 1), *compositeMap);

                mCompositeMapRenderer->addCompositeMap(compositeMap, false);

                geometry->setCompositeMap(compositeMap);
                geometry->setCompositeMapRenderer(mCompositeMapRenderer);

                TextureLayer layer;
                layer.mDiffuseMap = compositeMap->mTexture;
                layer.mParallax = false;
                layer.mSpecular = false;
                geometry->setPasses(::Terrain::createPasses(mSceneManager, std::vector<TextureLayer>(1, layer),
                    std::vector<osg::ref_ptr<osg::Texture2D>>(), 1, 1.f, false));
            }
            else
            {
                geometry->setPasses(createPasses(chunkSize, chunkCenter, false));
            }
        }

        geometry->setupWaterBoundingBox(-1, chunkSize * mStorage->getCellWorldSize(mWorldspace) / numVerts);

        if (mGpuChunkFactory != nullptr)
        {
            const double cellWorldSize = mStorage->getCellWorldSize(mWorldspace);
            const osg::Vec3d offset(chunkCenter.x() * cellWorldSize, chunkCenter.y() * cellWorldSize, 0.);
            // Chunks of one vertex resolution morph alike.
            const float morphSize = std::ldexp(1.f, static_cast<int>(lod) + mVertexLodMod);
            geometry->setTexCoordArray(7,
                morphTargets(*geometry, numVerts, lodFlags,
                    Morph::switchDistance(morphSize, static_cast<float>(cellWorldSize), mLodFactor)),
                osg::Array::BIND_PER_VERTEX);
            if (osg::ref_ptr<osg::Node> gpu = mGpuChunkFactory->createTerrainChunk(*geometry, offset, chunkSize <= 1.f))
            {
                if (const std::shared_ptr<CompositeMap>& compositeMap = geometry->getCompositeMap())
                    mCompositeMapRenderer->removeCompositeMap(compositeMap);
                geometry->setNodeMask(mGpuProxyMask);
                osg::ref_ptr<osg::Group> group = new osg::Group;
                group->addChild(geometry);
                group->addChild(gpu);
                group->setNodeMask(mNodeMask);
                return group;
            }
        }

        // Only the classic draw reads the cluster cull data.
        geometry->createClusterCullingCallback();

        if (!templateGeometry && compile && mSceneManager->getIncrementalCompileOperation())
        {
            SceneUtil::enqueueCompile(*mSceneManager->getIncrementalCompileOperation(), geometry);
        }
        geometry->setNodeMask(mNodeMask);

        return geometry;
    }

}
