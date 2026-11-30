#ifndef OPENMW_COMPONENTS_RESOURCEMANAGER_H
#define OPENMW_COMPONENTS_RESOURCEMANAGER_H

#include <components/files/istreamptr.hpp>

#include <filesystem>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "filemap.hpp"
#include "pathutil.hpp"

namespace VFS
{
    class Archive;
    class RecursiveDirectoryRange;
    class Manager;

    class FileDependencies
    {
    public:
        explicit FileDependencies(const Manager& manager);
        ~FileDependencies();
        FileDependencies(const FileDependencies&) = delete;
        FileDependencies& operator=(const FileDependencies&) = delete;

        std::set<Path::Normalized> mPaths;
        bool mComplete = true;

    private:
        friend class Manager;
        static thread_local FileDependencies* sCurrent;
        const Manager& mManager;
        FileDependencies* mPrevious;
    };

    /// @brief The main class responsible for loading files from a virtual file system.
    /// @par Various archive types (e.g. directories on the filesystem, or compressed archives)
    /// can be registered, and will be merged into a single file tree. If the same filename is
    /// contained in multiple archives, the last added archive will have priority.
    /// @par Most of the methods in this class are considered thread-safe, see each method documentation for details.
    class Manager
    {
    public:
        Manager();

        ~Manager();

        // Empty the file index and unregister archives.
        void reset();

        /// Register the given archive. All files contained in it will be added to the index on the next buildIndex()
        /// call.
        void addArchive(std::unique_ptr<Archive>&& archive);

        /// Build the file index. Should be called when all archives have been registered.
        void buildIndex();
        std::uint64_t getIndexRevision() const { return mIndexRevision; }

        /// Does a file with this name exist?
        /// @note May be called from any thread once the index has been built.
        bool exists(const Path::Normalized& name) const;

        bool exists(Path::NormalizedView name) const;

        // Returns open file if exists or nullptr.
        Files::IStreamPtr find(Path::NormalizedView name) const;

        /// Retrieve a file by name.
        /// @note Throws an exception if the file can not be found.
        /// @note May be called from any thread once the index has been built.
        Files::IStreamPtr get(const Path::Normalized& name) const;

        Files::IStreamPtr get(Path::NormalizedView name) const;

        std::string getArchive(const Path::Normalized& name) const;

        /// Recursively iterate over the elements of the given path
        /// In practice it return all files of the VFS starting with the given path
        /// @note the path is normalized
        /// @note May be called from any thread once the index has been built.
        RecursiveDirectoryRange getRecursiveDirectoryIterator(std::string_view path) const;

        RecursiveDirectoryRange getRecursiveDirectoryIterator(VFS::Path::NormalizedView path) const;

        RecursiveDirectoryRange getRecursiveDirectoryIterator() const;
        /// Snapshot of winning paths under a named directory at any depth, in index order.
        std::vector<std::string> getPathsInDirectory(std::string_view name) const;

        std::filesystem::file_time_type getLastModified(VFS::Path::NormalizedView name) const;

        const std::filesystem::path& getSourcePath(VFS::Path::NormalizedView name) const;

        void recordDependency(std::string_view name) const;
        void discardDependencies() const;

        // Equivalent to std::filesystem::path::stem. The result isn't normalized.
        std::string getStem(VFS::Path::NormalizedView name) const;

    private:
        std::vector<std::unique_ptr<Archive>> mArchives;

        FileMap mIndex;
        std::uint64_t mIndexRevision = 1;

        inline Files::IStreamPtr findNormalized(std::string_view normalizedPath) const;

        /// Retrieve a file by name (name is already normalized).
        /// @note Throws an exception if the file can not be found.
        /// @note May be called from any thread once the index has been built.
        Files::IStreamPtr getNormalized(std::string_view normalizedName) const;
    };

}

#endif
