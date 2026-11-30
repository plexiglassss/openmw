#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_BLITPASS_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_BLITPASS_H

#include "../scene/scenedevice.hpp"

#include <components/vulkan/buffers.hpp>
#include <components/vulkan/images.hpp>

#include <osg/Vec4f>
#include <osg/ref_ptr>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace osg
{
    class Image;
    class Texture2D;
}

namespace Shader
{
    class ShaderManager;
    struct SpirvProgram;
}

namespace MWRender::Clockwork
{
    class GuiPass;
    struct ViewDesc;
    struct ViewTarget;
    class ViewTargets;

    /// One textured rectangle a camera draws.
    struct BlitDesc
    {
        osg::ref_ptr<osg::Texture2D> mSource;
        /// Scales the alpha; none copies the source.
        osg::ref_ptr<osg::Texture2D> mMask;
        /// Coordinates at the lower-left and upper-right corners.
        osg::Vec4f mSourceRect;
        osg::Vec4f mMaskRect;
    };

    /// Pixels read back for an attached image.
    struct ImageRead
    {
        osg::ref_ptr<osg::Image> mImage;
        std::vector<std::byte> mBytes;
        std::uint32_t mWidth = 0;
        std::uint32_t mHeight = 0;
    };

    bool readyBlits(const ViewDesc& view, const ViewTargets& targets, const GuiPass& gui);

    /// Draws textured rectangles into view targets.
    class BlitPass
    {
    public:
        explicit BlitPass(const SceneDevice& device);

        ~BlitPass();

        BlitPass(const BlitPass&) = delete;

        BlitPass& operator=(const BlitPass&) = delete;

        /// Draws a view's rectangles; a fresh target starts cleared.
        bool draw(
            const ViewDesc& view, const ViewTarget& target, bool fresh, GuiPass& gui, Shader::ShaderManager& shaders);

        /// The record thread copies the view's rectangle out.
        void read(const ViewDesc& view, const ViewTarget& target, osg::Image& image);

        /// Moves out the reads the timeline reached.
        void poll(std::vector<ImageRead>& finished);
        void submitted(std::uint64_t value);
        void discard();

        bool preparePipelines(Shader::ShaderManager& shaders, VkFormat format);

    private:
        struct Pending : Vulkan::BufferHandle
        {
            osg::ref_ptr<osg::Image> mImage;
            std::uint32_t mWidth = 0;
            std::uint32_t mHeight = 0;
            /// Complete once the timeline reaches this.
            std::uint64_t mValue = 0;
        };

        bool buildProgram(Shader::ShaderManager& shaders);

        /// @note Null when the device refuses it.
        VkPipeline pipeline(VkFormat format);

        SceneDevice mDevice;
        std::unique_ptr<Shader::SpirvProgram> mProgram;
        VkPipeline mPipeline = VK_NULL_HANDLE;
        bool mProgramTried = false;
        std::vector<Pending> mPending;
    };
}

#endif
