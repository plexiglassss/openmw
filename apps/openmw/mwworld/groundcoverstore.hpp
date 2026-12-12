#ifndef GAME_MWWORLD_GROUNDCOVER_STORE_H
#define GAME_MWWORLD_GROUNDCOVER_STORE_H

#include <components/esm/refid.hpp>
#include <components/vfs/pathutil.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ESM
{
    struct ESM_Context;
    struct Static;
    struct Cell;
}

namespace Loading
{
    class Listener;
}

namespace Files
{
    class Collections;
}

namespace ToUTF8
{
    class Utf8Encoder;
}

namespace MWWorld
{
    template <class T>
    class Store;

    class GroundcoverStore
    {
    private:
        std::map<ESM::RefId, VFS::Path::Normalized> mMeshCache;
        std::map<std::pair<int, int>, std::vector<ESM::ESM_Context>> mCellContexts;

    public:
        struct DiagnosticPlacement
        {
            float mX, mY, mZ;
            std::string mMesh;
            std::string mId;
        };
        using DiagnosticPlacements = std::vector<DiagnosticPlacement>;

        // Only populated by diagnostic callers. Normal groundcover rendering is unchanged.
        std::shared_ptr<const DiagnosticPlacements> getDiagnosticPlacements(int cellX, int cellY) const;

    private:
        mutable std::mutex mDiagnosticMutex;
        bool mDiagnosticInitialized = false;
        mutable std::map<std::pair<int, int>, std::shared_ptr<const DiagnosticPlacements>> mDiagnosticCells;

    public:
        void init(const Store<ESM::Static>& statics, const Files::Collections& fileCollections,
            const std::vector<std::string>& groundcoverFiles, ToUTF8::Utf8Encoder* encoder,
            Loading::Listener* listener);

        VFS::Path::NormalizedView getGroundcoverModel(ESM::RefId id) const
        {
            auto it = mMeshCache.find(id);
            if (it == mMeshCache.end())
                return {};
            return it->second;
        }

        void initCell(ESM::Cell& cell, int cellX, int cellY) const;
    };
}

#endif
