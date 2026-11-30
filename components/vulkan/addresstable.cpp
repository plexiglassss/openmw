#include "addresstable.hpp"

#include <format>
#include <iterator>

namespace Vulkan
{
    namespace
    {
        /// Memory sorts before the resources at its base.
        std::pair<std::uint64_t, bool> keyOf(std::uint64_t base, VkObjectType type)
        {
            return { base, type != VK_OBJECT_TYPE_DEVICE_MEMORY };
        }
    }

    void AddressTable::bind(
        std::uint64_t object, VkObjectType type, std::uint64_t base, std::uint64_t size, bool internal)
    {
        const std::lock_guard lock(mMutex);
        mRanges[keyOf(base, type)] = Range{ size, object, type, internal };
    }

    void AddressTable::unbind(std::uint64_t base, VkObjectType type)
    {
        const std::lock_guard lock(mMutex);
        mRanges.erase(keyOf(base, type));
    }

    void AddressTable::name(std::uint64_t object, std::string_view name)
    {
        const std::lock_guard lock(mMutex);
        mNames[object] = name;
    }

    std::string AddressTable::describe(std::uint64_t address) const
    {
        const std::lock_guard lock(mMutex);
        // Walking down meets a resource before its memory.
        auto found = mRanges.upper_bound({ address, true });
        while (found != mRanges.begin() && address - std::prev(found)->first.first >= std::prev(found)->second.mSize)
            --found;
        if (found == mRanges.begin())
            return {};
        const auto& [key, range] = *std::prev(found);
        const auto named = mNames.find(range.mObject);
        const std::string_view name = named != mNames.end() ? std::string_view(named->second)
            : range.mInternal                               ? std::string_view("driver internal")
                                                            : std::string_view("unnamed");
        return std::format("{} (object type {}) at offset {:#x} of {:#x}", name, static_cast<int>(range.mType),
            address - key.first, range.mSize);
    }
}
