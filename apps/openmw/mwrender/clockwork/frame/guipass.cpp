#include "guipass.hpp"

#include "pipelinetable.hpp"
#include "preparation.hpp"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

#include <osg/Image>
#include <osg/Texture2D>

#include <components/debug/debuglog.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>

namespace MWRender::Clockwork
{
    namespace
    {
        using MyGUIPlatform::GuiVertex;

        VkSamplerAddressMode address(osg::Texture::WrapMode mode)
        {
            switch (mode)
            {
                case osg::Texture::CLAMP:
                case osg::Texture::CLAMP_TO_EDGE:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                case osg::Texture::CLAMP_TO_BORDER:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                case osg::Texture::MIRROR:
                    return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                default:
                    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            }
        }

        Vulkan::ImageOptions textureOptions(const osg::Texture2D& texture)
        {
            Vulkan::ImageOptions options;
            options.mSampler.mWrapS = address(texture.getWrap(osg::Texture::WRAP_S));
            options.mSampler.mWrapT = address(texture.getWrap(osg::Texture::WRAP_T));
            options.mSampler.mMagFilter = texture.getFilter(osg::Texture::MAG_FILTER) == osg::Texture::NEAREST
                ? VK_FILTER_NEAREST
                : VK_FILTER_LINEAR;
            options.mSampler.mMinFilter = texture.getFilter(osg::Texture::MIN_FILTER) == osg::Texture::NEAREST
                ? VK_FILTER_NEAREST
                : VK_FILTER_LINEAR;
            // The GUI samples stored channels, one level.
            options.mSampler.mMipmaps = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            options.mSingleLevel = true;
            return options;
        }

        /// What gui.frag reads from the push block.
        struct GuiParams
        {
            std::uint32_t mSlot = 0;
            float mGamma = 1;
            float mContrast = 1;
        };
        static_assert(sizeof(GuiParams) <= Vulkan::sPushBlockBytes);

        osg::ref_ptr<osg::Image> makeTransparent()
        {
            osg::ref_ptr<osg::Image> image = new osg::Image;
            image->allocateImage(1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE);
            std::fill_n(image->data(), 4, static_cast<unsigned char>(0));
            return image;
        }

        /// Copies level 0, the only one the GUI samples.
        osg::ref_ptr<osg::Image> copyFirstLevel(const osg::Image& image)
        {
            const std::size_t bytes = Resource::imageLevelBytes(image, 0);
            unsigned char* const data = new unsigned char[bytes];
            std::copy_n(image.data(), bytes, data);
            osg::ref_ptr<osg::Image> copy = new osg::Image;
            copy->setImage(image.s(), image.t(), image.r(), image.getInternalTextureFormat(), image.getPixelFormat(),
                image.getDataType(), data, osg::Image::USE_NEW_DELETE, image.getPacking());
            return copy;
        }
    }

    GuiPass::GuiPass(const SceneDevice& device)
        : mDevice(device)
    {
    }

    GuiPass::~GuiPass()
    {
        const std::uint64_t value = pending();
        for (const auto& [texture, handle] : mImages)
            mDevice.mImages->release(handle, value);
        mImages.clear();
        if (mPlaceholder.mImage != VK_NULL_HANDLE)
            mDevice.mImages->release(mPlaceholder, value);
        for (Buffer& buffer : mBuffers)
            Vulkan::destroyBuffer(mDevice.mDevice->allocator(), buffer);
        for (const VkPipeline held : mPipelines)
            if (held != VK_NULL_HANDLE)
                vkDestroyPipeline(mDevice.mDevice->handle(), held, nullptr);
    }

    void GuiPass::collect(std::span<const MyGUIPlatform::GuiBatch> batches, GuiFrame& frame)
    {
        frame.mDraws.clear();
        frame.mUploads.clear();
        frame.mRetired.clear();
        frame.mHeld = false;
        frame.mVertices = 0;

        sweepStaged(frame);
        for (const MyGUIPlatform::GuiBatch& batch : batches)
            if (batch.mTexture != nullptr)
                stage(batch.mTexture, frame);

        const std::size_t total = MyGUIPlatform::guiVertexCount(batches);
        if (total == 0)
            return;
        const std::size_t index = takeBuffer(total * sizeof(GuiVertex));
        Buffer& buffer = mBuffers[index];
        if (buffer.mMapped == nullptr)
            return;
        frame.mBuffer = index;
        frame.mHandle = buffer.mBuffer;
        frame.mHeld = true;
        frame.mVertices = static_cast<std::uint32_t>(
            MyGUIPlatform::copyGuiBatches(batches, { static_cast<GuiVertex*>(buffer.mMapped), total }, frame.mDraws));
    }

