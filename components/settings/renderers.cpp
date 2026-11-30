#include "renderers.hpp"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <memory>
#include <ranges>

#include <components/debug/debuglog.hpp>
#include <components/version/version.hpp>

#include "settings.hpp"

#ifdef OPENMW_USE_VULKAN
#include <components/vulkan/device.hpp>
#endif

namespace Settings
{
#ifdef OPENMW_USE_VULKAN
    namespace
    {
        Vulkan::Entry vulkanEntry(RendererEntry entry)
        {
            switch (entry)
            {
                case RendererEntry::Vulkan14:
                    return Vulkan::Entry::Vulkan14;
                case RendererEntry::Vulkan13:
                    return Vulkan::Entry::Vulkan13;
                case RendererEntry::Vulkan12:
                    return Vulkan::Entry::Vulkan12;
                case RendererEntry::OpenGL:
                    break;
            }
            return Vulkan::Entry::Vulkan14;
        }
    }
#endif

    std::string_view rendererLabel(RendererEntry entry)
    {
        for (const auto& info : rendererEntries())
            if (info.mEntry == entry)
                return info.mLabel;
        return {};
    }

    RendererEntry rendererForBuild(RendererEntry requested, bool vulkan)
    {
        return vulkan ? requested : RendererEntry::OpenGL;
    }

    std::optional<ValidationModes> parseValidationModes(std::string_view list)
    {
        ValidationModes modes;
        for (const auto part : std::views::split(list, ','))
        {
            const std::string_view word(part.begin(), part.end());
            if (word == "core")
                modes.mCore = true;
            else if (word == "sync")
                modes.mSync = true;
            else if (word == "gpu")
                modes.mGpu = true;
            else if (!word.empty())
                return std::nullopt;
        }
        return modes;
    }

    std::string validationModesName(const ValidationModes& modes)
    {
        std::string text;
        if (modes.mCore)
            text += ",core";
        if (modes.mSync)
            text += ",sync";
        if (modes.mGpu)
            text += ",gpu";
        return text.empty() ? text : text.substr(1);
    }

    bool RendererSupport::available() const
    {
        return mEntry == RendererEntry::OpenGL || std::any_of(mDevices.begin(), mDevices.end(), [](const auto& device) {
            return device.mMissing.empty();
        });
    }

    std::string refusalReason(const EntryProbe& probe, RendererEntry entry)
    {
        for (const RendererSupport& support : probe)
            if (support.mEntry == entry && !support.available())
                return support.mReason;
        return {};
    }

    bool rendererListed(
        const RendererInfo& info, const EntryProbe& earlier, RendererEntry requested, RendererEntry running)
    {
        if (info.mListed || info.mEntry == requested || info.mEntry == running)
            return true;
        // Stands in for the refused entry before it.
        return !earlier.empty() && !earlier.back().available();
    }

    EntryProbe probeEntries(RendererEntry requested, RendererEntry running, const Vulkan::Instance* live)
    {
        EntryProbe result;
        for (const auto& info : rendererEntries())
        {
            if (!rendererListed(info, result, requested, running))
                continue;
            RendererSupport support;
            support.mEntry = info.mEntry;
            if (info.mEntry != RendererEntry::OpenGL)
            {
#ifdef OPENMW_USE_VULKAN
                try
                {
                    Vulkan::InstanceOptions options;
                    options.mDebugUtils = false;
                    options.mEntry = vulkanEntry(info.mEntry);
                    std::unique_ptr<Vulkan::Instance> instance;
                    const bool reuse = live != nullptr && live->entry() == options.mEntry;
                    if (!reuse)
                        instance = std::make_unique<Vulkan::Instance>(options);
                    const Vulkan::Instance& source = reuse ? *live : *instance;
                    for (std::size_t i = 0; i < source.devices().size(); ++i)
                    {
                        const auto probe = Vulkan::probeDevice(source, source.devices()[i], VK_NULL_HANDLE);
                        RendererDevice device;
                        device.mIndex = static_cast<int>(i);
                        device.mName = source.describe(i).mName;
                        device.mMissing = probe.mMissing;
                        if (!probe.mQueueFamily)
                            device.mMissing.emplace_back("graphics queue");
                        support.mDevices.push_back(std::move(device));
                    }
                    if (support.mDevices.empty())
                        support.mReason = "No Vulkan devices";
                    else if (!support.available())
                        for (const auto& device : support.mDevices)
                        {
                            if (!support.mReason.empty())
                                support.mReason += "; ";
                            support.mReason += device.mName + ": ";
                            for (const auto& missing : device.mMissing)
                            {
                                if (support.mReason.back() != ' ')
                                    support.mReason += ", ";
                                support.mReason += missing;
                            }
                        }
                }
                catch (const std::exception& error)
                {
                    support.mReason = error.what();
                }
#else
                (void)live;
                support.mReason = "This build has no Vulkan renderer";
#endif
            }
            result.push_back(std::move(support));
        }
        return result;
    }

    const std::shared_future<EntryProbe>& entryProbe(
        RendererEntry requested, RendererEntry running, const Vulkan::Instance* live)
    {
        static std::shared_future<EntryProbe> result;
        if (!result.valid())
        {
            if (live != nullptr)
            {
                std::promise<EntryProbe> ready;
                ready.set_value(probeEntries(requested, running, live));
                result = ready.get_future().share();
            }
            else
                result = std::async(std::launch::async, [=] { return probeEntries(requested, running); }).share();
        }
        return result;
    }

    std::string currentBuild()
    {
        const std::string_view commit = Version::getCommitHash();
        // Builds without git still differ between builds.
        const std::string_view build = commit.empty() ? std::string_view(__DATE__ " " __TIME__) : commit;
        return std::string(Version::getVersion()) + " " + std::string(build);
    }

    RendererStatus readRendererStatus(const std::filesystem::path& path)
    {
        RendererStatus result;
        std::ifstream stream(path);
        if (!(stream >> std::quoted(result.mRequested) >> std::quoted(result.mActual) >> std::quoted(result.mOutcome)
                >> std::quoted(result.mReason)))
            return {};
        std::size_t count = 0;
        if (!(stream >> count) || count > rendererEntries().size())
            return {};
        for (std::size_t i = 0; i < count; ++i)
        {
            std::string entry;
            if (!(stream >> std::quoted(entry)))
                return {};
            result.mBlocked.push_back(std::move(entry));
        }
        result.mBuild.clear();
        stream >> std::quoted(result.mBuild);
        return result;
    }

    void writeRendererStatus(const std::filesystem::path& path, const RendererStatus& status)
    {
        std::ofstream stream(path);
        stream << std::quoted(status.mRequested) << '\n'
               << std::quoted(status.mActual) << '\n'
               << std::quoted(status.mOutcome) << '\n'
               << std::quoted(status.mReason) << '\n'
               << status.mBlocked.size() << '\n';
        for (const auto& entry : status.mBlocked)
            stream << std::quoted(entry) << '\n';
        stream << std::quoted(status.mBuild) << '\n';
        if (!stream)
            Log(Debug::Warning) << "Cannot write renderer status: " << path;
    }

    bool skipRenderer(const RendererStatus& status, RendererEntry entry)
    {
        const auto name = rendererEntryName(entry);
        return entry != RendererEntry::OpenGL && status.mBuild == currentBuild()
            && ((status.mOutcome == "starting" && status.mActual == name)
                || std::find(status.mBlocked.begin(), status.mBlocked.end(), name) != status.mBlocked.end());
    }
}
