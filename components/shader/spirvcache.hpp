#ifndef OPENMW_COMPONENTS_SHADER_SPIRVCACHE_H
#define OPENMW_COMPONENTS_SHADER_SPIRVCACHE_H

#include "spirvcompiler.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

namespace Shader
{
    struct SpirvKey
    {
        std::uint64_t mHash = 0;
    };

    SpirvKey makeSpirvKey(
        SpirvStage stage, SpirvTarget target, std::string_view source, std::string_view compilerVersion);

    /// The bytes of SPIR-V kept for this much free disk.
    std::uint64_t spirvCacheBudget(std::uint64_t freeBytes);

    /// Keeps compiled SPIR-V between sessions.
    class SpirvCache
    {
    public:
        /// @param cachePath Where ConfigurationManager::getCachePath points.
        explicit SpirvCache(const std::filesystem::path& cachePath);

        /// Stops a trim in progress.
        ~SpirvCache();

        SpirvCache(const SpirvCache&) = delete;

        SpirvCache& operator=(const SpirvCache&) = delete;

        /// @note Deletes a corrupt entry, then misses.
        std::optional<std::vector<std::uint32_t>> get(const SpirvKey& key) const;

        void put(const SpirvKey& key, std::span<const std::uint32_t> code);

        /// Removes the least recently used entries past the budget.
        /// @return The bytes removed.
        std::uint64_t trim(std::uint64_t budget) const;

        /// Trims for the disk's free space on an idle thread.
        void trimInBackground();

    private:
        std::filesystem::path mDirectory;
        std::atomic<bool> mStop{ false };
        std::thread mTrimmer;
    };
}

#endif