    void GuiPass::stage(osg::Texture2D* texture, GuiFrame& frame)
    {
        Staged& staged = mStaged[texture];
        osg::ref_ptr<osg::Texture2D> held;
        // An address the allocator reused holds nothing of ours.
        const bool known = staged.mTexture.lock(held) && held == texture;
        if (!known)
            staged = Staged();
        staged.mTexture = texture;

        const osg::Image* const image = texture->getImage();
        if (image == nullptr || image->data() == nullptr)
        {
            if (mMissing.insert(texture->getName()).second)
                Log(Debug::Info) << "A GUI texture carries no image: " << texture->getName();
            return;
        }

        const bool sized = known && staged.mWidth == image->s() && staged.mHeight == image->t()
            && staged.mFormat == image->getPixelFormat() && staged.mType == image->getDataType();
        if (sized && staged.mImage == image && staged.mModified == image->getModifiedCount())
            return;

        GuiUpload upload;
        upload.mTexture = texture;
        // MyGUI relocks while the record thread runs.
        upload.mImage = copyFirstLevel(*image);
        upload.mOptions = textureOptions(*texture);
        upload.mReplace = !sized;
        frame.mUploads.push_back(std::move(upload));

        staged.mImage = image;
        staged.mModified = image->getModifiedCount();
        staged.mWidth = image->s();
        staged.mHeight = image->t();
        staged.mFormat = image->getPixelFormat();
        staged.mType = image->getDataType();
    }

    void GuiPass::sweepStaged(GuiFrame& frame)
    {
        osg::ref_ptr<osg::Texture2D> alive;
        for (auto entry = mStaged.begin(); entry != mStaged.end();)
        {
            if (entry->second.mTexture.lock(alive))
            {
                ++entry;
                continue;
            }
            frame.mRetired.push_back(entry->first);
            entry = mStaged.erase(entry);
        }
    }

    void GuiPass::prepare(const GuiFrame& frame)
    {
        const std::uint64_t value = pending();
        for (const osg::Texture2D* const texture : frame.mRetired)
        {
            const auto found = mImages.find(texture);
            if (found == mImages.end())
                continue;
            mDevice.mImages->release(found->second, value);
            mImages.erase(found);
        }

        for (const GuiUpload& upload : frame.mUploads)
        {
            const auto found = mImages.find(upload.mTexture);
            if (found != mImages.end() && !upload.mReplace)
            {
                mDevice.mImages->update(found->second, *upload.mImage);
                continue;
            }
            if (found != mImages.end())
            {
                mDevice.mImages->release(found->second, value);
                mImages.erase(found);
            }
            mImages.emplace(upload.mTexture, mDevice.mImages->upload(*upload.mImage, upload.mOptions));
        }
        // Draws sample it where a texture has no image.
        if (mPlaceholder.mImage == VK_NULL_HANDLE)
        {
            Vulkan::ImageOptions options;
            options.mSingleLevel = true;
            // Staged everywhere, so an upload inside a pass fails validation.
            options.mStaging = true;
            mPlaceholder = mDevice.mImages->upload(*makeTransparent(), options);
        }
        // A write must not outlive the view it names.
        mDevice.mSet->update();
    }

    void GuiPass::draw(const GuiFrame& frame, Shader::ShaderManager& shaders, const GuiTarget& target)
    {
        if (frame.mDraws.empty() || !frame.mHeld || !buildProgram(shaders))
            return;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkPipelineLayout layout = mDevice.mLayouts->pipeline();

        const VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(target.mView, VK_ATTACHMENT_LOAD_OP_LOAD);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(target.mSize, &colour, 1);

        mDevice.mRing->beginTimestamp("gpu.gui");
        mDevice.mDevice->commands().beginRendering(commands, &rendering);
        // MyGUI's clip space keeps its OpenGL meaning.
        Vulkan::setFlippedViewport(commands, target.mSize);

        mDevice.mSet->update();
        const VkDescriptorSet images = mDevice.mSet->handle();
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &images, 0, nullptr);
        const VkBuffer vertices = buffer(frame);
        constexpr VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(commands, 0, 1, &vertices, &offset);

