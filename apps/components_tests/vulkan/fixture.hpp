#ifndef OPENMW_COMPONENTS_TESTS_VULKAN_FIXTURE_H
#define OPENMW_COMPONENTS_TESTS_VULKAN_FIXTURE_H

#include <components/vulkan/device.hpp>

#include <array>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

namespace TestingVulkan
{
    /// One instance and device per entry.
    struct Shared
    {
        std::unique_ptr<Vulkan::Instance> mInstance;
        std::unique_ptr<Vulkan::Device> mDevice;
        std::string mError;
        bool mTried = false;
    };

    inline std::array<Shared, 3>& entries()
    {
        static std::array<Shared, 3> value;
        return value;
    }

    /// No static destructor outlives the validation layer.
    class Teardown : public testing::Environment
    {
    public:
        void TearDown() override
        {
            for (Shared& entry : entries())
            {
                entry.mDevice.reset();
                entry.mInstance.reset();
            }
        }
    };

    inline const bool sTeardown = (testing::AddGlobalTestEnvironment(new Teardown), true);

    inline Vulkan::Entry entry()
    {
        const char* const value = std::getenv("OPENMW_TEST_VULKAN_ENTRY");
        if (value == nullptr)
            return Vulkan::Entry::Vulkan14;
        const std::string_view name(value);
        if (name == "1.2" || name == "vulkan 1.2")
            return Vulkan::Entry::Vulkan12;
        if (name == "1.3" || name == "vulkan 1.3")
            return Vulkan::Entry::Vulkan13;
        if (name == "1.4" || name == "vulkan 1.4")
            return Vulkan::Entry::Vulkan14;
        throw std::runtime_error("Invalid Vulkan test entry");
    }

    inline Shared& shared(Vulkan::Entry entry = TestingVulkan::entry())
    {
        static_cast<void>(sTeardown);
        Shared& result = entries()[static_cast<std::size_t>(entry)];
        if (result.mTried)
            return result;
        result.mTried = true;
        try
        {
            Vulkan::InstanceOptions options;
            options.mEntry = entry;
            options.mValidation.mCore = true;
            options.mValidation.mSync = true;
            // A Profiles file constrains every device test.
            if (const char* profile = std::getenv("OPENMW_TEST_VULKAN_PROFILE"))
                options.mProfile = profile;
            result.mInstance = std::make_unique<Vulkan::Instance>(options);
            result.mDevice = std::make_unique<Vulkan::Device>(*result.mInstance);
        }
        catch (const std::exception& error)
        {
            result.mDevice.reset();
            result.mError = error.what();
        }
        return result;
    }
}

#endif
