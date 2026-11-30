#ifndef OPENMW_COMPONENTS_VULKAN_PIPELINECACHE_H
#define OPENMW_COMPONENTS_VULKAN_PIPELINECACHE_H

#include "device.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <thread>

namespace Vulkan
{
    /// The largest cache file kept for this much memory.
    std::uint64_t pipelineCacheLimit(std::uint64_t memoryBytes, bool discrete);

    /// Removes cut-off temporaries and other devices' stale caches.
    /// @param current This device's cache, which stays.
    /// @return The files removed.
    std::size_t removeCacheLeftovers(const std::filesystem::path& directory, const std::filesystem::path& current);

    /// Creation feedback summed over the session.
    struct PipelineCacheStats
    {
        std::uint64_t mCreated = 0;
        /// Creations the driver gave feedback for.
        std::uint64_t mReported = 0;
        std::uint64_t mHits = 0;
    };

    /// What a save does with the file.
    enum class PipelineCacheSave
    {
        Write,
        Keep,
        Remove,
    };

    /// @param loadedOnly The file holds what this session loaded.
    PipelineCacheSave pipelineCacheSave(std::uint64_t bytes, std::uint64_t limit, std::uint64_t freeBytes,
        bool loadedOnly, const PipelineCacheStats& stats);

    /// Keeps compiled pipelines between sessions.
    class PipelineCache
    {
    public:
        /// @param cachePath Where ConfigurationManager::getCachePath points.
        /// @param limit A larger file starts the cache afresh.
        PipelineCache(const Device& device, const std::filesystem::path& cachePath, std::uint64_t limit = UINT64_MAX);

        /// Saves once more.
        ~PipelineCache();

        PipelineCache(const PipelineCache&) = delete;

        PipelineCache& operator=(const PipelineCache&) = delete;

        VkPipelineCache handle() const { return mCache; }

        const std::filesystem::path& path() const { return mPath; }

        /// True when the file matched this device.
        bool loaded() const { return mLoaded; }

        /// Creates through this cache and counts the feedback.
        VkResult create(const VkGraphicsPipelineCreateInfo& info, VkPipeline& pipeline) const;

        VkResult create(const VkComputePipelineCreateInfo& info, VkPipeline& pipeline) const;

        PipelineCacheStats stats() const;

        /// The bytes a save would write.
        std::size_t bytes() const;

        /// Writes the merged cache when it fits the limit.
        void save();

        /// Saves on a thread of its own.
        void saveInBackground();

    private:
        struct Stamp
        {
            std::uintmax_t mSize = 0;
            std::filesystem::file_time_type mTime;

            bool operator==(const Stamp& other) const = default;
        };

        static Stamp stampOf(const std::filesystem::path& path);

        void count(const VkPipelineCreationFeedback& feedback) const;

        const Device& mDevice;
        std::filesystem::path mPath;
        std::uint64_t mLimit = 0;
        VkPipelineCache mCache = VK_NULL_HANDLE;
        bool mLoaded = false;
        bool mWritten = false;
        mutable std::atomic<std::uint64_t> mCreated{ 0 };
        mutable std::atomic<std::uint64_t> mReported{ 0 };
        mutable std::atomic<std::uint64_t> mHits{ 0 };

        /// The file this cache holds whole; empty after a merge.
        Stamp mStamp;
        std::thread mSaver;
    };
}

#endif
