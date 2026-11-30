#ifndef OPENMW_COMPONENTS_VULKAN_DEVICEPROFILE_H
#define OPENMW_COMPONENTS_VULKAN_DEVICEPROFILE_H

#include "devicetable.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Diagnostics
{
    class Json;
}

namespace Vulkan
{
    /// Writes one queried struct as a JSON object.
    void writeFields(Diagnostics::Json& json, std::span<const Field> fields, const std::byte* data);

    /// The device as a Profiles capabilities block; startup only.
    std::string deviceCapabilities(VkPhysicalDevice device, std::uint32_t apiVersion);

    /// A Profiles layer file around one capabilities block.
    std::string profileDocument(
        std::string_view capabilities, std::string_view deviceName, std::uint32_t apiVersion, std::string_view comment);
}

#endif
