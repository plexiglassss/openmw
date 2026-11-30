#include "manager.hpp"

#include <cassert>
#include <stdexcept>

#include <components/files/conversion.hpp>
#include <components/misc/strings/lower.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include "archive.hpp"
#include "file.hpp"
#include "pathutil.hpp"
#include "recursivedirectoryiterator.hpp"

namespace VFS
{
    thread_local FileDependencies* FileDependencies::sCurrent = nullptr;

    FileDependencies::FileDependencies(const Manager& manager)
        : mManager(manager)
        , mPrevious(sCurrent)
    {
        sCurrent = this;
    }

    FileDependencies::~FileDependencies()
    {
        sCurrent = mPrevious;
    }

    void Manager::recordDependency(std::string_view name) const
    {
        if (FileDependencies* dependencies = FileDependencies::sCurrent;
            dependencies != nullptr && &dependencies->mManager == this && dependencies->mComplete)
        {
            if (dependencies->mPaths.size() < 4096)
                dependencies->mPaths.emplace(name);
            else
                dependencies->mComplete = false;
        }
    }

    void Manager::discardDependencies() const
    {
        if (FileDependencies* dependencies = FileDependencies::sCurrent;
            dependencies != nullptr && &dependencies->mManager == this)
            dependencies->mComplete = false;
    }

    Manager::Manager() = default;

    Manager::~Manager() = default;

    std::vector<std::string> Manager::getPathsInDirectory(std::string_view name) const
    {
        if (name.find_first_of("/\\") != std::string_view::npos)
            throw std::invalid_argument("Expected one directory name");
        const auto component = Path::Normalized(name);
        const std::string& directory = component.value();
        if (directory.empty() || directory == "." || directory == "..")
            throw std::invalid_argument("Expected one directory name");

        std::vector<std::string> paths;
        const auto root = directory + '/';
        const auto nested = '/' + root;
        for (const auto& item : mIndex)
        {
            const auto& path = item.first.value();
            if (path.starts_with(root) || path.find(nested) != std::string::npos)
                paths.emplace_back(path);
        }
        return paths;
    }

    void Manager::reset()
    {
        ++mIndexRevision;
        mIndex.clear();
        mArchives.clear();
    }

    void Manager::addArchive(std::unique_ptr<Archive>&& archive)
    {
        mArchives.push_back(std::move(archive));
    }

    void Manager::buildIndex()
    {
        ++mIndexRevision;
        mIndex.clear();

        for (const auto& archive : mArchives)
            archive->listResources(mIndex);
    }

    Files::IStreamPtr Manager::find(Path::NormalizedView name) const
    {
        return findNormalized(name.value());
    }

    Files::IStreamPtr Manager::get(const Path::Normalized& name) const
    {
        return getNormalized(name);
    }

    Files::IStreamPtr Manager::get(Path::NormalizedView name) const
    {
        return getNormalized(name.value());
    }

    Files::IStreamPtr Manager::getNormalized(std::string_view normalizedName) const
    {
        assert(Path::isNormalized(normalizedName));
        auto ptr = findNormalized(normalizedName);
        if (ptr == nullptr)
            throw std::runtime_error("Resource '" + std::string(normalizedName) + "' not found");
        return ptr;
    }

    bool Manager::exists(const Path::Normalized& name) const
    {
        recordDependency(name.value());
        return mIndex.find(name) != mIndex.end();
    }

    bool Manager::exists(Path::NormalizedView name) const
    {
        recordDependency(name.value());
        return mIndex.find(name) != mIndex.end();
    }

    std::string Manager::getArchive(const Path::Normalized& name) const
    {
        for (auto it = mArchives.rbegin(); it != mArchives.rend(); ++it)
        {
            if ((*it)->contains(name))
                return (*it)->getDescription();
        }
        return {};
    }

    std::filesystem::file_time_type Manager::getLastModified(VFS::Path::NormalizedView name) const
    {
        const auto found = mIndex.find(name);
        if (found == mIndex.end())
            throw std::runtime_error("Resource '" + std::string(name.value()) + "' not found");
        return found->second->getLastModified();
    }

    const std::filesystem::path& Manager::getSourcePath(VFS::Path::NormalizedView name) const
    {
        const auto found = mIndex.find(name);
        if (found == mIndex.end())
            throw std::runtime_error("Resource '" + std::string(name.value()) + "' not found");
        return found->second->getSourcePath();
    }

    std::string Manager::getStem(VFS::Path::NormalizedView name) const
    {
        const auto found = mIndex.find(name);
        if (found == mIndex.end())
            throw std::runtime_error("Resource '" + std::string(name.value()) + "' not found");
        return found->second->getStem();
    }

    RecursiveDirectoryRange Manager::getRecursiveDirectoryIterator(std::string_view path) const
    {
        if (path.empty())
            return { mIndex.begin(), mIndex.end() };
        std::string normalized = Path::normalizeFilename(path);
        const auto it = mIndex.lower_bound(normalized);
        if (it == mIndex.end() || !it->first.view().starts_with(normalized))
            return { it, it };
        ++normalized.back();
        return { it, mIndex.lower_bound(normalized) };
    }

    RecursiveDirectoryRange Manager::getRecursiveDirectoryIterator(VFS::Path::NormalizedView path) const
    {
        if (path.value().empty())
            return { mIndex.begin(), mIndex.end() };
        const auto it = mIndex.lower_bound(path);
        if (it == mIndex.end() || !it->first.view().starts_with(path.value()))
            return { it, it };
        std::string copy(path.value());
        ++copy.back();
        return { it, mIndex.lower_bound(copy) };
    }

    RecursiveDirectoryRange Manager::getRecursiveDirectoryIterator() const
    {
        return { mIndex.begin(), mIndex.end() };
    }

    Files::IStreamPtr Manager::findNormalized(std::string_view normalizedPath) const
    {
        assert(Path::isNormalized(normalizedPath));
        recordDependency(normalizedPath);
        const auto it = mIndex.find(normalizedPath);
        if (it == mIndex.end())
            return nullptr;
        return it->second->open();
    }
}
