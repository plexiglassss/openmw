#include "groundcoverstore.hpp"

#include <algorithm>
#include <cmath>
#include <components/esm3/cellref.hpp>

#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadstat.hpp>
#include <components/esm3/readerscache.hpp>
#include <components/esmloader/esmdata.hpp>
#include <components/esmloader/load.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/resource/resourcesystem.hpp>

#include "store.hpp"

namespace MWWorld
{
    void GroundcoverStore::init(const Store<ESM::Static>& statics, const Files::Collections& fileCollections,
        const std::vector<std::string>& groundcoverFiles, ToUTF8::Utf8Encoder* encoder, Loading::Listener* listener)
    {
        {
            std::lock_guard lock(mDiagnosticMutex);
            mDiagnosticCells.clear();
            mDiagnosticInitialized = false;
        }
        ::EsmLoader::Query query;
        query.mLoadStatics = true;
        query.mLoadCells = true;

        ESM::ReadersCache readers;
        ::EsmLoader::EsmData content
            = ::EsmLoader::loadEsmData(query, groundcoverFiles, fileCollections, readers, encoder, listener);

        static constexpr std::string_view prefix = "grass/";
        for (const ESM::Static& stat : statics)
        {
            const VFS::Path::NormalizedView model = stat.mModel.getNormalized();
            if (!model.value().starts_with(prefix))
                continue;
            mMeshCache[stat.mId] = Misc::ResourceHelpers::correctMeshPath(model);
        }

        for (const ESM::Static& stat : content.mStatics)
        {
            const VFS::Path::NormalizedView model = stat.mModel.getNormalized();
            if (!model.value().starts_with(prefix))
                continue;
            mMeshCache[stat.mId] = Misc::ResourceHelpers::correctMeshPath(model);
        }

        for (ESM::Cell& cell : content.mCells)
        {
            if (!cell.isExterior())
                continue;
            auto cellIndex = std::make_pair(cell.getGridX(), cell.getGridY());
            mCellContexts[cellIndex] = std::move(cell.mContextList);
        }
        {
            std::lock_guard lock(mDiagnosticMutex);
            mDiagnosticInitialized = true;
        }
    }

    std::shared_ptr<const GroundcoverStore::DiagnosticPlacements> GroundcoverStore::getDiagnosticPlacements(
        int cellX, int cellY) const
    {
        const std::pair key{cellX, cellY};
        std::lock_guard lock(mDiagnosticMutex);
        if (!mDiagnosticInitialized)
            return {};
        if (auto it = mDiagnosticCells.find(key); it != mDiagnosticCells.end())
            return it->second;

        // Match the renderer's reference override/deletion order, but deliberately
        // do not apply density sampling. These are authored placements, not drawn instances.
        ESM::Cell cell;
        initCell(cell, cellX, cellY);
        ESM::ReadersCache readers;
        std::map<ESM::RefNum, ESM::CellRef> refs;
        for (std::size_t i = 0; i < cell.mContextList.size(); ++i)
        {
            const auto reader = readers.get(static_cast<std::size_t>(cell.mContextList[i].index));
            cell.restore(*reader, i);
            ESM::CellRef ref;
            bool deleted = false;
            while (cell.getNextRef(*reader, ref, deleted))
            {
                if (deleted)
                    refs.erase(ref.mRefNum);
                else
                    refs[ref.mRefNum] = std::move(ref);
            }
        }
        auto result = std::make_shared<DiagnosticPlacements>();
        result->reserve(refs.size());
        for (const auto& entry : refs)
        {
            const auto& ref = entry.second;
            const auto model = getGroundcoverModel(ref.mRefID);
            const auto pos = ref.mPos.asVec3();
            if (model.empty() || !std::isfinite(pos.x()) || !std::isfinite(pos.y()) || !std::isfinite(pos.z()))
                continue;
            result->push_back({pos.x(), pos.y(), pos.z(), std::string(model.value()), ref.mRefID.serializeText()});
        }
        std::sort(result->begin(), result->end(), [](const auto& a, const auto& b) { return a.mX < b.mX; });

        // Bounded, lazy cache. Never touches renderer chunk or mesh caches.
        if (mDiagnosticCells.size() >= 8)
            mDiagnosticCells.erase(mDiagnosticCells.begin());
        mDiagnosticCells.emplace(key, result);
        return result;
    }

    void GroundcoverStore::initCell(ESM::Cell& cell, int cellX, int cellY) const
    {
        cell.blank();

        auto searchCell = mCellContexts.find(std::make_pair(cellX, cellY));
        if (searchCell != mCellContexts.end())
            cell.mContextList = searchCell->second;
    }
}
