#ifndef OPENMW_MWRENDER_GROUNDCOVER_H
#define OPENMW_MWRENDER_GROUNDCOVER_H

#include <map>
#include <memory>
#include <mutex>
#include <utility>

#include <osg/Matrixd>
#include <osg/observer_ptr>

#include <components/esm3/loadcell.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/terrain/quadtreeworld.hpp>
#include <components/vfs/pathutil.hpp>

#include "gpuscenematerial.hpp"

namespace MWWorld
{
    class ESMStore;
    class GroundcoverStore;
}
namespace osg
{
    class Program;
}

namespace MWRender
{
    class GpuScene;
    struct GpuTemplate;

    typedef std::tuple<osg::Vec2f, float> GroundcoverChunkId; // Center, Size
    class Groundcover : public Resource::NodeResourceManager<GroundcoverChunkId>,
                        public Terrain::QuadTreeWorld::ChunkManager
    {
    public:
        Groundcover(Resource::SceneManager* sceneManager, float density, float viewDistance,
            const MWWorld::GroundcoverStore& store, GpuScene* gpuScene);
        ~Groundcover();

        std::vector<VFS::Path::Normalized> listModels() const;
        /// Thread safe; state sharing stays within the model.
        std::vector<MaterialRecipe> collectMaterials(VFS::Path::NormalizedView model, Shader::MaterialMode mode,
            const std::vector<const osg::StateSet*>& inherited = {});

        osg::ref_ptr<osg::Node> getChunk(float size, const osg::Vec2f& center, unsigned char lod, unsigned int lodFlags,
            bool activeGrid, const osg::Vec3f& viewPoint, bool compile, const std::atomic_bool* abort = nullptr) override;

        void clearCache() override;
        void setGpuScene(GpuScene* gpuScene) { mGpuScene = gpuScene; }

        unsigned int getNodeMask() override;

        void reportStats(unsigned int frameNumber, osg::Stats* stats) const override;

        struct GroundcoverEntry
        {
            std::pair<osg::Matrixd, float> placement() const;

            ESM::Position mPos;
            float mScale;

            GroundcoverEntry(const ESM::CellRef& ref)
                : mPos(ref.mPos)
                , mScale(ref.mScale)
            {
            }
        };

    private:
        using InstanceMap = std::map<VFS::Path::Normalized, std::vector<GroundcoverEntry>, std::less<>>;

        Resource::SceneManager* mSceneManager;
        float mDensity;
        osg::ref_ptr<osg::StateSet> mStateset;
        osg::ref_ptr<osg::Program> mProgramTemplate;
        const MWWorld::GroundcoverStore& mGroundcoverStore;
        GpuScene* mGpuScene;
        const bool mViewPoint;
        const float mSwayMargin;

        std::mutex mGpuTemplateMutex;
        struct GpuModel
        {
            osg::observer_ptr<const osg::Node> mNode;
            osg::ref_ptr<osg::Group> mRoot;
            std::shared_ptr<const GpuTemplate> mTemplate;
        };
        /// One shaded template per model file.
        std::map<const osg::Node*, GpuModel> mGpuTemplates;

        osg::ref_ptr<osg::Group> createModel(const osg::Node& temp, osgDB::SharedStateManager* shared = nullptr);
        GpuModel lookupGpuModel(const osg::Node& temp);

        osg::ref_ptr<osg::Node> createChunk(InstanceMap& instances, const osg::Vec2f& center);
        void collectInstances(InstanceMap& instances, float size, const osg::Vec2f& center);
    };
}

#endif
