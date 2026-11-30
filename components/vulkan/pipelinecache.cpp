#include "pipelinecache.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/inflight.hpp>

#include "commands.hpp"

namespace Vulkan
{
    namespace
    {
        std::vector<std::byte> readFile(const std::filesystem::path& path, std::uint64_t limit)
        {
            std::ifstream stream(path, std::ios::binary | std::ios::ate);
            if (!stream)
                return {};
            const std::streamoff size = stream.tellg();
            if (size <= 0 || static_cast<std::uint64_t>(size) > limit)
                return {};
            std::vector<std::byte> data(static_cast<std::size_t>(size));
            stream.seekg(0);
            stream.read(reinterpret_cast<char*>(data.data()), size);
            if (!stream)
                return {};
            return data;
        }

        std::vector<std::byte> cacheData(const Device& device, VkPipelineCache cache, std::uint64_t limit)
        {
            std::size_t size = 0;
            if (vkGetPipelineCacheData(device.handle(), cache, &size, nullptr) != VK_SUCCESS || size == 0
                || size > limit)
                return {};
            std::vector<std::byte> data(size);
            if (vkGetPipelineCacheData(device.handle(), cache, &size, data.data()) != VK_SUCCESS)
                return {};
            data.resize(size);
            return data;
        }

        bool headerMatches(const std::vector<std::byte>& data, const DeviceDescription& description)
        {
            if (data.size() < sizeof(VkPipelineCacheHeaderVersionOne))
                return false;
            // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
            VkPipelineCacheHeaderVersionOne header{};
            std::memcpy(&header, data.data(), sizeof(header));
            if (header.headerSize < sizeof(header) || header.headerSize > data.size()
                || header.headerVersion != VK_PIPELINE_CACHE_HEADER_VERSION_ONE)
                return false;
            if (header.vendorID != description.mVendorId || header.deviceID != description.mDeviceId)
                return false;
            std::string uuid;
            for (std::size_t i = 0; i < VK_UUID_SIZE; ++i)
                uuid += std::format("{:02x}", header.pipelineCacheUUID[i]);
            return description.mPipelineCacheUuid == uuid;
        }

        std::uint64_t freeSpace(const std::filesystem::path& directory)
        {
            std::error_code error;
            const std::filesystem::space_info space = std::filesystem::space(directory, error);
            // Unknown space does not stop a save.
            return error ? UINT64_MAX : space.available;
        }
    }

    std::uint64_t pipelineCacheLimit(std::uint64_t memoryBytes, bool discrete)
    {
        constexpr std::uint64_t mebibyte = std::uint64_t{ 1 } << 20;
        constexpr std::uint64_t cap = 4096 * mebibyte;
        // A refused save rebuilds every pipeline next launch.
        if (discrete)
            return cap;
        // Shared memory holds the whole loaded cache.
        const std::uint64_t limit = memoryBytes != 0 ? memoryBytes / 32 : 64 * mebibyte;
        return std::clamp(limit, 32 * mebibyte, cap);
    }

