#include "registerarchives.hpp"

#include <filesystem>
#include <map>
#include <string_view>
#include <thread>

#include <components/diagnostics/timing.hpp>
#include <components/misc/parallelfor.hpp>
#include <set>
#include <stdexcept>

#include <components/debug/debuglog.hpp>
#include <components/files/conversion.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/loadinglistener/loadinglistener.hpp>

#include <components/vfs/bsaarchive.hpp>
#include <components/vfs/filesystemarchive.hpp>
#include <components/vfs/manager.hpp>

namespace VFS
{

    namespace
    {
        // Reuse a single reverse-priority search for this registration only.
        // As in Collections::getPath, the first case-insensitive match wins.
        // Stop at each requested archive so opening it and reporting failures
        // still happen in configuration order, including duplicate entries.
        template <class Visitor>
        void visitArchivePaths(const Files::PathContainer& dataDirs, const std::vector<std::string>& archives,
            Visitor&& visit)
        {
            std::map<std::string_view, std::filesystem::path, Misc::StringUtils::CiComp> paths;
            for (const auto& archive : archives)
                paths.try_emplace(archive);

            auto nextDir = dataDirs.rbegin();
            std::filesystem::directory_iterator entry;
            const std::filesystem::directory_iterator end;
            for (const auto& archive : archives)
            {
                const auto& path = paths.at(archive);
                while (path.empty())
                {
                    if (entry != end)
                        ++entry;
                    while (entry == end)
                    {
                        if (nextDir == dataDirs.rend())
                            throw std::runtime_error("Archive '" + archive + "' not found");
                        entry = std::filesystem::directory_iterator(*nextDir++);
                    }
                    const auto match = paths.find(Files::pathToUnicodeString(entry->path().filename()));
                    if (match != paths.end() && match->second.empty())
                        match->second = entry->path();
                }
                visit(path);
            }
        }
    }

    void registerArchives(VFS::Manager* vfs, const Files::Collections& collections,
        const std::vector<std::string>& archives, bool useLooseFiles, const ToUTF8::StatelessUtf8Encoder* encoder,
        Loading::Listener* listener)
    {
        Diagnostics::Scope timing("startup", "vfs", "registerArchives");
        const Files::PathContainer& dataDirs = collections.getPaths();

        visitArchivePaths(dataDirs, archives, [&](const std::filesystem::path& archivePath) {
            // Last BSA has the highest priority
            Log(Debug::Info) << "Adding BSA archive " << archivePath;
            vfs->addArchive(makeBsaArchive(archivePath, encoder));
            if (listener != nullptr)
                listener->increaseProgress();
        });

        if (useLooseFiles)
        {
            Diagnostics::Scope scanTiming("startup", "vfs", "scanDataDirectories");
            std::vector<std::filesystem::path> uniqueDirs;
            std::set<std::filesystem::path> seen;
            for (const auto& dataDir : dataDirs)
            {
                if (seen.insert(dataDir).second)
                {
                    Log(Debug::Info) << "Adding data directory " << dataDir;
                    uniqueDirs.push_back(dataDir);
                }
                else
                    Log(Debug::Info) << "Ignoring duplicate data directory " << dataDir;
            }
            if (listener)
            {
                // Preserve RC2's per-file progress on the UI thread.
                for (const auto& dataDir : uniqueDirs)
                    vfs->addArchive(std::make_unique<FileSystemArchive>(dataDir, listener));
            }
            else
            {
                // Preserve the custom parallel scanner with deterministic archive priority.
                std::vector<std::unique_ptr<FileSystemArchive>> scanned(uniqueDirs.size());
                const auto workers = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
                Misc::parallelFor(uniqueDirs.size(), workers,
                    [&](std::size_t i) { scanned[i] = std::make_unique<FileSystemArchive>(uniqueDirs[i]); });
                for (auto& archive : scanned)
                    vfs->addArchive(std::move(archive));
            }
        }

        Diagnostics::Scope indexTiming("startup", "vfs", "buildIndex");
        vfs->buildIndex();
    }

}
