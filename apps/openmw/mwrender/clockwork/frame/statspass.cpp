#include "statspass.hpp"

#include "pipelinetable.hpp"
#include "preparation.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

#include <components/debug/debuglog.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>

namespace MWRender::Clockwork
{
    namespace
    {
        /// What stats.vert and stats.frag read.
        struct StatsParams
        {
            float mLayers[2][4];
            /// Width, height, gamma, contrast.
            float mTarget[4];
            float mGlyph[4];
            std::uint32_t mAtlas = 0;
            std::uint32_t mNewest = 0;
            std::uint32_t mBlocks = 0;
            std::uint32_t mSamples = 0;
            VkDeviceAddress mRings = 0;
        };
        static_assert(sizeof(StatsParams) <= Vulkan::sPushBlockBytes);
    }

    StatsPass::StatsPass(const SceneDevice& device)
        : mDevice(device)
    {
    }

    StatsPass::~StatsPass()
    {
        const VmaAllocator allocator = mDevice.mDevice->allocator();
        for (Buffer& buffer : mBuffers)
            Vulkan::destroyBuffer(allocator, buffer);
        Vulkan::destroyBuffer(allocator, mRing);
        if (mAtlas.mImage != VK_NULL_HANDLE)
            mDevice.mImages->release(mAtlas, pending());
        if (mPipeline != VK_NULL_HANDLE)
            vkDestroyPipeline(mDevice.mDevice->handle(), mPipeline, nullptr);
    }

    std::span<std::uint32_t> StatsPass::rings()
    {
        if (mRing.mBuffer != VK_NULL_HANDLE)
            return mRingWords;
        // Coherent: samples land without a flush.
        const Vulkan::BufferOptions options{ .mBytes = Resource::StatsRings::sWords * sizeof(std::uint32_t),
            .mUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            .mHost = Vulkan::HostAccess::Write };
        const Vulkan::Device& device = *mDevice.mDevice;
        if (Vulkan::createBuffer(device, options, "stats rings", mRing) != VK_SUCCESS || mRing.mMapped == nullptr)
        {
            Vulkan::destroyBuffer(device.allocator(), mRing);
            Log(Debug::Error) << "No buffer for the stats timeline";
            return {};
        }
        mRingWords = std::span(static_cast<std::uint32_t*>(mRing.mMapped), Resource::StatsRings::sWords);
        std::fill(mRingWords.begin(), mRingWords.end(), 0u);
        mRingAddress = Vulkan::bufferAddress(device, mRing.mBuffer);
        return mRingWords;
    }

    void StatsPass::collect(const Resource::StatsGrid& grid, const Resource::StatsAtlas& atlas,
        std::uint64_t atlasVersion, const std::array<Resource::StatsProjection, 2>& layers, StatsFrame& frame)
    {
        if (!mCurrent.has_value() || grid.version() != mPublishedGrid || atlasVersion != mPublishedAtlas)
        {
            const std::size_t count = grid.quadCount();
            Buffer* buffer = nullptr;
            {
                const std::lock_guard<std::mutex> lock(mPoolMutex);
                if (mCurrent.has_value())
                    --mBuffers[*mCurrent].mUsers;
                mCurrent = takeBuffer(std::max<VkDeviceSize>(count * sizeof(Resource::StatsQuad), 256));
                buffer = &mBuffers[*mCurrent];
            }
            if (buffer->mMapped == nullptr)
            {
                mCurrent.reset();
                return;
            }
            // Cells step by the atlas's advance, in units.
            const float scale = layers[0].mScale;
            const float advance = scale > 0.f ? atlas.mAdvance / scale : 0.f;
            grid.writeQuads(std::span(static_cast<Resource::StatsQuad*>(buffer->mMapped), count), advance);
            vmaFlushAllocation(mDevice.mDevice->allocator(), buffer->mMemory, 0, VK_WHOLE_SIZE);
            mCurrentQuads = static_cast<std::uint32_t>(count);
            mPublishedGrid = grid.version();
            mPublishedAtlas = atlasVersion;
        }
        {
            const std::lock_guard<std::mutex> lock(mPoolMutex);
            Buffer& buffer = mBuffers[*mCurrent];
            ++buffer.mUsers;
            frame.mQuadBuffer = buffer.mBuffer;
        }
        frame.mBuffer = *mCurrent;
        frame.mQuads = mCurrentQuads;
        frame.mHeld = true;
        frame.mAtlas = atlas.mImage;
        frame.mAtlasVersion = atlasVersion;
        frame.mLayers = layers;
        frame.mGlyph = { static_cast<float>(atlas.mCellWidth), static_cast<float>(atlas.mCellHeight),
            static_cast<float>(atlas.mAscent), static_cast<float>(atlas.mPad) };
    }

