#ifndef OPENMW_MWRENDER_CLOCKWORK_MODELREADERS_H
#define OPENMW_MWRENDER_CLOCKWORK_MODELREADERS_H

#include <osgDB/Registry>

#include <components/misc/pathhelpers.hpp>
#include <components/misc/resourcehelpers.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>
#include <set>
#include <map>
#include <vector>

#include <algorithm>
#include <string>
#include <string_view>

namespace MWRender::Clockwork
{
    // Selection does not read model bytes. Unreferenced or missing resources are
    // left to the ordinary first-use loader, which retains its diagnostics.
    inline std::vector<VFS::Path::Normalized> materialModelPaths(const VFS::Manager& vfs,
        std::vector<VFS::Path::Normalized> roots, const std::map<std::string, bool>& readers)
    {
        const std::size_t original = roots.size();
        for (std::size_t i = 0; i < original; ++i)
        {
            const auto animated = Misc::ResourceHelpers::correctActorModelPath(roots[i], &vfs);
            if (animated != roots[i])
                roots.emplace_back(animated);
        }
        std::set<std::string> stems;
        std::set<std::string> animationDirectories;
        for (const auto& path : roots)
        {
            const std::string_view value = path.value();
            const auto dot = value.rfind('.');
            if (dot == std::string_view::npos)
                continue;
            const std::string stem(value.substr(0, dot));
            stems.insert(stem);
            if (value.starts_with("meshes/"))
                animationDirectories.insert("animations/" + stem.substr(7) + '/');
        }
        // Only inspect names here; do not parse unrelated NIFs in the VFS.
        for (const auto& path : vfs.getRecursiveDirectoryIterator())
        {
            const std::string_view value = path.value();
            if (!value.ends_with(".nif"))
                continue;
            std::string_view stem = value.substr(0, value.size() - 4);
            bool variant = false;
            for (const std::string_view suffix : { "_sh", "_dist", "_far", "_lod" })
            {
                const auto at = stem.rfind(suffix);
                if (at == std::string_view::npos)
                    continue;
                const auto tail = stem.substr(at + suffix.size());
                const bool numbered = suffix != "_sh" && tail.size() > 1 && tail.front() == '_'
                    && std::all_of(tail.begin() + 1, tail.end(), [](char c) { return c >= '0' && c <= '9'; });
                if ((tail.empty() || numbered) && stems.contains(std::string(stem.substr(0, at))))
                    variant = true;
            }
            if (variant)
                roots.emplace_back(path);
        }
        for (const auto& directory : animationDirectories)
            for (const auto& path : vfs.getRecursiveDirectoryIterator(directory))
                if (path.value().ends_with(".nif"))
                    roots.emplace_back(path);
        std::erase_if(roots, [&](const auto& path) {
            const auto found = readers.find(std::string(Misc::getFileExtension(path.value())));
            return found == readers.end() || !found->second || !vfs.exists(path);
        });
        std::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
        return roots;
    }

    // Select candidates from SceneManager's known formats and registered
    // readers. Only loading the real VFS resource establishes parse support;
    // parsing dummy filenames/streams is neither metadata nor a safe probe.
    inline bool materialModelCandidate(
        std::string_view extension, const osgDB::Registry::ReaderWriterList& readers)
    {
        if (extension == "nif")
            return true;
        constexpr std::string_view meshTypes[] = { "osg", "osgt", "osgb", "osgx", "osg2", "dae" };
        if (std::find(std::begin(meshTypes), std::end(meshTypes), extension) == std::end(meshTypes))
            return false;
        return std::any_of(readers.begin(), readers.end(), [&](const auto& reader) {
            return reader && reader->acceptsExtension(std::string(extension));
        });
    }
}

#endif
