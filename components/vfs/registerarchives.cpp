#include "registerarchives.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <string_view>
#include <thread>

#include <components/diagnostics/timing.hpp>
#include <components/diagnostics/startuptiming.hpp>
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

        namespace ST = Diagnostics::StartupTiming;
        const bool capture = ST::enabled;
        const auto archiveStart = ST::now(capture);
        double archiveOpenMs = 0;
        visitArchivePaths(dataDirs, archives, [&](const std::filesystem::path& archivePath) {
            // Last BSA has the highest priority
            Log(Debug::Info) << "Adding BSA archive " << archivePath;
            const auto openStart = ST::now(capture);
            vfs->addArchive(makeBsaArchive(archivePath, encoder));
            if (capture)
            {
                const double openMs = ST::elapsedMs(openStart);
                archiveOpenMs += openMs;
                if (openMs >= 100.0)
                    Log(Debug::Info) << "Startup slow BSA: ms=" << openMs << " path=" << archivePath;
            }
            if (listener != nullptr)
                listener->increaseProgress();
        });

        if (capture)
            Log(Debug::Info) << "Startup BSA registration: wallMs=" << ST::elapsedMs(archiveStart)
                         << " openMs=" << archiveOpenMs << " count=" << archives.size();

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
            std::vector<double> scanMs;
            if (capture)
                scanMs.resize(uniqueDirs.size());
            const auto scanStart = ST::now(capture);
            if (listener)
            {
                // Preserve RC2's per-file progress on the UI thread.
                for (std::size_t i = 0; i < uniqueDirs.size(); ++i)
                {
                    const auto start = ST::now(capture);
                    vfs->addArchive(std::make_unique<FileSystemArchive>(uniqueDirs[i], listener));
                    if (capture)
                        scanMs[i] = ST::elapsedMs(start);
                }
            }
            else
            {
                // Preserve the custom parallel scanner with deterministic archive priority.
                std::vector<std::unique_ptr<FileSystemArchive>> scanned(uniqueDirs.size());
                const auto workers = std::min(4u, std::max(1u, std::thread::hardware_concurrency()));
                Misc::parallelFor(uniqueDirs.size(), workers,
                    [&](std::size_t i) {
                        const auto start = ST::now(capture);
                        scanned[i] = std::make_unique<FileSystemArchive>(uniqueDirs[i]);
                        if (capture)
                            scanMs[i] = ST::elapsedMs(start);
                    });
                for (auto& archive : scanned)
                    vfs->addArchive(std::move(archive));
            }
            if (capture)
            {
                const double scanWallMs = ST::elapsedMs(scanStart);
                double sumMs = 0;
                double maxMs = 0;
                std::size_t slowCount = 0;
                // No log writes from scanner threads. Report only slow directories after joining.
                for (std::size_t i = 0; i < scanMs.size(); ++i)
                {
                    const double ms = scanMs[i];
                    sumMs += ms;
                    maxMs = std::max(maxMs, ms);
                    if (ms >= 100.0)
                    {
                        ++slowCount;
                        Log(Debug::Info) << "Startup slow directory: ms=" << ms << " path=" << uniqueDirs[i];
                    }
                }
                Log(Debug::Info) << "Startup loose scan: wallMs=" << scanWallMs << " sumWorkerMs=" << sumMs
                                 << " maxDirectoryMs=" << maxMs << " slowCount=" << slowCount
                                 << " directories=" << uniqueDirs.size()
                                 << " workerCap=" << (listener ? 1u : std::min(4u, std::max(1u, std::thread::hardware_concurrency())));
            }
        }

        Diagnostics::Scope indexTiming("startup", "vfs", "buildIndex");
        const auto indexStart = ST::now(capture);
        vfs->buildIndex();
        if (capture)
            Log(Debug::Info) << "Startup VFS merge: wallMs=" << ST::elapsedMs(indexStart);
    }

}
