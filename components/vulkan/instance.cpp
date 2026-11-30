#include "instance.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <format>
#include <stdexcept>

#include <components/debug/debuglog.hpp>
#include <components/files/conversion.hpp>
#include <components/version/version.hpp>

namespace
{

    constexpr const char* sValidationLayer = "VK_LAYER_KHRONOS_validation";

    constexpr const char* sProfilesLayer = "VK_LAYER_KHRONOS_profiles";

    /// Variables the layers read before the settings passed here.
    constexpr std::array sLayerVariables = { "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE",
        "VK_LOADER_LAYERS_DISABLE", "VK_LAYER_SETTINGS_PATH", "VK_KHRONOS_VALIDATION_VALIDATE_CORE",
        "VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "VK_KHRONOS_VALIDATION_GPUAV_ENABLE", "VK_KHRONOS_PROFILES_PROFILE_DIRS",
        "VK_KHRONOS_PROFILES_PROFILE_FILE", "VK_KHRONOS_PROFILES_PROFILE_NAME",
        "VK_KHRONOS_PROFILES_SIMULATE_CAPABILITIES", "VK_KHRONOS_PROFILES_DEFAULT_FEATURE_VALUES" };

    /// Settings kept alive through instance creation.
    class LayerSettings
    {
    public:
        void set(const char* layer, const char* name, bool value)
        {
            mSwitches.push_back(value ? VK_TRUE : VK_FALSE);
            add(layer, name, VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &mSwitches.back());
            mText.push_back(std::format("{} {}={}", layer, name, value));
        }

        void setList(const char* layer, const char* name, std::vector<const char*> values)
        {
            const std::vector<const char*>& list = mLists.emplace_back(std::move(values));
            add(layer, name, VK_LAYER_SETTING_TYPE_STRING_EXT, list.size(), list.data());
            std::string text;
            for (const char* value : list)
                text += (text.empty() ? "" : ",") + std::string(value);
            mText.push_back(std::format("{} {}={}", layer, name, text));
        }

        const std::vector<VkLayerSettingEXT>& settings() const { return mSettings; }

        std::vector<std::string>& text() { return mText; }

        void note(const char* layer, const char* name, bool value)
        {
            mText.push_back(std::format("{} {}={}", layer, name, value));
        }

    private:
        void add(const char* layer, const char* name, VkLayerSettingTypeEXT type, std::size_t count, const void* values)
        {
            mSettings.push_back(VkLayerSettingEXT{ layer, name, type, static_cast<std::uint32_t>(count), values });
        }

        std::vector<VkLayerSettingEXT> mSettings;
        std::deque<VkBool32> mSwitches;
        std::deque<std::vector<const char*>> mLists;
        std::vector<std::string> mText;
    };

    std::uint32_t applicationVersion()
    {
        std::array<std::uint32_t, 3> parts{ 0, 0, 0 };
        const std::string_view version = Version::getVersion();
        std::size_t begin = 0;
        for (std::uint32_t& part : parts)
        {
            const std::size_t end = std::min(version.find('.', begin), version.size());
            std::from_chars(version.data() + begin, version.data() + end, part);
            if (end == version.size())
                break;
            begin = end + 1;
        }
        return VK_MAKE_API_VERSION(0, parts[0], parts[1], parts[2]);
    }

    std::vector<std::string> instanceExtensions()
    {
        std::uint32_t count = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> properties(count);
        vkEnumerateInstanceExtensionProperties(nullptr, &count, properties.data());
        std::vector<std::string> names;
        names.reserve(properties.size());
        for (const VkExtensionProperties& property : properties)
            names.emplace_back(property.extensionName);
        return names;
    }

    bool hasLayer(const char* name)
    {
        std::uint32_t count = 0;
        vkEnumerateInstanceLayerProperties(&count, nullptr);
        std::vector<VkLayerProperties> layers(count);
        vkEnumerateInstanceLayerProperties(&count, layers.data());
        for (const VkLayerProperties& layer : layers)
            if (std::strcmp(layer.layerName, name) == 0)
                return true;
        return false;
    }

    bool layerHasExtension(const char* layer, std::string_view name)
    {
        std::uint32_t count = 0;
        vkEnumerateInstanceExtensionProperties(layer, &count, nullptr);
        std::vector<VkExtensionProperties> properties(count);
        vkEnumerateInstanceExtensionProperties(layer, &count, properties.data());
        for (const VkExtensionProperties& property : properties)
            if (property.extensionName == name)
                return true;
        return false;
    }

