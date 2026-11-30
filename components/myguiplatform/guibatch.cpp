#include "guibatch.hpp"

#include <algorithm>
#include <cstring>

#include <osg/BlendFunc>
#include <osg/StateSet>

namespace MyGUIPlatform
{
    GuiBlend guiBlend(const osg::StateSet* state)
    {
        if (state == nullptr)
            return GuiBlend::Over;
        const osg::BlendFunc* const blend
            = dynamic_cast<const osg::BlendFunc*>(state->getAttribute(osg::StateAttribute::BLENDFUNC));
        if (blend == nullptr)
            return GuiBlend::Over;
        // AdditiveLayer and the preview's inject state are the two producers.
        if (blend->getSource() == osg::BlendFunc::SRC_ALPHA && blend->getDestination() == osg::BlendFunc::ONE)
            return GuiBlend::Additive;
        if (blend->getSource() == osg::BlendFunc::ONE && blend->getDestination() == osg::BlendFunc::ONE_MINUS_SRC_ALPHA)
            return GuiBlend::Premultiplied;
        return GuiBlend::Over;
    }

    std::size_t guiVertexCount(std::span<const GuiBatch> batches)
    {
        std::size_t total = 0;
        for (const GuiBatch& batch : batches)
            if (batch.mVertices != nullptr)
                total += batch.mCount;
        return total;
    }

    std::size_t copyGuiBatches(
        std::span<const GuiBatch> batches, std::span<GuiVertex> vertices, std::vector<GuiDraw>& draws)
    {
        draws.clear();
        std::size_t written = 0;
        for (const GuiBatch& batch : batches)
        {
            if (batch.mVertices == nullptr || batch.mCount == 0)
                continue;
            if (written == vertices.size())
                break;
            const std::size_t count = std::min(batch.mCount, vertices.size() - written);
            std::memcpy(vertices.data() + written, batch.mVertices, count * sizeof(GuiVertex));
            const bool merges
                = !draws.empty() && draws.back().mTexture == batch.mTexture && draws.back().mBlend == batch.mBlend;
            if (merges)
                draws.back().mCount += static_cast<std::uint32_t>(count);
            else
                draws.push_back({ batch.mTexture, batch.mBlend, static_cast<std::uint32_t>(written),
                    static_cast<std::uint32_t>(count) });
            written += count;
        }
        return written;
    }
}