        VkPipeline bound = VK_NULL_HANDLE;
        for (const MyGUIPlatform::GuiDraw& item : frame.mDraws)
        {
            const VkPipeline next = pipeline(item.mBlend, target.mFormat, target.mSamples);
            if (next == VK_NULL_HANDLE)
                continue;
            if (next != bound)
            {
                bound = next;
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, next);
            }
            const bool displayEncoded = targetIsDisplayEncoded(item.mTexture);
            const GuiParams params{ slot(item.mTexture), displayEncoded ? 1.f : target.mGamma,
                displayEncoded ? 1.f : target.mContrast };
            vkCmdPushConstants(commands, layout,
                VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                sizeof(params), &params);
            vkCmdDraw(commands, item.mCount, 1, item.mFirst, 0);
        }
        mDevice.mDevice->commands().endRendering(commands);
        mDevice.mRing->endTimestamp();
    }

    bool GuiPass::preparePipelines(Shader::ShaderManager& shaders, VkFormat format, VkSampleCountFlagBits samples)
    {
        if (!buildProgram(shaders))
            return false;
        bool complete = true;
        for (const MyGUIPlatform::GuiBlend blend : { MyGUIPlatform::GuiBlend::Over, MyGUIPlatform::GuiBlend::Additive,
                 MyGUIPlatform::GuiBlend::Premultiplied })
            complete = pipeline(blend, format, samples) != VK_NULL_HANDLE && complete;
        return complete;
    }

    bool GuiPass::buildProgram(Shader::ShaderManager& shaders)
    {
        if (mProgramTried)
        {
            if (mProgram == nullptr)
                CompileScope::require("GUI program");
            return mProgram != nullptr;
        }
        CompileScope::require("GUI program");
        mProgramTried = true;
        mProgram = shaders.compileFixedProgram("compatibility/gui.vert", "compatibility/gui.frag", mDevice.mTarget,
            { { "diffuseMapUnit", "0" }, { "disableNormals", "1" } });
        if (mProgram == nullptr)
            Log(Debug::Error) << "The GUI pass has no shaders";
        return mProgram != nullptr;
    }

    VkPipeline GuiPass::pipeline(MyGUIPlatform::GuiBlend blend, VkFormat format, VkSampleCountFlagBits samples)
    {
        if (format != mPipelineFormat || samples != mPipelineSamples)
        {
            CompileScope::require("GUI format");
            // Frames in flight may still draw with these.
            const VkDevice device = mDevice.mDevice->handle();
            for (VkPipeline& held : mPipelines)
            {
                if (held != VK_NULL_HANDLE)
                    mDevice.mRing->retire(
                        [device, pipeline = held] { vkDestroyPipeline(device, pipeline, nullptr); }, pending());
                held = VK_NULL_HANDLE;
            }
            mPipelineFormat = format;
            mPipelineSamples = samples;
        }
        const std::size_t index = static_cast<std::size_t>(blend);
        if (mPipelines[index] != VK_NULL_HANDLE)
            return mPipelines[index];

        CompileScope::require("GUI pipeline");
        PipelineKey key;
        key.mColourFormat = format;
        key.mSamples = samples;
        key.mCullMode = VK_CULL_MODE_NONE;
        key.mDepthTest = false;
        key.mDepthWrite = false;
        key.mBlend = true;
        key.mGuiVertex = true;
        key.mSourceFactor
            = blend == MyGUIPlatform::GuiBlend::Premultiplied ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_SRC_ALPHA;
        key.mDestinationFactor
            = blend == MyGUIPlatform::GuiBlend::Additive ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        mPipelines[index] = buildPipeline(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, key, *mProgram);
        if (mPipelines[index] != VK_NULL_HANDLE)
            mDevice.mDevice->setName(Vulkan::objectHandle(mPipelines[index]), VK_OBJECT_TYPE_PIPELINE, "gui pipeline");
        return mPipelines[index];
    }

    std::uint32_t GuiPass::slot(const osg::Texture2D* texture)
    {
        const auto found = mImages.find(texture);
        if (found != mImages.end())
            return found->second.mSlot;
        const auto target = mTargets.find(texture);
        if (target != mTargets.end())
            return target->second.mSlot;
        return mPlaceholder.mSlot;
    }

    void GuiPass::registerTarget(const osg::Texture* texture, const Vulkan::ImageHandle& handle, bool displayEncoded)
    {
        mTargets[texture] = handle;
        if (displayEncoded)
            mDisplayEncoded.insert(texture);
        else
            mDisplayEncoded.erase(texture);
    }

    void GuiPass::forgetTarget(const osg::Texture* texture)
    {
        mTargets.erase(texture);
        mDisplayEncoded.erase(texture);
    }

    std::size_t GuiPass::takeBuffer(VkDeviceSize bytes)
    {
        const std::uint64_t reached = mDevice.mRing->completed();
        const std::lock_guard<std::mutex> lock(mPoolMutex);
        std::size_t index = mBuffers.size();
        for (std::size_t slot = 0; slot < mBuffers.size(); ++slot)
        {
            if (mBuffers[slot].mBusy || mBuffers[slot].mValue > reached)
                continue;
            index = slot;
            break;
        }
        if (index == mBuffers.size())
            mBuffers.emplace_back();
        Buffer& buffer = mBuffers[index];
        buffer.mBusy = true;
        if (buffer.mBytes >= bytes)
            return index;

        Vulkan::destroyBuffer(mDevice.mDevice->allocator(), buffer);
        Vulkan::requireBuffer(*mDevice.mDevice,
            { .mBytes = bytes * 2, .mUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, .mHost = Vulkan::HostAccess::Write },
            "gui vertices", buffer);
        return index;
    }

    void GuiPass::release(const GuiFrame& frame)
    {
        if (!frame.mHeld)
            return;
        const std::lock_guard<std::mutex> lock(mPoolMutex);
        mBuffers[frame.mBuffer].mBusy = false;
        mBuffers[frame.mBuffer].mValue = pending();
    }

    VkBuffer GuiPass::buffer(const GuiFrame& frame) const
    {
        if (!frame.mHeld)
            return VK_NULL_HANDLE;
        return frame.mHandle;
    }

    std::uint64_t GuiPass::pending() const
    {
        return mDevice.mRing->submitted() + 1;
    }
}
