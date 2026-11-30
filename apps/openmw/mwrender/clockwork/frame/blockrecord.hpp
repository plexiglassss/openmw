#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_BLOCKRECORD_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_BLOCKRECORD_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace osg
{
    class StateSet;
    class Uniform;
}

namespace MWRender::Clockwork
{
    /// Where one member sits inside a record.
    struct BlockMember
    {
        std::string mName;
        std::uint32_t mOffset = 0;
        std::uint32_t mBytes = 0;
    };

    using BlockLayout = std::vector<BlockMember>;

    /// The vertex, fragment and particle blocks.
    inline constexpr std::uint32_t sBlockStride = 256;
    inline constexpr std::uint32_t sRecordBytes = sBlockStride * 3;

    /// Reads the set 2 template blocks.
    BlockLayout blockLayout(std::span<const std::uint32_t> vertex, std::span<const std::uint32_t> fragment);

    /// Fills a record from bucket then root.
    void writeBlocks(
        const BlockLayout& layout, const osg::StateSet& bucket, const osg::StateSet* root, std::span<std::byte> record);

    /// Copies a uniform's block bytes; returns zero when unsupported.
    std::size_t readUniform(const osg::Uniform& uniform, std::span<std::byte> value);

    /// True when a function loads that binding.
    bool readsBinding(std::span<const std::uint32_t> module, std::uint32_t set, std::uint32_t binding);
}

#endif
