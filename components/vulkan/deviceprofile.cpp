#include "deviceprofile.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <format>
#include <utility>
#include <vector>

#include <components/diagnostics/identity.hpp>
#include <components/diagnostics/json.hpp>

namespace Vulkan
{
    namespace
    {
        /// The formats the Vulkan entries create images or vertices with.
        constexpr auto sFormats = std::to_array<std::pair<VkFormat, std::string_view>>({
            { VK_FORMAT_R5G6B5_UNORM_PACK16, "VK_FORMAT_R5G6B5_UNORM_PACK16" },
            { VK_FORMAT_A1R5G5B5_UNORM_PACK16, "VK_FORMAT_A1R5G5B5_UNORM_PACK16" },
            { VK_FORMAT_R8_UNORM, "VK_FORMAT_R8_UNORM" },
            { VK_FORMAT_R8_SRGB, "VK_FORMAT_R8_SRGB" },
            { VK_FORMAT_R8G8_UNORM, "VK_FORMAT_R8G8_UNORM" },
            { VK_FORMAT_R8G8_SRGB, "VK_FORMAT_R8G8_SRGB" },
            { VK_FORMAT_R8G8B8A8_UNORM, "VK_FORMAT_R8G8B8A8_UNORM" },
            { VK_FORMAT_R8G8B8A8_SNORM, "VK_FORMAT_R8G8B8A8_SNORM" },
            { VK_FORMAT_R8G8B8A8_SRGB, "VK_FORMAT_R8G8B8A8_SRGB" },
            { VK_FORMAT_B8G8R8A8_UNORM, "VK_FORMAT_B8G8R8A8_UNORM" },
            { VK_FORMAT_B8G8R8A8_SRGB, "VK_FORMAT_B8G8R8A8_SRGB" },
            { VK_FORMAT_A8B8G8R8_SRGB_PACK32, "VK_FORMAT_A8B8G8R8_SRGB_PACK32" },
            { VK_FORMAT_A2B10G10R10_UNORM_PACK32, "VK_FORMAT_A2B10G10R10_UNORM_PACK32" },
            { VK_FORMAT_R16_SFLOAT, "VK_FORMAT_R16_SFLOAT" },
            { VK_FORMAT_R16G16_SFLOAT, "VK_FORMAT_R16G16_SFLOAT" },
            { VK_FORMAT_R16G16B16A16_SFLOAT, "VK_FORMAT_R16G16B16A16_SFLOAT" },
            { VK_FORMAT_R32_UINT, "VK_FORMAT_R32_UINT" },
            { VK_FORMAT_R32_SFLOAT, "VK_FORMAT_R32_SFLOAT" },
            { VK_FORMAT_R32G32_UINT, "VK_FORMAT_R32G32_UINT" },
            { VK_FORMAT_R32G32_SFLOAT, "VK_FORMAT_R32G32_SFLOAT" },
            { VK_FORMAT_R32G32B32_SFLOAT, "VK_FORMAT_R32G32B32_SFLOAT" },
            { VK_FORMAT_R32G32B32A32_SFLOAT, "VK_FORMAT_R32G32B32A32_SFLOAT" },
            { VK_FORMAT_D32_SFLOAT, "VK_FORMAT_D32_SFLOAT" },
            { VK_FORMAT_D16_UNORM_S8_UINT, "VK_FORMAT_D16_UNORM_S8_UINT" },
            { VK_FORMAT_D24_UNORM_S8_UINT, "VK_FORMAT_D24_UNORM_S8_UINT" },
            { VK_FORMAT_D32_SFLOAT_S8_UINT, "VK_FORMAT_D32_SFLOAT_S8_UINT" },
            { VK_FORMAT_BC1_RGB_UNORM_BLOCK, "VK_FORMAT_BC1_RGB_UNORM_BLOCK" },
            { VK_FORMAT_BC1_RGB_SRGB_BLOCK, "VK_FORMAT_BC1_RGB_SRGB_BLOCK" },
            { VK_FORMAT_BC1_RGBA_UNORM_BLOCK, "VK_FORMAT_BC1_RGBA_UNORM_BLOCK" },
            { VK_FORMAT_BC1_RGBA_SRGB_BLOCK, "VK_FORMAT_BC1_RGBA_SRGB_BLOCK" },
            { VK_FORMAT_BC2_UNORM_BLOCK, "VK_FORMAT_BC2_UNORM_BLOCK" },
            { VK_FORMAT_BC2_SRGB_BLOCK, "VK_FORMAT_BC2_SRGB_BLOCK" },
            { VK_FORMAT_BC3_UNORM_BLOCK, "VK_FORMAT_BC3_UNORM_BLOCK" },
            { VK_FORMAT_BC3_SRGB_BLOCK, "VK_FORMAT_BC3_SRGB_BLOCK" },
            { VK_FORMAT_BC4_UNORM_BLOCK, "VK_FORMAT_BC4_UNORM_BLOCK" },
            { VK_FORMAT_BC5_UNORM_BLOCK, "VK_FORMAT_BC5_UNORM_BLOCK" },
            { VK_FORMAT_BC7_UNORM_BLOCK, "VK_FORMAT_BC7_UNORM_BLOCK" },
            { VK_FORMAT_BC7_SRGB_BLOCK, "VK_FORMAT_BC7_SRGB_BLOCK" },
            { VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK, "VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK" },
            { VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK, "VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK" },
            { VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK, "VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK" },
            { VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK, "VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK" },
            { VK_FORMAT_ASTC_4x4_UNORM_BLOCK, "VK_FORMAT_ASTC_4x4_UNORM_BLOCK" },
            { VK_FORMAT_ASTC_4x4_SRGB_BLOCK, "VK_FORMAT_ASTC_4x4_SRGB_BLOCK" },
        });

