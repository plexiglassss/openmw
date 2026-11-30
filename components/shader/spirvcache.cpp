#include "spirvcache.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <fstream>
#include <functional>
#include <system_error>
#include <thread>

#include <zlib.h>

#include <components/debug/debuglog.hpp>
#include <components/misc/hash.hpp>
#include <components/misc/thread.hpp>

namespace
{
    constexpr std::uint32_t sMagic = 0x564b4c43;
    constexpr std::size_t sHeaderWords = 5;
    // No shader reaches this many words.
    constexpr std::uint32_t sMaxWords = 1 << 22;

    std::uint32_t checksum(std::span<const std::uint32_t> code)
    {
        const Bytef* bytes = reinterpret_cast<const Bytef*>(code.data());
        return static_cast<std::uint32_t>(crc32(crc32(0, nullptr, 0), bytes, static_cast<uInt>(code.size_bytes())));
    }

    std::filesystem::path entryPath(const std::filesystem::path& directory, const Shader::SpirvKey& key)
    {
        return directory / std::format("{:016x}.spv", key.mHash);
    }

    // Trims evict by last use; a day's precision suffices.
    void touch(const std::filesystem::path& path)
    {
        const std::filesystem::file_time_type now = std::filesystem::file_time_type::clock::now();
        std::error_code error;
        const std::filesystem::file_time_type time = std::filesystem::last_write_time(path, error);
        if (!error && now - time > std::chrono::days(1))
            std::filesystem::last_write_time(path, now, error);
    }
}

namespace Shader
{
    SpirvKey makeSpirvKey(
        SpirvStage stage, SpirvTarget target, std::string_view source, std::string_view compilerVersion)
    {
        std::uint64_t hash = 0;
        Misc::hashCombine(hash, source);
        Misc::hashCombine(hash, compilerVersion);
        Misc::hashCombine(hash, static_cast<int>(stage));
        Misc::hashCombine(hash, static_cast<int>(target));
        return SpirvKey{ hash };
    }

    std::uint64_t spirvCacheBudget(std::uint64_t freeBytes)
    {
        constexpr std::uint64_t mebibyte = std::uint64_t{ 1 } << 20;
        // One build's shaders fit the floor several times.
        return std::clamp(freeBytes / 16, 512 * mebibyte, 2048 * mebibyte);
    }

    SpirvCache::SpirvCache(const std::filesystem::path& cachePath)
        : mDirectory(cachePath / "spirv")
    {
    }

    SpirvCache::~SpirvCache()
    {
        mStop = true;
        if (mTrimmer.joinable())
            mTrimmer.join();
    }

    std::optional<std::vector<std::uint32_t>> SpirvCache::get(const SpirvKey& key) const
    {
        const std::filesystem::path path = entryPath(mDirectory, key);
        std::ifstream stream(path, std::ios::binary);
        if (!stream)
            return std::nullopt;

        std::array<std::uint32_t, sHeaderWords> header{};
        stream.read(reinterpret_cast<char*>(header.data()), sizeof(header));
        if (stream.gcount() == static_cast<std::streamsize>(sizeof(header)) && header[0] == sMagic
            && header[1] == static_cast<std::uint32_t>(key.mHash)
            && header[2] == static_cast<std::uint32_t>(key.mHash >> 32) && header[3] > 0 && header[3] <= sMaxWords)
        {
            std::vector<std::uint32_t> code(header[3]);
            const std::streamsize bytes = static_cast<std::streamsize>(code.size() * sizeof(std::uint32_t));
            stream.read(reinterpret_cast<char*>(code.data()), bytes);
            if (stream.gcount() == bytes && checksum(code) == header[4])
            {
                stream.close();
                touch(path);
                return code;
            }
        }

        stream.close();
        std::error_code error;
        std::filesystem::remove(path, error);
        return std::nullopt;
    }

    void SpirvCache::put(const SpirvKey& key, std::span<const std::uint32_t> code)
    {
        if (code.empty() || code.size() > sMaxWords)
            return;

        std::error_code error;
        std::filesystem::create_directories(mDirectory, error);
        if (error)
            return;

        // Threads writing one shared stage keep separate files.
        const std::size_t thread = std::hash<std::thread::id>{}(std::this_thread::get_id());
        const std::filesystem::path temporary = mDirectory / std::format("{:016x}.{:x}.tmp", key.mHash, thread);
        {
            std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
            if (!stream)
                return;
            const std::array<std::uint32_t, sHeaderWords> header = { sMagic, static_cast<std::uint32_t>(key.mHash),
                static_cast<std::uint32_t>(key.mHash >> 32), static_cast<std::uint32_t>(code.size()), checksum(code) };
            stream.write(reinterpret_cast<const char*>(header.data()), sizeof(header));
            stream.write(reinterpret_cast<const char*>(code.data()), static_cast<std::streamsize>(code.size_bytes()));
            stream.close();
            if (!stream)
            {
                std::filesystem::remove(temporary, error);
                return;
            }
        }
        std::filesystem::rename(temporary, entryPath(mDirectory, key), error);
        if (error)
            std::filesystem::remove(temporary, error);
    }

    std::uint64_t SpirvCache::trim(std::uint64_t budget) const
    {
        // Writes rename within seconds; older temporaries were cut off.
        constexpr auto temporaryAge = std::chrono::hours(1);
        struct Entry
        {
            std::filesystem::file_time_type mTime;
            std::uint64_t mSize = 0;
            std::filesystem::path mPath;
        };
        const std::filesystem::file_time_type now = std::filesystem::file_time_type::clock::now();
        std::vector<Entry> entries;
        std::uint64_t total = 0;
        std::uint64_t removed = 0;
        std::error_code error;
        for (std::filesystem::directory_iterator it(mDirectory, error), end; !error && it != end && !mStop;
             it.increment(error))
        {
            std::error_code fileError;
            if (it->symlink_status(fileError).type() != std::filesystem::file_type::regular)
                continue;
            const std::filesystem::file_time_type time = it->last_write_time(fileError);
            const std::uint64_t size = fileError ? 0 : it->file_size(fileError);
            if (fileError)
                continue;
            const std::filesystem::path& path = it->path();
            if (path.extension() == ".tmp")
            {
                if (now - time > temporaryAge && std::filesystem::remove(path, fileError))
                    removed += size;
                continue;
            }
            if (path.extension() != ".spv")
                continue;
            entries.push_back(Entry{ time, size, path });
            total += size;
        }
        if (total <= budget)
            return removed;

        // Trimming to three quarters spaces the trims out.
        const std::uint64_t target = budget / 4 * 3;
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.mTime < b.mTime; });
        for (const Entry& entry : entries)
        {
            if (total <= target || mStop)
                break;
            std::error_code fileError;
            if (!std::filesystem::remove(entry.mPath, fileError))
                continue;
            total -= entry.mSize;
            removed += entry.mSize;
        }
        return removed;
    }

    void SpirvCache::trimInBackground()
    {
        if (mTrimmer.joinable())
            return;
        mTrimmer = std::thread([this] {
            Misc::setCurrentThreadIdlePriority();
            std::error_code error;
            const std::filesystem::space_info space = std::filesystem::space(mDirectory, error);
            // Unknown space keeps the full budget.
            const std::uint64_t removed = trim(spirvCacheBudget(error ? UINT64_MAX : space.available));
            if (removed != 0)
                Log(Debug::Info) << "Removed " << (removed >> 20) << " MiB of old SPIR-V";
        });
    }
}