    void StatsPass::close()
    {
        if (!mCurrent.has_value())
            return;
        const std::lock_guard<std::mutex> lock(mPoolMutex);
        --mBuffers[*mCurrent].mUsers;
        mCurrent.reset();
    }

    void StatsPass::prepare(const StatsFrame& frame)
    {
        if (!frame.mHeld || frame.mAtlas == nullptr || frame.mAtlasVersion == mAtlasVersion)
            return;
        if (mAtlas.mImage != VK_NULL_HANDLE)
            mDevice.mImages->release(std::exchange(mAtlas, {}), pending());
        Vulkan::ImageOptions options;
        options.mSampler.mMinFilter = VK_FILTER_NEAREST;
        options.mSampler.mMagFilter = VK_FILTER_NEAREST;
        options.mSampler.mMipmaps = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        options.mSampler.mWrapS = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        options.mSampler.mWrapT = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        options.mSingleLevel = true;
        mAtlas = mDevice.mImages->upload(*frame.mAtlas, options);
        mAtlasVersion = frame.mAtlasVersion;
        // A write must not outlive the view it names.
        mDevice.mSet->update();
    }

    void StatsPass::draw(const StatsFrame& frame, Shader::ShaderManager& shaders, const GuiTarget& target)
    {
        if (!frame.mHeld || frame.mQuads == 0 || mAtlas.mImage == VK_NULL_HANDLE || !buildProgram(shaders))
            return;
        const VkPipeline bound = pipeline(target.mFormat, target.mSamples);
        if (bound == VK_NULL_HANDLE)
            return;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkPipelineLayout layout = mDevice.mLayouts->pipeline();

        const VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(target.mView, VK_ATTACHMENT_LOAD_OP_LOAD);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(target.mSize, &colour, 1);

        mDevice.mRing->beginTimestamp(sStatsScope);
        mDevice.mDevice->commands().beginRendering(commands, &rendering);
        Vulkan::setViewport(commands, target.mSize);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, bound);
        const VkDescriptorSet images = mDevice.mSet->handle();
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &images, 0, nullptr);
        constexpr VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(commands, 0, 1, &frame.mQuadBuffer, &offset);

        StatsParams params;
        for (std::size_t layer = 0; layer < frame.mLayers.size(); ++layer)
        {
            params.mLayers[layer][0] = frame.mLayers[layer].mX;
            params.mLayers[layer][1] = frame.mLayers[layer].mY;
            params.mLayers[layer][2] = frame.mLayers[layer].mScale;
            params.mLayers[layer][3] = 0;
        }
        params.mTarget[0] = static_cast<float>(target.mSize.width);
        params.mTarget[1] = static_cast<float>(target.mSize.height);
        params.mTarget[2] = target.mGamma;
        params.mTarget[3] = target.mContrast;
        std::copy(frame.mGlyph.begin(), frame.mGlyph.end(), params.mGlyph);
        params.mAtlas = mAtlas.mSlot;
        params.mNewest = frame.mNewest;
        params.mBlocks = frame.mBlocks;
        params.mSamples = frame.mSamples;
        params.mRings = frame.mRings;
        vkCmdPushConstants(commands, layout,
            VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params),
            &params);
        vkCmdDraw(commands, 6, frame.mQuads, 0, 0);
        mDevice.mDevice->commands().endRendering(commands);
        mDevice.mRing->endTimestamp();
    }

    void StatsPass::release(const StatsFrame& frame)
    {
        if (!frame.mHeld)
            return;
        const std::lock_guard<std::mutex> lock(mPoolMutex);
        Buffer& buffer = mBuffers[frame.mBuffer];
        --buffer.mUsers;
        buffer.mValue = pending();
    }

    std::size_t StatsPass::takeBuffer(VkDeviceSize bytes)
    {
        const std::uint64_t reached = mDevice.mRing->completed();
        std::size_t index = mBuffers.size();
        for (std::size_t slot = 0; slot < mBuffers.size(); ++slot)
        {
            if (mBuffers[slot].mUsers != 0 || mBuffers[slot].mValue > reached)
                continue;
            index = slot;
            if (mBuffers[slot].mBytes >= bytes)
                break;
        }
        if (index == mBuffers.size())
            mBuffers.emplace_back();
        Buffer& buffer = mBuffers[index];
        buffer.mUsers = 1;
        if (buffer.mBytes >= bytes)
            return index;

        const VmaAllocator allocator = mDevice.mDevice->allocator();
        Vulkan::destroyBuffer(allocator, buffer);
        buffer = Buffer{};
        buffer.mUsers = 1;
        const Vulkan::BufferOptions options{ .mBytes = bytes * 2,
            .mUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            .mHost = Vulkan::HostAccess::Write,
            .mRequired = 0 };
        if (Vulkan::createBuffer(*mDevice.mDevice, options, "stats quads", buffer) != VK_SUCCESS
            || buffer.mMapped == nullptr)
        {
            Vulkan::destroyBuffer(allocator, buffer);
            buffer = Buffer{};
            Log(Debug::Error) << "No buffer for the stats overlay";
        }
        return index;
    }

    bool StatsPass::preparePipelines(Shader::ShaderManager& shaders, VkFormat format, VkSampleCountFlagBits samples)
    {
        return buildProgram(shaders) && pipeline(format, samples) != VK_NULL_HANDLE;
    }

    bool StatsPass::buildProgram(Shader::ShaderManager& shaders)
    {
        if (mProgramTried)
        {
            if (mProgram == nullptr)
                CompileScope::require("stats program");
            return mProgram != nullptr;
        }
        CompileScope::require("stats program");
        mProgramTried = true;
        mProgram = shaders.compileFixedProgram("clockwork/stats.vert", "clockwork/stats.frag", mDevice.mTarget);
        if (mProgram == nullptr)
            Log(Debug::Error) << "The stats overlay has no shaders";
        return mProgram != nullptr;
    }

    VkPipeline StatsPass::pipeline(VkFormat format, VkSampleCountFlagBits samples)
    {
        if (format == mPipelineFormat && samples == mPipelineSamples && mPipeline != VK_NULL_HANDLE)
            return mPipeline;
        CompileScope::require("stats pipeline");
        if (mPipeline != VK_NULL_HANDLE)
        {
            // Frames in flight may still draw with it.
            mDevice.mRing->retire(
                [device = mDevice.mDevice->handle(), held = mPipeline] { vkDestroyPipeline(device, held, nullptr); },
                pending());
            mPipeline = VK_NULL_HANDLE;
        }
        mPipelineFormat = format;
        mPipelineSamples = samples;
        PipelineKey key;
        key.mColourFormat = format;
        key.mSamples = samples;
        key.mCullMode = VK_CULL_MODE_NONE;
        key.mDepthTest = false;
        key.mDepthWrite = false;
        key.mBlend = true;
        key.mSourceFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        key.mDestinationFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        key.mStatsQuad = true;
        mPipeline = buildPipeline(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, key, *mProgram);
        if (mPipeline != VK_NULL_HANDLE)
            mDevice.mDevice->setName(Vulkan::objectHandle(mPipeline), VK_OBJECT_TYPE_PIPELINE, "stats pipeline");
        return mPipeline;
    }

    std::uint64_t StatsPass::pending() const
    {
        return mDevice.mRing->submitted() + 1;
    }
}
