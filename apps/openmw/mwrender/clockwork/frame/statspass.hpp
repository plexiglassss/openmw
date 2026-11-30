#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_STATSPASS_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_STATSPASS_H

#include "guipass.hpp"

#include "../scene/scenedevice.hpp"

#include <components/resource/statsoverlay.hpp>
#include <components/vulkan/buffers.hpp>
#include <components/vulkan/images.hpp>

#include <osg/Image>
#include <osg/Timer>
#include <osg/ref_ptr>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>

namespace Shader
{
    class ShaderManager;
    struct SpirvProgram;
}

namespace MWRender::Clockwork
{
    /// The overlay's own GPU scope.
    inline constexpr std::string_view sStatsScope = "gpu.stats";

    /// What one frame's stats overlay draws.
    struct StatsFrame
    {
        /// The pooled buffer holding the quads.
        std::size_t mBuffer = 0;
        VkBuffer mQuadBuffer = VK_NULL_HANDLE;
        std::uint32_t mQuads = 0;
        bool mHeld = false;
        /// The frame measures its spans for the overlay.
        bool mSpans = false;
        /// The GPU scene counts what the frame submits.
        bool mCounts = false;
        osg::Timer_t mStartTick = 0;
        osg::ref_ptr<const osg::Image> mAtlas;
        std::uint64_t mAtlasVersion = 0;
        std::array<Resource::StatsProjection, 2> mLayers{};
        /// Cell width and height, ascent, pad, in pixels.
        std::array<float, 4> mGlyph{};
        /// The rings, zero before the timeline shows.
        VkDeviceAddress mRings = 0;
        /// The timeline's newest frame and frame count.
        std::uint32_t mNewest = 0;
        std::uint32_t mBlocks = 0;
        std::uint32_t mSamples = 0;
    };

    /// F3 and F4, drawn over the presented image.
    class StatsPass
    {
    public:
        explicit StatsPass(const SceneDevice& device);

        ~StatsPass();

        StatsPass(const StatsPass&) = delete;

        StatsPass& operator=(const StatsPass&) = delete;

        /// Main thread: republishes quads when grid or atlas change.
        void collect(const Resource::StatsGrid& grid, const Resource::StatsAtlas& atlas, std::uint64_t atlasVersion,
            const std::array<Resource::StatsProjection, 2>& layers, StatsFrame& frame);

        /// Lets the published quads go.
        void close();

        /// Mapped words the main thread writes.
        std::span<std::uint32_t> rings();

        VkDeviceAddress ringAddress() const { return mRingAddress; }

        /// Record thread, outside a pass: uploads a changed atlas.
        void prepare(const StatsFrame& frame);

        void draw(const StatsFrame& frame, Shader::ShaderManager& shaders, const GuiTarget& target);

        /// @note The record thread calls this before submitting.
        void release(const StatsFrame& frame);

        bool preparePipelines(
            Shader::ShaderManager& shaders, VkFormat format, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);

    private:
        /// One host-visible buffer of quads.
        struct Buffer : Vulkan::BufferHandle
        {
            /// Free once the timeline passes this.
            std::uint64_t mValue = 0;
            /// Frames and the main thread holding it.
            std::uint32_t mUsers = 0;
        };

        /// @note The caller holds the pool lock.
        std::size_t takeBuffer(VkDeviceSize bytes);

        bool buildProgram(Shader::ShaderManager& shaders);

        VkPipeline pipeline(VkFormat format, VkSampleCountFlagBits samples);

        std::uint64_t pending() const;

        SceneDevice mDevice;

        std::mutex mPoolMutex;
        /// Appending must not move a live buffer.
        std::deque<Buffer> mBuffers;

        /// The main thread owns these.
        Vulkan::BufferHandle mRing;
        std::span<std::uint32_t> mRingWords;
        VkDeviceAddress mRingAddress = 0;
        std::optional<std::size_t> mCurrent;
        std::uint32_t mCurrentQuads = 0;
        std::uint64_t mPublishedGrid = 0;
        std::uint64_t mPublishedAtlas = 0;

        /// The record thread owns these.
        Vulkan::ImageHandle mAtlas;
        std::uint64_t mAtlasVersion = 0;
        std::unique_ptr<Shader::SpirvProgram> mProgram;
        VkPipeline mPipeline = VK_NULL_HANDLE;
        VkFormat mPipelineFormat = VK_FORMAT_UNDEFINED;
        VkSampleCountFlagBits mPipelineSamples = VK_SAMPLE_COUNT_1_BIT;
        bool mProgramTried = false;
    };
}

#endif
