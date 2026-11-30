#ifndef OPENMW_MWWORLD_MODELPATHS_H
#define OPENMW_MWWORLD_MODELPATHS_H

#include <components/vfs/pathutil.hpp>
#include <vector>

namespace MWWorld
{
    class ESMStore;
    // Effective ESM3 record models, including dynamically inserted records.
    // Engine skeletons, weather and terrain are prepared by their owners.
    std::vector<VFS::Path::Normalized> getRecordModelPaths(const ESMStore& store);
}

#endif
