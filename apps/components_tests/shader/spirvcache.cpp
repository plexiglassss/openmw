#include <components/shader/spirvcache.hpp>

#include <components/testing/util.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Shader;

    constexpr std::uint32_t sMagic = 0x07230203;

    constexpr std::string_view sFragment = R"GLSL(#version 450
layout(location = 0) out vec4 color;
void main()
{
    color = vec4(1.0);
}
)GLSL";

    SpirvKey probeKey()
    {
        return makeSpirvKey(SpirvStage::Fragment, SpirvTarget::Vulkan14, sFragment, getSpirvCompilerVersion());
    }

    std::optional<std::vector<std::uint32_t>> compileInto(SpirvCache& cache, SpirvTarget target)
    {
        std::optional<SpirvResult> result
            = SpirvCompiler().compile(SpirvStage::Fragment, target, sFragment, "probe.frag");
        if (!result.has_value())
            return std::nullopt;
        cache.put(makeSpirvKey(SpirvStage::Fragment, target, sFragment, getSpirvCompilerVersion()), result->mCode);
        return std::move(result->mCode);
    }

    std::filesystem::path entryPath(const std::filesystem::path& directory)
    {
        return directory / "spirv" / std::format("{:016x}.spv", probeKey().mHash);
    }

    TEST(SpirvCache, misses_an_empty_directory)
    {
        const SpirvCache cache(TestingOpenMW::currentTestDirPath());
        EXPECT_FALSE(cache.get(probeKey()).has_value());
    }

    TEST(SpirvCache, reads_back_what_it_wrote)
    {
        SpirvCache cache(TestingOpenMW::currentTestDirPath());
        const std::vector<std::uint32_t> code = { sMagic, 1, 2, 3 };
        cache.put(probeKey(), code);
        const std::optional<std::vector<std::uint32_t>> loaded = cache.get(probeKey());
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(*loaded, code);
    }

    TEST(SpirvCache, drops_a_truncated_entry)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        SpirvCache cache(directory);
        cache.put(probeKey(), std::vector<std::uint32_t>{ sMagic, 1, 2, 3 });
        std::filesystem::resize_file(entryPath(directory), 12);

        EXPECT_FALSE(cache.get(probeKey()).has_value());
        EXPECT_FALSE(std::filesystem::exists(entryPath(directory)));
    }

    TEST(SpirvCache, drops_an_entry_with_a_broken_checksum)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        SpirvCache cache(directory);
        cache.put(probeKey(), std::vector<std::uint32_t>{ sMagic, 1, 2, 3 });
        {
            std::fstream stream(entryPath(directory), std::ios::binary | std::ios::in | std::ios::out);
            stream.seekp(20);
            stream.put('\x7f');
        }

        EXPECT_FALSE(cache.get(probeKey()).has_value());
        EXPECT_FALSE(std::filesystem::exists(entryPath(directory)));
    }

    TEST(SpirvCache, refreshes_an_entry_it_reads)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        SpirvCache cache(directory);
        cache.put(probeKey(), std::vector<std::uint32_t>{ sMagic, 1, 2, 3 });
        const std::filesystem::file_time_type old
            = std::filesystem::file_time_type::clock::now() - std::chrono::days(3);
        std::filesystem::last_write_time(entryPath(directory), old);

        ASSERT_TRUE(cache.get(probeKey()).has_value());
        EXPECT_GT(std::filesystem::last_write_time(entryPath(directory)), old + std::chrono::days(2));
    }

    TEST(SpirvCache, trims_the_least_recently_used)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        const SpirvCache cache(directory);
        std::filesystem::create_directories(directory / "spirv");
        const std::filesystem::file_time_type now = std::filesystem::file_time_type::clock::now();
        std::vector<std::filesystem::path> entries;
        for (int i = 0; i < 8; ++i)
        {
            entries.push_back(directory / "spirv" / std::format("{:016x}.spv", i));
            std::ofstream(entries.back(), std::ios::binary) << std::string(1000, 'x');
            std::filesystem::last_write_time(entries.back(), now - std::chrono::hours(8 - i));
        }

        EXPECT_EQ(cache.trim(8000), 0u);
        EXPECT_EQ(cache.trim(4000), 5000u);
        for (int i = 0; i < 8; ++i)
            EXPECT_EQ(std::filesystem::exists(entries[i]), i >= 5) << i;
    }

    TEST(SpirvCache, trims_cut_off_writes)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        const SpirvCache cache(directory);
        std::filesystem::create_directories(directory / "spirv");
        const std::filesystem::path cutOff = directory / "spirv" / "0000000000000001.2.tmp";
        const std::filesystem::path writing = directory / "spirv" / "0000000000000003.4.tmp";
        std::ofstream(cutOff, std::ios::binary) << "x";
        std::ofstream(writing, std::ios::binary) << "x";
        std::filesystem::last_write_time(cutOff, std::filesystem::file_time_type::clock::now() - std::chrono::hours(2));

        cache.trim(UINT64_MAX);
        EXPECT_FALSE(std::filesystem::exists(cutOff));
        EXPECT_TRUE(std::filesystem::exists(writing));
    }

    TEST(SpirvCache, scales_the_budget_with_free_space)
    {
        constexpr std::uint64_t mebibyte = std::uint64_t{ 1 } << 20;
        EXPECT_EQ(spirvCacheBudget(0), 512 * mebibyte);
        EXPECT_EQ(spirvCacheBudget(16384 * mebibyte), 1024 * mebibyte);
        EXPECT_EQ(spirvCacheBudget(UINT64_MAX), 2048 * mebibyte);
    }

    TEST(SpirvCache, keys_the_stage_target_and_compiler)
    {
        const SpirvKey key = probeKey();
        EXPECT_NE(key.mHash,
            makeSpirvKey(SpirvStage::Vertex, SpirvTarget::Vulkan14, sFragment, getSpirvCompilerVersion()).mHash);
        EXPECT_NE(key.mHash,
            makeSpirvKey(SpirvStage::Fragment, SpirvTarget::Vulkan13, sFragment, getSpirvCompilerVersion()).mHash);
        EXPECT_NE(key.mHash,
            makeSpirvKey(SpirvStage::Fragment, SpirvTarget::Vulkan12, sFragment, getSpirvCompilerVersion()).mHash);
        EXPECT_NE(
            key.mHash, makeSpirvKey(SpirvStage::Fragment, SpirvTarget::Vulkan14, sFragment, "glslang 0.0.0").mHash);
    }

    TEST(SpirvCache, compiles_a_miss_and_keeps_it)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        SpirvCache cache(directory);

        const std::optional<std::vector<std::uint32_t>> compiled = compileInto(cache, SpirvTarget::Vulkan14);
        ASSERT_TRUE(compiled.has_value());
        EXPECT_EQ(compiled->front(), sMagic);

        const SpirvCache reopened(directory);
        EXPECT_EQ(reopened.get(probeKey()), compiled);
    }

    TEST(SpirvCache, separates_target_entries)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        SpirvCache cache(directory);

        const std::optional<std::vector<std::uint32_t>> vulkan12 = compileInto(cache, SpirvTarget::Vulkan12);
        const std::optional<std::vector<std::uint32_t>> vulkan13 = compileInto(cache, SpirvTarget::Vulkan13);
        ASSERT_TRUE(vulkan12.has_value());
        ASSERT_TRUE(vulkan13.has_value());
        ASSERT_GT(vulkan12->size(), 1);
        ASSERT_GT(vulkan13->size(), 1);
        EXPECT_NE((*vulkan12)[1], (*vulkan13)[1]);

        const SpirvKey key12
            = makeSpirvKey(SpirvStage::Fragment, SpirvTarget::Vulkan12, sFragment, getSpirvCompilerVersion());
        const SpirvKey key13
            = makeSpirvKey(SpirvStage::Fragment, SpirvTarget::Vulkan13, sFragment, getSpirvCompilerVersion());
        EXPECT_EQ(cache.get(key12), vulkan12);
        EXPECT_EQ(cache.get(key13), vulkan13);
    }
}
