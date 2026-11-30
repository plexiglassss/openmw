#ifndef OPENMW_COMPONENTS_VULKAN_DEVICETABLE_H
#define OPENMW_COMPONENTS_VULKAN_DEVICETABLE_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include <vulkan/vulkan_core.h>

namespace Vulkan
{
    enum class FieldType : std::uint8_t
    {
        Bool,
        Uint8,
        Uint32,
        Int32,
        Uint64,
        Size,
        Float,
        Text,
        Flags,
        Enum,
        Nested,
        /// An image layout array with its count elsewhere.
        Layouts,
    };

    /// A flag bit or enum value with its registry name.
    struct NamedValue
    {
        std::uint64_t mValue;
        std::string_view mName;
    };

    /// One member of a feature or property struct.
    struct Field
    {
        std::string_view mName;
        /// From the start of the queried struct.
        std::size_t mOffset;
        FieldType mType;
        std::size_t mCount;
        std::span<const Field> mMembers = {};
        std::span<const NamedValue> mNames = {};
        /// Where a Layouts field finds its count.
        std::size_t mLength = 0;
    };

    /// A queried struct, named as the Profiles schema does.
    struct StructInfo
    {
        std::string_view mName;
        VkStructureType mType;
        std::size_t mSize;
        std::span<const Field> mFields;
        bool mFeatures;
        /// The core version that has it, 0 for an extension.
        std::uint32_t mVersion;
        std::string_view mExtension;
        /// The core version that absorbed the extension.
        std::uint32_t mPromoted;
    };

    std::span<const StructInfo> deviceStructs();

    std::span<const NamedValue> formatFeatureNames();

    std::span<const NamedValue> formatFeatureNames2();

    /// Device extensions the registry names, sorted.
    std::span<const std::string_view> deviceExtensionNames();
}

#endif