    bool layerTakesSettings(const char* layer)
    {
        return layerHasExtension(layer, VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
    }

    std::string joined(const std::vector<std::string>& items)
    {
        std::string text;
        for (const std::string& item : items)
            text += (text.empty() ? "" : ", ") + item;
        return text;
    }

    std::vector<std::string> layerEnvironment()
    {
        std::vector<std::string> found;
        for (const char* name : sLayerVariables)
            if (const char* value = std::getenv(name))
                found.push_back(std::format("{}={}", name, value));
        return found;
    }

    std::string formatUuid(const std::uint8_t* bytes, std::size_t size)
    {
        std::string text;
        text.reserve(size * 2);
        for (std::size_t i = 0; i < size; ++i)
            text += std::format("{:02x}", bytes[i]);
        return text;
    }
}

namespace Vulkan
{
    std::uint32_t entryVersion(Entry entry)
    {
        switch (entry)
        {
            case Entry::Vulkan14:
                return VK_API_VERSION_1_4;
            case Entry::Vulkan13:
                return VK_API_VERSION_1_3;
            case Entry::Vulkan12:
                return VK_API_VERSION_1_2;
        }
        return VK_API_VERSION_1_2;
    }

    std::string_view entryName(Entry entry)
    {
        switch (entry)
        {
            case Entry::Vulkan14:
                return "vulkan 1.4";
            case Entry::Vulkan13:
                return "vulkan 1.3";
            case Entry::Vulkan12:
                return "vulkan 1.2";
        }
        return "vulkan 1.2";
    }

    std::string resultName(VkResult result)
    {
        switch (result)
        {
            case VK_SUCCESS:
                return "VK_SUCCESS";
            case VK_NOT_READY:
                return "VK_NOT_READY";
            case VK_TIMEOUT:
                return "VK_TIMEOUT";
            case VK_INCOMPLETE:
                return "VK_INCOMPLETE";
            case VK_SUBOPTIMAL_KHR:
                return "VK_SUBOPTIMAL_KHR";
            case VK_ERROR_OUT_OF_HOST_MEMORY:
                return "VK_ERROR_OUT_OF_HOST_MEMORY";
            case VK_ERROR_OUT_OF_DEVICE_MEMORY:
                return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
            case VK_ERROR_INITIALIZATION_FAILED:
                return "VK_ERROR_INITIALIZATION_FAILED";
            case VK_ERROR_DEVICE_LOST:
                return "VK_ERROR_DEVICE_LOST";
            case VK_ERROR_LAYER_NOT_PRESENT:
                return "VK_ERROR_LAYER_NOT_PRESENT";
            case VK_ERROR_EXTENSION_NOT_PRESENT:
                return "VK_ERROR_EXTENSION_NOT_PRESENT";
            case VK_ERROR_FEATURE_NOT_PRESENT:
                return "VK_ERROR_FEATURE_NOT_PRESENT";
            case VK_ERROR_INCOMPATIBLE_DRIVER:
                return "VK_ERROR_INCOMPATIBLE_DRIVER";
            case VK_ERROR_FORMAT_NOT_SUPPORTED:
                return "VK_ERROR_FORMAT_NOT_SUPPORTED";
            case VK_ERROR_SURFACE_LOST_KHR:
                return "VK_ERROR_SURFACE_LOST_KHR";
            case VK_ERROR_OUT_OF_DATE_KHR:
                return "VK_ERROR_OUT_OF_DATE_KHR";
            default:
                return std::format("VkResult {}", static_cast<int>(result));
        }
    }

    bool hasInstanceExtension(std::string_view name)
    {
        const std::vector<std::string> names = instanceExtensions();
        return std::find(names.begin(), names.end(), name) != names.end();
    }

    void check(VkResult result, std::string_view what)
    {
        if (result != VK_SUCCESS)
        {
            const std::string message = std::format("{} failed: {}", what, resultName(result));
            if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY)
                throw OutOfMemory(message);
            throw std::runtime_error(message);
        }
    }

    void check(VkResult result, std::string_view what, std::string_view owner, VkDeviceSize bytes)
    {
        if (result != VK_SUCCESS)
        {
            const std::string message
                = std::format("{} failed: {} ({}; {} bytes)", what, resultName(result), owner, bytes);
            if (result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY)
                throw OutOfMemory(message);
            throw std::runtime_error(message);
        }
    }

