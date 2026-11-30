#include "fixture.hpp"

#include <components/shader/spirvcompiler.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    constexpr VkFormat sColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr VkFormat sDepthFormat = VK_FORMAT_D32_SFLOAT;
    constexpr VkFormat sStencilFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;

    FrameOptions ringOptions()
    {
        FrameOptions options;
        options.mStagingBytes = 4096;
        options.mDescriptorSets = 1;
        return options;
    }

    void barrier(Device& device, VkCommandBuffer commands, VkImage image, VkImageAspectFlags aspects,
        VkImageLayout from, VkImageLayout to)
    {
        VkImageMemoryBarrier2 imageBarrier{};
        imageBarrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        imageBarrier.srcStageMask
            = from == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        imageBarrier.srcAccessMask
            = from == VK_IMAGE_LAYOUT_UNDEFINED ? VK_ACCESS_2_NONE : VK_ACCESS_2_MEMORY_WRITE_BIT;
        imageBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        imageBarrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        imageBarrier.oldLayout = from;
        imageBarrier.newLayout = to;
        imageBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        imageBarrier.image = image;
        imageBarrier.subresourceRange = { aspects, 0, 1, 0, 1 };

        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &imageBarrier;
        device.commands().pipelineBarrier(commands, &dependency);
    }

    std::vector<std::byte> readImage(Device& device, FrameRing& ring, std::size_t frame, const ImageHandle& image,
        VkImageAspectFlags aspect, VkImageLayout layout, std::size_t bytes)
    {
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = bytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        if (vmaCreateBuffer(device.allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, &mapped) != VK_SUCCESS)
            return {};

        ring.begin(frame);
        barrier(device, ring.commands(), image.mImage, aspect, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        region.imageSubresource = { aspect, 0, 0, 1 };
        region.imageExtent = { image.mWidth, image.mHeight, 1 };
        VkCopyImageToBufferInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2;
        copy.srcImage = image.mImage;
        copy.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        copy.dstBuffer = buffer;
        copy.regionCount = 1;
        copy.pRegions = &region;
        device.commands().copyImageToBuffer(ring.commands(), &copy);
        barrier(device, ring.commands(), image.mImage, aspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout);
        ring.submit({}, {});
        device.waitIdle();

        check(vmaInvalidateAllocation(device.allocator(), memory, 0, bytes), "vmaInvalidateAllocation");
        std::vector<std::byte> result(bytes);
        std::memcpy(result.data(), mapped.pMappedData, bytes);
        vmaDestroyBuffer(device.allocator(), buffer, memory);
        return result;
    }

    std::vector<std::byte> readDepthStencil(Device& device, FrameRing& ring, const ImageHandle& image)
    {
        constexpr std::size_t bytes = sizeof(float) + sizeof(std::uint8_t);
        VkBufferCreateInfo bufferInfo{};
        bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bufferInfo.size = bytes;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo memoryInfo{};
        memoryInfo.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
        memoryInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation memory = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        if (vmaCreateBuffer(device.allocator(), &bufferInfo, &memoryInfo, &buffer, &memory, &mapped) != VK_SUCCESS)
            return {};

        ring.begin(1);
        constexpr VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
        barrier(device, ring.commands(), image.mImage, aspects, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        std::array<VkBufferImageCopy2, 2> regions{};
        regions[0].sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        regions[0].imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
        regions[0].imageExtent = { 1, 1, 1 };
        regions[1].sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        regions[1].bufferOffset = sizeof(float);
        regions[1].imageSubresource = { VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1 };
        regions[1].imageExtent = { 1, 1, 1 };
        VkCopyImageToBufferInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2;
        copy.srcImage = image.mImage;
        copy.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        copy.dstBuffer = buffer;
        copy.regionCount = static_cast<std::uint32_t>(regions.size());
        copy.pRegions = regions.data();
        device.commands().copyImageToBuffer(ring.commands(), &copy);
        barrier(device, ring.commands(), image.mImage, aspects, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        ring.submit({}, {});
        device.waitIdle();

        check(vmaInvalidateAllocation(device.allocator(), memory, 0, bytes), "vmaInvalidateAllocation");
        std::vector<std::byte> result(bytes);
        std::memcpy(result.data(), mapped.pMappedData, bytes);
        vmaDestroyBuffer(device.allocator(), buffer, memory);
        return result;
    }

    bool formatSupports(const Device& device, VkFormat format, VkFormatFeatureFlags features)
    {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(device.physical(), format, &properties);
        return (properties.optimalTilingFeatures & features) == features;
    }

    VkSampleCountFlags attachmentSamples(const Device& device, VkFormat format, VkImageUsageFlags usage)
    {
        VkImageFormatProperties properties{};
        if (vkGetPhysicalDeviceImageFormatProperties(
                device.physical(), format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &properties)
            != VK_SUCCESS)
            return 0;
        return properties.sampleCounts;
    }

    std::size_t imageBytes(VkExtent2D size, std::size_t texelBytes)
    {
        return static_cast<std::size_t>(size.width) * size.height * texelBytes;
    }

    struct Graphics
    {
        explicit Graphics(Device& device)
            : mDevice(device)
        {
        }

        ~Graphics()
        {
            if (mPipeline != VK_NULL_HANDLE)
                vkDestroyPipeline(mDevice.handle(), mPipeline, nullptr);
            if (mLayout != VK_NULL_HANDLE)
                vkDestroyPipelineLayout(mDevice.handle(), mLayout, nullptr);
            if (mFragment != VK_NULL_HANDLE)
                vkDestroyShaderModule(mDevice.handle(), mFragment, nullptr);
            if (mVertex != VK_NULL_HANDLE)
                vkDestroyShaderModule(mDevice.handle(), mVertex, nullptr);
        }

        Device& mDevice;
        VkShaderModule mVertex = VK_NULL_HANDLE;
        VkShaderModule mFragment = VK_NULL_HANDLE;
        VkPipelineLayout mLayout = VK_NULL_HANDLE;
        VkPipeline mPipeline = VK_NULL_HANDLE;
    };

    constexpr std::string_view sGreen = R"(
#version 450
layout(location = 0) out vec4 colour;
void main()
{
    colour = vec4(0, 1, 0, 1);
}
)";

    constexpr std::string_view sGreenAndBlue = R"(
#version 450
layout(location = 0) out vec4 colour;
layout(location = 2) out vec4 third;
void main()
{
    colour = vec4(0, 1, 0, 1);
    third = vec4(0, 0, 1, 1);
}
)";

    void makePipeline(Graphics& graphics, VkExtent2D size, VkSampleCountFlagBits samples, VkFormat depth, bool half,
        std::span<const VkFormat> colours = std::span(&sColourFormat, 1), std::string_view fragment = sGreen)
    {
        constexpr std::string_view vertex = R"(
#version 450
void main()
{
    const vec2 positions[3] = vec2[3](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(positions[gl_VertexIndex], 0, 1);
}
)";
        const Shader::SpirvLinked code
            = Shader::SpirvCompiler().compileLinked(Shader::SpirvTarget::Vulkan12, vertex, fragment, "fallback");
        if (!code.mError.empty())
            throw std::runtime_error(code.mError);

        VkShaderModuleCreateInfo moduleInfo{};
        moduleInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        moduleInfo.codeSize = code.mVertex.size() * sizeof(std::uint32_t);
        moduleInfo.pCode = code.mVertex.data();
        check(vkCreateShaderModule(graphics.mDevice.handle(), &moduleInfo, nullptr, &graphics.mVertex),
            "vkCreateShaderModule");
        moduleInfo.codeSize = code.mFragment.size() * sizeof(std::uint32_t);
        moduleInfo.pCode = code.mFragment.data();
        check(vkCreateShaderModule(graphics.mDevice.handle(), &moduleInfo, nullptr, &graphics.mFragment),
            "vkCreateShaderModule");

        VkPipelineLayoutCreateInfo layoutInfo{};
        layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        check(vkCreatePipelineLayout(graphics.mDevice.handle(), &layoutInfo, nullptr, &graphics.mLayout),
            "vkCreatePipelineLayout");

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = graphics.mVertex;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = graphics.mFragment;
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vertexInput{};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        VkPipelineInputAssemblyStateCreateInfo assembly{};
        assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        const VkViewport viewport{ 0, 0, static_cast<float>(size.width), static_cast<float>(size.height), 0, 1 };
        const VkRect2D scissor{ { 0, 0 }, { half ? size.width / 2 : size.width, size.height } };
        VkPipelineViewportStateCreateInfo viewportInfo{};
        viewportInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
        viewportInfo.viewportCount = 1;
        viewportInfo.pViewports = &viewport;
        viewportInfo.scissorCount = 1;
        viewportInfo.pScissors = &scissor;
        VkPipelineRasterizationStateCreateInfo raster{};
        raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        raster.lineWidth = 1;
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPipelineMultisampleStateCreateInfo multisample{};
        multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
        multisample.rasterizationSamples = samples;
        VkPipelineDepthStencilStateCreateInfo depthStencil{};
        depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
        VkPipelineColorBlendAttachmentState colourBlend{};
        colourBlend.colorWriteMask
            = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        const std::array<VkPipelineColorBlendAttachmentState, 3> colourBlends{ colourBlend, colourBlend, colourBlend };
        VkPipelineColorBlendStateCreateInfo blend{};
        blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
        blend.attachmentCount = static_cast<std::uint32_t>(colours.size());
        blend.pAttachments = colourBlends.data();
        VkPipelineRenderingCreateInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
        rendering.colorAttachmentCount = static_cast<std::uint32_t>(colours.size());
        rendering.pColorAttachmentFormats = colours.data();
        rendering.depthAttachmentFormat = depth;
        VkGraphicsPipelineCreateInfo pipelineInfo{};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pipelineInfo.pNext = &rendering;
        pipelineInfo.stageCount = static_cast<std::uint32_t>(stages.size());
        pipelineInfo.pStages = stages.data();
        pipelineInfo.pVertexInputState = &vertexInput;
        pipelineInfo.pInputAssemblyState = &assembly;
        pipelineInfo.pViewportState = &viewportInfo;
        pipelineInfo.pRasterizationState = &raster;
        pipelineInfo.pMultisampleState = &multisample;
        pipelineInfo.pDepthStencilState = &depthStencil;
        pipelineInfo.pColorBlendState = &blend;
        pipelineInfo.layout = graphics.mLayout;
        check(graphics.mDevice.commands().createPipeline(VK_NULL_HANDLE, pipelineInfo, &graphics.mPipeline),
            "vkCreateGraphicsPipelines");
    }

    ImageHandle makeTarget(Device& device, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspects,
        VkSampleCountFlagBits samples, VkExtent2D size)
    {
        TargetOptions options;
        options.mFormat = format;
        options.mUsage = usage;
        options.mAspect = aspects;
        options.mWidth = size.width;
        options.mHeight = size.height;
        options.mSamples = samples;
        return createTarget(device, options, "fallback target");
    }

    TEST(VulkanRenderPasses, loads_draws_and_rebuilds)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        Device& device = *vulkan.mDevice;
        FrameRing ring(device, ringOptions());
        constexpr VkExtent2D size{ 8, 4 };
        ImageHandle target
            = makeTarget(device, sColourFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, VK_SAMPLE_COUNT_1_BIT, size);

        ring.begin(0);
        barrier(device, ring.commands(), target.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo colour{};
        colour.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colour.imageView = target.mView;
        colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colour.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colour.clearValue.color = { { 1, 0, 0, 1 } };
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = size;
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colour;
        device.commands().beginRendering(ring.commands(), &rendering);
        device.commands().endRendering(ring.commands());
        ring.submit({}, {});
        device.waitIdle();

        device.commands().destroyView(target.mView, nullptr);
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = target.mImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = target.mFormat;
        viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        check(device.commands().createView(&viewInfo, nullptr, &target.mView), "vkCreateImageView");
        target.mSampleView = target.mView;

        Graphics graphics(device);
        makePipeline(graphics, size, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_UNDEFINED, true);
        ring.begin(1);
        colour.imageView = target.mView;
        colour.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        device.commands().beginRendering(ring.commands(), &rendering);
        vkCmdBindPipeline(ring.commands(), VK_PIPELINE_BIND_POINT_GRAPHICS, graphics.mPipeline);
        vkCmdDraw(ring.commands(), 3, 1, 0, 0);
        device.commands().endRendering(ring.commands());
        ring.submit({}, {});
        device.waitIdle();

        const std::vector<std::byte> pixels = readImage(device, ring, 2, target, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, imageBytes(size, 4));
        ASSERT_EQ(pixels.size(), imageBytes(size, 4));
        for (std::uint32_t y = 0; y < size.height; ++y)
        {
            for (std::uint32_t x = 0; x < size.width; ++x)
            {
                const std::size_t offset = (static_cast<std::size_t>(y) * size.width + x) * 4;
                EXPECT_EQ(pixels[offset], x < size.width / 2 ? std::byte{ 0 } : std::byte{ 255 });
                EXPECT_EQ(pixels[offset + 1], x < size.width / 2 ? std::byte{ 255 } : std::byte{ 0 });
                EXPECT_EQ(pixels[offset + 2], std::byte{ 0 });
                EXPECT_EQ(pixels[offset + 3], std::byte{ 255 });
            }
        }
        destroyTarget(device, target);
    }

    TEST(VulkanRenderPasses, draws_three_colours_around_unused_slot)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        Device& device = *vulkan.mDevice;
        FrameRing ring(device, ringOptions());
        constexpr VkExtent2D size{ 8, 4 };
        constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ImageHandle first
            = makeTarget(device, sColourFormat, usage, VK_IMAGE_ASPECT_COLOR_BIT, VK_SAMPLE_COUNT_1_BIT, size);
        ImageHandle third
            = makeTarget(device, sColourFormat, usage, VK_IMAGE_ASPECT_COLOR_BIT, VK_SAMPLE_COUNT_1_BIT, size);
        // The middle slot has no format and no view.
        const std::array<VkFormat, 3> formats{ sColourFormat, VK_FORMAT_UNDEFINED, sColourFormat };
        Graphics graphics(device);
        makePipeline(graphics, size, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_UNDEFINED, false, formats, sGreenAndBlue);

        ring.begin(0);
        for (const ImageHandle* target : { &first, &third })
            barrier(device, ring.commands(), target->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo colour{};
        colour.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colour.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colour.clearValue.color = { { 1, 0, 0, 1 } };
        std::array<VkRenderingAttachmentInfo, 3> colours{ colour, colour, colour };
        colours[0].imageView = first.mView;
        colours[2].imageView = third.mView;
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = size;
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = static_cast<std::uint32_t>(colours.size());
        rendering.pColorAttachments = colours.data();
        device.commands().beginRendering(ring.commands(), &rendering);
        vkCmdBindPipeline(ring.commands(), VK_PIPELINE_BIND_POINT_GRAPHICS, graphics.mPipeline);
        vkCmdDraw(ring.commands(), 3, 1, 0, 0);
        device.commands().endRendering(ring.commands());
        ring.submit({}, {});
        device.waitIdle();

        // Slot zero takes green and slot two blue.
        const std::array<const ImageHandle*, 2> targets{ &first, &third };
        for (std::size_t index = 0; index < targets.size(); ++index)
        {
            const std::vector<std::byte> pixels = readImage(device, ring, index + 1, *targets[index],
                VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, imageBytes(size, 4));
            ASSERT_EQ(pixels.size(), imageBytes(size, 4));
            for (std::size_t offset = 0; offset < pixels.size(); offset += 4)
            {
                EXPECT_EQ(pixels[offset], std::byte{ 0 });
                EXPECT_EQ(pixels[offset + 1], index == 0 ? std::byte{ 255 } : std::byte{ 0 });
                EXPECT_EQ(pixels[offset + 2], index == 0 ? std::byte{ 0 } : std::byte{ 255 });
                EXPECT_EQ(pixels[offset + 3], std::byte{ 255 });
            }
        }
        destroyTarget(device, first);
        destroyTarget(device, third);
    }

    TEST(VulkanRenderPasses, draws_with_an_explicit_unused_trailing_output_in_a_shorter_pass)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        Device& device = *vulkan.mDevice;
        FrameRing ring(device, ringOptions());
        constexpr VkExtent2D size{ 8, 4 };
        ImageHandle target = makeTarget(device, sColourFormat,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT, VK_SAMPLE_COUNT_1_BIT, size);
        // The fragment shader declares locations zero and two. Only zero has
        // storage; the pipeline explicitly discards the trailing output.
        const std::array<VkFormat, 3> formats{ sColourFormat, VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED };
        Graphics graphics(device);
        makePipeline(graphics, size, VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_UNDEFINED, false, formats, sGreenAndBlue);
        ring.begin(0);
        barrier(device, ring.commands(), target.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo colour{};
        colour.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colour.imageView = target.mView;
        colour.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colour.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colour.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colour.clearValue.color = { { 1, 0, 0, 1 } };
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = size;
        rendering.layerCount = 1;
        // Missing trailing references in this shorter real pass are unused,
        // and are compatible with the pipeline's explicit unused references.
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colour;
        device.commands().beginRendering(ring.commands(), &rendering);
        vkCmdBindPipeline(ring.commands(), VK_PIPELINE_BIND_POINT_GRAPHICS, graphics.mPipeline);
        vkCmdDraw(ring.commands(), 3, 1, 0, 0);
        device.commands().endRendering(ring.commands());
        ring.submit({}, {});
        device.waitIdle();
        const auto pixels = readImage(device, ring, 1, target, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, imageBytes(size, 4));
        ASSERT_EQ(pixels.size(), imageBytes(size, 4));
        for (std::size_t offset = 0; offset < pixels.size(); offset += 4)
        {
            EXPECT_EQ(pixels[offset], std::byte{ 0 });
            EXPECT_EQ(pixels[offset + 1], std::byte{ 255 });
            EXPECT_EQ(pixels[offset + 2], std::byte{ 0 });
            EXPECT_EQ(pixels[offset + 3], std::byte{ 255 });
        }
        destroyTarget(device, target);
    }

    TEST(VulkanRenderPasses, stores_depth_and_stencil)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        Device& device = *vulkan.mDevice;
        constexpr VkFormatFeatureFlags features
            = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        if (!formatSupports(device, sStencilFormat, features))
            GTEST_SKIP() << "Depth stencil format unsupported";
        FrameRing ring(device, ringOptions());
        constexpr VkExtent2D size{ 1, 1 };
        ImageHandle target = makeTarget(device, sStencilFormat,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
            VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, VK_SAMPLE_COUNT_1_BIT, size);

        ring.begin(0);
        barrier(device, ring.commands(), target.mImage, VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo attachment{};
        attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        attachment.imageView = target.mView;
        attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.clearValue.depthStencil = { 0.25f, 83 };
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = size;
        rendering.layerCount = 1;
        rendering.pDepthAttachment = &attachment;
        rendering.pStencilAttachment = &attachment;
        device.commands().beginRendering(ring.commands(), &rendering);
        device.commands().endRendering(ring.commands());
        ring.submit({}, {});
        device.waitIdle();

        const std::vector<std::byte> depthStencil = readDepthStencil(device, ring, target);
        ASSERT_EQ(depthStencil.size(), sizeof(float) + sizeof(std::uint8_t));
        float value = 0;
        std::memcpy(&value, depthStencil.data(), sizeof(value));
        EXPECT_FLOAT_EQ(value, 0.25f);
        EXPECT_EQ(depthStencil[sizeof(float)], std::byte{ 83 });
        destroyTarget(device, target);
    }

    TEST(VulkanRenderPasses, resolves_multisampled_attachments)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared(Entry::Vulkan12);
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        Device& device = *vulkan.mDevice;
        const VkSampleCountFlags supported
            = attachmentSamples(device, sColourFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
            & attachmentSamples(device, sDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        const VkSampleCountFlagBits samples = sampleCount(4, supported);
        if (samples == VK_SAMPLE_COUNT_1_BIT)
            GTEST_SKIP() << "No multisampling";
        constexpr VkFormatFeatureFlags depthFeatures
            = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT;
        if (!formatSupports(device, sDepthFormat, depthFeatures))
            GTEST_SKIP() << "Depth format unsupported";
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPhysicalDeviceVulkan12Properties properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
        VkPhysicalDeviceProperties2 allProperties{};
        allProperties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        allProperties.pNext = &properties;
        vkGetPhysicalDeviceProperties2(device.physical(), &allProperties);
        if ((properties.supportedDepthResolveModes & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT) == 0)
            GTEST_SKIP() << "No depth resolve";

        FrameRing ring(device, ringOptions());
        constexpr VkExtent2D size{ 4, 4 };
        ImageHandle colour = makeTarget(
            device, sColourFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, samples, size);
        ImageHandle colourResolve
            = makeTarget(device, sColourFormat, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, VK_SAMPLE_COUNT_1_BIT, size);
        ImageHandle depth = makeTarget(device, sDepthFormat, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
            VK_IMAGE_ASPECT_DEPTH_BIT, samples, size);
        ImageHandle depthResolve = makeTarget(device, sDepthFormat,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_SAMPLE_COUNT_1_BIT, size);
        Graphics graphics(device);
        makePipeline(graphics, size, samples, sDepthFormat, false);

        ring.begin(0);
        barrier(device, ring.commands(), colour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        barrier(device, ring.commands(), colourResolve.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        barrier(device, ring.commands(), depth.mImage, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        barrier(device, ring.commands(), depthResolve.mImage, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo colourAttachment{};
        colourAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        colourAttachment.imageView = colour.mView;
        colourAttachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colourAttachment.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        colourAttachment.resolveImageView = colourResolve.mView;
        colourAttachment.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        colourAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        colourAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkRenderingAttachmentInfo depthAttachment{};
        depthAttachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depthAttachment.imageView = depth.mView;
        depthAttachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAttachment.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        depthAttachment.resolveImageView = depthResolve.mView;
        depthAttachment.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depthAttachment.clearValue.depthStencil.depth = 0.375f;
        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = size;
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &colourAttachment;
        rendering.pDepthAttachment = &depthAttachment;
        device.commands().beginRendering(ring.commands(), &rendering);
        vkCmdBindPipeline(ring.commands(), VK_PIPELINE_BIND_POINT_GRAPHICS, graphics.mPipeline);
        vkCmdDraw(ring.commands(), 3, 1, 0, 0);
        device.commands().endRendering(ring.commands());
        ring.submit({}, {});
        device.waitIdle();

        const std::vector<std::byte> pixels = readImage(device, ring, 1, colourResolve, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, imageBytes(size, 4));
        ASSERT_EQ(pixels.size(), imageBytes(size, 4));
        for (std::size_t offset = 0; offset < pixels.size(); offset += 4)
        {
            EXPECT_EQ(pixels[offset], std::byte{ 0 });
            EXPECT_EQ(pixels[offset + 1], std::byte{ 255 });
            EXPECT_EQ(pixels[offset + 2], std::byte{ 0 });
            EXPECT_EQ(pixels[offset + 3], std::byte{ 255 });
        }
        const std::vector<std::byte> resolvedDepth = readImage(device, ring, 2, depthResolve, VK_IMAGE_ASPECT_DEPTH_BIT,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, imageBytes(size, sizeof(float)));
        ASSERT_EQ(resolvedDepth.size(), imageBytes(size, sizeof(float)));
        for (std::size_t offset = 0; offset < resolvedDepth.size(); offset += sizeof(float))
        {
            float value = 0;
            std::memcpy(&value, resolvedDepth.data() + offset, sizeof(value));
            EXPECT_FLOAT_EQ(value, 0.375f);
        }
        destroyTarget(device, depthResolve);
        destroyTarget(device, depth);
        destroyTarget(device, colourResolve);
        destroyTarget(device, colour);
    }
}
