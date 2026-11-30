#ifndef OPENMW_COMPONENTS_DIAGNOSTICS_IDENTITY_H
#define OPENMW_COMPONENTS_DIAGNOSTICS_IDENTITY_H

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Diagnostics
{
    // Startup facts the capture sections read.
    struct Runtime
    {
        std::string mRendererEntry = "opengl";
        std::string mRendererRequested;
        std::string mRendererReason;
        /// The device block a Vulkan entry writes.
        std::string mDeviceJson;
        /// Its features, limits and formats, as a Profiles file.
        std::string mDeviceProfile;
        std::string mDeviceName;
        std::string mDriver;
        /// The largest device-local heap, in bytes.
        std::uint64_t mDeviceMemory = 0;
        /// Device-local bytes the driver grants this process.
        std::uint64_t mDeviceBudget = 0;
        /// Layers one image array may hold.
        std::uint32_t mMaxArrayLayers = 0;
        bool mDiscrete = false;
        std::string mApiVersion;
        std::vector<std::string> mFallbackChain;
        std::string mGlVendor;
        std::string mGlRenderer;
        std::string mGlVersion;
        std::string mGlShadingLanguage;
        int mGlContextFlags = 0;
        bool mHeadless = false;
        /// Each overridden "Category/name" with its value.
        std::vector<std::pair<std::string, std::string>> mCommandLineSettings;
    };

    Runtime& runtime();

    // Host memory this process holds, in bytes.
    struct ProcessMemory
    {
        /// Resident pages, the working set.
        std::uint64_t mWorkingSet = 0;
        /// Private commit; on Linux anonymous resident plus swapped.
        std::uint64_t mPrivate = 0;
    };

    /// Zero where the platform has no reader.
    ProcessMemory processMemory();

    std::string buildIdentity();
    std::string hostIdentity();
    std::string rendererIdentity();

    // The build line of the watermark.
    std::string buildStamp();

    /// Replaces each whole home path in the text with "~".
    std::string maskHome(std::string_view text);

    /// maskHome within the text; allocates nothing.
    /// @return The bytes left.
    std::size_t maskHomeInPlace(std::span<char> text, std::size_t used);

    /// The UTC wall time, ISO 8601; allocates nothing.
    std::size_t writeUtcNow(std::span<char> room);

    std::string utcTimestamp();
}

#endif
