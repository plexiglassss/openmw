#ifndef OPENMW_COMPONENTS_VULKAN_BLOCKDECODE_H
#define OPENMW_COMPONENTS_VULKAN_BLOCKDECODE_H

#include <cstddef>
#include <cstdint>
#include <vector>

#include <vulkan/vulkan_core.h>

namespace Vulkan
{
    /// Undefined for formats without a decoder.
    VkFormat decodedFormat(VkFormat format);

    /// BC blocks to texels, slice after slice.
    std::vector<std::byte> decodeBlocks(
        VkFormat format, const std::byte* source, std::uint32_t width, std::uint32_t height, std::uint32_t depth);
}

#endif