        template <class T>
        T read(const std::byte* at)
        {
            T value;
            std::memcpy(&value, at, sizeof(T));
            return value;
        }

        std::size_t elementSize(FieldType type)
        {
            switch (type)
            {
                case FieldType::Uint8:
                    return 1;
                case FieldType::Uint64:
                    return 8;
                case FieldType::Size:
                    return sizeof(std::size_t);
                default:
                    return 4;
            }
        }

        void writeFlags(Diagnostics::Json& json, std::uint64_t bits, std::span<const NamedValue> names)
        {
            json.beginArray();
            for (const NamedValue& name : names)
                if ((bits & name.mValue) != 0)
                    json.value(name.mName);
            json.endArray();
        }

        void writeNumber(Diagnostics::Json& json, FieldType type, const std::byte* at)
        {
            switch (type)
            {
                case FieldType::Bool:
                    json.value(read<VkBool32>(at) != VK_FALSE);
                    break;
                case FieldType::Uint8:
                    json.integer(std::uint64_t{ read<std::uint8_t>(at) });
                    break;
                case FieldType::Uint32:
                    json.integer(std::uint64_t{ read<std::uint32_t>(at) });
                    break;
                case FieldType::Int32:
                    json.integer(std::int64_t{ read<std::int32_t>(at) });
                    break;
                case FieldType::Uint64:
                    json.integer(read<std::uint64_t>(at));
                    break;
                case FieldType::Size:
                    json.integer(static_cast<std::uint64_t>(read<std::size_t>(at)));
                    break;
                default:
                    json.value(static_cast<double>(read<float>(at)));
                    break;
            }
        }

        void writeFormats(Diagnostics::Json& json, VkPhysicalDevice device, bool flags2)
        {
            json.beginObject();
            for (const auto& [format, name] : sFormats)
            {
                VkFormatProperties3 properties3{};
                properties3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
                VkFormatProperties2 properties{};
                properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
                properties.pNext = flags2 ? &properties3 : nullptr;
                vkGetPhysicalDeviceFormatProperties2(device, format, &properties);

                json.key(name).beginObject();
                const VkFormatProperties& basic = properties.formatProperties;
                json.key("VkFormatProperties").beginObject();
                writeFlags(json.key("linearTilingFeatures"), basic.linearTilingFeatures, formatFeatureNames());
                writeFlags(json.key("optimalTilingFeatures"), basic.optimalTilingFeatures, formatFeatureNames());
                writeFlags(json.key("bufferFeatures"), basic.bufferFeatures, formatFeatureNames());
                json.endObject();
                if (flags2)
                {
                    json.key("VkFormatProperties3").beginObject();
                    writeFlags(
                        json.key("linearTilingFeatures"), properties3.linearTilingFeatures, formatFeatureNames2());
                    writeFlags(
                        json.key("optimalTilingFeatures"), properties3.optimalTilingFeatures, formatFeatureNames2());
                    writeFlags(json.key("bufferFeatures"), properties3.bufferFeatures, formatFeatureNames2());
                    json.endObject();
                }
                json.endObject();
            }
            json.endObject();
        }
    }

