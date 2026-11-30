#include "fixture.hpp"

#include <components/vulkan/bindings.hpp>
#include <components/vulkan/descriptors.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    using Numbers = std::set<std::uint32_t>;

    std::filesystem::path shaderPath()
    {
        return std::filesystem::path{ OPENMW_PROJECT_SOURCE_DIR } / "files" / "shaders";
    }

    std::string readShader(const std::filesystem::path& path)
    {
        std::ifstream stream(path, std::ios::binary);
        std::ostringstream text;
        text << stream.rdbuf();
        return text.str();
    }

    std::map<std::string, std::uint32_t> readPassInputs()
    {
        std::map<std::string, std::uint32_t> inputs;
        std::ifstream stream(shaderPath() / "lib" / "core" / "passinputs.glsl");
        const std::regex pattern(R"(#define (OSG_\w+) (\d+))");
        std::string line;
        while (std::getline(stream, line))
        {
            std::smatch match;
            if (std::regex_search(line, match, pattern))
                inputs.emplace(match[1], std::stoul(match[2]));
        }
        return inputs;
    }

    std::vector<std::filesystem::path> gpuSceneShaders()
    {
        std::vector<std::filesystem::path> paths{ shaderPath() / "lib" / "core" / "instance.glsl",
            shaderPath() / "lib" / "light" / "bindings.glsl", shaderPath() / "lib" / "light" / "localshadows.glsl",
            shaderPath() / "lib" / "light" / "slotmask.glsl", shaderPath() / "lib" / "light" / "capsules.glsl",
            shaderPath() / "lib" / "light" / "actorbounce.glsl", shaderPath() / "core" / "lighting" / "bound.comp",
            shaderPath() / "core" / "lighting" / "cull.comp" };
        for (const std::filesystem::path& directory : { shaderPath() / "compatibility", shaderPath() / "lib" / "core" })
            for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directory))
                if (entry.path().filename().string().starts_with("gpuscene_"))
                    paths.push_back(entry.path());
        return paths;
    }

    std::map<std::string, Numbers> readParamBlocks()
    {
        std::map<std::string, Numbers> blocks;
        const std::regex pattern(R"(osg_ParamsBegin\((\w+), (\d+), (\d+)\))");
        for (const std::filesystem::directory_entry& entry :
            std::filesystem::recursive_directory_iterator(shaderPath()))
        {
            if (!entry.is_regular_file())
                continue;
            const std::string text = readShader(entry.path());
            for (std::sregex_iterator it(text.begin(), text.end(), pattern), end; it != end; ++it)
                if ((*it)[2].str() == "2")
                    blocks[(*it)[1].str()].insert(static_cast<std::uint32_t>(std::stoul((*it)[3].str())));
        }
        return blocks;
    }

    std::map<std::string, Numbers> readStorageBuffers()
    {
        std::map<std::string, Numbers> buffers;
        const std::regex pattern(R"(layout\(std430,[^)]*binding = (\d+)\)[^;{]*buffer\s+(\w+))");
        for (const std::filesystem::path& path : gpuSceneShaders())
        {
            const std::string text = readShader(path);
            for (std::sregex_iterator it(text.begin(), text.end(), pattern), end; it != end; ++it)
                buffers[(*it)[2].str()].insert(static_cast<std::uint32_t>(std::stoul((*it)[1].str())));
        }
        return buffers;
    }

    TEST(VulkanBindings, mirrors_the_pass_inputs)
    {
        const std::map<std::string, std::uint32_t> inputs = readPassInputs();
        const std::map<std::string, std::uint32_t> expected = {
            { "OSG_PASS_SKY", Bindings::sPassSky },
            { "OSG_PASS_OPAQUE_DEPTH", Bindings::sPassOpaqueDepth },
            { "OSG_PASS_OPAQUE_COLOR", Bindings::sPassOpaqueColor },
            { "OSG_PASS_LAST_SHADER", Bindings::sPassLastShader },
            { "OSG_PASS_REFLECTION", Bindings::sPassReflection },
            { "OSG_PASS_ORTHO_DEPTH", Bindings::sPassOrthoDepth },
            { "OSG_MAP_DIFFUSE", Bindings::sMapDiffuse },
            { "OSG_MAP_DARK", Bindings::sMapDark },
            { "OSG_MAP_DETAIL", Bindings::sMapDetail },
            { "OSG_MAP_DECAL", Bindings::sMapDecal },
            { "OSG_MAP_EMISSIVE", Bindings::sMapEmissive },
            { "OSG_MAP_NORMAL", Bindings::sMapNormal },
            { "OSG_MAP_ENV", Bindings::sMapEnv },
            { "OSG_MAP_SPECULAR", Bindings::sMapSpecular },
            { "OSG_MAP_BUMP", Bindings::sMapBump },
            { "OSG_MAP_GLOSS", Bindings::sMapGloss },
            { "OSG_MAP_BLEND", Bindings::sMapBlend },
            { "OSG_PASS_DEPTH_PYRAMID", Bindings::sPassDepthPyramid },
            { "OSG_PASS_SHADOW0", Bindings::sFirstShadowMap },
            { "OSG_PASS_SHADOW1", Bindings::sFirstShadowMap + 1 },
            { "OSG_PASS_SHADOW2", Bindings::sLastShadowMap },
            { "OSG_PASS_AMBIENT", Bindings::sPassAmbient },
            { "OSG_PASS_FOG", Bindings::sPassFog },
            { "OSG_PASS_RIPPLE", Bindings::sPassRipple },
        };
        EXPECT_EQ(inputs, expected);

        Numbers declared;
        for (std::uint32_t binding = 0; binding <= Bindings::sLastPassInput; ++binding)
            declared.insert(binding);
        for (std::uint32_t binding = Bindings::sFirstShadowMap; binding <= Bindings::sLastShadowMap; ++binding)
            declared.insert(binding);
        declared.insert(Bindings::sPassAmbient);
        declared.insert(Bindings::sPassFog);
        declared.insert(Bindings::sPassRipple);
        Numbers used;
        for (const auto& [name, value] : inputs)
            used.insert(value);
        EXPECT_EQ(used, declared);
    }

    TEST(VulkanBindings, mirrors_the_storage_buffers)
    {
        const std::map<std::string, Numbers> buffers = readStorageBuffers();
        const std::map<std::string, Numbers> expected = {
            { "InstanceBuffer", { Bindings::sInstances } },
            { "BatchBuffer", { Bindings::sBatches } },
            { "TerrainBatchBuffer", { Bindings::sBatches } },
            { "PlacementBuffer", { Bindings::sPlacements } },
            { "CountBuffer", { Bindings::sCounts } },
            { "VisibleBuffer", { Bindings::sVisible } },
            { "CommandBuffer", { Bindings::sCommands } },
            { "MaterialBuffer", { Bindings::sMaterials } },
            { "ViewBuffer", { Bindings::sViews } },
            { "LightMaskBuffer", { Bindings::sLightMasks } },
            { "localShadowSSBO", { Bindings::sLocalSlots } },
            { "slotGridSSBO", { Bindings::sSlotGrid } },
            { "ambientCapsuleSSBO", { Bindings::sCapsuleGrid } },
            { "clusterBoundSSBO", { Bindings::sClusterBounds } },
            { "BoundWorkBuffer", { Bindings::sBoundWork } },
            { "OcclusionBuffer", { Bindings::sOcclusion } },
            { "OrderBuffer", { Bindings::sOrdered } },
            { "SourceBuffer", { Bindings::sSkinSource } },
            { "ActorSkinBuffer", { Bindings::sSkinSource } },
            { "GroupBuffer", { Bindings::sSkinGroups } },
            { "TaskBuffer", { Bindings::sTasks } },
            { "MatrixBuffer", { Bindings::sSkinMatrices } },
            { "PoseBuffer", { Bindings::sSkinMatrices } },
            { "RangeBuffer", { Bindings::sSkinRanges } },
            { "InfluenceBuffer", { Bindings::sSkinInfluences } },
            { "VoxelOccupancy", { Bindings::sVoxelOccupancy } },
            { "VoxelLight", { Bindings::sVoxelLight } },
            { "GiAlbedo", { Bindings::sGiAlbedo } },
            { "ActorBounce", { Bindings::sActorBounce } },
            { "BouncePoints", { Bindings::sBouncePoints } },
            // Each light buffer keeps its 120 number.
            { "clusterSSBO", { 1, Bindings::sClusters } },
            { "pointLightSSBO", { 2, Bindings::sPointLights } },
            { "lightGridSSBO", { 3, Bindings::sLightGrid } },
            { "lightIndexListSSBO", { 4, Bindings::sLightIndices } },
            { "lightIndexCounterSSBO", { 5, Bindings::sLightCounter } },
        };
        EXPECT_EQ(buffers, expected);
    }

    TEST(VulkanBindings, mirrors_the_uniform_blocks)
    {
        const std::map<std::string, Numbers> blocks = readParamBlocks();
        ASSERT_FALSE(blocks.empty());

        Numbers declared;
        for (std::uint32_t binding = Bindings::sFirstBlock; binding <= Bindings::sLastBlock; ++binding)
            declared.insert(binding);
        Numbers used;
        for (const auto& [name, numbers] : blocks)
            for (const std::uint32_t number : numbers)
            {
                EXPECT_GE(number, Bindings::sFirstBlock) << name;
                EXPECT_LE(number, Bindings::sLastBlock) << name;
                used.insert(number);
            }
        EXPECT_EQ(used, declared);

        // The shared modules own their own numbers.
        EXPECT_EQ(blocks.at("MaterialParams"), Numbers{ Bindings::sBlockMaterial });
        EXPECT_EQ(blocks.at("LightListParams"), Numbers{ Bindings::sBlockLights });
        EXPECT_EQ(blocks.at("SunParams"), Numbers{ Bindings::sBlockSun });
        EXPECT_EQ(blocks.at("ClusterParams"), Numbers{ Bindings::sBlockCluster });
        EXPECT_EQ(blocks.at("FogParams"), Numbers{ Bindings::sBlockFog });
        EXPECT_EQ(blocks.at("ObjectsVertexParams"), Numbers{ Bindings::sBlockVertex });
        EXPECT_EQ(blocks.at("ObjectsParams"), Numbers{ Bindings::sBlockFragment });
        EXPECT_EQ(blocks.at("ObjectsSoftParticleParams"), Numbers{ Bindings::sBlockParticle });
    }

    // Templates share a block, samplers do not.
    TEST(VulkanBindings, tiles_set_two_without_a_gap)
    {
        Numbers samplers;
        for (const auto& [name, value] : readPassInputs())
            samplers.insert(value);
        Numbers blocks;
        for (const auto& [name, numbers] : readParamBlocks())
            for (const std::uint32_t number : numbers)
            {
                if (samplers.count(number) != 0)
                    ADD_FAILURE() << name << " shares binding " << number << " with a sampler";
                blocks.insert(number);
            }

        Numbers taken = samplers;
        taken.insert(blocks.begin(), blocks.end());
        Numbers declared;
        for (std::uint32_t binding = 0; binding <= Bindings::sLastPassSlot; ++binding)
            declared.insert(binding);
        EXPECT_EQ(taken, declared);
    }

    TEST(VulkanBindings, declares_the_three_sets)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        const Layouts layouts(*vulkan.mDevice);
        EXPECT_NE(layouts.frame(), VK_NULL_HANDLE);
        EXPECT_NE(layouts.images(), VK_NULL_HANDLE);
        EXPECT_NE(layouts.pass(), VK_NULL_HANDLE);
        EXPECT_NE(layouts.pipeline(), VK_NULL_HANDLE);
        EXPECT_EQ(layouts.pushConstants(), vulkan.mDevice->caps().mPushConstants);
        EXPECT_EQ(layouts.pushed(), vulkan.mDevice->caps().mPushDescriptor);
    }

    TEST(VulkanBindings, returns_a_slot_without_polling_the_ring)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        FrameOptions options;
        options.mStagingBytes = 4096;
        FrameRing ring(device, options);
        const Layouts layouts(device);
        Set1 set(device, layouts, ring);

        const std::uint32_t first = set.acquire();
        ring.begin(0);
        const std::uint64_t value = ring.submit({}, {});
        device.waitIdle();
        set.release(first, value);

        // The set owns its retirement.
        EXPECT_EQ(set.acquire(), first);
    }

    TEST(VulkanBindings, reuses_a_slot_after_retirement)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        FrameOptions options;
        options.mStagingBytes = 4096;
        FrameRing ring(device, options);
        const Layouts layouts(device);
        Set1 set(device, layouts, ring);
        ASSERT_EQ(set.capacity(), device.caps().mSet1Capacity);

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8_UNORM;
        imageInfo.extent = { 1, 1, 1 };
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO;
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        ASSERT_EQ(vmaCreateImage(device.allocator(), &imageInfo, &memoryInfo, &image, &memory, nullptr), VK_SUCCESS);

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = VK_FORMAT_R8_UNORM;
        viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView view = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateImageView(device.handle(), &viewInfo, nullptr, &view), VK_SUCCESS);

        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
        VkSampler sampler = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateSampler(device.handle(), &samplerInfo, nullptr, &sampler), VK_SUCCESS);

        const std::uint32_t first = set.acquire();
        set.write(first, view, sampler);
        set.update();

        ring.begin(0);
        const std::uint64_t value = ring.submit({}, {});
        device.waitIdle();
        set.release(first, value + 1);

        ring.pollRetired();
        EXPECT_NE(set.acquire(), first);

        ring.begin(1);
        ring.submit({}, {});
        device.waitIdle();
        ring.pollRetired();
        EXPECT_EQ(set.acquire(), first);

        set.write(first, view, sampler);
        set.release(first, 0);
        vkDestroyImageView(device.handle(), view, nullptr);
        const std::size_t messages = vulkan.mInstance->messages().size();
        set.update();
        EXPECT_EQ(vulkan.mInstance->messages().size(), messages);

        vkDestroySampler(device.handle(), sampler, nullptr);
        vmaDestroyImage(device.allocator(), image, memory);
    }

    std::uint32_t heardCount(const Instance& instance, std::string_view id)
    {
        std::uint32_t count = 0;
        for (const DebugMessage& message : instance.messages())
            if (message.mId.find(id) != std::string::npos)
                count += message.mCount;
        return count;
    }

    TEST(VulkanBindings, drops_the_write_of_a_released_slot)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan14);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        FrameOptions options;
        options.mStagingBytes = 4096;
        FrameRing ring(device, options);
        const Layouts layouts(device);
        Set1 set(device, layouts, ring);

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8_UNORM;
        imageInfo.extent = { 1, 1, 1 };
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO;
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        ASSERT_EQ(vmaCreateImage(device.allocator(), &imageInfo, &memoryInfo, &image, &memory, nullptr), VK_SUCCESS);
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = image;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = VK_FORMAT_R8_UNORM;
        viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView view = VK_NULL_HANDLE;
        ASSERT_EQ(vkCreateImageView(device.handle(), &viewInfo, nullptr, &view), VK_SUCCESS);

        // Uploaded and released before a frame flushed the set.
        const std::uint32_t slot = set.acquire();
        set.write(slot, view, VK_NULL_HANDLE);
        set.release(slot, 0);
        vkDestroyImageView(device.handle(), view, nullptr);
        vmaDestroyImage(device.allocator(), image, memory);
        const std::uint32_t before = heardCount(*vulkan.mInstance, "VUID-VkWriteDescriptorSet-descriptorType-02996");
        set.update();
        EXPECT_EQ(heardCount(*vulkan.mInstance, "VUID-VkWriteDescriptorSet-descriptorType-02996"), before);
    }
}
