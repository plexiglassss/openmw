#ifndef OPENMW_COMPONENTS_SETTINGS_RENDERERS_H
#define OPENMW_COMPONENTS_SETTINGS_RENDERERS_H

#include "rendererentry.hpp"

#include <array>
#include <filesystem>
#include <future>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Vulkan
{
    class Instance;
}

namespace Settings
{
    struct RendererInfo
    {
        RendererEntry mEntry;
        std::string_view mLabel;
        /// Listed without being requested, running or standing in.
        bool mListed;
    };

    constexpr std::array<RendererInfo, 4> rendererEntries()
    {
        return { { { RendererEntry::Vulkan14, "Vulkan 1.4", true }, { RendererEntry::Vulkan13, "Vulkan 1.3", true },
            { RendererEntry::Vulkan12, "Vulkan 1.2", false }, { RendererEntry::OpenGL, "OpenGL", true } } };
    }

    std::string_view rendererLabel(RendererEntry entry);

#ifdef OPENMW_USE_VULKAN
    inline constexpr bool vulkanBuilt = true;
#else
    inline constexpr bool vulkanBuilt = false;
#endif

    /// A build without Vulkan starts OpenGL for any request.
    RendererEntry rendererForBuild(RendererEntry requested, bool vulkan = vulkanBuilt);

    /// @return Nullopt for a word besides core, sync, gpu.
    std::optional<ValidationModes> parseValidationModes(std::string_view list);

    std::string validationModesName(const ValidationModes& modes);

    struct RendererDevice
    {
        int mIndex = -1;
        std::string mName;
        std::vector<std::string> mMissing;
    };

    struct RendererSupport
    {
        RendererEntry mEntry = RendererEntry::OpenGL;
        std::vector<RendererDevice> mDevices;
        std::string mReason;

        bool available() const;
    };

    using EntryProbe = std::vector<RendererSupport>;

    /// Unlisted entries join when requested, running, or after a refusal.
    bool rendererListed(
        const RendererInfo& info, const EntryProbe& earlier, RendererEntry requested, RendererEntry running);

    EntryProbe probeEntries(RendererEntry requested, RendererEntry running, const Vulkan::Instance* live = nullptr);
    /// The first call's entries decide the probe.
    const std::shared_future<EntryProbe>& entryProbe(RendererEntry requested = RendererEntry::OpenGL,
        RendererEntry running = RendererEntry::OpenGL, const Vulkan::Instance* live = nullptr);

    /// Why the probe refuses this entry; empty otherwise.
    std::string refusalReason(const EntryProbe& probe, RendererEntry entry);

    /// This build's version and commit, else its build time.
    std::string currentBuild();

    struct RendererStatus
    {
        std::string mRequested;
        std::string mActual;
        /// starting, switching or success.
        std::string mOutcome;
        std::string mReason;
        std::vector<std::string> mBlocked;
        /// Empty when the file has no build field.
        std::string mBuild = currentBuild();
    };

    RendererStatus readRendererStatus(const std::filesystem::path& path);
    void writeRendererStatus(const std::filesystem::path& path, const RendererStatus& status);
    /// Skips hold only within the build that recorded them.
    bool skipRenderer(const RendererStatus& status, RendererEntry entry);
}

#endif