    void writeFields(Diagnostics::Json& json, std::span<const Field> fields, const std::byte* data)
    {
        json.beginObject();
        for (const Field& field : fields)
        {
            const std::byte* at = data + field.mOffset;
            switch (field.mType)
            {
                case FieldType::Nested:
                    writeFields(json.key(field.mName), field.mMembers, data);
                    break;
                case FieldType::Text:
                {
                    const char* text = reinterpret_cast<const char*>(at);
                    json.pair(field.mName, std::string_view(text, std::find(text, text + field.mCount, '\0')));
                    break;
                }
                case FieldType::Flags:
                    writeFlags(json.key(field.mName), read<std::uint32_t>(at), field.mNames);
                    break;
                case FieldType::Layouts:
                {
                    const auto* layouts = read<const VkImageLayout*>(at);
                    const std::uint32_t count = layouts == nullptr ? 0 : read<std::uint32_t>(data + field.mLength);
                    json.key(field.mName).beginArray();
                    for (std::uint32_t i = 0; i < count; ++i)
                    {
                        const auto found
                            = std::find_if(field.mNames.begin(), field.mNames.end(), [&](const NamedValue& name) {
                                  return name.mValue == static_cast<std::uint64_t>(layouts[i]);
                              });
                        if (found != field.mNames.end())
                            json.value(found->mName);
                    }
                    json.endArray();
                    break;
                }
                case FieldType::Enum:
                {
                    // The schema takes names, so unknown values are omitted.
                    const auto value = static_cast<std::uint64_t>(read<std::int32_t>(at));
                    const auto found = std::find_if(field.mNames.begin(), field.mNames.end(),
                        [&](const NamedValue& name) { return name.mValue == value; });
                    if (found != field.mNames.end())
                        json.pair(field.mName, found->mName);
                    break;
                }
                default:
                    json.key(field.mName);
                    if (field.mCount == 1)
                    {
                        writeNumber(json, field.mType, at);
                        break;
                    }
                    json.beginArray();
                    for (std::size_t i = 0; i < field.mCount; ++i)
                        writeNumber(json, field.mType, at + i * elementSize(field.mType));
                    json.endArray();
            }
        }
        json.endObject();
    }

