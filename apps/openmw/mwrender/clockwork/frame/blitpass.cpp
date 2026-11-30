#include "blitpass.hpp"

#include "framedriver.hpp"
#include "guipass.hpp"
#include "pipelinetable.hpp"
#include "preparation.hpp"
#include "viewtargets.hpp"

#include <components/debug/debuglog.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>

#include <osg/Image>
#include <osg/Texture2D>

#include <algorithm>
#include <cstring>
#include <optional>
#include <string>

namespace MWRender::Clockwork
{
    namespace
    {
        /// What blit.vert and blit.frag read.
        struct BlitParams
        {
            osg::Vec4f mSource;
            osg::Vec4f mMask;
            std::uint32_t mImage = 0;
            std::uint32_t mMaskImage = 0;
            std::uint32_t mMasked = 0;
        };
        static_assert(sizeof(BlitParams) <= Vulkan::sPushBlockBytes);

        VkImageMemoryBarrier2 colourBarrier(VkImage image, VkImageLayout from, VkImageLayout to,
            VkPipelineStageFlags2 sourceStage, VkAccessFlags2 sourceAccess, VkPipelineStageFlags2 targetStage,
            VkAccessFlags2 targetAccess)
        {
            return Vulkan::imageBarrier(image, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }, from, to, sourceStage,
                sourceAccess, targetStage, targetAccess);
        }

