#ifndef OPENMW_COMPONENTS_MYGUIPLATFORM_GUIBATCH_H
#define OPENMW_COMPONENTS_MYGUIPLATFORM_GUIBATCH_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace osg
{
    class StateSet;
    class Texture2D;
}

namespace MyGUIPlatform
{
    /// MyGUI's vertex, as a pipeline reads it.
    struct GuiVertex
    {
        float mPosition[3];
        std::uint8_t mColour[4];
        float mUv[2];
    };

    static_assert(sizeof(GuiVertex) == 24);

    /// How a batch reaches the target.
    enum class GuiBlend
    {
        Over,
        Additive,
        Premultiplied,
    };

    /// One batch of one frame's GUI.
    struct GuiBatch
    {
        /// The batch list holds this alive.
        osg::Texture2D* mTexture = nullptr;
        const GuiVertex* mVertices = nullptr;
        std::size_t mCount = 0;
        GuiBlend mBlend = GuiBlend::Over;
    };

    /// One draw a GUI pass records.
    struct GuiDraw
    {
        osg::Texture2D* mTexture = nullptr;
        GuiBlend mBlend = GuiBlend::Over;
        std::uint32_t mFirst = 0;
        std::uint32_t mCount = 0;
    };

    /// Batch list slots the cull fills and a draw reads.
    class GuiBatchRing
    {
    public:
        static constexpr std::size_t sSize = 4;

        /// The cull starts the next list.
        std::size_t write() { return mWrite = (mWrite + 1) % sSize; }

        std::size_t written() const { return mWrite; }

        /// The OpenGL draw takes the next list.
        std::size_t read() { return mRead = (mRead + 1) % sSize; }

        /// The Vulkan frame takes the newest list.
        std::size_t collect()
        {
            // Keeps an OpenGL draw after a switch in step.
            mRead = mWrite;
            return mWrite;
        }

    private:
        std::size_t mWrite = 0;
        std::size_t mRead = 0;
    };

    /// Source alpha over, unless the batch says otherwise.
    GuiBlend guiBlend(const osg::StateSet* state);

    std::size_t guiVertexCount(std::span<const GuiBatch> batches);

    /// Copies, merging neighbours that share a draw.
    /// @return Vertices written.
    std::size_t copyGuiBatches(
        std::span<const GuiBatch> batches, std::span<GuiVertex> vertices, std::vector<GuiDraw>& draws);
}

#endif
