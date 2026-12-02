#include "fixture.hpp"

#include <components/diagnostics/scope.hpp>
#include <components/shader/spirvcompiler.hpp>
#include <components/testing/util.hpp>
#include <components/vulkan/descriptors.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/pipelinecache.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    FrameOptions smallRing()
    {
        FrameOptions options;
        options.mStagingBytes = 4096;
        options.mDescriptorSets = 4;
        return options;
    }

    TEST(VulkanFrame, submits_ten_empty_frames)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        FrameRing ring(*vulkan.mDevice, smallRing());
        for (std::size_t frame = 0; frame < 10; ++frame)
        {
            ring.begin(frame);
            EXPECT_EQ(ring.submit({}, {}), frame + 1);
        }
        vulkan.mDevice->waitIdle();
        EXPECT_EQ(ring.submitted(), 10u);
        EXPECT_EQ(ring.completed(), 10u);
    }

    TEST(VulkanFrame, reports_stalled_frame_slots)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        for (const bool stalled : { false, true })
        {
            SCOPED_TRACE(stalled);
            Device device(*vulkan.mInstance);
            FrameRing ring(device, smallRing());
            int lost = 0;
            device.setLostCallback([&] { ++lost; });
            VkSemaphoreTypeCreateInfo type{};
            type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            info.pNext = &type;
            VkSemaphore gate = VK_NULL_HANDLE;
            ASSERT_EQ(vkCreateSemaphore(device.handle(), &info, nullptr, &gate), VK_SUCCESS);
            VkSemaphoreSubmitInfo wait{};
            wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wait.semaphore = gate;
            wait.value = 1;
            wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            ring.begin(0);
            ring.submit({ &wait, 1 }, {});
            auto pending = std::async(std::launch::async, [&] {
                try
                {
                    ring.begin(sFramesInFlight);
                }
                catch (const std::exception& error)
                {
                    return std::string(error.what());
                }
                return std::string();
            });
            const auto status
                = pending.wait_for(stalled ? std::chrono::milliseconds(7000) : std::chrono::milliseconds(100));
            VkSemaphoreSignalInfo release{};
            release.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
            release.semaphore = gate;
            release.value = 1;
            EXPECT_EQ(vkSignalSemaphore(device.handle(), &release), VK_SUCCESS);
            const std::string error = pending.get();
            EXPECT_EQ(status, stalled ? std::future_status::ready : std::future_status::timeout);
            EXPECT_EQ(lost, stalled ? 1 : 0);
            EXPECT_EQ(error, stalled ? "Vulkan device lost" : "");
            EXPECT_EQ(ring.recording(), !stalled);
            if (!stalled)
                ring.submit({}, {});
            device.waitIdle();
            vkDestroySemaphore(device.handle(), gate, nullptr);
            device.setLostCallback({});
        }
    }

    TEST(VulkanFrame, honors_explicit_finite_wait_budgets)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        for (const bool releaseAfterDefault : { false, true })
        {
            SCOPED_TRACE(releaseAfterDefault);
            Device device(*vulkan.mInstance);
            auto options = smallRing();
            options.mWaitNanoseconds = releaseAfterDefault ? 30'000'000'000ull : 20'000'000ull;
            FrameRing ring(device, options);
            int lost = 0;
            device.setLostCallback([&] { ++lost; });
            VkSemaphoreTypeCreateInfo type{};
            type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            info.pNext = &type;
            VkSemaphore gate = VK_NULL_HANDLE;
            ASSERT_EQ(vkCreateSemaphore(device.handle(), &info, nullptr, &gate), VK_SUCCESS);
            VkSemaphoreSubmitInfo wait{};
            wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
            wait.semaphore = gate;
            wait.value = 1;
            wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            ring.begin(0);
            ring.submit({ &wait, 1 }, {});
            std::promise<void> entered;
            auto started = entered.get_future();
            auto pending = std::async(std::launch::async, [&] {
                std::string error;
                const auto start = std::chrono::steady_clock::now();
                entered.set_value();
                try
                {
                    ring.begin(sFramesInFlight);
                }
                catch (const std::exception& failure)
                {
                    error = failure.what();
                }
                return std::pair{ error, std::chrono::steady_clock::now() - start };
            });
            started.wait();
            // The long arm must remain inside its first wait beyond the default
            // five seconds. The short arm must time out while the gate is held.
            const auto status = pending.wait_for(
                releaseAfterDefault ? std::chrono::milliseconds(6000) : std::chrono::milliseconds(2000));
            VkSemaphoreSignalInfo release{};
            release.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
            release.semaphore = gate;
            release.value = 1;
            EXPECT_EQ(vkSignalSemaphore(device.handle(), &release), VK_SUCCESS);
            const auto [error, elapsed] = pending.get();
            testing::Test::RecordProperty(
                releaseAfterDefault ? "extended_wait_milliseconds" : "bounded_wait_milliseconds",
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()));
            if (releaseAfterDefault)
            {
                EXPECT_GE(elapsed, std::chrono::seconds(5));
            }
            EXPECT_EQ(status, releaseAfterDefault ? std::future_status::timeout : std::future_status::ready);
            EXPECT_EQ(lost, releaseAfterDefault ? 0 : 1);
            EXPECT_EQ(error, releaseAfterDefault ? "" : "Vulkan device lost");
            EXPECT_EQ(ring.recording(), releaseAfterDefault);
            if (ring.recording())
                ring.submit({}, {});
            device.waitIdle();
            vkDestroySemaphore(device.handle(), gate, nullptr);
            device.setLostCallback({});
        }
    }

    TEST(VulkanFrame, rejects_zero_and_infinite_wait_budgets)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        for (const std::uint64_t timeout : { std::uint64_t{ 0 }, UINT64_MAX })
        {
            auto options = smallRing();
            options.mWaitNanoseconds = timeout;
            EXPECT_THROW((FrameRing(*vulkan.mDevice, options)), std::invalid_argument);
        }
    }

    TEST(VulkanFrame, retires_in_timeline_order)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        FrameRing ring(*vulkan.mDevice, smallRing());
        std::vector<int> order;
        ring.retire([&] { order.push_back(1); }, 1);
        ring.retire([&] { order.push_back(2); }, 2);

        ring.pollRetired();
        EXPECT_TRUE(order.empty());

        ring.begin(0);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();
        ring.pollRetired();
        EXPECT_EQ(order, std::vector<int>({ 1 }));

        ring.begin(1);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();
        ring.pollRetired();
        EXPECT_EQ(order, std::vector<int>({ 1, 2 }));
    }

    TEST(VulkanFrame, drains_the_retire_list)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        FrameRing ring(*vulkan.mDevice, smallRing());
        bool ran = false;
        ring.retire([&] { ran = true; }, 99);
        ring.pollRetired();
        EXPECT_FALSE(ran);
        ring.waitAll();
        EXPECT_TRUE(ran);
    }

    TEST(VulkanFrame, aligns_and_rolls_over_staging)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        FrameRing ring(*vulkan.mDevice, smallRing());
        ring.begin(0);
        const StagingAllocation first = ring.allocate(16, 256);
        const StagingAllocation second = ring.allocate(16, 256);
        EXPECT_EQ(first.mOffset % 256, 0u);
        EXPECT_EQ(second.mOffset % 256, 0u);
        EXPECT_GE(second.mOffset, first.mOffset + 16);
        EXPECT_EQ(first.mBuffer, second.mBuffer);
        EXPECT_NE(first.mMapped, nullptr);

        const StagingAllocation spilled = ring.allocate(8192, 16);
        EXPECT_NE(spilled.mBuffer, first.mBuffer);
        EXPECT_NE(spilled.mMapped, nullptr);
        ring.submit({}, {});

        ring.begin(1);
        ring.submit({}, {});
        ring.begin(2);
        EXPECT_EQ(ring.allocate(16, 256).mOffset, 0u);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();
    }

    TEST(VulkanFrame, shares_and_reuses_spill_pages)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        FrameOptions options = smallRing();
        FrameRing ring(*vulkan.mDevice, options);
        ring.begin(0);
        const StagingAllocation ringFull = ring.allocate(options.mStagingBytes, 16);
        EXPECT_EQ(ringFull.mOffset, 0u);
        const StagingAllocation first = ring.allocate(100, 16);
        const StagingAllocation second = ring.allocate(100, 256);
        EXPECT_NE(first.mBuffer, ringFull.mBuffer);
        EXPECT_EQ(second.mBuffer, first.mBuffer);
        EXPECT_EQ(second.mOffset, 256u);
        EXPECT_EQ(static_cast<std::byte*>(second.mMapped) - static_cast<std::byte*>(first.mMapped), 256);
        const StagingAllocation large = ring.allocate(options.mStagingBytes + 1000, 16);
        EXPECT_NE(large.mBuffer, first.mBuffer);
        EXPECT_EQ(large.mOffset, 0u);
        ring.submit({}, {});

        ring.begin(1);
        ring.submit({}, {});

        // The slot's first frame finished, so its page is spare.
        ring.begin(2);
        ring.allocate(options.mStagingBytes, 16);
        const StagingAllocation reused = ring.allocate(100, 16);
        EXPECT_EQ(reused.mBuffer, first.mBuffer);
        EXPECT_EQ(reused.mOffset, 0u);
        EXPECT_EQ(reused.mMapped, first.mMapped);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();
    }

    TEST(VulkanFrame, times_one_pair)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        if (!vulkan.mDevice->caps().mTimestamps)
            GTEST_SKIP() << "The device has no timestamp queries";

        FrameRing ring(*vulkan.mDevice, smallRing());
        std::vector<TimestampPair> captured;
        ring.setTimestampSink(
            [&](std::span<const TimestampPair> pairs) { captured.assign(pairs.begin(), pairs.end()); });

        ring.begin(0);
        ring.beginTimestamp("probe");
        ring.endTimestamp();
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();

        ring.begin(2);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();

        ASSERT_EQ(captured.size(), 1u);
        EXPECT_EQ(captured[0].mName, "probe");
        EXPECT_LE(captured[0].mBegin, captured[0].mEnd);
    }

    TEST(VulkanFrame, continues_after_the_previous_pair)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        if (!vulkan.mDevice->caps().mTimestamps)
            GTEST_SKIP() << "The device has no timestamp queries";

        FrameRing ring(*vulkan.mDevice, smallRing());
        std::vector<TimestampPair> captured;
        ring.setTimestampSink(
            [&](std::span<const TimestampPair> pairs) { captured.assign(pairs.begin(), pairs.end()); });

        ring.begin(0);
        ring.beginTimestamp("first");
        ring.endTimestamp();
        ring.continueTimestamp("second");
        ring.endTimestamp();
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();

        ring.begin(2);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();

        ASSERT_EQ(captured.size(), 2u);
        EXPECT_EQ(captured[1].mName, "second");
        // Its begin waits for the first pair's work.
        EXPECT_GE(captured[1].mBegin, captured[0].mEnd);
        EXPECT_LE(captured[1].mBegin, captured[1].mEnd);
    }

    TEST(VulkanFrame, counts_a_scope_without_timing_it)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        if (!vulkan.mDevice->caps().mTimestamps || !vulkan.mDevice->caps().mPipelineStatistics)
            GTEST_SKIP() << "The device has no counter queries";

        FrameRing ring(*vulkan.mDevice, smallRing());
        std::vector<TimestampPair> timed;
        std::vector<ScopeCounters> counted;
        ring.setTimestampSink([&](std::span<const TimestampPair> pairs) { timed.assign(pairs.begin(), pairs.end()); });
        ring.setCounterSink(
            [&](std::span<const ScopeCounters> counters) { counted.assign(counters.begin(), counters.end()); });

        constexpr std::array<std::string_view, 1> names{ "probe draws" };
        ring.begin(0);
        ring.countScopes(names);
        ring.beginTimestamp("probe");
        ring.beginCount("probe draws");
        ring.endCount();
        ring.endTimestamp();
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();

        ring.begin(2);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();

        ASSERT_EQ(timed.size(), 1u);
        EXPECT_EQ(timed[0].mName, "probe");
        ASSERT_EQ(counted.size(), 1u);
        EXPECT_EQ(counted[0].mName, "probe draws");
        EXPECT_EQ(counted[0].mSamples, 0u);
    }

    TEST(VulkanPipelineCache, saves_and_reloads)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        std::filesystem::path path;
        {
            const PipelineCache cache(*vulkan.mDevice, directory);
            EXPECT_FALSE(cache.loaded());
            EXPECT_NE(cache.handle(), VK_NULL_HANDLE);
            path = cache.path();
        }
        ASSERT_TRUE(std::filesystem::exists(path));

        const PipelineCache reloaded(*vulkan.mDevice, directory);
        EXPECT_TRUE(reloaded.loaded());
    }

    TEST(VulkanPipelineCache, saves_under_a_non_ascii_directory)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory
            = TestingOpenMW::currentTestDirPath() / std::filesystem::path(u8"Документы 文書");
        std::filesystem::path path;
        {
            const PipelineCache cache(*vulkan.mDevice, directory);
            path = cache.path();
        }
        EXPECT_TRUE(std::filesystem::exists(path));
        EXPECT_TRUE(PipelineCache(*vulkan.mDevice, directory).loaded());
    }

    TEST(VulkanPipelineCache, rejects_a_foreign_uuid)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        std::filesystem::path path;
        {
            const PipelineCache cache(*vulkan.mDevice, directory);
            path = cache.path();
        }

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPipelineCacheHeaderVersionOne header{};
        header.headerSize = sizeof(header);
        header.headerVersion = VK_PIPELINE_CACHE_HEADER_VERSION_ONE;
        const DeviceDescription description = vulkan.mInstance->describe(vulkan.mDevice->index());
        header.vendorID = description.mVendorId;
        header.deviceID = description.mDeviceId;
        std::memset(header.pipelineCacheUUID, 0x5a, VK_UUID_SIZE);
        {
            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            stream.write(reinterpret_cast<const char*>(&header), sizeof(header));
        }

        const PipelineCache cache(*vulkan.mDevice, directory);
        EXPECT_FALSE(cache.loaded());
    }

    TEST(VulkanPipelineCache, drops_a_header_past_the_file)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        std::filesystem::path path;
        {
            const PipelineCache cache(*vulkan.mDevice, directory);
            path = cache.path();
        }
        std::vector<char> data;
        {
            std::ifstream stream(path, std::ios::binary);
            data.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        }
        ASSERT_GE(data.size(), sizeof(VkPipelineCacheHeaderVersionOne));
        // A header size past the file's end.
        const std::uint32_t headerSize = 1 << 20;
        std::memcpy(data.data(), &headerSize, sizeof(headerSize));
        {
            std::ofstream stream(path, std::ios::binary | std::ios::trunc);
            stream.write(data.data(), static_cast<std::streamsize>(data.size()));
        }

        {
            const PipelineCache cache(*vulkan.mDevice, directory);
            EXPECT_FALSE(cache.loaded());
            EXPECT_FALSE(std::filesystem::exists(path));
        }
        EXPECT_TRUE(PipelineCache(*vulkan.mDevice, directory).loaded());
    }

    std::vector<std::uint32_t> computeShader(std::uint32_t width)
    {
        const std::string source
            = "#version 450\nlayout(local_size_x = " + std::to_string(width) + ") in;\nvoid main() {}\n";
        const std::optional<Shader::SpirvResult> result = Shader::SpirvCompiler().compile(
            Shader::SpirvStage::Compute, Shader::SpirvTarget::Vulkan14, source, "probe.comp");
        return result.has_value() ? result->mCode : std::vector<std::uint32_t>{};
    }

    /// Builds one compute pipeline; empty without feedback.
    std::optional<bool> buildsFromCache(
        const Device& device, const PipelineCache& cache, const std::vector<std::uint32_t>& code)
    {
        VkShaderModuleCreateInfo moduleInfo{};
        moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleInfo.codeSize = code.size() * sizeof(std::uint32_t);
        moduleInfo.pCode = code.data();
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device.handle(), &moduleInfo, nullptr, &module), "vkCreateShaderModule");
        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        check(vkCreatePipelineLayout(device.handle(), &layoutInfo, nullptr, &layout), "vkCreatePipelineLayout");

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkComputePipelineCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module;
        info.stage.pName = "main";
        info.layout = layout;
        const PipelineCacheStats before = cache.stats();
        VkPipeline pipeline = VK_NULL_HANDLE;
        const VkResult result = cache.create(info, pipeline);
        const PipelineCacheStats after = cache.stats();
        if (pipeline != VK_NULL_HANDLE)
        {
            device.setName(objectHandle(pipeline), VK_OBJECT_TYPE_PIPELINE, "cache test pipeline");
            vkDestroyPipeline(device.handle(), pipeline, nullptr);
        }
        vkDestroyPipelineLayout(device.handle(), layout, nullptr);
        vkDestroyShaderModule(device.handle(), module, nullptr);
        check(result, "vkCreateComputePipelines");
        if (after.mReported == before.mReported)
            return std::nullopt;
        return after.mHits != before.mHits;
    }

    /// Shaders no earlier run built.
    std::uint32_t freshWidth()
    {
        return 1 + static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count() % 60);
    }

    TEST(VulkanPipelineCache, merges_what_another_cache_saved)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        const std::uint32_t width = freshWidth();
        const std::vector<std::uint32_t> first = computeShader(width);
        const std::vector<std::uint32_t> second = computeShader(width + 1);
        const std::vector<std::uint32_t> never = computeShader(width + 2);
        ASSERT_FALSE(first.empty() || second.empty() || never.empty());
        {
            PipelineCache one(*vulkan.mDevice, directory);
            PipelineCache two(*vulkan.mDevice, directory);
            buildsFromCache(*vulkan.mDevice, one, first);
            buildsFromCache(*vulkan.mDevice, two, second);
            one.save();
            // The second writes over a file it never read.
            two.save();
        }

        const PipelineCache reloaded(*vulkan.mDevice, directory);
        EXPECT_TRUE(reloaded.loaded());
        const std::optional<bool> missed = buildsFromCache(*vulkan.mDevice, reloaded, never);
        // Lavapipe reports every build and never a hit.
        const std::optional<bool> again = buildsFromCache(*vulkan.mDevice, reloaded, never);
        if (!missed.has_value() || *missed || !again.value_or(false))
            GTEST_SKIP() << "The driver reports no cache hits";
        EXPECT_EQ(buildsFromCache(*vulkan.mDevice, reloaded, first), true);
        EXPECT_EQ(buildsFromCache(*vulkan.mDevice, reloaded, second), true);
    }

    TEST(VulkanPipelineCache, starts_afresh_past_the_limit)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        std::filesystem::path path;
        {
            const PipelineCache cache(*vulkan.mDevice, directory);
            buildsFromCache(*vulkan.mDevice, cache, computeShader(freshWidth()));
            path = cache.path();
        }
        const std::uintmax_t size = std::filesystem::file_size(path);
        const PipelineCache small(*vulkan.mDevice, directory, size - 1);
        EXPECT_FALSE(small.loaded());
        EXPECT_FALSE(std::filesystem::exists(path));
    }

    TEST(VulkanPipelineCache, keeps_its_own_save_past_the_limit)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        const std::uint32_t width = freshWidth();
        const std::vector<std::uint32_t> first = computeShader(width);
        const std::vector<std::uint32_t> second = computeShader(width + 1);
        ASSERT_FALSE(first.empty() || second.empty());
        std::size_t one = 0;
        std::size_t both = 0;
        {
            const PipelineCache sizes(*vulkan.mDevice, directory / "sizes");
            buildsFromCache(*vulkan.mDevice, sizes, first);
            one = sizes.bytes();
            buildsFromCache(*vulkan.mDevice, sizes, second);
            both = sizes.bytes();
        }
        if (both <= one)
            GTEST_SKIP() << "The driver keeps no pipelines in the cache";

        std::filesystem::path path;
        {
            // Room for the first pipeline, not both.
            PipelineCache cache(*vulkan.mDevice, directory, one + (both - one) / 2);
            buildsFromCache(*vulkan.mDevice, cache, first);
            cache.save();
            buildsFromCache(*vulkan.mDevice, cache, second);
            path = cache.path();
        }
        ASSERT_TRUE(std::filesystem::exists(path));
        EXPECT_EQ(std::filesystem::file_size(path), one);
    }

    TEST(VulkanPipelineCache, keeps_a_file_it_hits_past_the_limit)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        const std::uint32_t width = freshWidth();
        const std::vector<std::uint32_t> first = computeShader(width);
        const std::vector<std::uint32_t> second = computeShader(width + 1);
        ASSERT_FALSE(first.empty() || second.empty());
        std::filesystem::path path;
        {
            const PipelineCache cache(*vulkan.mDevice, directory);
            buildsFromCache(*vulkan.mDevice, cache, first);
            path = cache.path();
        }
        const std::uintmax_t size = std::filesystem::file_size(path);
        {
            // The file fits; the session's second pipeline does not.
            const PipelineCache cache(*vulkan.mDevice, directory, size);
            ASSERT_TRUE(cache.loaded());
            if (buildsFromCache(*vulkan.mDevice, cache, first) != true)
                GTEST_SKIP() << "The driver reports no cache hits";
            buildsFromCache(*vulkan.mDevice, cache, second);
            ASSERT_GT(cache.bytes(), size);
        }
        ASSERT_TRUE(std::filesystem::exists(path));
        EXPECT_EQ(std::filesystem::file_size(path), size);
        EXPECT_TRUE(PipelineCache(*vulkan.mDevice, directory).loaded());
    }

    TEST(VulkanPipelineCache, counts_creation_feedback)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const PipelineCache cache(*vulkan.mDevice, TestingOpenMW::currentTestDirPath());
        const std::vector<std::uint32_t> code = computeShader(freshWidth());
        ASSERT_FALSE(code.empty());
        const std::optional<bool> first = buildsFromCache(*vulkan.mDevice, cache, code);
        const std::optional<bool> second = buildsFromCache(*vulkan.mDevice, cache, code);
        EXPECT_EQ(cache.stats().mCreated, 2u);
        EXPECT_GT(cache.bytes(), 0u);
        if (!first.has_value() || !second.has_value() || !*second)
            GTEST_SKIP() << "The driver reports no cache hits";
        EXPECT_EQ(cache.stats().mReported, 2u);
        EXPECT_EQ(cache.stats().mHits, *first ? 2u : 1u);
    }

    TEST(VulkanPipelineCache, keeps_small_devices_small)
    {
        constexpr std::uint64_t mebibyte = std::uint64_t{ 1 } << 20;
        EXPECT_EQ(pipelineCacheLimit(512 * mebibyte, false), 32 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(1024 * mebibyte, false), 32 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(4096 * mebibyte, false), 128 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(8192 * mebibyte, false), 256 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(16384 * mebibyte, false), 512 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(65536 * mebibyte, false), 2048 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(262144 * mebibyte, false), 4096 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(0, false), 64 * mebibyte);
    }

    TEST(VulkanPipelineCache, caps_discrete_devices_flat)
    {
        constexpr std::uint64_t mebibyte = std::uint64_t{ 1 } << 20;
        EXPECT_EQ(pipelineCacheLimit(0, true), 4096 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(8192 * mebibyte, true), 4096 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(32768 * mebibyte, true), 4096 * mebibyte);
        EXPECT_EQ(pipelineCacheLimit(262144 * mebibyte, true), 4096 * mebibyte);
    }

    TEST(VulkanPipelineCache, removes_old_leftovers)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        const std::filesystem::path current = directory / "pipeline-00000000000000000000000000000000.bin";
        const auto write = [&](std::string_view name, std::chrono::hours age) {
            const std::filesystem::path path = directory / name;
            std::ofstream(path, std::ios::binary) << "x";
            std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - age);
            return path;
        };
        const std::filesystem::path own = write(current.filename().string(), std::chrono::hours(24 * 60));
        const std::filesystem::path cutOff
            = write("pipeline-00000000000000000000000000000000.bin.1.tmp", std::chrono::hours(2));
        const std::filesystem::path catalog = write("material-catalog.bin.2.tmp", std::chrono::hours(2));
        const std::filesystem::path writing
            = write("pipeline-00000000000000000000000000000000.bin.3.tmp", std::chrono::hours(0));
        const std::filesystem::path stranded
            = write("pipeline-11111111111111111111111111111111.bin", std::chrono::hours(24 * 31));
        const std::filesystem::path recent
            = write("pipeline-22222222222222222222222222222222.bin", std::chrono::hours(24));
        const std::filesystem::path other = write("notes.bin", std::chrono::hours(24 * 60));

        EXPECT_EQ(removeCacheLeftovers(directory, current), 3u);
        EXPECT_TRUE(std::filesystem::exists(own));
        EXPECT_FALSE(std::filesystem::exists(cutOff));
        EXPECT_FALSE(std::filesystem::exists(catalog));
        EXPECT_TRUE(std::filesystem::exists(writing));
        EXPECT_FALSE(std::filesystem::exists(stranded));
        EXPECT_TRUE(std::filesystem::exists(recent));
        EXPECT_TRUE(std::filesystem::exists(other));
    }

    TEST(VulkanPipelineCache, chooses_what_a_save_keeps)
    {
        constexpr std::uint64_t limit = std::uint64_t{ 128 } << 20;
        constexpr std::uint64_t disk = std::uint64_t{ 1 } << 40;
        const PipelineCacheStats warm{ .mCreated = 100, .mReported = 100, .mHits = 46 };
        const PipelineCacheStats cold{ .mCreated = 100, .mReported = 100, .mHits = 8 };
        const PipelineCacheStats silent{ .mCreated = 100 };
        EXPECT_EQ(pipelineCacheSave(limit, limit, disk, true, cold), PipelineCacheSave::Write);
        EXPECT_EQ(pipelineCacheSave(limit + 1, limit, disk, true, warm), PipelineCacheSave::Keep);
        EXPECT_EQ(pipelineCacheSave(limit + 1, limit, disk, true, cold), PipelineCacheSave::Remove);
        EXPECT_EQ(pipelineCacheSave(limit + 1, limit, disk, true, silent), PipelineCacheSave::Remove);
        // This session's own file, or another process's, stays.
        EXPECT_EQ(pipelineCacheSave(limit + 1, limit, disk, false, cold), PipelineCacheSave::Keep);
        EXPECT_EQ(pipelineCacheSave(limit, limit, 2 * limit - 1, true, warm), PipelineCacheSave::Keep);
        EXPECT_EQ(pipelineCacheSave(limit, limit, 2 * limit, true, warm), PipelineCacheSave::Write);
    }

    TEST(VulkanFrame, holds_a_full_frame_of_scene_sets)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const Layouts layouts(*vulkan.mDevice);
        FrameOptions options = smallRing();
        // Two sets per draw view, then two.
        options.mDescriptorSets = 100;
        options.mSetSizes = ringSetSizes(layouts);
        for (const std::vector<VkDescriptorPoolSize>* set : { &layouts.frameSizes(), &layouts.passSizes() })
            for (const VkDescriptorPoolSize& need : *set)
            {
                const auto have = std::find_if(options.mSetSizes.begin(), options.mSetSizes.end(),
                    [&](const VkDescriptorPoolSize& size) { return size.type == need.type; });
                ASSERT_NE(have, options.mSetSizes.end()) << need.type;
                EXPECT_GE(have->descriptorCount, need.descriptorCount) << need.type;
            }

        FrameRing ring(*vulkan.mDevice, options);
        ring.begin(0);
        // The compute set, two per drawn view, then pass sets.
        std::vector<VkDescriptorSetLayout> wanted(97, layouts.frame());
        // A push device never allocates a pass set.
        wanted.resize(100, layouts.pushed() ? layouts.frame() : layouts.pass());
        std::vector<VkDescriptorSet> sets(wanted.size(), VK_NULL_HANDLE);
        VkDescriptorSetAllocateInfo allocateInfo{};
        allocateInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocateInfo.descriptorPool = ring.descriptors();
        allocateInfo.descriptorSetCount = static_cast<std::uint32_t>(wanted.size());
        allocateInfo.pSetLayouts = wanted.data();
        EXPECT_EQ(vkAllocateDescriptorSets(vulkan.mDevice->handle(), &allocateInfo, sets.data()), VK_SUCCESS);
        ring.submit({}, {});
        vulkan.mDevice->waitIdle();
    }

    TEST(VulkanFrame, grows_its_pools_for_a_frame_without_push_descriptors)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const Layouts layouts(*vulkan.mDevice, false);
        ASSERT_FALSE(layouts.pushed());
        FrameOptions options = smallRing();
        options.mDescriptorSets = 100;
        options.mSetSizes = ringSetSizes(layouts);
        FrameRing ring(*vulkan.mDevice, options);
        for (std::size_t frame = 0; frame < 3; ++frame)
        {
            ring.begin(frame);
            // Frame sets, then a pass set per record change.
            for (int set = 0; set < 97; ++set)
                EXPECT_NE(ring.allocateSet(layouts.frame()), VK_NULL_HANDLE);
            for (int set = 0; set < 400; ++set)
                EXPECT_NE(ring.allocateSet(layouts.pass()), VK_NULL_HANDLE);
            ring.submit({}, {});
        }
        vulkan.mDevice->waitIdle();
    }
}
