#ifndef OPENMW_APPS_OPENMW_MAPEXTRACTOR_HPP
#define OPENMW_APPS_OPENMW_MAPEXTRACTOR_HPP

#include <filesystem>
#include <memory>
#include <string>
#include <vector>
#include <functional>
#include <chrono>
#include <deque>
#include <set>

#include "localmapextraction.hpp"

#include <components/esm/refid.hpp>

namespace osg
{
    class Group;
}

namespace osgViewer
{
    class Viewer;
}

namespace SceneUtil
{
    class WorkQueue;
}

namespace MWRender
{
    class GlobalMap;
    class LocalMap;
    class RenderingManager;
}

namespace MWWorld
{
    class World;
    class CellStore;
    class ESMStore;
}

namespace MWBase
{
    class WindowManager;
}

namespace OMW
{
    class MapExtractor
    {
    public:
        MapExtractor(const std::string& worldMapOutput, const std::string& localMapOutput,
                     MWRender::RenderingManager* renderingManager, const MWWorld::ESMStore* store, int localMapSize = 256);
        ~MapExtractor();

        void setLocalMap(MWRender::LocalMap* localMap) { mLocalMap = localMap; }
        void setFitLocalMaps(bool fit) { mFitLocalMaps = fit; }
        void setAmbiguousInteriorStems(const std::set<std::string>& stems) { mAmbiguousInteriorStems = stems; }

        void extractWorldMap(int cellSize = 32, int borderWidth = 0, bool waterAlphaMode = true);
        void extractLocalMaps(const std::vector<const MWWorld::CellStore*>& activeCells, std::uint64_t generation);
        const LocalMapExtractionResult& getLocalMapExtractionResult() const { return mExtractionResult; }
        void cancelLocalMaps();
        
        // Called every frame to process pending extractions
        void update();
        
        // Check if extraction is complete
        bool isExtractionComplete() const;

    private:
        struct PendingExtraction
        {
            const MWWorld::CellStore* cellStore;
            bool isExterior;
            std::filesystem::path outputPath;
            std::string id;
            std::chrono::steady_clock::time_point deadline;
        };

        std::filesystem::path mWorldMapOutputDir;
        std::filesystem::path mLocalMapOutputDir;
        MWRender::RenderingManager* mRenderingManager;
        const MWWorld::ESMStore* mStore;

        std::unique_ptr<MWRender::GlobalMap> mGlobalMap;
        MWRender::LocalMap* mLocalMap;
        
        std::deque<PendingExtraction> mPendingExtractions;
        LocalMapExtractionResult mExtractionResult;
        std::set<std::string> mAmbiguousInteriorStems;
        int mLocalMapSize;
        bool mFitLocalMaps;
        bool mInteriorDisableWater;
        int mInteriorAplhaOption;

        void saveWorldMapTexture();
        void saveWorldMapTextureBlocks(bool waterAlphaMode);
        void saveWorldMapInfo();
        
        void startExtraction(const std::vector<const MWWorld::CellStore*>& activeCells);
        void processNextCell();
        void finishCurrentCell(bool success, const std::string& message);
        void finishExtraction();
        bool savePendingExtraction(const PendingExtraction& extraction);
        
        bool extractExteriorCell(const MWWorld::CellStore* cellStore, bool forceOverwrite);
        bool extractInteriorCell(const MWWorld::CellStore* cellStore, bool forceOverwrite);
        bool saveExteriorCellHeights(const MWWorld::CellStore* cellStore, const std::filesystem::path& outputPath);
        bool saveInteriorCellTextures(const ESM::RefId& cellId, const std::string& cellName);
        bool saveInteriorMapInfo(const ESM::RefId& cellId, const std::filesystem::path& yamlPath,
                                 int segmentsX, int segmentsY, bool useAlpha);
    };
}

#endif
