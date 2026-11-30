#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_GUIPASS_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_GUIPASS_H

#include "../scene/scenedevice.hpp"

#include <components/myguiplatform/guibatch.hpp>
#include <components/vulkan/buffers.hpp>
#include <components/vulkan/images.hpp>

#include <osg/observer_ptr>
#include <osg/ref_ptr>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace osg
{
    class Image;
    class Texture;
    class Texture2D;
}

namespace Shader
{
    class ShaderManager;
    struct SpirvProgram;
}

namespace MWRender::Clockwork
{
    /// Pixels the record thread uploads.
    struct GuiUpload
    {
        const osg::Texture2D* mTexture = nullptr;
        /// A copy of the frame's pixels.
        osg::ref_ptr<const osg::Image> mImage;
        Vulkan::ImageOptions mOptions;
        /// Asks for a fresh image, not an update.
        bool mReplace = false;
    };

    /// What one frame's GUI draws.
    struct GuiFrame
    {
        std::vector<MyGUIPlatform::GuiDraw> mDraws;
        std::vector<GuiUpload> mUploads;
        std::vector<const osg::Texture2D*> mRetired;
        /// The pooled buffer holding the vertices.
        std::size_t mBuffer = 0;
        /// Its handle, so recording never reads the pool.
        VkBuffer mHandle = VK_NULL_HANDLE;
        std::uint32_t mVertices = 0;
        bool mHeld = false;
    };

    /// Where one frame's GUI lands.
    struct GuiTarget
    {
        VkImageView mView = VK_NULL_HANDLE;
        VkFormat mFormat = VK_FORMAT_UNDEFINED;
        VkExtent2D mSize{};
        VkSampleCountFlagBits mSamples = VK_SAMPLE_COUNT_1_BIT;
        float mGamma = 1;
        float mContrast = 1;
    };

    /// MyGUI's batches, drawn by one Vulkan pass.
    class GuiPass
    {
    public:
        explicit GuiPass(const SceneDevice& device);

        ~GuiPass();

        GuiPass(const GuiPass&) = delete;

        GuiPass& operator=(const GuiPass&) = delete;

        /// The main thread stages one frame's batches inside the cull.
        void collect(std::span<const MyGUIPlatform::GuiBatch> batches, GuiFrame& frame);

        /// The record thread uploads the pixels and retires dead images.
        void prepare(const GuiFrame& frame);

        /// The record thread draws the batches in their own pass.
        void draw(const GuiFrame& frame, Shader::ShaderManager& shaders, const GuiTarget& target);

        /// The record thread looks up a texture's set 1 slot.
        std::uint32_t slot(const osg::Texture2D* texture);

        /// The main thread stages one texture's pixels.
        void stage(osg::Texture2D* texture, GuiFrame& frame);

        /// Whether an upload exists for the texture.
        bool hasImage(const osg::Texture2D* texture) const { return mImages.contains(texture); }

        /// Lends an image to the texture a view fills.
        void registerTarget(const osg::Texture* texture, const Vulkan::ImageHandle& handle,
            bool displayEncoded = false);

        bool targetIsDisplayEncoded(const osg::Texture* texture) const { return mDisplayEncoded.contains(texture); }

        void forgetTarget(const osg::Texture* texture);

        /// The record thread hands the buffer back before submitting.
        void release(const GuiFrame& frame);

        VkBuffer buffer(const GuiFrame& frame) const;

        bool preparePipelines(
            Shader::ShaderManager& shaders, VkFormat format, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);

    private:
        /// One host-visible buffer of GUI vertices.
        struct Buffer : Vulkan::BufferHandle
        {
            /// Free once the timeline passes this.
            std::uint64_t mValue = 0;
            bool mBusy = false;
        };

        /// What the main thread last staged.
        struct Staged
        {
            osg::observer_ptr<osg::Texture2D> mTexture;
            const osg::Image* mImage = nullptr;
            unsigned int mModified = 0;
            int mWidth = 0;
            int mHeight = 0;
            unsigned int mFormat = 0;
            unsigned int mType = 0;
        };

        /// Compiles the program, once per session.
        bool buildProgram(Shader::ShaderManager& shaders);

        /// @note Null when the device refuses it.
        VkPipeline pipeline(MyGUIPlatform::GuiBlend blend, VkFormat format, VkSampleCountFlagBits samples);

        /// Retires the textures that died.
        void sweepStaged(GuiFrame& frame);

        std::size_t takeBuffer(VkDeviceSize bytes);

        std::uint64_t pending() const;

        SceneDevice mDevice;

        /// The main thread owns these.
        std::map<const osg::Texture2D*, Staged> mStaged;
        std::set<std::string> mMissing;

        std::mutex mPoolMutex;
        /// Appending must not move a live buffer.
        std::deque<Buffer> mBuffers;

        /// The record thread owns these.
        std::map<const osg::Texture2D*, Vulkan::ImageHandle> mImages;
        std::map<const osg::Texture*, Vulkan::ImageHandle> mTargets;
        std::set<const osg::Texture*> mDisplayEncoded;
        Vulkan::ImageHandle mPlaceholder;
        std::unique_ptr<Shader::SpirvProgram> mProgram;
        /// One pipeline per blend key.
        std::array<VkPipeline, 3> mPipelines{};
        VkFormat mPipelineFormat = VK_FORMAT_UNDEFINED;
        VkSampleCountFlagBits mPipelineSamples = VK_SAMPLE_COUNT_1_BIT;
        bool mProgramTried = false;
    };
}

#endif
