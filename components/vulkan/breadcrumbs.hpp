#ifndef OPENMW_COMPONENTS_VULKAN_BREADCRUMBS_H
#define OPENMW_COMPONENTS_VULKAN_BREADCRUMBS_H

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include <vk_mem_alloc.h>

#include <components/misc/strings/algorithm.hpp>

#include <components/diagnostics/crasharena.hpp>

namespace Vulkan
{
    class Device;

    /// Vendor marks at pass edges name a lost pass.
    class Breadcrumbs
    {
    public:
        Breadcrumbs(const Device& device, bool checkpoints, bool markers);

        ~Breadcrumbs();

        Breadcrumbs(const Breadcrumbs&) = delete;

        Breadcrumbs& operator=(const Breadcrumbs&) = delete;

        /// @return The mark's sequence number.
        std::uint32_t mark(VkCommandBuffer commands, std::string_view pass, bool end);

        /// Marks one bucket's draw and keeps what it drew.
        void markDraw(VkCommandBuffer commands, std::uint32_t bucket, std::string_view program, std::uint32_t count,
            bool dynamic);

        /// Reads where the queue stopped; allocates nothing.
        void readLost(VkQueue queue);

        /// Writes the last read as raw records.
        std::size_t copyLast(std::span<char> room) const;

        /// Writes the latest bucket draws, oldest first.
        std::size_t copyDraws(std::span<char> room) const;

    private:
        static constexpr std::size_t sPasses = 256;

        std::uint32_t passIndex(std::string_view pass);

        /// Fills a record's sequence, edge and pass name.
        void describe(std::uint32_t value, Diagnostics::RawBreadcrumb& out) const;

        VmaAllocator mAllocator = VK_NULL_HANDLE;
        PFN_vkCmdSetCheckpointNV mSetCheckpoint = nullptr;
        PFN_vkGetQueueCheckpointDataNV mGetCheckpoints = nullptr;
        PFN_vkCmdWriteBufferMarkerAMD mWriteMarker = nullptr;
        VkBuffer mMarkers = VK_NULL_HANDLE;
        VmaAllocation mMarkerMemory = VK_NULL_HANDLE;
        const volatile std::uint32_t* mMarked = nullptr;
        /// Names by index; the last one takes the overflow.
        std::array<std::array<char, 40>, sPasses> mNames{};
        /// Names a crash may read.
        std::atomic<std::uint32_t> mNamed{ 0 };
        std::unordered_map<std::string, std::uint32_t, Misc::StringUtils::StringHash, std::equal_to<>> mIndex;
        std::uint32_t mSequence = 0;
        std::array<VkCheckpointDataNV, 8> mCheckpoints{};
        std::uint32_t mCheckpointCount = 0;
        std::array<std::uint32_t, 2> mMarkerValues{};
        bool mRead = false;
        std::array<Diagnostics::RawBucketMark, Diagnostics::sBucketMarks> mDraws{};
        std::uint32_t mDrawCount = 0;
    };
}

#endif
