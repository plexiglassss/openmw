#include "breadcrumbs.hpp"

#include <algorithm>
#include <cstring>

#include "buffers.hpp"

namespace Vulkan
{
    namespace
    {
        constexpr std::uint32_t sIndexBits = 8;
        constexpr std::uint32_t sEndBit = 1u << sIndexBits;
        constexpr std::uint32_t sSequenceShift = sIndexBits + 1;

        template <class Function>
        Function deviceFunction(const Device& device, const char* name)
        {
            return reinterpret_cast<Function>(vkGetDeviceProcAddr(device.handle(), name));
        }
    }

    Breadcrumbs::Breadcrumbs(const Device& device, bool checkpoints, bool markers)
        : mAllocator(device.allocator())
    {
        Diagnostics::copyText(mNames.back(), "other passes");
        if (checkpoints)
        {
            mSetCheckpoint = deviceFunction<PFN_vkCmdSetCheckpointNV>(device, "vkCmdSetCheckpointNV");
            mGetCheckpoints = deviceFunction<PFN_vkGetQueueCheckpointDataNV>(device, "vkGetQueueCheckpointDataNV");
            for (VkCheckpointDataNV& checkpoint : mCheckpoints)
                checkpoint.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
        }
        if (!markers)
            return;
        mWriteMarker = deviceFunction<PFN_vkCmdWriteBufferMarkerAMD>(device, "vkCmdWriteBufferMarkerAMD");

        // Host memory stays readable after a loss.
        BufferHandle buffer;
        requireBuffer(device,
            { .mBytes = sizeof(mMarkerValues),
                .mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .mHost = HostAccess::Random,
                .mRequired = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT },
            "breadcrumb markers", buffer);
        mMarkers = buffer.mBuffer;
        mMarkerMemory = buffer.mMemory;
        // Zero reads as no edge reached.
        std::memset(buffer.mMapped, 0, sizeof(mMarkerValues));
        mMarked = static_cast<const volatile std::uint32_t*>(buffer.mMapped);
    }

    Breadcrumbs::~Breadcrumbs()
    {
        if (mMarkers != VK_NULL_HANDLE)
            vmaDestroyBuffer(mAllocator, mMarkers, mMarkerMemory);
    }

    std::uint32_t Breadcrumbs::mark(VkCommandBuffer commands, std::string_view pass, bool end)
    {
        const std::uint32_t value = (++mSequence << sSequenceShift) | (end ? sEndBit : 0) | passIndex(pass);
        if (mSetCheckpoint != nullptr)
            mSetCheckpoint(commands, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(value)));
        if (mWriteMarker != nullptr)
        {
            // The first word says started, the second finished.
            mWriteMarker(commands, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, mMarkers, 0, value);
            mWriteMarker(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, mMarkers, sizeof(std::uint32_t), value);
        }
        return value >> sSequenceShift;
    }

    void Breadcrumbs::markDraw(
        VkCommandBuffer commands, std::uint32_t bucket, std::string_view program, std::uint32_t count, bool dynamic)
    {
        Diagnostics::RawBucketMark& draw = mDraws[mDrawCount++ % mDraws.size()];
        draw.mSequence = mark(commands, "bucket draw", false);
        draw.mBucket = bucket;
        draw.mCommands = count;
        draw.mDynamic = dynamic ? 1 : 0;
        Diagnostics::copyText(draw.mLabel, program);
    }

    std::size_t Breadcrumbs::copyDraws(std::span<char> room) const
    {
        const std::size_t kept = std::min<std::size_t>(mDrawCount, mDraws.size());
        return Diagnostics::writeRaw<Diagnostics::RawBucketMark>(
            room, kept, mDrawCount, [&](std::size_t i, Diagnostics::RawBucketMark& out) {
                out = mDraws[(mDrawCount - kept + i) % mDraws.size()];
            });
    }

    std::uint32_t Breadcrumbs::passIndex(std::string_view pass)
    {
        const auto found = mIndex.find(pass);
        if (found != mIndex.end())
            return found->second;
        const std::uint32_t named = mNamed.load(std::memory_order_relaxed);
        if (named + 1 >= sPasses)
            return sPasses - 1;
        Diagnostics::copyText(mNames[named], pass);
        mNamed.store(named + 1, std::memory_order_release);
        mIndex.emplace(pass, named);
        return named;
    }

    void Breadcrumbs::readLost(VkQueue queue)
    {
        if (mGetCheckpoints != nullptr)
        {
            mCheckpointCount = static_cast<std::uint32_t>(mCheckpoints.size());
            mGetCheckpoints(queue, &mCheckpointCount, mCheckpoints.data());
        }
        if (mMarked != nullptr)
            mMarkerValues = { mMarked[0], mMarked[1] };
        mRead = true;
    }

    void Breadcrumbs::describe(std::uint32_t value, Diagnostics::RawBreadcrumb& out) const
    {
        const std::uint32_t index = value & (sEndBit - 1);
        const bool known = index < mNamed.load(std::memory_order_acquire) || index == sPasses - 1;
        out.mSequence = value >> sSequenceShift;
        out.mEnd = (value & sEndBit) != 0 ? 1 : 0;
        Diagnostics::copyText(out.mPass, known ? std::string_view(mNames[index].data()) : "?");
    }

    std::size_t Breadcrumbs::copyLast(std::span<char> room) const
    {
        const std::uint32_t checkpoints = mRead ? mCheckpointCount : 0;
        const std::uint32_t total = checkpoints + (mRead && mMarked != nullptr ? 2 : 0);
        const auto fill = [&](std::size_t i, Diagnostics::RawBreadcrumb& out) {
            if (i < checkpoints)
            {
                const auto marker = reinterpret_cast<std::uintptr_t>(mCheckpoints[i].pCheckpointMarker);
                Diagnostics::copyText(out.mSource, "checkpoint");
                out.mStage = mCheckpoints[i].stage;
                describe(static_cast<std::uint32_t>(marker), out);
                return;
            }
            Diagnostics::copyText(out.mSource, "marker");
            out.mStage = i == checkpoints ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
            describe(mMarkerValues[i - checkpoints], out);
        };
        return Diagnostics::writeRaw<Diagnostics::RawBreadcrumb>(room, total, total, fill);
    }
}