    std::string deviceCapabilities(VkPhysicalDevice device, std::uint32_t apiVersion)
    {
        VkPhysicalDeviceProperties base;
        vkGetPhysicalDeviceProperties(device, &base);
        const std::uint32_t queriedVersion = std::min(apiVersion, base.apiVersion);
        std::uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> extensions(count);
        vkEnumerateDeviceExtensionProperties(device, nullptr, &count, extensions.data());
        // The Profiles schema refuses names outside the registry.
        const std::span<const std::string_view> known = deviceExtensionNames();
        std::erase_if(extensions, [&](const VkExtensionProperties& extension) {
            return !std::binary_search(known.begin(), known.end(), std::string_view(extension.extensionName));
        });
        std::sort(extensions.begin(), extensions.end(),
            [](const auto& a, const auto& b) { return std::strcmp(a.extensionName, b.extensionName) < 0; });
        const auto has = [&](std::string_view name) {
            return std::any_of(extensions.begin(), extensions.end(),
                [&](const VkExtensionProperties& extension) { return name == extension.extensionName; });
        };

        // Only a struct the device has may be chained.
        std::vector<const StructInfo*> infos;
        std::vector<std::vector<std::byte>> buffers;
        for (const StructInfo& info : deviceStructs())
        {
            const bool present = info.mExtension.empty()
                ? info.mVersion <= queriedVersion
                : has(info.mExtension) && (info.mPromoted == 0 || queriedVersion < info.mPromoted);
            if (!present)
                continue;
            infos.push_back(&info);
            buffers.emplace_back(info.mSize);
        }
        std::array<std::byte*, 2> roots{};
        for (std::size_t i = 0; i < infos.size(); ++i)
        {
            std::byte* data = buffers[i].data();
            std::memcpy(data, &infos[i]->mType, sizeof(VkStructureType));
            const bool root = infos[i]->mType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2
                || infos[i]->mType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
            std::byte*& head = roots[infos[i]->mFeatures ? 0 : 1];
            if (root)
                head = data;
            else
            {
                // Link it behind the root, which leads the table.
                constexpr std::size_t next = offsetof(VkBaseOutStructure, pNext);
                std::memcpy(data + next, head + next, sizeof(void*));
                std::memcpy(head + next, &data, sizeof(void*));
            }
        }
        vkGetPhysicalDeviceFeatures2(device, reinterpret_cast<VkPhysicalDeviceFeatures2*>(roots[0]));
        vkGetPhysicalDeviceProperties2(device, reinterpret_cast<VkPhysicalDeviceProperties2*>(roots[1]));
        // The first query counted the layouts; the second fills them.
        std::vector<std::vector<VkImageLayout>> layouts;
        for (std::size_t i = 0; i < infos.size(); ++i)
            for (const Field& field : infos[i]->mFields)
                if (field.mType == FieldType::Layouts)
                {
                    const VkImageLayout* list
                        = layouts.emplace_back(read<std::uint32_t>(buffers[i].data() + field.mLength)).data();
                    std::memcpy(buffers[i].data() + field.mOffset, &list, sizeof(list));
                }
        if (!layouts.empty())
            vkGetPhysicalDeviceProperties2(device, reinterpret_cast<VkPhysicalDeviceProperties2*>(roots[1]));
        reinterpret_cast<VkPhysicalDeviceProperties2*>(roots[1])->properties.apiVersion = queriedVersion;

        Diagnostics::Json json;
        json.beginObject();
        json.key("extensions").beginObject();
        for (const VkExtensionProperties& extension : extensions)
            json.key(extension.extensionName).integer(std::uint64_t{ extension.specVersion });
        json.endObject();
        for (const bool features : { true, false })
        {
            json.key(features ? "features" : "properties").beginObject();
            for (std::size_t i = 0; i < infos.size(); ++i)
                if (infos[i]->mFeatures == features)
                    writeFields(json.key(infos[i]->mName), infos[i]->mFields, buffers[i].data());
            json.endObject();
        }
        const bool flags2 = base.apiVersion >= VK_API_VERSION_1_3 || has(VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME);
        writeFormats(json.key("formats"), device, flags2);
        json.endObject();
        return json.text();
    }

    std::string profileDocument(
        std::string_view capabilities, std::string_view deviceName, std::uint32_t apiVersion, std::string_view comment)
    {
        std::string name = "VP_OPENMW_";
        for (const char c : deviceName)
            name += std::isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_';

        Diagnostics::Json json;
        json.beginObject();
        json.pair("$schema", "https://schema.khronos.org/vulkan/profiles-0.8-latest.json#");
        json.key("capabilities").beginObject().key("device").raw(capabilities).endObject();
        json.key("profiles").beginObject().key(name).beginObject();
        json.key("version").integer(std::uint64_t{ 1 });
        json.pair("api-version",
            std::format("{}.{}.{}", VK_API_VERSION_MAJOR(apiVersion), VK_API_VERSION_MINOR(apiVersion),
                VK_API_VERSION_PATCH(apiVersion)));
        json.pair("label", deviceName);
        json.pair("description", "Exported by OpenMW");
        json.key("contributors").beginObject().endObject();
        json.key("history").beginArray().beginObject();
        json.key("revision").integer(std::uint64_t{ 1 });
        json.pair("date", Diagnostics::utcTimestamp().substr(0, 10));
        json.pair("author", "OpenMW");
        json.pair("comment", comment);
        json.endObject().endArray();
        json.key("capabilities").beginArray().value("device").endArray();
        json.endObject().endObject();
        json.endObject();
        return json.text();
    }
}
