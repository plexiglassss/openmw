#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/guipass.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/viewtargets.hpp>

#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Image>
#include <osg/Texture2D>

#ifdef _WIN32
#include <components/misc/windows.hpp>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    osg::ref_ptr<osg::Texture2D> makeGuiTexture(const osg::ref_ptr<osg::Image>& image)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::LINEAR);
        return texture;
    }

    std::vector<MyGUIPlatform::GuiBatch> guiBatch(
        osg::Texture2D* texture, const std::array<MyGUIPlatform::GuiVertex, 6>& quad)
    {
        std::vector<MyGUIPlatform::GuiBatch> batches;
        batches.push_back({ texture, quad.data(), quad.size(), MyGUIPlatform::GuiBlend::Over });
        return batches;
    }

    std::array<MyGUIPlatform::GuiVertex, 6> guiQuad()
    {
        std::array<MyGUIPlatform::GuiVertex, 6> quad{};
        for (MyGUIPlatform::GuiVertex& vertex : quad)
            std::fill_n(vertex.mColour, 4, std::uint8_t{ 255 });
        return quad;
    }

    /// Bytes that end where an unreadable page starts.
    class GuardedBytes
    {
    public:
        explicit GuardedBytes(std::size_t count)
        {
#ifdef _WIN32
            SYSTEM_INFO info;
            GetSystemInfo(&info);
            const std::size_t page = info.dwPageSize;
#else
            const std::size_t page = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#endif
            const std::size_t readable = (count + page - 1) / page * page;
            mSize = readable + page;
#ifdef _WIN32
            mBase = static_cast<unsigned char*>(VirtualAlloc(nullptr, mSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            DWORD previous = 0;
            if (mBase != nullptr && VirtualProtect(mBase + readable, page, PAGE_NOACCESS, &previous))
                mData = mBase + readable - count;
#else
            void* const base = mmap(nullptr, mSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            mBase = base == MAP_FAILED ? nullptr : static_cast<unsigned char*>(base);
            if (mBase != nullptr && mprotect(mBase + readable, page, PROT_NONE) == 0)
                mData = mBase + readable - count;
#endif
        }

        ~GuardedBytes()
        {
            if (mBase == nullptr)
                return;
#ifdef _WIN32
            VirtualFree(mBase, 0, MEM_RELEASE);
#else
            munmap(mBase, mSize);
#endif
        }

        GuardedBytes(const GuardedBytes&) = delete;

        GuardedBytes& operator=(const GuardedBytes&) = delete;

        unsigned char* data() const
        {
            return mData;
        }

    private:
        unsigned char* mBase = nullptr;
        unsigned char* mData = nullptr;
        std::size_t mSize = 0;
    };

    TEST_F(MWRenderGpuSceneVk, stages_a_gui_texture_once)
    {
        Device& value = shared();

        Clockwork::GuiPass pass(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> texture = makeGuiTexture(makeImage());
        const std::array<MyGUIPlatform::GuiVertex, 6> quad = guiQuad();

        Clockwork::GuiFrame frame;
        pass.collect(guiBatch(texture, quad), frame);
        ASSERT_EQ(frame.mUploads.size(), 1u);
        EXPECT_TRUE(frame.mUploads[0].mReplace);
        // The staged pixels are a copy of their own.
        EXPECT_NE(frame.mUploads[0].mImage, texture->getImage());
        ASSERT_EQ(frame.mDraws.size(), 1u);
        EXPECT_EQ(frame.mVertices, 6u);
        EXPECT_TRUE(frame.mHeld);
        EXPECT_NE(pass.buffer(frame), VK_NULL_HANDLE);

        value.mRing->begin(0);
        pass.prepare(frame);
        const std::uint32_t slot = pass.slot(texture);
        pass.release(frame);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        Clockwork::GuiFrame second;
        pass.collect(guiBatch(texture, quad), second);
        EXPECT_TRUE(second.mUploads.empty());
        // The pool hands the finished buffer back.
        EXPECT_EQ(second.mBuffer, frame.mBuffer);

        value.mRing->begin(1);
        pass.prepare(second);
        EXPECT_EQ(pass.slot(texture), slot);
        pass.release(second);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
    }

    TEST_F(MWRenderGpuSceneVk, stages_compressed_gui_pixels_exactly)
    {
        Device& value = shared();

        for (const auto [format, size, bytes] : {
                 std::tuple<GLenum, int, std::size_t>{ GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 64, 2048 },
                 { GL_COMPRESSED_RGBA_BPTC_UNORM, 4, 16 },
                 { GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, 4, 16 },
                 { GL_COMPRESSED_RGBA_BPTC_UNORM, 5, 64 },
                 { GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM, 7, 64 } })
        {
            SCOPED_TRACE(format);
            SCOPED_TRACE(size);
            GuardedBytes pixels(bytes);
            ASSERT_NE(pixels.data(), nullptr);
            for (std::size_t i = 0; i < bytes; ++i)
                pixels.data()[i] = static_cast<unsigned char>(i * 7);
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->setImage(size, size, 1, format, format,
                GL_UNSIGNED_BYTE, pixels.data(), osg::Image::NO_DELETE);

            Clockwork::GuiPass pass(sceneDevice(value));
            osg::ref_ptr<osg::Texture2D> texture = makeGuiTexture(image);
            const std::array<MyGUIPlatform::GuiVertex, 6> quad = guiQuad();

            Clockwork::GuiFrame frame;
            // A read past the texels faults on the guard page.
            pass.collect(guiBatch(texture, quad), frame);
            ASSERT_EQ(frame.mUploads.size(), 1u);
            const osg::Image& staged = *frame.mUploads[0].mImage;
            EXPECT_EQ(staged.s(), size);
            EXPECT_EQ(staged.t(), size);
            EXPECT_EQ(staged.getPixelFormat(), format);
            EXPECT_TRUE(std::equal(pixels.data(), pixels.data() + bytes, staged.data()));

            value.mRing->begin(0);
            pass.prepare(frame);
            pass.release(frame);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
        }
    }

    TEST_F(MWRenderGpuSceneVk, updates_a_gui_texture_in_place)
    {
        Device& value = shared();

        Clockwork::GuiPass pass(sceneDevice(value));
        osg::ref_ptr<osg::Image> image = makeImage();
        osg::ref_ptr<osg::Texture2D> texture = makeGuiTexture(image);
        const std::array<MyGUIPlatform::GuiVertex, 6> quad = guiQuad();

        Clockwork::GuiFrame frame;
        pass.collect(guiBatch(texture, quad), frame);
        value.mRing->begin(0);
        pass.prepare(frame);
        const std::uint32_t slot = pass.slot(texture);
        pass.release(frame);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        std::memset(image->data(), 0x20, std::size_t{ 4 } * 4 * 4);
        image->dirty();
        Clockwork::GuiFrame second;
        pass.collect(guiBatch(texture, quad), second);
        ASSERT_EQ(second.mUploads.size(), 1u);
        // Same extent and format: no second image.
        EXPECT_FALSE(second.mUploads[0].mReplace);

        value.mRing->begin(1);
        pass.prepare(second);
        EXPECT_EQ(pass.slot(texture), slot);
        pass.release(second);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        // A different extent asks for another image.
        texture->setImage(makePixels(2, 2, GL_RGBA, std::vector<unsigned char>(16, 0x40)));
        Clockwork::GuiFrame third;
        pass.collect(guiBatch(texture, quad), third);
        ASSERT_EQ(third.mUploads.size(), 1u);
        EXPECT_TRUE(third.mUploads[0].mReplace);

        value.mRing->begin(0);
        pass.prepare(third);
        EXPECT_NE(pass.slot(texture), slot);
        pass.release(third);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
    }

    TEST_F(MWRenderGpuSceneVk, resolves_a_gui_texture_without_an_image)
    {
        Device& value = shared();

        Clockwork::GuiPass pass(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> target = new osg::Texture2D;
        target->setName("preview");
        osg::ref_ptr<osg::Texture2D> absent = new osg::Texture2D;
        absent->setName("missing");
        const std::array<MyGUIPlatform::GuiVertex, 6> quad = guiQuad();

        Clockwork::GuiFrame frame;
        std::vector<MyGUIPlatform::GuiBatch> batches = guiBatch(target, quad);
        batches.push_back({ absent, quad.data(), quad.size(), MyGUIPlatform::GuiBlend::Over });
        pass.collect(batches, frame);
        EXPECT_TRUE(frame.mUploads.empty());

        value.mRing->begin(0);
        pass.prepare(frame);
        const std::uint32_t placeholder = pass.slot(absent);
        EXPECT_EQ(pass.slot(target), placeholder);
        const Vulkan::ImageHandle lent = value.mImages->renderTarget(4, 4, {});
        pass.registerTarget(target, lent);
        EXPECT_EQ(pass.slot(target), lent.mSlot);
        EXPECT_EQ(pass.slot(absent), placeholder);
        pass.release(frame);
        // The write must flush while the view lives.
        value.mSet->update();
        value.mImages->release(lent, value.mRing->submitted() + 1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
    }

    TEST_F(MWRenderGpuSceneVk, retires_a_gui_texture_after_the_timeline)
    {
        Device& value = shared();

        Clockwork::GuiPass pass(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> texture = makeGuiTexture(makeImage());
        const osg::Texture2D* const key = texture;
        const std::array<MyGUIPlatform::GuiVertex, 6> quad = guiQuad();

        Clockwork::GuiFrame frame;
        pass.collect(guiBatch(texture, quad), frame);
        value.mRing->begin(0);
        pass.prepare(frame);
        const std::uint32_t slot = pass.slot(texture);
        pass.release(frame);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        texture = nullptr;
        Clockwork::GuiFrame second;
        pass.collect({}, second);
        ASSERT_EQ(second.mRetired.size(), 1u);
        EXPECT_EQ(second.mRetired[0], key);

        value.mRing->begin(1);
        pass.prepare(second);
        // The slot waits for its frame's value.
        EXPECT_NE(value.mSet->acquire(), slot);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        bool reused = false;
        for (int attempt = 0; attempt < 64 && !reused; ++attempt)
            reused = value.mSet->acquire() == slot;
        EXPECT_TRUE(reused);
    }

    constexpr std::uint32_t sGuiSize = 8;

    /// Two triangles in MyGUI's clip space.
    std::array<MyGUIPlatform::GuiVertex, 6> guiQuadVertices(float left, float top, float right, float bottom, float u0,
        float v0, float u1, float v1, const std::array<std::uint8_t, 4>& colour)
    {
        const auto corner = [&](float x, float y, float u, float v) {
            MyGUIPlatform::GuiVertex vertex{};
            vertex.mPosition[0] = x;
            vertex.mPosition[1] = y;
            vertex.mUv[0] = u;
            vertex.mUv[1] = v;
            std::copy(colour.begin(), colour.end(), vertex.mColour);
            return vertex;
        };
        return { corner(left, top, u0, v0), corner(right, top, u1, v0), corner(left, bottom, u0, v1),
            corner(left, bottom, u0, v1), corner(right, top, u1, v0), corner(right, bottom, u1, v1) };
    }

    /// Clears the target, draws the batches, reads back.
    std::vector<std::byte> renderGui(Device& value, Clockwork::GuiPass& pass,
        std::span<const MyGUIPlatform::GuiBatch> batches, const std::array<float, 4>& clear, std::size_t slot = 0,
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, bool linear = true, float gamma = 1.f, float contrast = 1.f)
    {
        Clockwork::GuiFrame frame;
        pass.collect(batches, frame);

        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = sGuiSize;
        options.mHeight = sGuiSize;
        options.mSamples = samples;
        if (samples != VK_SAMPLE_COUNT_1_BIT && linear)
            options.mSampleFormat = VK_FORMAT_R8G8B8A8_SRGB;
        const Vulkan::ImageHandle target = Vulkan::createTarget(*value.mDevice, options, "gui test");

        value.mRing->begin(slot);
        pass.prepare(frame);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, target.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue colour{};
        std::copy(clear.begin(), clear.end(), colour.float32);
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(commands, target.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &range);
        imageBarrier(
            commands, target.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        Clockwork::GuiTarget where;
        where.mView = target.mView;
        where.mFormat = options.mFormat;
        where.mSize = { sGuiSize, sGuiSize };
        where.mSamples = samples;
        where.mGamma = gamma;
        where.mContrast = contrast;
        pass.draw(frame, guiShaders(), where);

        imageBarrier(commands, target.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        Vulkan::ImageHandle resolved;
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (samples != VK_SAMPLE_COUNT_1_BIT)
        {
            options.mSamples = VK_SAMPLE_COUNT_1_BIT;
            options.mSampleFormat = VK_FORMAT_UNDEFINED;
            resolved = Vulkan::createTarget(*value.mDevice, options, "GUI resolve test");
            Shader::ShaderManager& shaders = guiShaders();
            Shader::SpirvProgram program;
            const auto vertex = shaders.getUnifiedSource("clockwork/present.vert", {}, osg::Shader::VERTEX);
            const auto fragment = shaders.getUnifiedSource(
                "clockwork/guiresolve.frag", { { "guiLinearResolve", linear ? "1" : "0" } }, osg::Shader::FRAGMENT);
            if (!vertex || !fragment)
                throw std::runtime_error("Missing GUI resolve shader");
            const Shader::SpirvTarget targetVersion = sceneDevice(value).mTarget;
            program.mVertex
                = *shaders.compileSpirv(Shader::SpirvStage::Vertex, targetVersion, *vertex, "clockwork/present.vert");
            program.mFragment = *shaders.compileSpirv(
                Shader::SpirvStage::Fragment, targetVersion, *fragment, "clockwork/guiresolve.frag");
            Clockwork::PipelineKey key;
            key.mColourFormat = options.mFormat;
            key.mDepthTest = false;
            key.mDepthWrite = false;
            key.mCullMode = VK_CULL_MODE_NONE;
            key.mPostPass = true;
            pipeline = Clockwork::buildPipeline(*value.mDevice, *value.mLayouts, *value.mCache, key, program);
            imageBarrier(
                commands, resolved.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            VkRenderingAttachmentInfo attachment{};
            attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            attachment.imageView = resolved.mView;
            attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo rendering{};
            rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            rendering.renderArea = { { 0, 0 }, { sGuiSize, sGuiSize } };
            rendering.layerCount = 1;
            rendering.colorAttachmentCount = 1;
            rendering.pColorAttachments = &attachment;
            value.mDevice->commands().beginRendering(commands, &rendering);
            const VkViewport viewport{ 0, 0, sGuiSize, sGuiSize, 0, 1 };
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            const VkDescriptorImageInfo image{ value.mImages->sampler({}), target.mSampleView,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstBinding = Vulkan::Bindings::sPassLastShader;
            write.descriptorCount = 1;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &image;
            if (value.mLayouts->pushed())
                value.mLayouts->push(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, 2, 1, &write);
            else
            {
                const VkDescriptorSet set = value.mLayouts->pooledSet(*value.mRing);
                write.dstSet = set;
                vkUpdateDescriptorSets(value.mDevice->handle(), 1, &write, 0, nullptr);
                vkCmdBindDescriptorSets(
                    commands, VK_PIPELINE_BIND_POINT_GRAPHICS, value.mLayouts->pipeline(), 2, 1, &set, 0, nullptr);
            }
            vkCmdDraw(commands, 3, 1, 0, 0);
            value.mDevice->commands().endRendering(commands);
            imageBarrier(commands, resolved.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        pass.release(frame);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        std::vector<std::byte> pixels = readLevel(value, (slot + 1) % Vulkan::sFramesInFlight,
            samples == VK_SAMPLE_COUNT_1_BIT ? target : resolved, 0, sGuiSize * sGuiSize * 4);
        if (pipeline != VK_NULL_HANDLE)
            vkDestroyPipeline(value.mDevice->handle(), pipeline, nullptr);
        Vulkan::destroyTarget(*value.mDevice, resolved);
        Vulkan::destroyTarget(*value.mDevice, target);
        return pixels;
    }

    std::array<int, 4> guiPixel(const std::vector<std::byte>& pixels, std::size_t column, std::size_t row)
    {
        const std::size_t base = (row * sGuiSize + column) * 4;
        return { std::to_integer<int>(pixels[base]), std::to_integer<int>(pixels[base + 1]),
            std::to_integer<int>(pixels[base + 2]), std::to_integer<int>(pixels[base + 3]) };
    }

    osg::ref_ptr<osg::Texture2D> makeNearestTexture(const osg::ref_ptr<osg::Image>& image)
    {
        osg::ref_ptr<osg::Texture2D> texture = makeGuiTexture(image);
        texture->setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST);
        texture->setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST);
        return texture;
    }

    TEST_F(MWRenderGpuSceneVk, prepares_present_without_scene)
    {
        Shader::ShaderManager shaders;
        shaders.setShaderPath(std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "shaders");
        shaders.setSpirvCache(std::filesystem::temp_directory_path() / "openmw-test-cache");
        for (const char* linear : { "0", "1" })
        {
            const Shader::ShaderManager::DefineMap defines{ { "disableNormals", "1" }, { "glslVersion", "450" },
                { "guiLinearResolve", linear }, { "giView", "0" } };
            for (const auto target : { Shader::SpirvTarget::Vulkan12, Shader::SpirvTarget::Vulkan14 })
                for (const char* name :
                    { "clockwork/present.vert", "clockwork/present.frag", "clockwork/guiresolve.frag" })
                {
                    SCOPED_TRACE(name);
                    const bool vertex = std::string_view(name).ends_with(".vert");
                    const auto source
                        = shaders.getUnifiedSource(name, defines, vertex ? osg::Shader::VERTEX : osg::Shader::FRAGMENT);
                    ASSERT_TRUE(source);
                    EXPECT_TRUE(shaders.compileSpirv(
                        vertex ? Shader::SpirvStage::Vertex : Shader::SpirvStage::Fragment, target, *source, name));
                }
        }
    }

    TEST_F(MWRenderGpuSceneVk, displays_gi_radiance)
    {
        Device& value = shared();
        Vulkan::TargetOptions options;
        options.mWidth = sGuiSize;
        options.mHeight = sGuiSize;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        const auto output = Vulkan::createTarget(*value.mDevice, options, "GI display");
        options.mWidth = 1;
        options.mHeight = 1;
        options.mFormat = VK_FORMAT_R32G32B32A32_UINT;
        options.mUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        const auto source = Vulkan::createTarget(*value.mDevice, options, "GI source");
        VkSampler sampler = VK_NULL_HANDLE;
        VkSamplerCreateInfo samplerInfo{};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        Vulkan::check(vkCreateSampler(value.mDevice->handle(), &samplerInfo, nullptr, &sampler), "vkCreateSampler");
        Vulkan::BufferHandle params;
        Vulkan::requireBuffer(*value.mDevice,
            { .mBytes = 16, .mUsage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, .mHost = Vulkan::HostAccess::Write },
            "GI display values", params);
        const std::array<float, 4> settings{ 4.f, 0.2f, 0.f, 0.f };
        std::memcpy(params.mMapped, settings.data(), sizeof(settings));
        unsigned int frame = 0;
        for (const char* mode : { "1", "2" })
        {
            SCOPED_TRACE(mode);
            const auto program = guiShaders().compileFixedProgram("clockwork/present.vert", "clockwork/present.frag",
                sceneDevice(value).mTarget, { { "disableNormals", "1" }, { "giView", mode } });
            ASSERT_TRUE(program);
            Clockwork::PipelineKey key;
            key.mColourFormat = output.mFormat;
            key.mDepthTest = false;
            key.mDepthWrite = false;
            key.mCullMode = VK_CULL_MODE_NONE;
            key.mPostPass = true;
            const auto pipeline
                = Clockwork::buildPipeline(*value.mDevice, *value.mLayouts, *value.mCache, key, *program);
            ASSERT_NE(pipeline, VK_NULL_HANDLE);
            for (const bool lit : { true, false })
            {
                value.mRing->begin(frame++ % Vulkan::sFramesInFlight);
                const auto commands = value.mRing->commands();
                imageBarrier(commands, source.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                // Half-float RGB: one, one-half, one-quarter. Metadata stays bright.
                VkClearColorValue clear{};
                clear.uint32[0] = lit ? 0x38003c00u : 0u;
                clear.uint32[1] = lit ? 0x3c003400u : 0x3c000000u;
                clear.uint32[2] = 0xffffffffu;
                clear.uint32[3] = 0xffffffffu;
                const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                vkCmdClearColorImage(commands, source.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
                imageBarrier(commands, source.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                imageBarrier(
                    commands, output.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                const auto attachment = Vulkan::colourAttachment(output.mView, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
                const auto rendering = Vulkan::renderingInfo({ sGuiSize, sGuiSize }, &attachment, 1);
                value.mDevice->commands().beginRendering(commands, &rendering);
                Vulkan::setViewport(commands, { sGuiSize, sGuiSize });
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                const VkDescriptorImageInfo image{ sampler, source.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                const VkDescriptorBufferInfo buffer{ params.mBuffer, 0, 16 };
                std::array writes{ Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassLastShader, &image),
                    Vulkan::bufferWrite(
                        VK_NULL_HANDLE, Vulkan::Bindings::sBlockFragment, &buffer, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) };
                value.mLayouts->bindPass(*value.mRing, commands, VK_PIPELINE_BIND_POINT_GRAPHICS, writes);
                vkCmdDraw(commands, 3, 1, 0, 0);
                value.mDevice->commands().endRendering(commands);
                imageBarrier(commands, output.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                value.mRing->submit({}, {});
                value.mDevice->waitIdle();
                const auto pixels
                    = readLevel(value, frame++ % Vulkan::sFramesInFlight, output, 0, sGuiSize * sGuiSize * 4);
                const auto pixel = guiPixel(pixels, 0, 0);
                const std::array expected = lit ? std::array{ 186, 155, 123, 255 } : std::array{ 0, 0, 0, 255 };
                for (std::size_t channel = 0; channel < expected.size(); ++channel)
                    EXPECT_NEAR(pixel[channel], expected[channel], 1);
            }
            vkDestroyPipeline(value.mDevice->handle(), pipeline, nullptr);
        }
        Vulkan::destroyBuffer(value.mDevice->allocator(), params);
        vkDestroySampler(value.mDevice->handle(), sampler, nullptr);
        Vulkan::destroyTarget(*value.mDevice, source);
        Vulkan::destroyTarget(*value.mDevice, output);
    }

    TEST_F(MWRenderGpuSceneVk, resolves_gui_sample_coverage)
    {
        Device& value = shared();
        if ((value.mDevice->caps().mSampleCounts & VK_SAMPLE_COUNT_4_BIT) == 0)
            GTEST_SKIP() << "Four samples unsupported";
        Clockwork::GuiPass pass(sceneDevice(value));
        for (const bool linear : { false, true })
            for (const std::uint8_t alpha : { std::uint8_t{ 255 }, std::uint8_t{ 128 } })
            {
                SCOPED_TRACE(linear);
                SCOPED_TRACE(static_cast<int>(alpha));
                osg::ref_ptr<osg::Texture2D> texture
                    = makeNearestTexture(makePixels(1, 1, GL_RGBA, { 193, 163, 111, alpha }));
                // The top edge splits the four sample positions equally.
                const auto quad = guiQuadVertices(-1.f, 0.375f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });
                const auto pixels = renderGui(value, pass, guiBatch(texture, quad),
                    { 14.f / 255.f, 14.f / 255.f, 15.f / 255.f, 1.f }, 0, VK_SAMPLE_COUNT_4_BIT, linear);
                const std::array<int, 3> inside
                    = alpha == 255 ? std::array{ 193, 163, 111 } : std::array{ 104, 89, 63 };
                std::array<int, 3> edge = alpha == 255 ? std::array{ 104, 89, 63 } : std::array{ 59, 52, 39 };
                if (linear)
                    edge = alpha == 255 ? std::array{ 142, 119, 81 } : std::array{ 75, 64, 46 };
                for (std::size_t channel = 0; channel < 3; ++channel)
                {
                    EXPECT_NEAR(guiPixel(pixels, 4, 2)[channel], edge[channel], 1);
                    EXPECT_NEAR(guiPixel(pixels, 4, 4)[channel], inside[channel], 1);
                }
                EXPECT_EQ(guiPixel(pixels, 4, 1), (std::array{ 14, 14, 15, 255 }));
            }
    }

    TEST_F(MWRenderGpuSceneVk, preserves_gui_resolve_channels)
    {
        Device& value = shared();
        if ((value.mDevice->caps().mSampleCounts & VK_SAMPLE_COUNT_4_BIT) == 0)
            GTEST_SKIP() << "Four samples unsupported";
        Clockwork::GuiPass pass(sceneDevice(value));
        const auto quad = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });
        for (int offset = 0; offset < 4; ++offset)
        {
            std::vector<unsigned char> bytes;
            for (int pixel = 0; pixel < 64; ++pixel)
            {
                const auto level = static_cast<unsigned char>(4 * pixel + offset);
                bytes.insert(bytes.end(), { level, level, level, 255 });
            }
            osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(makePixels(8, 8, GL_RGBA, bytes));
            const auto single = renderGui(value, pass, guiBatch(texture, quad), { 0, 0, 0, 1 });
            for (const bool linear : { false, true })
            {
                const auto resolved
                    = renderGui(value, pass, guiBatch(texture, quad), { 0, 0, 0, 1 }, 0, VK_SAMPLE_COUNT_4_BIT, linear);
                EXPECT_EQ(single, resolved) << "offset " << offset << ", linear " << linear;
            }
        }
    }

    TEST_F(MWRenderGpuSceneVk, draws_a_gui_quad_in_the_right_orientation)
    {
        Device& value = shared();

        // Rows run down the image: red, green, then blue, white.
        const std::vector<unsigned char> texels{ 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255 };
        osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(makePixels(2, 2, GL_RGBA, texels));
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });

        Clockwork::GuiPass pass(sceneDevice(value));
        const std::vector<std::byte> pixels = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f });
        ASSERT_EQ(pixels.size(), sGuiSize * sGuiSize * 4);
        EXPECT_EQ(guiPixel(pixels, 1, 1), (std::array<int, 4>{ 255, 0, 0, 255 }));
        EXPECT_EQ(guiPixel(pixels, 6, 1), (std::array<int, 4>{ 0, 255, 0, 255 }));
        EXPECT_EQ(guiPixel(pixels, 1, 6), (std::array<int, 4>{ 0, 0, 255, 255 }));
        EXPECT_EQ(guiPixel(pixels, 6, 6), (std::array<int, 4>{ 255, 255, 255, 255 }));
    }

    TEST_F(MWRenderGpuSceneVk, modulates_a_gui_quad_by_its_vertex_colour)
    {
        Device& value = shared();

        osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 128, 64, 32, 255 });

        Clockwork::GuiPass pass(sceneDevice(value));
        const std::vector<std::byte> pixels = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f });
        EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 128, 64, 32, 255 }));
    }

    TEST_F(MWRenderGpuSceneVk, loading_copy_keeps_its_display_encoding)
    {
        Device& value = shared();
        Clockwork::GuiPass pass(sceneDevice(value));
        Clockwork::ViewTargets targets(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        const auto& target = targets.acquire(*texture, sGuiSize, sGuiSize, VK_FORMAT_R8G8B8A8_UNORM,
            VK_FORMAT_UNDEFINED, true);
        value.mRing->begin(0);
        imageBarrier(value.mRing->commands(), target.mColour.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue colour{ { 64.f / 255.f, 96.f / 255.f, 128.f / 255.f, 1.f } };
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(value.mRing->commands(), target.mColour.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &range);
        imageBarrier(value.mRing->commands(), target.mColour.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mRing->waitAll();
        const auto quad = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });
        pass.registerTarget(texture, target.mColour, true);
        const auto encoded = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f }, 0,
            VK_SAMPLE_COUNT_1_BIT, true, 2.2f, 1.25f);
        EXPECT_EQ(guiPixel(encoded, 4, 4), (std::array<int, 4>{ 64, 96, 128, 255 }));
        // Control: ordinary scene targets still receive the selected display transform.
        pass.registerTarget(texture, target.mColour);
        const auto ordinary = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f }, 0,
            VK_SAMPLE_COUNT_1_BIT, true, 2.2f, 1.25f);
        EXPECT_NE(guiPixel(ordinary, 4, 4), guiPixel(encoded, 4, 4));
        pass.forgetTarget(texture);
        EXPECT_FALSE(pass.targetIsDisplayEncoded(texture));
    }

    TEST_F(MWRenderGpuSceneVk, draws_gui_quads_at_both_opengl_depth_bounds)
    {
        Device& value = shared();

        osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 }));
        Clockwork::GuiPass pass(sceneDevice(value));
        std::size_t slot = 0;
        // BookPage writes -1 without reverse-z; MyGUI widgets write 1.
        for (const float depth : { -1.f, 1.f })
        {
            std::array<MyGUIPlatform::GuiVertex, 6> quad
                = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });
            for (MyGUIPlatform::GuiVertex& vertex : quad)
                vertex.mPosition[2] = depth;
            const std::vector<std::byte> pixels
                = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f }, slot);
            slot = (slot + 1) % Vulkan::sFramesInFlight;
            EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 255, 255, 255, 255 })) << "depth " << depth;
        }
    }

    TEST_F(MWRenderGpuSceneVk, blends_a_gui_quad_over_the_background)
    {
        Device& value = shared();

        osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(makePixels(1, 1, GL_RGBA, { 128, 128, 128, 128 }));
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });
        constexpr std::array<float, 4> background{ 0.25f, 0.25f, 0.25f, 1.f };

        Clockwork::GuiPass pass(sceneDevice(value));
        ASSERT_TRUE(pass.preparePipelines(guiShaders(), VK_FORMAT_R8G8B8A8_UNORM));
        const auto builds = value.mCache->stats().mCreated;
        for (const auto& [blend, expected] :
            { std::pair(MyGUIPlatform::GuiBlend::Over, 96), std::pair(MyGUIPlatform::GuiBlend::Additive, 128),
                std::pair(MyGUIPlatform::GuiBlend::Premultiplied, 159) })
        {
            std::vector<MyGUIPlatform::GuiBatch> batches;
            batches.push_back({ texture, quad.data(), quad.size(), blend });
            const std::vector<std::byte> pixels = renderGui(value, pass, batches, background);
            const std::array<int, 4> read = guiPixel(pixels, 4, 4);
            EXPECT_NEAR(read[0], expected, 1) << "blend " << static_cast<int>(blend);
        }
        EXPECT_EQ(value.mCache->stats().mCreated, builds);
    }

    TEST_F(MWRenderGpuSceneVk, samples_a_luminance_alpha_gui_texture)
    {
        Device& value = shared();

        osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(makePixels(1, 1, GL_LUMINANCE_ALPHA, { 64, 128 }));
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });

        Clockwork::GuiPass pass(sceneDevice(value));
        const std::vector<std::byte> pixels = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 0.f });
        const std::array<int, 4> read = guiPixel(pixels, 4, 4);
        // The luminance lands in all three channels.
        EXPECT_NEAR(read[0], 32, 1);
        EXPECT_NEAR(read[1], 32, 1);
        EXPECT_NEAR(read[2], 32, 1);
        EXPECT_NEAR(read[3], 64, 1);
    }

    TEST_F(MWRenderGpuSceneVk, samples_a_gui_texel_updated_in_place)
    {
        Device& value = shared();

        osg::ref_ptr<osg::Image> image = makePixels(1, 1, GL_RGBA, { 255, 255, 255, 255 });
        osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(image);
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });

        Clockwork::GuiPass pass(sceneDevice(value));
        std::vector<std::byte> pixels = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f });
        EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 255, 255, 255, 255 }));
        const std::uint32_t slot = pass.slot(texture);

        std::fill_n(image->data(), 3, static_cast<unsigned char>(64));
        image->dirty();
        pixels = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f }, 1);
        EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 64, 64, 64, 255 }));
        // The image kept its slot, so it kept its handle.
        EXPECT_EQ(pass.slot(texture), slot);
    }

    TEST_F(MWRenderGpuSceneVk, samples_a_swapped_gui_video_frame_in_place)
    {
        Device& value = shared();

        // The video player swaps two images of one size.
        osg::ref_ptr<osg::Image> first = makePixels(1, 1, GL_RGBA, { 255, 0, 0, 255 });
        osg::ref_ptr<osg::Image> second = makePixels(1, 1, GL_RGBA, { 0, 0, 255, 255 });
        osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(first);
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });

        Clockwork::GuiPass pass(sceneDevice(value));
        std::vector<std::byte> pixels = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f });
        EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 255, 0, 0, 255 }));
        const std::uint32_t slot = pass.slot(texture);

        texture->setImage(second);
        pixels = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f }, 1);
        EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 0, 0, 255, 255 }));
        // Replacing the Vulkan image would have taken another slot.
        EXPECT_EQ(pass.slot(texture), slot);
    }

    /// A block near solid green.
    std::vector<unsigned char> greenBlock(unsigned int format)
    {
        if (format == GL_COMPRESSED_RGBA_BPTC_UNORM || format == GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM)
            return { 0x40, 0x00, 0xe0, 0xff, 0x07, 0x00, 0xfe, 0xff, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
        std::vector<unsigned char> colour{ 0xe0, 0x07, 0xe0, 0x07, 0, 0, 0, 0 };
        if (format == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT)
        {
            std::vector<unsigned char> block(8, 0xff);
            block.insert(block.end(), colour.begin(), colour.end());
            return block;
        }
        if (format == GL_COMPRESSED_RGBA_S3TC_DXT5_EXT)
        {
            std::vector<unsigned char> block{ 0xff, 0xff, 0, 0, 0, 0, 0, 0 };
            block.insert(block.end(), colour.begin(), colour.end());
            return block;
        }
        return colour;
    }

    TEST_F(MWRenderGpuSceneVk, samples_every_gui_texture_format)
    {
        Device& value = shared();

        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });
        Clockwork::GuiPass pass(sceneDevice(value));
        std::size_t slot = 0;
        // Green, because 565 holds it exactly.
        for (const auto& [format, pixel] : { std::pair(GL_RGBA, std::vector<unsigned char>{ 0, 255, 0, 255 }),
                 std::pair(GL_RGB, std::vector<unsigned char>{ 0, 255, 0 }),
                 std::pair(GL_LUMINANCE, std::vector<unsigned char>{ 255 }) })
        {
            osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(makePixels(1, 1, format, pixel));
            const std::vector<std::byte> pixels
                = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f }, slot);
            slot = (slot + 1) % Vulkan::sFramesInFlight;
            const std::array<int, 4> read = guiPixel(pixels, 4, 4);
            EXPECT_EQ(read[1], 255) << "format " << format;
            EXPECT_EQ(read[0], format == GL_LUMINANCE ? 255 : 0) << "format " << format;
            EXPECT_EQ(read[3], 255) << "format " << format;
        }

        for (const unsigned int format : { GL_COMPRESSED_RGB_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT,
                 GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, GL_COMPRESSED_RGBA_BPTC_UNORM, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM })
        {
            const VkFormat wanted = format == GL_COMPRESSED_RGB_S3TC_DXT1_EXT ? VK_FORMAT_BC1_RGB_UNORM_BLOCK
                : format == GL_COMPRESSED_RGBA_S3TC_DXT3_EXT                  ? VK_FORMAT_BC2_UNORM_BLOCK
                : format == GL_COMPRESSED_RGBA_S3TC_DXT5_EXT                  ? VK_FORMAT_BC3_UNORM_BLOCK
                                                                              : VK_FORMAT_BC7_UNORM_BLOCK;
            VkFormatProperties properties{};
            vkGetPhysicalDeviceFormatProperties(value.mDevice->physical(), wanted, &properties);
            if ((properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0)
                continue;

            osg::ref_ptr<osg::Image> image = new osg::Image;
            const std::vector<unsigned char> block = greenBlock(format);
            unsigned char* const bytes = new unsigned char[block.size()];
            std::copy(block.begin(), block.end(), bytes);
            image->setImage(4, 4, 1, format, format, GL_UNSIGNED_BYTE, bytes, osg::Image::USE_NEW_DELETE);
            osg::ref_ptr<osg::Texture2D> texture = makeNearestTexture(image);
            const std::vector<std::byte> pixels
                = renderGui(value, pass, guiBatch(texture, quad), { 0.f, 0.f, 0.f, 1.f }, slot);
            slot = (slot + 1) % Vulkan::sFramesInFlight;
            const std::array<int, 4> read = guiPixel(pixels, 4, 4);
            const bool bc7 = format == GL_COMPRESSED_RGBA_BPTC_UNORM || format == GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM;
            EXPECT_EQ(read[0], bc7 ? 1 : 0) << "format " << format;
            EXPECT_EQ(read[1], 255) << "format " << format;
            EXPECT_EQ(read[2], bc7 ? 1 : 0) << "format " << format;
            EXPECT_EQ(read[3], 255) << "format " << format;
        }
    }

    TEST_F(MWRenderGpuSceneVk, draws_the_gui_placeholder_on_its_first_frame)
    {
        Device& value = shared();

        osg::ref_ptr<osg::Texture2D> absent = new osg::Texture2D;
        absent->setName("absent");
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });

        Clockwork::GuiPass pass(sceneDevice(value));
        const std::vector<std::byte> pixels = renderGui(value, pass, guiBatch(absent, quad), { 0.2f, 0.2f, 0.2f, 1.f });
        // The transparent placeholder leaves the background.
        EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 51, 51, 51, 255 }));
        // Its staged upload recorded outside the pass.
    }

    TEST_F(MWRenderGpuSceneVk, draws_an_opaque_view_target_over_the_background)
    {
        Device& value = shared();

        // A frozen frame with alpha below one.
        Clockwork::ViewTargets targets(sceneDevice(value));
        osg::ref_ptr<osg::Texture2D> frozen = new osg::Texture2D;
        const Clockwork::ViewTarget& target
            = targets.acquire(*frozen, 2, 2, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED, true);
        value.mRing->begin(0);
        const VkCommandBuffer commands = value.mRing->commands();
        imageBarrier(commands, target.mColour.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue colour{ { 0.5f, 0.25f, 0.125f, 0.25f } };
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(commands, target.mColour.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &colour, 1, &range);
        imageBarrier(commands, target.mColour.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();

        Clockwork::GuiPass pass(sceneDevice(value));
        pass.registerTarget(frozen.get(), target.mColour);
        const std::array<MyGUIPlatform::GuiVertex, 6> quad
            = guiQuadVertices(-1.f, 1.f, 1.f, -1.f, 0.f, 0.f, 1.f, 1.f, { 255, 255, 255, 255 });
        const std::vector<std::byte> pixels = renderGui(value, pass, guiBatch(frozen, quad), { 0.f, 0.f, 1.f, 1.f }, 1);
        // The frozen colour replaces the blue clear colour.
        EXPECT_EQ(guiPixel(pixels, 4, 4), (std::array<int, 4>{ 128, 64, 32, 255 }));
    }

    TEST_F(MWRenderGpuSceneVk, tears_the_gui_cache_down_with_a_release_pending)
    {
        Device& value = shared();

        const std::array<MyGUIPlatform::GuiVertex, 6> quad = guiQuad();
        osg::ref_ptr<osg::Texture2D> texture = makeGuiTexture(makeImage());
        {
            Clockwork::GuiPass pass(sceneDevice(value));
            Clockwork::GuiFrame frame;
            pass.collect(guiBatch(texture, quad), frame);
            value.mRing->begin(0);
            pass.prepare(frame);
            pass.slot(texture);
            pass.release(frame);
            value.mRing->submit({}, {});
        }
        // The retire closures hold values, not the cache.
        value.mDevice->waitIdle();
        value.mRing->begin(1);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
    }
}
