#ifndef OPENMW_COMPONENTS_VULKAN_ADDRESSTABLE_H
#define OPENMW_COMPONENTS_VULKAN_ADDRESSTABLE_H

#include <vulkan/vulkan.h>

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace Vulkan
{
    /// Device address ranges the driver reported bound, with names.
    class AddressTable
    {
    public:
        void bind(std::uint64_t object, VkObjectType type, std::uint64_t base, std::uint64_t size, bool internal);

        void unbind(std::uint64_t base, VkObjectType type);

        void name(std::uint64_t object, std::string_view name);

        /// The object an address falls in, or empty.
        std::string describe(std::uint64_t address) const;

    private:
        struct Range
        {
            std::uint64_t mSize = 0;
            std::uint64_t mObject = 0;
            VkObjectType mType = VK_OBJECT_TYPE_UNKNOWN;
            bool mInternal = false;
        };

        mutable std::mutex mMutex;
        /// By base, then resources after memory.
        std::map<std::pair<std::uint64_t, bool>, Range> mRanges;
        std::unordered_map<std::uint64_t, std::string> mNames;
    };
}

#endif