    std::size_t removeCacheLeftovers(const std::filesystem::path& directory, const std::filesystem::path& current)
    {
        // Saves rename within seconds; older temporaries were cut off.
        constexpr auto temporaryAge = std::chrono::hours(1);
        // Driver updates change the UUID and strand the old file.
        constexpr auto foreignAge = std::chrono::days(30);
        const std::filesystem::file_time_type now = std::filesystem::file_time_type::clock::now();
        std::size_t removed = 0;
        std::error_code error;
        for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error))
        {
            std::error_code fileError;
            if (it->symlink_status(fileError).type() != std::filesystem::file_type::regular)
                continue;
            const std::filesystem::path& path = it->path();
            const bool temporary = path.extension() == ".tmp";
            const bool foreign = !temporary && path.extension() == ".bin"
                && path.filename().u8string().starts_with(u8"pipeline-") && path.filename() != current.filename();
            if (!temporary && !foreign)
                continue;
            const auto age = now - it->last_write_time(fileError);
            if (fileError || (temporary ? age < temporaryAge : age < foreignAge))
                continue;
            if (std::filesystem::remove(path, fileError))
                ++removed;
        }
        return removed;
    }

    PipelineCacheSave pipelineCacheSave(std::uint64_t bytes, std::uint64_t limit, std::uint64_t freeBytes,
        bool loadedOnly, const PipelineCacheStats& stats)
    {
        if (bytes > limit)
        {
            // Few or unreported hits mean older builds wrote it.
            const bool stale = stats.mReported == 0 || stats.mHits * 4 < stats.mReported;
            return loadedOnly && stale ? PipelineCacheSave::Remove : PipelineCacheSave::Keep;
        }
        // The disk keeps at least the cache's size free.
        return freeBytes / 2 < bytes ? PipelineCacheSave::Keep : PipelineCacheSave::Write;
    }

    PipelineCache::PipelineCache(const Device& device, const std::filesystem::path& cachePath, std::uint64_t limit)
        : mDevice(device)
        , mLimit(limit)
    {
        const DeviceDescription description = device.instance().describe(device.index());
        mPath = cachePath / ("pipeline-" + description.mPipelineCacheUuid + ".bin");
        if (const std::size_t removed = removeCacheLeftovers(cachePath, mPath); removed != 0)
            Log(Debug::Info) << "Removed " << removed << " leftover cache files";

        std::error_code error;
        const std::uintmax_t size = std::filesystem::file_size(mPath, error);
        std::vector<std::byte> data;
        if (!error && size > mLimit)
        {
            Log(Debug::Info) << "Starting a new pipeline cache past " << (mLimit >> 20) << " MiB";
            std::filesystem::remove(mPath, error);
        }
        else
            data = readFile(mPath, mLimit);
        mLoaded = headerMatches(data, description);
        mStamp = stampOf(mPath);

        VkPipelineCacheCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        if (mLoaded)
        {
            createInfo.initialDataSize = data.size();
            createInfo.pInitialData = data.data();
        }
        else if (!data.empty())
        {
            // The name holds this device's UUID; the file is stale.
            Log(Debug::Info) << "Dropping a pipeline cache that does not match";
            std::filesystem::remove(mPath, error);
        }

        check(vkCreatePipelineCache(device.handle(), &createInfo, nullptr, &mCache), "vkCreatePipelineCache");
        device.setName(objectHandle(mCache), VK_OBJECT_TYPE_PIPELINE_CACHE, "pipeline cache");
    }

    PipelineCache::~PipelineCache()
    {
        if (mSaver.joinable())
            mSaver.join();
        save();
        vkDestroyPipelineCache(mDevice.handle(), mCache, nullptr);
    }

    VkResult PipelineCache::create(const VkGraphicsPipelineCreateInfo& info, VkPipeline& pipeline) const
    {
        if (mDevice.caps().mEntry == Entry::Vulkan12)
        {
            const VkResult result = mDevice.commands().createPipeline(mCache, info, &pipeline);
            expectName(objectHandle(pipeline));
            mCreated.fetch_add(1, std::memory_order_relaxed);
            return result;
        }
        VkPipelineCreationFeedback whole{};
        VkPipelineCreationFeedbackCreateInfo feedback{};
        feedback.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO;
        feedback.pNext = info.pNext;
        feedback.pPipelineCreationFeedback = &whole;
        VkGraphicsPipelineCreateInfo chained = info;
        chained.pNext = &feedback;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Pipeline, "graphics");
        const VkResult result = vkCreateGraphicsPipelines(mDevice.handle(), mCache, 1, &chained, nullptr, &pipeline);
        expectName(objectHandle(pipeline));
        count(whole);
        return result;
    }

    VkResult PipelineCache::create(const VkComputePipelineCreateInfo& info, VkPipeline& pipeline) const
    {
        if (mDevice.caps().mEntry == Entry::Vulkan12)
        {
            const VkResult result = vkCreateComputePipelines(mDevice.handle(), mCache, 1, &info, nullptr, &pipeline);
            expectName(objectHandle(pipeline));
            mCreated.fetch_add(1, std::memory_order_relaxed);
            return result;
        }
        VkPipelineCreationFeedback whole{};
        VkPipelineCreationFeedbackCreateInfo feedback{};
        feedback.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO;
        feedback.pNext = info.pNext;
        feedback.pPipelineCreationFeedback = &whole;
        VkComputePipelineCreateInfo chained = info;
        chained.pNext = &feedback;
        const Diagnostics::InFlightCall call(Diagnostics::DriverCall::Pipeline, "compute");
        const VkResult result = vkCreateComputePipelines(mDevice.handle(), mCache, 1, &chained, nullptr, &pipeline);
        expectName(objectHandle(pipeline));
        count(whole);
        return result;
    }

    void PipelineCache::count(const VkPipelineCreationFeedback& feedback) const
    {
        mCreated.fetch_add(1, std::memory_order_relaxed);
        if ((feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) == 0)
            return;
        mReported.fetch_add(1, std::memory_order_relaxed);
        if ((feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0)
            mHits.fetch_add(1, std::memory_order_relaxed);
    }

    PipelineCacheStats PipelineCache::stats() const
    {
        return PipelineCacheStats{ mCreated.load(std::memory_order_relaxed), mReported.load(std::memory_order_relaxed),
            mHits.load(std::memory_order_relaxed) };
    }

    std::size_t PipelineCache::bytes() const
    {
        std::size_t size = 0;
        if (vkGetPipelineCacheData(mDevice.handle(), mCache, &size, nullptr) != VK_SUCCESS)
            return 0;
        return size;
    }

    PipelineCache::Stamp PipelineCache::stampOf(const std::filesystem::path& path)
    {
        std::error_code error;
        Stamp stamp;
        stamp.mSize = std::filesystem::file_size(path, error);
        if (error)
            return {};
        stamp.mTime = std::filesystem::last_write_time(path, error);
        return error ? Stamp{} : stamp;
    }

    void PipelineCache::save()
    {
        std::vector<std::byte> data;
        bool merged = false;
        // Another process wrote the file since this one read it.
        if (stampOf(mPath) != mStamp)
        {
            VkPipelineCache other = VK_NULL_HANDLE;
            {
                const DeviceDescription description = mDevice.instance().describe(mDevice.index());
                const std::vector<std::byte> disk = readFile(mPath, mLimit);
                if (headerMatches(disk, description))
                {
                    VkPipelineCacheCreateInfo createInfo{};
                    createInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
                    createInfo.initialDataSize = disk.size();
                    createInfo.pInitialData = disk.data();
                    if (vkCreatePipelineCache(mDevice.handle(), &createInfo, nullptr, &other) != VK_SUCCESS)
                        other = VK_NULL_HANDLE;
                }
            }
            if (other != VK_NULL_HANDLE)
            {
                if (vkMergePipelineCaches(mDevice.handle(), other, 1, &mCache) == VK_SUCCESS)
                {
                    // Past the limit, this session's pipelines stay.
                    data = cacheData(mDevice, other, mLimit);
                    merged = !data.empty();
                }
                vkDestroyPipelineCache(mDevice.handle(), other, nullptr);
            }
        }

        const std::size_t size = merged ? data.size() : bytes();
        if (size == 0)
            return;

        std::error_code error;
        std::filesystem::create_directories(mPath.parent_path(), error);
        const bool loadedOnly = mLoaded && !mWritten && stampOf(mPath) == mStamp;
        switch (pipelineCacheSave(size, mLimit, freeSpace(mPath.parent_path()), loadedOnly, stats()))
        {
            case PipelineCacheSave::Remove:
                Log(Debug::Info) << "Removed a stale pipeline cache past " << (mLimit >> 20) << " MiB";
                std::filesystem::remove(mPath, error);
                mStamp = {};
                return;
            case PipelineCacheSave::Keep:
                Log(Debug::Info) << "Did not save " << (size >> 20) << " MiB of pipeline cache";
                return;
            case PipelineCacheSave::Write:
                break;
        }

        if (!merged)
            data = cacheData(mDevice, mCache, mLimit);
        if (data.empty())
            return;

        // Appending keeps the native path, whatever its code page.
        std::filesystem::path temporary = mPath;
        // Each process writes its own file before the rename.
        temporary += std::format(".{:x}.tmp", std::chrono::steady_clock::now().time_since_epoch().count());
        {
            std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
            if (stream)
                stream.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
            if (!stream)
            {
                stream.close();
                std::filesystem::remove(temporary, error);
                return;
            }
        }
        std::filesystem::rename(temporary, mPath, error);
        if (error)
        {
            std::filesystem::remove(temporary, error);
            return;
        }
        mWritten = true;
        // A merged file holds more than this cache.
        mStamp = merged ? Stamp{} : stampOf(mPath);
        Log(Debug::Info) << "Saved " << (data.size() >> 20) << " MiB of pipeline cache" << (merged ? ", merged" : "");
    }

    void PipelineCache::saveInBackground()
    {
        if (mSaver.joinable())
            mSaver.join();
        mSaver = std::thread([this] { save(); });
    }
}
