#ifndef OPENMW_COMPONENTS_VULKAN_INSTANCE_H
#define OPENMW_COMPONENTS_VULKAN_INSTANCE_H

#include "addresstable.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <vulkan/vulkan_core.h>

#include <components/diagnostics/messagelog.hpp>
#include <components/settings/rendererentry.hpp>

namespace Vulkan
{
    /// The renderer entries of the Video page.
    enum class Entry
    {
        Vulkan14,
        Vulkan13,
        Vulkan12,
    };

    std::uint32_t entryVersion(Entry entry);

    std::string_view entryName(Entry entry);

    std::string resultName(VkResult result);

    class OutOfMemory : public std::runtime_error
    {
    public:
        using std::runtime_error::runtime_error;
    };

    /// @note Throws unless the result is VK_SUCCESS.
    void check(VkResult result, std::string_view what);

    void check(VkResult result, std::string_view what, std::string_view owner, VkDeviceSize bytes);

    /// @note Asks the loader, no instance needed.
    bool hasInstanceExtension(std::string_view name);

    /// Only dispatchable handles are pointers.
    template <class T>
    std::uint64_t objectHandle(T handle)
    {
        if constexpr (std::is_pointer_v<T>)
            return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
        else
            return static_cast<std::uint64_t>(handle);
    }

    struct InstanceOptions
    {
        /// Surface extensions from the window system.
        std::vector<const char*> mWindowExtensions;
        Settings::ValidationModes mValidation;
        /// A Profiles layer file the device reports instead.
        std::filesystem::path mProfile;
        /// Turns on the costly diagnostics, vendor extensions included.
        bool mFullDiagnostics = false;
        bool mDebugUtils = true;
        Entry mEntry = Entry::Vulkan14;
    };

    /// The layers an instance runs and their settings.
    struct LayerReport
    {
        /// Nearest the application first.
        std::vector<std::string> mEnabled;
        std::vector<std::string> mSettings;
        /// Variables that override the settings above.
        std::vector<std::string> mEnvironment;
        Settings::ValidationModes mValidation;
        std::filesystem::path mProfile;
    };

    struct MemoryHeapInfo
    {
        VkDeviceSize mSize = 0;
        VkDeviceSize mBudget = 0;
        VkDeviceSize mUsage = 0;
        VkMemoryHeapFlags mFlags = 0;
    };

    /// Usage and budget stay zero without VK_EXT_memory_budget.
    std::vector<MemoryHeapInfo> memoryHeaps(VkPhysicalDevice device, bool budgetKnown);

    struct MemoryTypeInfo
    {
        std::uint32_t mHeap = 0;
        VkMemoryPropertyFlags mFlags = 0;
    };

    /// What the launcher and capture identity print.
    struct DeviceDescription
    {
        std::string mName;
        std::string mDriverName;
        std::string mDriverInfo;
        std::string mConformance;
        std::string mPipelineCacheUuid;
        std::vector<std::string> mExtensions;
        std::vector<MemoryHeapInfo> mHeaps;
        std::vector<MemoryTypeInfo> mMemoryTypes;
        std::uint32_t mVendorId = 0;
        std::uint32_t mDeviceId = 0;
        std::uint32_t mApiVersion = 0;
        std::uint32_t mMaxArrayLayers = 0;
        VkDriverId mDriverId = VK_DRIVER_ID_MAX_ENUM;
        VkPhysicalDeviceType mType = VK_PHYSICAL_DEVICE_TYPE_OTHER;
        bool mBudgetKnown = false;
    };

    using DebugMessage = Diagnostics::DebugMessage;

    class Instance
    {
    public:
        explicit Instance(const InstanceOptions& options);

        ~Instance();

        Instance(const Instance&) = delete;

        Instance& operator=(const Instance&) = delete;

        VkInstance handle() const { return mInstance; }

        Entry entry() const { return mEntry; }

        std::uint32_t version() const { return mVersion; }

        bool debugUtils() const { return mDebugUtils; }

        bool validation() const { return mLayers.mValidation.any(); }

        bool fullDiagnostics() const { return mFullDiagnostics; }

        const LayerReport& layers() const { return mLayers; }

        bool hasExtension(std::string_view name) const;

        /// @note What this instance turned on.
        bool enabled(std::string_view name) const;

        const std::vector<std::string>& enabledExtensions() const { return mEnabled; }

        const std::vector<VkPhysicalDevice>& devices() const { return mDevices; }

        DeviceDescription describe(std::size_t index) const;

        std::vector<DebugMessage> messages() const { return mMessages.counts(); }

        const Diagnostics::MessageLog& messageLog() const { return mMessages; }

        /// Bound device addresses; null without full diagnostics.
        const AddressTable* addresses() const { return mAddresses.get(); }

        /// Fills the table; a device with the reports calls it.
        void hearBindings() const;

        /// @note Does nothing without debug utils.
        void setName(VkDevice device, std::uint64_t object, VkObjectType type, std::string_view name) const;

        void label(VkCommandBuffer buffer, std::string_view name) const;

        void endLabel(VkCommandBuffer buffer) const;

    private:
        /// Destroys whatever the constructor built.
        void release();

        /// Keeps a reported address range in the table.
        void noteBinding(const VkDebugUtilsMessengerCallbackDataEXT& data);

        static VKAPI_ATTR VkBool32 VKAPI_CALL report(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
            VkDebugUtilsMessageTypeFlagsEXT types, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user);

        VkInstance mInstance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT mMessenger = VK_NULL_HANDLE;
        mutable VkDebugUtilsMessengerEXT mBindingMessenger = VK_NULL_HANDLE;
        PFN_vkSetDebugUtilsObjectNameEXT mSetObjectName = nullptr;
        PFN_vkCmdBeginDebugUtilsLabelEXT mBeginLabel = nullptr;
        PFN_vkCmdEndDebugUtilsLabelEXT mEndLabel = nullptr;
        PFN_vkDestroyDebugUtilsMessengerEXT mDestroyMessenger = nullptr;
        std::vector<VkPhysicalDevice> mDevices;
        std::vector<std::string> mExtensions;
        std::vector<std::string> mEnabled;
        Diagnostics::MessageLog mMessages;
        std::unique_ptr<AddressTable> mAddresses;
        LayerReport mLayers;
        std::uint32_t mVersion = 0;
        Entry mEntry = Entry::Vulkan14;
        bool mDebugUtils = false;
        bool mFullDiagnostics = false;
    };
}

#endif