    Instance::Instance(const InstanceOptions& options)
        : mExtensions(instanceExtensions())
        , mEntry(options.mEntry)
        , mFullDiagnostics(options.mFullDiagnostics)
    {
        std::uint32_t supported = VK_API_VERSION_1_0;
        if (vkEnumerateInstanceVersion(&supported) != VK_SUCCESS)
            supported = VK_API_VERSION_1_0;
        // A 1.1 loader takes newer versions for newer devices.
        mVersion = supported >= VK_API_VERSION_1_1 ? entryVersion(options.mEntry) : VK_API_VERSION_1_0;

        const std::string application = std::format("OpenMW {}", Version::getVersion());
        VkApplicationInfo applicationInfo{};
        applicationInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        applicationInfo.pApplicationName = application.c_str();
        applicationInfo.applicationVersion = applicationVersion();
        applicationInfo.pEngineName = "OpenMW";
        applicationInfo.engineVersion = applicationInfo.applicationVersion;
        applicationInfo.apiVersion = mVersion;

        std::vector<const char*> extensions = options.mWindowExtensions;
        mDebugUtils = options.mDebugUtils && hasExtension(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        if (mDebugUtils)
            extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        // Full diagnostics ask a surface for its present stages.
        constexpr std::string_view capabilities = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
        const auto listed
            = [&](std::string_view name) { return std::ranges::find(extensions, name) != extensions.end(); };
        if (mFullDiagnostics && hasExtension(capabilities) && listed(VK_KHR_SURFACE_EXTENSION_NAME)
            && !listed(capabilities))
            extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);

        VkInstanceCreateFlags flags = 0;
        if (hasExtension(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME))
        {
            extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }

        // Validation sits above the profile, so it checks that device.
        std::vector<const char*> layers;
        LayerSettings settings;
        std::vector<VkValidationFeatureEnableEXT> enabledValidation;
        std::vector<VkValidationFeatureDisableEXT> disabledValidation;
        bool usesValidationFeatures = false;
        const std::string profile = Files::pathToUnicodeString(options.mProfile);
        if (options.mValidation.any())
        {
            if (hasLayer(sValidationLayer))
            {
                layers.push_back(sValidationLayer);
                mLayers.mValidation = options.mValidation;
                if (layerTakesSettings(sValidationLayer))
                {
                    settings.set(sValidationLayer, "validate_core", options.mValidation.mCore);
                    settings.set(sValidationLayer, "stateless_param", options.mValidation.mCore);
                    settings.set(sValidationLayer, "object_lifetime", options.mValidation.mCore);
                    settings.set(sValidationLayer, "validate_sync", options.mValidation.mSync);
                    settings.set(sValidationLayer, "gpuav_enable", options.mValidation.mGpu);
                }
                else
                {
                    const bool needsFeatures
                        = !options.mValidation.mCore || options.mValidation.mSync || options.mValidation.mGpu;
                    if (needsFeatures
                        && !layerHasExtension(sValidationLayer, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME))
                        throw std::runtime_error("Vulkan validation layer cannot configure requested checks");
                    usesValidationFeatures = needsFeatures;
                    if (usesValidationFeatures)
                        extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
                    if (options.mValidation.mSync)
                        enabledValidation.push_back(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
                    if (options.mValidation.mGpu)
                        enabledValidation.push_back(VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT);
                    if (!options.mValidation.mCore)
                    {
                        disabledValidation.push_back(VK_VALIDATION_FEATURE_DISABLE_API_PARAMETERS_EXT);
                        disabledValidation.push_back(VK_VALIDATION_FEATURE_DISABLE_OBJECT_LIFETIMES_EXT);
                        disabledValidation.push_back(VK_VALIDATION_FEATURE_DISABLE_CORE_CHECKS_EXT);
                    }
                    settings.note(sValidationLayer, "validate_core", options.mValidation.mCore);
                    settings.note(sValidationLayer, "stateless_param", options.mValidation.mCore);
                    settings.note(sValidationLayer, "object_lifetime", options.mValidation.mCore);
                    settings.note(sValidationLayer, "validate_sync", options.mValidation.mSync);
                    settings.note(sValidationLayer, "gpuav_enable", options.mValidation.mGpu);
                }
            }
            else
                Log(Debug::Warning) << "Vulkan validation layer is not installed";
        }
        if (!options.mProfile.empty())
        {
            if (!std::filesystem::is_regular_file(options.mProfile))
                throw std::runtime_error("The Vulkan profile file does not exist");
            if (hasLayer(sProfilesLayer))
            {
                layers.push_back(sProfilesLayer);
                mLayers.mProfile = options.mProfile;
                settings.setList(sProfilesLayer, "profile_dirs", { profile.c_str() });
                settings.set(sProfilesLayer, "profile_validation", true);
                settings.setList(sProfilesLayer, "simulate_capabilities",
                    { "SIMULATE_API_VERSION_BIT", "SIMULATE_FEATURES_BIT", "SIMULATE_PROPERTIES_BIT",
                        "SIMULATE_EXTENSIONS_BIT", "SIMULATE_FORMATS_BIT" });
                // Features the file omits read false.
                settings.setList(sProfilesLayer, "default_feature_values", { "DEFAULT_FEATURE_VALUES_FALSE" });
                // The file's device, without Metal's portability limits.
                settings.set(sProfilesLayer, "emulate_portability", false);
            }
            else
                Log(Debug::Warning) << "Vulkan profiles layer is not installed";
        }
        mLayers.mEnabled.assign(layers.begin(), layers.end());
        mLayers.mEnvironment = layerEnvironment();

        VkLayerSettingsCreateInfoEXT settingsInfo{};
        settingsInfo.sType = VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT;
        settingsInfo.settingCount = static_cast<std::uint32_t>(settings.settings().size());
        settingsInfo.pSettings = settings.settings().data();
        const bool takesSettings = std::any_of(layers.begin(), layers.end(), layerTakesSettings);
        if (takesSettings)
            extensions.push_back(VK_EXT_LAYER_SETTINGS_EXTENSION_NAME);
        if (takesSettings || mLayers.mValidation.any())
            mLayers.mSettings = std::move(settings.text());
        else if (!layers.empty())
            Log(Debug::Warning) << "Vulkan layers take no settings here";
        if (!layers.empty())
            Log(Debug::Info) << "Vulkan layers " << joined(mLayers.mEnabled);
        for (const std::string& line : mLayers.mSettings)
            Log(Debug::Info) << "Vulkan layer setting " << line;
        if (!mLayers.mEnvironment.empty())
            Log(Debug::Warning) << "Vulkan layer variables set: " << joined(mLayers.mEnvironment);

        VkInstanceCreateInfo createInfo{};
        createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        createInfo.flags = flags;
        createInfo.pApplicationInfo = &applicationInfo;
        createInfo.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
        createInfo.ppEnabledLayerNames = layers.data();
        createInfo.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
        createInfo.ppEnabledExtensionNames = extensions.data();

        VkDebugUtilsMessengerCreateInfoEXT messengerInfo{};
        messengerInfo.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        messengerInfo.messageSeverity
            = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        messengerInfo.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
            | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        // A device with address reports adds its messenger.
        if (mFullDiagnostics && mDebugUtils)
            mAddresses = std::make_unique<AddressTable>();
        messengerInfo.pfnUserCallback = &Instance::report;
        messengerInfo.pUserData = this;
        // The messenger also covers instance creation.
        if (mDebugUtils)
            createInfo.pNext = &messengerInfo;
        if (takesSettings)
        {
            settingsInfo.pNext = createInfo.pNext;
            createInfo.pNext = &settingsInfo;
        }
        VkValidationFeaturesEXT validationInfo{};
        validationInfo.sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT;
        validationInfo.enabledValidationFeatureCount = static_cast<std::uint32_t>(enabledValidation.size());
        validationInfo.pEnabledValidationFeatures = enabledValidation.data();
        validationInfo.disabledValidationFeatureCount = static_cast<std::uint32_t>(disabledValidation.size());
        validationInfo.pDisabledValidationFeatures = disabledValidation.data();
        if (usesValidationFeatures)
        {
            validationInfo.pNext = createInfo.pNext;
            createInfo.pNext = &validationInfo;
        }

        check(vkCreateInstance(&createInfo, nullptr, &mInstance), "vkCreateInstance");

        // No destructor runs for a failed constructor.
        try
        {
            mEnabled.assign(extensions.begin(), extensions.end());

            if (mDebugUtils)
            {
                mSetObjectName = reinterpret_cast<PFN_vkSetDebugUtilsObjectNameEXT>(
                    vkGetInstanceProcAddr(mInstance, "vkSetDebugUtilsObjectNameEXT"));
                mBeginLabel = reinterpret_cast<PFN_vkCmdBeginDebugUtilsLabelEXT>(
                    vkGetInstanceProcAddr(mInstance, "vkCmdBeginDebugUtilsLabelEXT"));
                mEndLabel = reinterpret_cast<PFN_vkCmdEndDebugUtilsLabelEXT>(
                    vkGetInstanceProcAddr(mInstance, "vkCmdEndDebugUtilsLabelEXT"));
                mDestroyMessenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                    vkGetInstanceProcAddr(mInstance, "vkDestroyDebugUtilsMessengerEXT"));
                const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                    vkGetInstanceProcAddr(mInstance, "vkCreateDebugUtilsMessengerEXT"));
                if (create != nullptr)
                    check(create(mInstance, &messengerInfo, nullptr, &mMessenger), "vkCreateDebugUtilsMessengerEXT");
            }

            std::uint32_t count = 0;
            check(vkEnumeratePhysicalDevices(mInstance, &count, nullptr), "vkEnumeratePhysicalDevices");
            mDevices.resize(count);
            if (count > 0)
                check(vkEnumeratePhysicalDevices(mInstance, &count, mDevices.data()), "vkEnumeratePhysicalDevices");
        }
        catch (...)
        {
            release();
            throw;
        }
    }

    Instance::~Instance()
    {
        release();
    }

    void Instance::release()
    {
        if (mMessenger != VK_NULL_HANDLE && mDestroyMessenger != nullptr)
            mDestroyMessenger(mInstance, mMessenger, nullptr);
        if (mBindingMessenger != VK_NULL_HANDLE && mDestroyMessenger != nullptr)
            mDestroyMessenger(mInstance, mBindingMessenger, nullptr);
        if (mInstance != VK_NULL_HANDLE)
            vkDestroyInstance(mInstance, nullptr);
    }

    bool Instance::hasExtension(std::string_view name) const
    {
        return std::find(mExtensions.begin(), mExtensions.end(), name) != mExtensions.end();
    }

    bool Instance::enabled(std::string_view name) const
    {
        return std::find(mEnabled.begin(), mEnabled.end(), name) != mEnabled.end();
    }

    DeviceDescription Instance::describe(std::size_t index) const
    {
        const VkPhysicalDevice device = mDevices.at(index);

        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization)
        VkPhysicalDeviceDriverProperties driver{};
        driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &driver;
        vkGetPhysicalDeviceProperties2(device, &properties);

        DeviceDescription description;
        description.mName = properties.properties.deviceName;
        description.mVendorId = properties.properties.vendorID;
        description.mDeviceId = properties.properties.deviceID;
        description.mApiVersion = properties.properties.apiVersion;
        description.mMaxArrayLayers = properties.properties.limits.maxImageArrayLayers;
        description.mType = properties.properties.deviceType;
        description.mPipelineCacheUuid = formatUuid(properties.properties.pipelineCacheUUID, VK_UUID_SIZE);
        description.mDriverId = driver.driverID;
        description.mDriverName = driver.driverName;
        description.mDriverInfo = driver.driverInfo;
        description.mConformance = std::format("{}.{}.{}.{}", driver.conformanceVersion.major,
            driver.conformanceVersion.minor, driver.conformanceVersion.subminor, driver.conformanceVersion.patch);

        std::uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(device, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> extensions(count);
        vkEnumerateDeviceExtensionProperties(device, nullptr, &count, extensions.data());
        description.mExtensions.reserve(extensions.size());
        for (const VkExtensionProperties& extension : extensions)
            description.mExtensions.emplace_back(extension.extensionName);
        std::sort(description.mExtensions.begin(), description.mExtensions.end());

        description.mBudgetKnown = std::find(description.mExtensions.begin(), description.mExtensions.end(),
                                       VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)
            != description.mExtensions.end();

        description.mHeaps = memoryHeaps(device, description.mBudgetKnown);
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceMemoryProperties(device, &memory);
        for (std::uint32_t type = 0; type < memory.memoryTypeCount; ++type)
            description.mMemoryTypes.push_back(
                MemoryTypeInfo{ memory.memoryTypes[type].heapIndex, memory.memoryTypes[type].propertyFlags });

        return description;
    }

    std::vector<MemoryHeapInfo> memoryHeaps(VkPhysicalDevice device, bool budgetKnown)
    {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
        budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        VkPhysicalDeviceMemoryProperties2 memory{};
        memory.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
        if (budgetKnown)
            memory.pNext = &budget;
        vkGetPhysicalDeviceMemoryProperties2(device, &memory);

        std::vector<MemoryHeapInfo> heaps;
        heaps.reserve(memory.memoryProperties.memoryHeapCount);
        for (std::uint32_t heap = 0; heap < memory.memoryProperties.memoryHeapCount; ++heap)
        {
            MemoryHeapInfo info;
            info.mSize = memory.memoryProperties.memoryHeaps[heap].size;
            info.mFlags = memory.memoryProperties.memoryHeaps[heap].flags;
            if (budgetKnown)
            {
                info.mBudget = budget.heapBudget[heap];
                info.mUsage = budget.heapUsage[heap];
            }
            heaps.push_back(info);
        }
        return heaps;
    }

    void Instance::hearBindings() const
    {
        if (mAddresses == nullptr || mBindingMessenger != VK_NULL_HANDLE)
            return;
        const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(mInstance, "vkCreateDebugUtilsMessengerEXT"));
        if (create == nullptr)
            return;
        VkDebugUtilsMessengerCreateInfoEXT info{};
        info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT
            | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
            | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT;
        info.pfnUserCallback = &Instance::report;
        info.pUserData = const_cast<Instance*>(this);
        check(create(mInstance, &info, nullptr, &mBindingMessenger), "vkCreateDebugUtilsMessengerEXT");
    }

    void Instance::noteBinding(const VkDebugUtilsMessengerCallbackDataEXT& data)
    {
        const auto* next = static_cast<const VkBaseInStructure*>(data.pNext);
        while (next != nullptr && next->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT)
            next = next->pNext;
        if (next == nullptr || mAddresses == nullptr)
            return;
        const auto& binding = *reinterpret_cast<const VkDeviceAddressBindingCallbackDataEXT*>(next);
        const std::uint64_t object = data.objectCount > 0 ? data.pObjects[0].objectHandle : 0;
        const VkObjectType type = data.objectCount > 0 ? data.pObjects[0].objectType : VK_OBJECT_TYPE_UNKNOWN;
        if (binding.bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_UNBIND_EXT)
        {
            mAddresses->unbind(binding.baseAddress, type);
            return;
        }
        mAddresses->bind(object, type, binding.baseAddress, binding.size,
            (binding.flags & VK_DEVICE_ADDRESS_BINDING_INTERNAL_OBJECT_BIT_EXT) != 0);
    }

    void Instance::setName(VkDevice device, std::uint64_t object, VkObjectType type, std::string_view name) const
    {
        if (mAddresses != nullptr)
            mAddresses->name(object, name);
        if (mSetObjectName == nullptr)
            return;
        const std::string text(name);
        VkDebugUtilsObjectNameInfoEXT info{};
        info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
        info.objectType = type;
        info.objectHandle = object;
        info.pObjectName = text.c_str();
        mSetObjectName(device, &info);
    }

    void Instance::label(VkCommandBuffer buffer, std::string_view name) const
    {
        if (mBeginLabel == nullptr)
            return;
        const std::string text(name);
        VkDebugUtilsLabelEXT info{};
        info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
        info.pLabelName = text.c_str();
        mBeginLabel(buffer, &info);
    }

    void Instance::endLabel(VkCommandBuffer buffer) const
    {
        if (mEndLabel == nullptr)
            return;
        mEndLabel(buffer);
    }

    VkBool32 Instance::report(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT types,
        const VkDebugUtilsMessengerCallbackDataEXT* data, void* user)
    {
        Instance* instance = static_cast<Instance*>(user);
        if (instance == nullptr || data == nullptr)
            return VK_FALSE;
        if ((types & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) != 0)
        {
            instance->noteBinding(*data);
            return VK_FALSE;
        }

        const char* const id = data->pMessageIdName != nullptr ? data->pMessageIdName : "";
        const char* const text = data->pMessage != nullptr ? data->pMessage : "";
        if (!instance->mMessages.add(data->messageIdNumber, id, text))
            return VK_FALSE;

        const Debug::Level level
            = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0 ? Debug::Error : Debug::Warning;
        Log(level) << "Vulkan " << id << ": " << text;
        return VK_FALSE;
    }
}
