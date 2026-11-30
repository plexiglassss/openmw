#include "fixture.hpp"

#include <components/debug/debuglog.hpp>
#include <components/testing/util.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/deviceprofile.hpp>
#include <components/vulkan/images.hpp>

#include <array>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <osg/Image>
#include <osg/Texture>

#include <gtest/gtest.h>

namespace
{
    using namespace Vulkan;

    FrameOptions ringOptions()
    {
        FrameOptions options;
        options.mStagingBytes = 1024ull * 1024;
        options.mDescriptorSets = 4;
        return options;
    }

    /// The ring, layouts and registry per test.
    struct Registry
    {
        explicit Registry(Device& device)
            : mRing(device, ringOptions())
            , mLayouts(device)
            , mSet(device, mLayouts, mRing)
            , mImages(device, mSet, mRing)
        {
        }

        FrameRing mRing;
        Layouts mLayouts;
        Set1 mSet;
        Images mImages;
    };

    osg::ref_ptr<osg::Image> makeImage(int width, int height, unsigned format, const std::vector<unsigned char>& fill)
    {
        osg::ref_ptr<osg::Image> image = new osg::Image;
        image->allocateImage(width, height, 1, format, GL_UNSIGNED_BYTE);
        unsigned char* data = image->data();
        const std::size_t pixels = static_cast<std::size_t>(width) * height;
        for (std::size_t pixel = 0; pixel < pixels; ++pixel)
            std::memcpy(data + pixel * fill.size(), fill.data(), fill.size());
        return image;
    }

    void barrier(const Device& device, VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to,
        std::uint32_t level = 0, std::uint32_t levels = VK_REMAINING_MIP_LEVELS)
    {
        VkImageMemoryBarrier2 info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        info.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        info.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        info.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        info.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        info.oldLayout = from;
        info.newLayout = to;
        info.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        info.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        info.image = image;
        info.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, level, levels, 0, 1 };