        VkRect2D viewRect(const ViewDesc& view)
        {
            return { { view.mX, view.mY },
                { static_cast<std::uint32_t>(view.mWidth), static_cast<std::uint32_t>(view.mHeight) } };
        }
    }

    BlitPass::BlitPass(const SceneDevice& device)
        : mDevice(device)
    {
    }

    BlitPass::~BlitPass()
    {
        mDevice.mDevice->waitIdle();
        for (Pending& pending : mPending)
            Vulkan::destroyBuffer(mDevice.mDevice->allocator(), pending);
        if (mPipeline != VK_NULL_HANDLE)
            vkDestroyPipeline(mDevice.mDevice->handle(), mPipeline, nullptr);
    }

    bool readyBlits(const ViewDesc& view, const ViewTargets& targets, const GuiPass& gui)
    {
        const auto ready = [&](const osg::Texture2D* texture) {
            return texture == nullptr || targets.ready(texture) != nullptr
                || (!targets.pending(texture) && gui.hasImage(texture));
        };
        return std::all_of(view.mBlits.begin(), view.mBlits.end(),
            [&](const BlitDesc& blit) { return ready(blit.mSource.get()) && ready(blit.mMask.get()); });
    }

    bool BlitPass::draw(
        const ViewDesc& view, const ViewTarget& target, bool fresh, GuiPass& gui, Shader::ShaderManager& shaders)
    {
        const Vulkan::ImageHandle& colour = target.mColour;
        if (colour.mImage == VK_NULL_HANDLE || !buildProgram(shaders))
            return false;
        const VkPipeline bound = pipeline(colour.mFormat);
        if (bound == VK_NULL_HANDLE)
            return false;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkPipelineLayout layout = mDevice.mLayouts->pipeline();
        const VkRect2D rect = viewRect(view);

        // A kept target loads; a fresh one starts cleared.
        mDevice.mDevice->commands().barrier(commands,
            colourBarrier(colour.mImage, fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT));

        const VkRenderingAttachmentInfo attachment
            = Vulkan::colourAttachment(colour.mView, fresh ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD);
        const VkRenderingInfo rendering = Vulkan::renderingInfo({ colour.mWidth, colour.mHeight }, &attachment, 1);
        mDevice.mDevice->commands().beginRendering(commands, &rendering);

        // The camera's clear covers its viewport alone.
        if (!fresh && (view.mClearMask & GL_COLOR_BUFFER_BIT) != 0)
        {
            VkClearAttachment clear{};
            clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            for (int channel = 0; channel < 4; ++channel)
                clear.clearValue.color.float32[channel] = view.mClearColour[channel];
            const VkClearRect area{ rect, 0, 1 };
            vkCmdClearAttachments(commands, 1, &clear, 1, &area);
        }

        if (!view.mBlits.empty())
        {
            const VkViewport viewport{ static_cast<float>(rect.offset.x), static_cast<float>(rect.offset.y),
                static_cast<float>(rect.extent.width), static_cast<float>(rect.extent.height), 0, 1 };
            Vulkan::setViewport(commands, viewport, rect);
            mDevice.mSet->update();
            const VkDescriptorSet images = mDevice.mSet->handle();
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &images, 0, nullptr);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, bound);
            for (const BlitDesc& blit : view.mBlits)
            {
                BlitParams params;
                params.mSource = blit.mSourceRect;
                params.mMask = blit.mMaskRect;
                params.mImage = gui.slot(blit.mSource.get());
                params.mMasked = blit.mMask != nullptr ? 1 : 0;
                params.mMaskImage = blit.mMask != nullptr ? gui.slot(blit.mMask.get()) : 0;
                vkCmdPushConstants(commands, layout,
                    VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                    sizeof(params), &params);
                vkCmdDraw(commands, 6, 1, 0, 0);
            }
        }
        mDevice.mDevice->commands().endRendering(commands);

        mDevice.mDevice->commands().barrier(commands,
            colourBarrier(colour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
        return true;
    }

    void BlitPass::read(const ViewDesc& view, const ViewTarget& target, osg::Image& image)
    {
        const Vulkan::ImageHandle& colour = target.mColour;
        const VkRect2D rect = viewRect(view);
        Pending pending;
        pending.mImage = &image;
        pending.mWidth = rect.extent.width;
        pending.mHeight = rect.extent.height;

        Vulkan::requireBuffer(*mDevice.mDevice,
            { .mBytes = VkDeviceSize{ rect.extent.width } * rect.extent.height * 4,
                .mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .mHost = Vulkan::HostAccess::Random },
            "blit readback", pending);

        const VkCommandBuffer commands = mDevice.mRing->commands();
        mDevice.mDevice->commands().barrier(commands,
            colourBarrier(colour.mImage, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT));
        mDevice.mDevice->commands().copyImageToBuffer(commands, colour.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            pending.mBuffer,
            Vulkan::bufferImageCopy(0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { rect.offset.x, rect.offset.y, 0 },
                { rect.extent.width, rect.extent.height, 1 }));
        mDevice.mDevice->commands().barrier(commands,
            colourBarrier(colour.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT));
        mPending.push_back(std::move(pending));
    }

    void BlitPass::submitted(std::uint64_t value)
    {
        for (Pending& pending : mPending)
            if (pending.mValue == 0)
                pending.mValue = value;
    }

    void BlitPass::discard()
    {
        std::erase_if(mPending, [&](Pending& pending) {
            if (pending.mValue != 0)
                return false;
            Vulkan::destroyBuffer(mDevice.mDevice->allocator(), pending);
            return true;
        });
    }

    void BlitPass::poll(std::vector<ImageRead>& finished)
    {
        const std::uint64_t reached = mDevice.mRing->completed();
        for (auto it = mPending.begin(); it != mPending.end();)
        {
            if (it->mValue == 0 || it->mValue > reached)
            {
                ++it;
                continue;
            }
            ImageRead read;
            read.mImage = it->mImage;
            read.mWidth = it->mWidth;
            read.mHeight = it->mHeight;
            const std::size_t bytes = std::size_t{ it->mWidth } * it->mHeight * 4;
            read.mBytes.resize(bytes);
            std::memcpy(read.mBytes.data(), it->mMapped, bytes);
            finished.push_back(std::move(read));
            Vulkan::destroyBuffer(mDevice.mDevice->allocator(), *it);
            it = mPending.erase(it);
        }
    }

    bool BlitPass::preparePipelines(Shader::ShaderManager& shaders, VkFormat format)
    {
        return buildProgram(shaders) && pipeline(format) != VK_NULL_HANDLE;
    }

    bool BlitPass::buildProgram(Shader::ShaderManager& shaders)
    {
        if (mProgramTried)
        {
            if (mProgram == nullptr)
                CompileScope::require("blit program");
            return mProgram != nullptr;
        }
        CompileScope::require("blit program");
        mProgramTried = true;
        mProgram = shaders.compileFixedProgram("clockwork/blit.vert", "clockwork/blit.frag", mDevice.mTarget);
        if (mProgram == nullptr)
            Log(Debug::Error) << "The blit pass has no shaders";
        return mProgram != nullptr;
    }

    VkPipeline BlitPass::pipeline(VkFormat format)
    {
        if (mPipeline != VK_NULL_HANDLE)
            return mPipeline;
        CompileScope::require("blit pipeline");
        PipelineKey key;
        key.mColourFormat = format;
        key.mCullMode = VK_CULL_MODE_NONE;
        key.mDepthTest = false;
        key.mDepthWrite = false;
        // The vertex stage places the corners by index.
        key.mPostPass = true;
        mPipeline = buildPipeline(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, key, *mProgram);
        if (mPipeline != VK_NULL_HANDLE)
            mDevice.mDevice->setName(Vulkan::objectHandle(mPipeline), VK_OBJECT_TYPE_PIPELINE, "blit pipeline");
        return mPipeline;
    }
}
