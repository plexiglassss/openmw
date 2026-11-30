#include <atomic>
#include <cstdio>
#include <cstring>

#include <dlfcn.h>
#include <vulkan/vulkan.h>

namespace
{
    VKAPI_ATTR VkResult VKAPI_CALL createBuffer(
        VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* callbacks, VkBuffer* buffer)
    {
        static std::atomic_flag rejected{};
        if (info->usage == VK_BUFFER_USAGE_VERTEX_BUFFER_BIT && !rejected.test_and_set())
        {
            std::fprintf(stderr, "Rejected GUI buffer: %llu bytes\n", static_cast<unsigned long long>(info->size));
            *buffer = VK_NULL_HANDLE;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        const auto original = reinterpret_cast<PFN_vkCreateBuffer>(dlsym(RTLD_NEXT, "vkCreateBuffer"));
        return original(device, info, callbacks, buffer);
    }
}

extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice device, const char* name)
{
    if (std::strcmp(name, "vkCreateBuffer") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(&createBuffer);
    const auto original = reinterpret_cast<PFN_vkGetDeviceProcAddr>(dlsym(RTLD_NEXT, "vkGetDeviceProcAddr"));
    return original(device, name);
}