        VkDependencyInfo dependency{};
        dependency.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &info;
        device.commands().pipelineBarrier(commands, &dependency);
    }

    std::vector<std::byte> readLevel(Device& device, FrameRing& ring, std::size_t frame, const ImageHandle& handle,
        std::uint32_t level, std::uint32_t bytes)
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
        barrier(device, ring.commands(), handle.mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);

        VkBufferImageCopy2 region{};
        region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
        region.imageExtent = { std::max(1u, handle.mWidth >> level), std::max(1u, handle.mHeight >> level),
            std::max(1u, handle.mDepth >> level) };

        VkCopyImageToBufferInfo2 copy{};
        copy.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2;
        copy.srcImage = handle.mImage;
        copy.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        copy.dstBuffer = buffer;
        copy.regionCount = 1;
        copy.pRegions = &region;
        device.commands().copyImageToBuffer(ring.commands(), &copy);

        barrier(device, ring.commands(), handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        ring.submit({}, {});
        device.waitIdle();

        check(vmaInvalidateAllocation(device.allocator(), memory, 0, bytes), "vmaInvalidateAllocation");
        std::vector<std::byte> result(bytes);
        std::memcpy(result.data(), mapped.pMappedData, bytes);
        vmaDestroyBuffer(device.allocator(), buffer, memory);
        return result;
    }

    VkImageView renderBase(Device& device, FrameRing& ring, const ImageHandle& handle)
    {
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = handle.mImage;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = handle.mFormat;
        viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageView view = VK_NULL_HANDLE;
        check(vkCreateImageView(device.handle(), &viewInfo, nullptr, &view), "vkCreateImageView");

        barrier(device, ring.commands(), handle.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, 1);

        VkRenderingAttachmentInfo attachment{};
        attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        attachment.imageView = view;
        attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.clearValue.color.float32[0] = 1;
        attachment.clearValue.color.float32[3] = 1;

        VkRenderingInfo rendering{};
        rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        rendering.renderArea.extent = { handle.mWidth, handle.mHeight };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &attachment;
        vkCmdBeginRendering(ring.commands(), &rendering);

        VkClearAttachment clear{};
        clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        clear.clearValue.color.float32[2] = 1;
        clear.clearValue.color.float32[3] = 1;
        VkClearRect right{};
        right.rect.offset.x = static_cast<std::int32_t>(handle.mWidth / 2);
        right.rect.extent = { handle.mWidth - handle.mWidth / 2, handle.mHeight };
        right.layerCount = 1;
        vkCmdClearAttachments(ring.commands(), 1, &clear, 1, &right);
        vkCmdEndRendering(ring.commands());
        return view;
    }

    TEST(VulkanImages, renders_target_mips)
    {
        bool ran = false;
        for (const Entry entry : { Entry::Vulkan14, Entry::Vulkan13 })
        {
            SCOPED_TRACE(entry == Entry::Vulkan14 ? "Vulkan 1.4" : "Vulkan 1.3");
            TestingVulkan::Shared& vulkan = TestingVulkan::shared(entry);
            if (vulkan.mDevice == nullptr)
                continue;
            ran = true;

            Device& device = *vulkan.mDevice;
            Registry registry(device);
            SamplerOptions options;

            registry.mRing.begin(0);
            const ImageHandle target = registry.mImages.renderTarget(8, 8, options);
            const VkImageView attachment = renderBase(device, registry.mRing, target);
            registry.mImages.finishTarget(target);
            registry.mSet.update();
            registry.mRing.submit({}, {});
            device.waitIdle();
            vkDestroyImageView(device.handle(), attachment, nullptr);

            EXPECT_EQ(target.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
            EXPECT_EQ(target.mLevels, 4u);
            const std::vector<std::byte> base = readLevel(device, registry.mRing, 1, target, 0, 8 * 8 * 4);
            ASSERT_EQ(base.size(), 8u * 8 * 4);
            for (std::size_t pixel = 0; pixel < 64; ++pixel)
            {
                const std::size_t offset = pixel * 4;
                const bool red = pixel % 8 < 4;
                EXPECT_EQ(base[offset + 0], red ? std::byte{ 255 } : std::byte{ 0 });
                EXPECT_EQ(base[offset + 1], std::byte{ 0 });
                EXPECT_EQ(base[offset + 2], red ? std::byte{ 0 } : std::byte{ 255 });
                EXPECT_EQ(base[offset + 3], std::byte{ 255 });
            }

            const std::vector<std::byte> last = readLevel(device, registry.mRing, 2, target, 3, 4);
            ASSERT_EQ(last.size(), 4u);
            EXPECT_NEAR(std::to_integer<int>(last[0]), 128, 1);
            EXPECT_EQ(last[1], std::byte{ 0 });
            EXPECT_NEAR(std::to_integer<int>(last[2]), 128, 1);
            EXPECT_EQ(last[3], std::byte{ 255 });

            const std::uint32_t slot = target.mSlot;
            registry.mImages.release(target, registry.mRing.submitted());
            // A slot returns once its value passes.
            const ImageHandle recycled = registry.mImages.renderTarget(2, 2, options);
            EXPECT_EQ(recycled.mSlot, slot);
            EXPECT_EQ(recycled.mSampler, target.mSampler);

            registry.mRing.begin(3);
            registry.mSet.update();
            const std::uint64_t value = registry.mRing.submit({}, {});
            registry.mImages.release(recycled, value);
            registry.mRing.waitAll();
        }
        if (!ran)
            GTEST_SKIP() << "No Vulkan target";
    }

    bool offersLazyMemory(const Device& device)
    {
        VkPhysicalDeviceMemoryProperties properties{};
        vkGetPhysicalDeviceMemoryProperties(device.physical(), &properties);
        for (std::uint32_t type = 0; type < properties.memoryTypeCount; ++type)
            if ((properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) != 0)
                return true;
        return false;
    }

    TEST(VulkanImages, takes_lazy_memory_for_a_transient_target)
    {
        bool ran = false;
        for (const Entry entry : { Entry::Vulkan14, Entry::Vulkan13 })
        {
            SCOPED_TRACE(entry == Entry::Vulkan14 ? "Vulkan 1.4" : "Vulkan 1.3");
            TestingVulkan::Shared& vulkan = TestingVulkan::shared(entry);
            if (vulkan.mDevice == nullptr)
                continue;
            ran = true;

            Device& device = *vulkan.mDevice;
            TargetOptions options;
            options.mFormat = VK_FORMAT_D32_SFLOAT;
            options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
            options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            options.mWidth = 8;
            options.mHeight = 8;
            options.mTransient = true;
            const ImageHandle target = createTarget(device, options, "transient depth");
            EXPECT_NE(target.mImage, VK_NULL_HANDLE);
            // Devices without the memory fall back to plain memory.
            EXPECT_EQ(target.mLazy, offersLazyMemory(device));
            destroyTarget(device, target);
        }
        if (!ran)
            GTEST_SKIP() << "No Vulkan target";
    }

    TEST(VulkanImages, uploads_through_both_paths)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        const std::vector<unsigned char> colour{ 12, 34, 56, 78 };
        const osg::ref_ptr<osg::Image> source = makeImage(8, 8, GL_RGBA, colour);

        for (const bool staging : { true, false })
        {
            if (!staging && !device.caps().mHostImageCopy)
                continue;
            Registry registry(device);
            ImageOptions options;
            options.mStaging = staging;

            registry.mRing.begin(0);
            const ImageHandle handle = registry.mImages.upload(*source, options);
            registry.mRing.submit({}, {});
            device.waitIdle();

            EXPECT_EQ(handle.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
            const std::vector<std::byte> read = readLevel(device, registry.mRing, 1, handle, 0, 8 * 8 * 4);
            ASSERT_EQ(read.size(), 8u * 8 * 4);
            for (std::size_t pixel = 0; pixel < 64; ++pixel)
                for (std::size_t channel = 0; channel < 4; ++channel)
                    ASSERT_EQ(read[pixel * 4 + channel], std::byte{ colour[channel] }) << staging;
            registry.mImages.release(handle, registry.mRing.submitted());
            registry.mRing.waitAll();
        }
    }

    TEST(VulkanImages, keeps_alpha_linear)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        const osg::ref_ptr<osg::Image> source = makeImage(8, 8, GL_ALPHA, { 64 });

        for (const bool staging : { true, false })
        {
            if (!staging && !device.caps().mHostImageCopy)
                continue;
            Registry registry(device);
            ImageOptions options;
            options.mColour = true;
            options.mStaging = staging;

            registry.mRing.begin(0);
            const ImageHandle handle = registry.mImages.upload(*source, options);
            registry.mRing.submit({}, {});
            device.waitIdle();

            ASSERT_EQ(handle.mFormat, VK_FORMAT_R8_UNORM);
            ASSERT_EQ(handle.mLevels, 4u);
            const std::vector<std::byte> read = readLevel(device, registry.mRing, 1, handle, 1, 4 * 4);
            ASSERT_EQ(read.size(), 4u * 4);
            for (const std::byte value : read)
                EXPECT_EQ(value, std::byte{ 64 }) << staging;
            registry.mImages.release(handle, registry.mRing.submitted());
            registry.mRing.waitAll();
        }
    }

    TEST(VulkanImages, widens_three_channels)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        const osg::ref_ptr<osg::Image> source = makeImage(4, 4, GL_RGB, { 10, 20, 30 });

        registry.mRing.begin(0);
        const ImageHandle handle = registry.mImages.upload(*source, ImageOptions{});
        registry.mRing.submit({}, {});
        device.waitIdle();

        EXPECT_EQ(handle.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
        const std::vector<std::byte> read = readLevel(device, registry.mRing, 1, handle, 0, 4 * 4 * 4);
        ASSERT_EQ(read.size(), 4u * 4 * 4);
        for (std::size_t pixel = 0; pixel < 16; ++pixel)
        {
            EXPECT_EQ(read[pixel * 4 + 0], std::byte{ 10 });
            EXPECT_EQ(read[pixel * 4 + 1], std::byte{ 20 });
            EXPECT_EQ(read[pixel * 4 + 2], std::byte{ 30 });
            EXPECT_EQ(read[pixel * 4 + 3], std::byte{ 255 });
        }
        registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    TEST(VulkanImages, keeps_compressed_blocks)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        const std::array<unsigned char, 8> block{ 0x1f, 0x00, 0xe0, 0x07, 0x55, 0x55, 0x55, 0x55 };
        osg::ref_ptr<osg::Image> source = new osg::Image;
        unsigned char* data = new unsigned char[block.size()];
        std::memcpy(data, block.data(), block.size());
        source->setImage(4, 4, 1, GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GL_UNSIGNED_BYTE,
            data, osg::Image::USE_NEW_DELETE);

        registry.mRing.begin(0);
        const ImageHandle handle = registry.mImages.upload(*source, ImageOptions{});
        registry.mRing.submit({}, {});
        device.waitIdle();

        EXPECT_EQ(handle.mFormat, VK_FORMAT_BC1_RGB_UNORM_BLOCK);
        EXPECT_EQ(handle.mLevels, 1u);
        const std::vector<std::byte> read = readLevel(device, registry.mRing, 1, handle, 0, 8);
        ASSERT_EQ(read.size(), 8u);
        for (std::size_t byte = 0; byte < block.size(); ++byte)
            EXPECT_EQ(read[byte], std::byte{ block[byte] });
        registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    TEST(VulkanImages, keeps_bc7_blocks)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        struct Case
        {
            unsigned int mPixels;
            bool mColour;
            VkFormat mFormat;
        };
        constexpr std::array cases{ Case{ GL_COMPRESSED_RGBA_BPTC_UNORM, false, VK_FORMAT_BC7_UNORM_BLOCK },
            Case{ GL_COMPRESSED_RGBA_BPTC_UNORM, true, VK_FORMAT_BC7_SRGB_BLOCK },
            Case{ GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, false, VK_FORMAT_BC7_UNORM_BLOCK },
            Case{ GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, true, VK_FORMAT_BC7_SRGB_BLOCK } };

        Device& device = *vulkan.mDevice;
        for (const VkFormat format : { VK_FORMAT_BC7_UNORM_BLOCK, VK_FORMAT_BC7_SRGB_BLOCK })
        {
            VkFormatProperties properties{};
            vkGetPhysicalDeviceFormatProperties(device.physical(), format, &properties);
            if ((properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0)
                GTEST_SKIP() << "The device does not sample BC7";
        }

        Registry registry(device);
        const std::array<unsigned char, 16> block{ 0x40, 0x00, 0xe0, 0xff, 0x07, 0x00, 0xfe, 0xff, 0x01, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00 };
        std::array<unsigned char, 32> chain;
        std::copy(block.begin(), block.end(), chain.begin());
        std::copy(block.begin(), block.end(), chain.begin() + block.size());
        chain.back() = 0x80;
        std::size_t frame = 0;
        const auto nextFrame = [&] {
            const std::size_t result = frame;
            frame = (frame + 1) % sFramesInFlight;
            return result;
        };
        for (const Case& test : cases)
        {
            osg::ref_ptr<osg::Image> source = new osg::Image;
            unsigned char* data = new unsigned char[chain.size()];
            std::memcpy(data, chain.data(), chain.size());
            source->setImage(4, 4, 1, test.mPixels, test.mPixels, GL_UNSIGNED_BYTE, data, osg::Image::USE_NEW_DELETE);
            source->setMipmapLevels({ 16 });

            ImageOptions options;
            options.mColour = test.mColour;
            registry.mRing.begin(nextFrame());
            const ImageHandle handle = registry.mImages.upload(*source, options);
            registry.mRing.submit({}, {});
            device.waitIdle();

            EXPECT_EQ(handle.mFormat, test.mFormat);
            EXPECT_EQ(handle.mLevels, 2u);
            for (std::uint32_t level = 0; level < 2; ++level)
            {
                const std::vector<std::byte> read = readLevel(device, registry.mRing, nextFrame(), handle, level, 16);
                ASSERT_EQ(read.size(), block.size());
                for (std::size_t byte = 0; byte < block.size(); ++byte)
                    EXPECT_EQ(read[byte], std::byte{ chain[level * block.size() + byte] });
            }
            registry.mImages.release(handle, registry.mRing.submitted());
            registry.mRing.waitAll();
        }
    }

    /// Empties the feature lists of every BC format.
    std::string withoutBlockFormats(std::string text)
    {
        for (std::size_t at = text.find("\"VK_FORMAT_BC"); at != std::string::npos;
             at = text.find("\"VK_FORMAT_BC", at + 1))
        {
            int depth = 0;
            for (std::size_t i = text.find('{', at); i < text.size(); ++i)
            {
                if (text[i] == '[')
                    text.erase(i + 1, text.find(']', i) - i - 1);
                else if (text[i] == '{')
                    ++depth;
                else if (text[i] == '}' && --depth == 0)
                    break;
            }
        }
        const std::string feature = "\"textureCompressionBC\":true";
        if (const std::size_t at = text.find(feature); at != std::string::npos)
            text.replace(at, feature.size(), "\"textureCompressionBC\":false");
        return text;
    }

    osg::ref_ptr<osg::Image> makeBlocks(int width, int height, unsigned format,
        const std::vector<unsigned char>& blocks, const osg::Image::MipmapDataType& mips)
    {
        unsigned char* data = new unsigned char[blocks.size()];
        std::memcpy(data, blocks.data(), blocks.size());
        osg::ref_ptr<osg::Image> image = new osg::Image;
        image->setImage(width, height, 1, format, format, GL_UNSIGNED_BYTE, data, osg::Image::USE_NEW_DELETE);
        image->setMipmapLevels(mips);
        return image;
    }

    using Texel = std::array<unsigned char, 4>;
    using Palette = std::array<Texel, 4>;

    std::vector<std::byte> texels(std::uint32_t width, std::uint32_t height, const auto& texel)
    {
        std::vector<std::byte> result;
        for (std::uint32_t y = 0; y < height; ++y)
            for (std::uint32_t x = 0; x < width; ++x)
                for (const unsigned char channel : texel(x, y))
                    result.push_back(std::byte{ channel });
        return result;
    }

    TEST(VulkanImages, decodes_blocks_the_device_does_not_sample)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;
        VkPhysicalDeviceProperties base;
        vkGetPhysicalDeviceProperties(vulkan.mDevice->physical(), &base);
        const std::filesystem::path path = TestingOpenMW::outputFilePath("no-bc-profile.json");
        std::ofstream(path) << profileDocument(
            withoutBlockFormats(deviceCapabilities(vulkan.mDevice->physical(), vulkan.mDevice->instance().version())),
            base.deviceName, base.apiVersion, "test");

        InstanceOptions instanceOptions;
        instanceOptions.mEntry = TestingVulkan::entry();
        instanceOptions.mValidation.mCore = true;
        instanceOptions.mProfile = path;
        const Instance instance(instanceOptions);
        if (instance.layers().mProfile.empty())
            GTEST_SKIP() << "The Profiles layer is not installed";
        Device device(instance);
        VkFormatProperties masked{};
        vkGetPhysicalDeviceFormatProperties(device.physical(), VK_FORMAT_BC1_RGBA_UNORM_BLOCK, &masked);
        ASSERT_EQ(masked.optimalTilingFeatures, 0u);

        // BC1: four colours, then three and a transparent one.
        const std::array<unsigned char, 8> four{ 0x00, 0xf8, 0x1f, 0x00, 0xe4, 0xe4, 0xe4, 0xe4 };
        const std::array<unsigned char, 8> three{ 0x00, 0x00, 0x10, 0x84, 0xe4, 0xe4, 0xe4, 0xe4 };
        const Palette fourColours{ Texel{ 255, 0, 0, 255 }, Texel{ 0, 0, 255, 255 }, Texel{ 170, 0, 85, 255 },
            Texel{ 85, 0, 170, 255 } };
        const Palette threeColours{ Texel{ 0, 0, 0, 255 }, Texel{ 132, 130, 132, 255 }, Texel{ 66, 65, 66, 255 },
            Texel{ 0, 0, 0, 0 } };
        // Level zero holds four blocks; each mip holds one.
        std::vector<unsigned char> bc1;
        for (const auto* block : { &four, &three, &three, &four, &three, &four, &three })
            bc1.insert(bc1.end(), block->begin(), block->end());

        // BC3: eight alphas, then six; colours always four.
        const std::vector<unsigned char> bc3{ 252, 0, 0x88, 0xc6, 0xfa, 0x88, 0xc6, 0xfa, 0x00, 0xf8, 0xe0, 0x07, 0xe4,
            0xe4, 0xe4, 0xe4, 0, 250, 0x88, 0xc6, 0xfa, 0x88, 0xc6, 0xfa, 0x1f, 0x00, 0x00, 0xf8, 0xe4, 0xe4, 0xe4,
            0xe4 };
        using Alphas = std::array<unsigned char, 8>;
        const std::array<Alphas, 2> alphas{ Alphas{ 252, 0, 216, 180, 144, 108, 72, 36 },
            Alphas{ 0, 250, 50, 100, 150, 200, 0, 255 } };
        const std::array<Palette, 2> colours{ Palette{ Texel{ 255, 0, 0 }, Texel{ 0, 255, 0 }, Texel{ 170, 85, 0 },
                                                  Texel{ 85, 170, 0 } },
            Palette{ Texel{ 0, 0, 255 }, Texel{ 255, 0, 0 }, Texel{ 85, 0, 170 }, Texel{ 170, 0, 85 } } };

        // BC7 mode 1, partition 13: lower rows are subset one.
        const std::vector<unsigned char> bc7{ 0x36, 0xc0, 0xff, 0x03, 0xc0, 0x0f, 0x00, 0xc0, 0x0f, 0xfc, 0x72, 0x02,
            0x00, 0x30, 0x00, 0xc0 };
        const auto modeOne = [](std::uint32_t x, std::uint32_t y) {
            const std::uint32_t texel = y * 4 + x;
            if (texel == 9 || texel == 15)
                return Texel{ 148, 2, 109, 255 };
            if (texel >= 8)
                return Texel{ 255, 2, 2, 255 };
            const unsigned char grey = texel == 1 ? 253 : texel == 2 ? 146 : 0;
            return Texel{ grey, grey, grey, 255 };
        };

        std::size_t frame = 0;
        const auto nextFrame = [&] { return frame++ % sFramesInFlight; };
        for (const bool staging : { true, false })
        {
            if (!staging && !device.caps().mHostImageCopy)
                continue;
            SCOPED_TRACE(staging ? "staging" : "host copy");
            Registry registry(device);
            ImageOptions options;
            options.mStaging = staging;
            registry.mRing.begin(nextFrame());
            const ImageHandle first = registry.mImages.upload(
                *makeBlocks(8, 8, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, bc1, { 32, 40, 48 }), options);
            const ImageHandle second
                = registry.mImages.upload(*makeBlocks(8, 4, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, bc3, {}), options);
            const ImageHandle third
                = registry.mImages.upload(*makeBlocks(4, 4, GL_COMPRESSED_RGBA_BPTC_UNORM, bc7, {}), options);
            registry.mRing.submit({}, {});
            device.waitIdle();

            EXPECT_EQ(first.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
            EXPECT_EQ(first.mLevels, 4u);
            for (std::uint32_t level = 0; level < 4; ++level)
            {
                const std::uint32_t side = 8u >> level;
                const auto texel = [&](std::uint32_t x, std::uint32_t y) {
                    const bool fourBlock = level == 0 ? (x / 4 + y / 4) % 2 == 0 : level % 2 == 0;
                    return (fourBlock ? fourColours : threeColours)[x % 4];
                };
                EXPECT_EQ(readLevel(device, registry.mRing, nextFrame(), first, level, side * side * 4),
                    texels(side, side, texel))
                    << "BC1 level " << level;
            }

            EXPECT_EQ(second.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
            const auto texel = [&](std::uint32_t x, std::uint32_t y) {
                Texel result = colours[x / 4][x % 4];
                result[3] = alphas[x / 4][(y * 4 + x % 4) % 8];
                return result;
            };
            EXPECT_EQ(readLevel(device, registry.mRing, nextFrame(), second, 0, 8 * 4 * 4), texels(8, 4, texel))
                << "BC3";

            EXPECT_EQ(third.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
            EXPECT_EQ(readLevel(device, registry.mRing, nextFrame(), third, 0, 4 * 4 * 4), texels(4, 4, modeOne))
                << "BC7";
            for (const ImageHandle& handle : { first, second, third })
                registry.mImages.release(handle, registry.mRing.submitted());
            registry.mRing.waitAll();
        }
        for (const Diagnostics::DebugMessage& message : instance.messages())
            EXPECT_FALSE(message.mId.starts_with("VUID")) << message.mText;
    }

    TEST(VulkanImages, builds_the_mip_chain)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        const std::vector<unsigned char> colour{ 40, 80, 120, 255 };
        const osg::ref_ptr<osg::Image> source = makeImage(8, 8, GL_RGBA, colour);

        registry.mRing.begin(0);
        const ImageHandle handle = registry.mImages.upload(*source, ImageOptions{});
        registry.mRing.submit({}, {});
        device.waitIdle();

        EXPECT_EQ(handle.mLevels, 4u);
        const std::vector<std::byte> read = readLevel(device, registry.mRing, 1, handle, 1, 4 * 4 * 4);
        ASSERT_EQ(read.size(), 4u * 4 * 4);
        for (std::size_t pixel = 0; pixel < 16; ++pixel)
            for (std::size_t channel = 0; channel < 4; ++channel)
                ASSERT_EQ(read[pixel * 4 + channel], std::byte{ colour[channel] });
        registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    TEST(VulkanImages, uploads_a_volume_with_its_mips)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        osg::ref_ptr<osg::Image> source = new osg::Image;
        source->allocateImage(4, 4, 4, GL_RGBA, GL_UNSIGNED_BYTE);
        for (int slice = 0; slice < 4; ++slice)
            for (int texel = 0; texel < 16; ++texel)
            {
                unsigned char* pixel = source->data(texel % 4, texel / 4, slice);
                pixel[0] = static_cast<unsigned char>(slice * 50);
                pixel[1] = 0;
                pixel[2] = 0;
                pixel[3] = 255;
            }

        ImageOptions options;
        options.mType = VK_IMAGE_TYPE_3D;
        registry.mRing.begin(0);
        const ImageHandle handle = registry.mImages.upload(*source, options);
        registry.mRing.submit({}, {});
        device.waitIdle();

        EXPECT_EQ(handle.mDepth, 4u);
        EXPECT_EQ(handle.mLevels, 3u);
        const std::vector<std::byte> base = readLevel(device, registry.mRing, 1, handle, 0, 4 * 4 * 4 * 4);
        ASSERT_EQ(base.size(), 4u * 4 * 4 * 4);
        // The first texel of slice two.
        EXPECT_EQ(base[std::size_t{ 2 } * 16 * 4], std::byte{ 100 });
        // Level one averages pairs of slices.
        const std::vector<std::byte> half = readLevel(device, registry.mRing, 0, handle, 1, 2 * 2 * 2 * 4);
        ASSERT_EQ(half.size(), 2u * 2 * 2 * 4);
        EXPECT_NEAR(static_cast<int>(half[0]), 25, 1);
        EXPECT_NEAR(static_cast<int>(half[std::size_t{ 4 } * 4]), 125, 1);
        registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    TEST(VulkanImages, shares_one_sampler)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        const osg::ref_ptr<osg::Image> source = makeImage(4, 4, GL_RGBA, { 1, 2, 3, 4 });

        registry.mRing.begin(0);
        const ImageHandle first = registry.mImages.upload(*source, ImageOptions{});
        const ImageHandle second = registry.mImages.upload(*source, ImageOptions{});
        ImageOptions other;
        other.mSampler.mWrapS = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        const ImageHandle third = registry.mImages.upload(*source, other);
        registry.mRing.submit({}, {});
        device.waitIdle();

        EXPECT_EQ(first.mSampler, second.mSampler);
        EXPECT_NE(first.mSampler, third.mSampler);
        EXPECT_NE(first.mSlot, second.mSlot);
        for (const ImageHandle& handle : { first, second, third })
            registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    struct FormatCase
    {
        const char* mName;
        unsigned mInternal;
        unsigned mPixels;
        unsigned mType;
        std::vector<unsigned char> mSource;
        VkFormat mFormat;
        std::vector<unsigned char> mUploaded;
    };

    bool isBlock(const FormatCase& format)
    {
        return format.mPixels == GL_COMPRESSED_RED_RGTC1_EXT || format.mPixels == GL_COMPRESSED_RED_GREEN_RGTC2_EXT;
    }

    /// Four by four, the size of one block.
    osg::ref_ptr<osg::Image> makeFormatImage(const FormatCase& format)
    {
        const std::size_t bytes = isBlock(format) ? format.mSource.size() : 16 * format.mSource.size();
        unsigned char* data = new unsigned char[bytes];
        for (std::size_t offset = 0; offset < bytes; offset += format.mSource.size())
            std::memcpy(data + offset, format.mSource.data(), format.mSource.size());
        osg::ref_ptr<osg::Image> image = new osg::Image;
        image->setImage(4, 4, 1, static_cast<GLint>(format.mInternal), format.mPixels, format.mType, data,
            osg::Image::USE_NEW_DELETE, 1);
        return image;
    }

    TEST(VulkanImages, uploads_the_dds_reader_formats)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        // The pixel formats and types OSG's DDS reader produces.
        const std::vector<FormatCase> cases{
            { "BC4", GL_COMPRESSED_RED_RGTC1_EXT, GL_COMPRESSED_RED_RGTC1_EXT, GL_UNSIGNED_BYTE,
                { 0xff, 0x00, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24 }, VK_FORMAT_BC4_UNORM_BLOCK,
                { 0xff, 0x00, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24 } },
            { "BC5", GL_COMPRESSED_RED_GREEN_RGTC2_EXT, GL_COMPRESSED_RED_GREEN_RGTC2_EXT, GL_UNSIGNED_BYTE,
                { 0xff, 0x00, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x80, 0x10, 0, 0, 0, 0, 0, 0 },
                VK_FORMAT_BC5_UNORM_BLOCK,
                { 0xff, 0x00, 0x49, 0x92, 0x24, 0x49, 0x92, 0x24, 0x80, 0x10, 0, 0, 0, 0, 0, 0 } },
            { "R5G6B5", GL_RGB, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, { 0x34, 0x12 }, VK_FORMAT_R5G6B5_UNORM_PACK16,
                { 0x34, 0x12 } },
            { "A1R5G5B5", GL_RGBA, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, { 0x34, 0x92 },
                VK_FORMAT_A1R5G5B5_UNORM_PACK16, { 0x34, 0x92 } },
            { "X1R5G5B5", GL_RGB, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, { 0x34, 0x12 },
                VK_FORMAT_A1R5G5B5_UNORM_PACK16, { 0x34, 0x12 } },
            { "A2B10G10R10", GL_RGBA, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV, { 0x78, 0x56, 0x34, 0x92 },
                VK_FORMAT_A2B10G10R10_UNORM_PACK32, { 0x78, 0x56, 0x34, 0x92 } },
            { "A2R10G10B10", GL_RGBA, GL_BGRA, GL_UNSIGNED_INT_2_10_10_10_REV, { 0x78, 0x56, 0x34, 0x92 },
                VK_FORMAT_A2B10G10R10_UNORM_PACK32, { 0x78, 0x56, 0x34, 0x92 } },
            // 4-bit channels widen by seventeen.
            { "A4R4G4B4", GL_RGBA, GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV, { 0x21, 0x43 }, VK_FORMAT_R8G8B8A8_UNORM,
                { 0x33, 0x22, 0x11, 0x44 } },
            // Fields 7, 2 and 1, three, three and two bits.
            { "R3G3B2", GL_RGB, GL_RGB, GL_UNSIGNED_BYTE_3_3_2, { 0xe9 }, VK_FORMAT_R8G8B8A8_UNORM,
                { 0xff, 0x49, 0x55, 0xff } },
            { "L16", GL_LUMINANCE, GL_LUMINANCE, GL_UNSIGNED_SHORT, { 0x00, 0x80 }, VK_FORMAT_R8_UNORM, { 0x80 } },
            { "L16A16", GL_LUMINANCE_ALPHA, GL_LUMINANCE_ALPHA, GL_UNSIGNED_SHORT, { 0xff, 0xff, 0x00, 0x40 },
                VK_FORMAT_R8G8_UNORM, { 0xff, 0x40 } },
        };

        Device& device = *vulkan.mDevice;
        for (const FormatCase& format : cases)
        {
            SCOPED_TRACE(format.mName);
            Registry registry(device);
            const osg::ref_ptr<osg::Image> source = makeFormatImage(format);
            ImageOptions options;
            options.mSingleLevel = true;

            registry.mRing.begin(0);
            const ImageHandle handle = registry.mImages.upload(*source, options);
            registry.mRing.submit({}, {});
            device.waitIdle();

            ASSERT_EQ(handle.mFormat, format.mFormat);
            EXPECT_EQ(handle.mWidth, 4u);
            const std::size_t bytes = isBlock(format) ? format.mUploaded.size() : 16 * format.mUploaded.size();
            std::vector<std::byte> expected(bytes);
            for (std::size_t byte = 0; byte < bytes; ++byte)
                expected[byte] = std::byte{ format.mUploaded[byte % format.mUploaded.size()] };
            EXPECT_EQ(readLevel(device, registry.mRing, 1, handle, 0, static_cast<std::uint32_t>(bytes)), expected);
            registry.mImages.release(handle, registry.mRing.submitted());
            registry.mRing.waitAll();
        }
    }

    TEST(VulkanImages, reports_one_bad_format)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        osg::ref_ptr<osg::Image> source = new osg::Image;
        source->allocateImage(1, 1, 1, GL_RGBA, GL_UNSIGNED_SHORT);

        const Debug::Level level = Log::sMinDebugLevel;
        Log::sMinDebugLevel = Debug::Warning;
        testing::internal::CaptureStdout();
        registry.mRing.begin(0);
        const ImageHandle handle = registry.mImages.upload(*source, ImageOptions{});
        const ImageHandle second = registry.mImages.upload(*source, ImageOptions{});
        registry.mRing.submit({}, {});
        device.waitIdle();
        const std::string logged = testing::internal::GetCapturedStdout();
        Log::sMinDebugLevel = level;

        EXPECT_EQ(handle.mFormat, VK_FORMAT_R8G8B8A8_UNORM);
        EXPECT_EQ(handle.mWidth, 1u);
        EXPECT_EQ(logged.find("Unsupported texture format"), logged.rfind("Unsupported texture format")) << logged;

        const std::vector<std::byte> read = readLevel(device, registry.mRing, 1, handle, 0, 4);
        ASSERT_EQ(read.size(), 4u);
        EXPECT_EQ(read[0], std::byte{ 255 });
        EXPECT_EQ(read[1], std::byte{ 0 });
        EXPECT_EQ(read[2], std::byte{ 255 });
        EXPECT_EQ(read[3], std::byte{ 255 });
        registry.mImages.release(handle, registry.mRing.submitted());
        registry.mImages.release(second, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    TEST(VulkanImages, refuses_an_update_of_another_size)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        ImageOptions options;
        options.mSingleLevel = true;
        registry.mRing.begin(0);
        const ImageHandle handle = registry.mImages.upload(*makeImage(4, 4, GL_RGBA, { 10, 20, 30, 255 }), options);
        registry.mRing.submit({}, {});
        device.waitIdle();

        const Debug::Level level = Log::sMinDebugLevel;
        Log::sMinDebugLevel = Debug::Warning;
        testing::internal::CaptureStdout();
        registry.mRing.begin(1);
        registry.mImages.update(handle, *makeImage(2, 2, GL_RGBA, { 200, 0, 0, 255 }));
        registry.mRing.submit({}, {});
        device.waitIdle();
        const std::string logged = testing::internal::GetCapturedStdout();
        Log::sMinDebugLevel = level;

        EXPECT_NE(logged.find("A texture update does not fit its image"), std::string::npos) << logged;
        const std::vector<std::byte> read = readLevel(device, registry.mRing, 0, handle, 0, 64);
        ASSERT_EQ(read.size(), 64u);
        EXPECT_EQ(read[0], std::byte{ 10 });
        EXPECT_EQ(read[60], std::byte{ 10 });
        registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    TEST(VulkanImages, clamps_an_over_long_mip_list)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        // NiPixelData can list 20 levels for a 256 image.
        constexpr int size = 256;
        constexpr std::size_t claimed = 20;
        osg::Image::MipmapDataType offsets;
        std::size_t bytes = std::size_t{ size } * size * 4;
        for (std::size_t level = 1; level < claimed; ++level)
        {
            offsets.push_back(static_cast<unsigned>(bytes));
            const std::size_t side = std::max<std::size_t>(1, size >> level);
            bytes += side * side * 4;
        }
        unsigned char* data = new unsigned char[bytes];
        std::memset(data, 90, bytes);
        osg::ref_ptr<osg::Image> source = new osg::Image;
        source->setImage(size, size, 1, GL_RGBA, GL_RGBA, GL_UNSIGNED_BYTE, data, osg::Image::USE_NEW_DELETE);
        source->setMipmapLevels(offsets);
        ASSERT_EQ(source->getNumMipmapLevels(), claimed);

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        registry.mRing.begin(0);
        const ImageHandle handle = registry.mImages.upload(*source, ImageOptions{});
        registry.mRing.submit({}, {});
        device.waitIdle();

        EXPECT_EQ(handle.mLevels, 9u);
        const std::vector<std::byte> read = readLevel(device, registry.mRing, 1, handle, 8, 4);
        ASSERT_EQ(read.size(), 4u);
        EXPECT_EQ(read[0], std::byte{ 90 });
        registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }

    TEST(VulkanImages, replaces_an_image_past_the_device_limit)
    {
        TestingVulkan::Shared& vulkan = TestingVulkan::shared();
        if (vulkan.mDevice == nullptr)
            GTEST_SKIP() << vulkan.mError;

        Device& device = *vulkan.mDevice;
        Registry registry(device);
        const osg::ref_ptr<osg::Image> source = makeImage(40000, 1, GL_RGBA, { 10, 20, 30, 255 });
        registry.mRing.begin(0);
        ImageHandle handle;
        EXPECT_NO_THROW(handle = registry.mImages.upload(*source, ImageOptions{}));
        registry.mRing.submit({}, {});
        device.waitIdle();

        EXPECT_EQ(handle.mWidth, 1u);
        EXPECT_EQ(handle.mHeight, 1u);
        if (handle.mImage != VK_NULL_HANDLE)
            registry.mImages.release(handle, registry.mRing.submitted());
        registry.mRing.waitAll();
    }
}
