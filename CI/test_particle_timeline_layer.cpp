// CPU-only fake dispatch chain: no Vulkan loader, device, GPU or driver is used.
#ifdef NDEBUG
#error Observer controls require active assertions
#endif
#include "particle_timeline_layer.cpp"
#include <cassert>
#include <iostream>
#include <vector>

namespace
{
    struct Dispatch { void* table; };
    int instanceTable = 0, deviceTable = 0;
    Dispatch fakeInstance{ &instanceTable }, fakePhysical{ &instanceTable };
    Dispatch fakeDevice{ &deviceTable }, fakeQueue{ &deviceTable }, fakeCommands{ &deviceTable };
    auto inst = reinterpret_cast<VkInstance>(&fakeInstance);
    auto phys = reinterpret_cast<VkPhysicalDevice>(&fakePhysical);
    auto dev = reinterpret_cast<VkDevice>(&fakeDevice);
    auto queue = reinterpret_cast<VkQueue>(&fakeQueue);
    auto commands = reinterpret_cast<VkCommandBuffer>(&fakeCommands);
    auto semaphore = reinterpret_cast<VkSemaphore>(std::uintptr_t{ 1234 });
    std::atomic<unsigned int> waitCalls{ 0 }, counterCalls{ 0 }, submitCalls{ 0 }, idleCalls{ 0 };
    unsigned int destroyedDevices = 0, destroyedInstances = 0, destroyedSemaphores = 0;
    std::atomic<std::uint64_t> counterValue{ 2110 };
    VkResult waitResult = VK_TIMEOUT, submitResult = VK_SUCCESS;
    const VkSubmitInfo2* expectedSubmit = nullptr;
    const VkSemaphoreWaitInfo* expectedWait = nullptr;
    std::uint64_t expectedTimeout = 5000000000ull;
    bool reenter = false;

    VKAPI_ATTR void VKAPI_CALL dummy() {}
    VKAPI_ATTR VkResult VKAPI_CALL createInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* output)
    {
        assert(allocator == nullptr);
        auto* chain = static_cast<const VkLayerInstanceCreateInfo*>(info->pNext);
        assert(chain->u.pLayerInfo == nullptr);
        *output = inst;
        return VK_SUCCESS;
    }
    VKAPI_ATTR VkResult VKAPI_CALL createDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* output)
    {
        assert(physical == phys && allocator == nullptr);
        auto* chain = static_cast<const VkLayerDeviceCreateInfo*>(info->pNext);
        assert(chain->u.pLayerInfo == nullptr);
        *output = dev;
        return VK_SUCCESS;
    }
    VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice handle, const VkAllocationCallbacks*) { assert(handle == dev); ++destroyedDevices; }
    VKAPI_ATTR void VKAPI_CALL destroyInstance(VkInstance handle, const VkAllocationCallbacks*) { assert(handle == inst); ++destroyedInstances; }
    VKAPI_ATTR void VKAPI_CALL getQueue(VkDevice handle, std::uint32_t family, std::uint32_t index, VkQueue* output)
    { assert(handle == dev && family == 3 && index == 1); *output = queue; }
    VKAPI_ATTR void VKAPI_CALL getQueue2(VkDevice handle, const VkDeviceQueueInfo2* info, VkQueue* output)
    { getQueue(handle, info->queueFamilyIndex, info->queueIndex, output); }
    VKAPI_ATTR VkResult VKAPI_CALL setName(VkDevice handle, const VkDebugUtilsObjectNameInfoEXT*) { assert(handle == dev); return VK_SUCCESS; }
    VKAPI_ATTR VkResult VKAPI_CALL submit2Call(VkQueue handle, std::uint32_t count, const VkSubmitInfo2* info, VkFence fence)
    { assert(handle == queue && count == 1 && info == expectedSubmit && fence == VK_NULL_HANDLE); ++submitCalls; return submitResult; }
    VKAPI_ATTR VkResult VKAPI_CALL submit1Call(VkQueue handle, std::uint32_t count, const VkSubmitInfo* info, VkFence fence)
    { assert(handle == queue && count == 0 && info == nullptr && fence == VK_NULL_HANDLE); ++submitCalls; return submitResult; }
    VKAPI_ATTR VkResult VKAPI_CALL counter(VkDevice handle, VkSemaphore value, std::uint64_t* output)
    { assert(handle == dev && value == semaphore); ++counterCalls; *output = counterValue.load(); return VK_SUCCESS; }
    VKAPI_ATTR VkResult VKAPI_CALL wait(VkDevice handle, const VkSemaphoreWaitInfo* info, std::uint64_t timeout)
    {
        assert(handle == dev && info == expectedWait && timeout == expectedTimeout);
        ++waitCalls;
        if (reenter) { std::uint64_t value = 0; assert(vkGetSemaphoreCounterValue(handle, semaphore, &value) == VK_SUCCESS); }
        return waitResult;
    }
    VKAPI_ATTR VkResult VKAPI_CALL deviceIdle(VkDevice handle) { assert(handle == dev); ++idleCalls; return VK_SUCCESS; }
    VKAPI_ATTR VkResult VKAPI_CALL queueIdle(VkQueue handle) { assert(handle == queue); ++idleCalls; return VK_SUCCESS; }
    VKAPI_ATTR void VKAPI_CALL destroySemaphore(VkDevice handle, VkSemaphore value, const VkAllocationCallbacks*)
    { assert(handle == dev && value == semaphore); ++destroyedSemaphores; }
    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nextDevice(VkDevice handle, const char* name)
    {
        assert(handle == dev);
#define RETURN(NAME, FUNCTION) if (std::strcmp(name, NAME) == 0) return reinterpret_cast<PFN_vkVoidFunction>(FUNCTION)
        RETURN("vkGetDeviceProcAddr", nextDevice);
        RETURN("vkDestroyDevice", destroyDevice); RETURN("vkGetDeviceQueue", getQueue); RETURN("vkGetDeviceQueue2", getQueue2);
        RETURN("vkSetDebugUtilsObjectNameEXT", setName); RETURN("vkQueueSubmit", submit1Call);
        RETURN("vkQueueSubmit2", submit2Call); RETURN("vkQueueSubmit2KHR", submit2Call);
        RETURN("vkWaitSemaphores", wait); RETURN("vkWaitSemaphoresKHR", wait);
        RETURN("vkGetSemaphoreCounterValue", counter); RETURN("vkGetSemaphoreCounterValueKHR", counter);
        RETURN("vkDestroySemaphore", destroySemaphore); RETURN("vkDeviceWaitIdle", deviceIdle); RETURN("vkQueueWaitIdle", queueIdle);
        RETURN("vkUnchangedExtension", dummy);
#undef RETURN
        return nullptr;
    }
    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nextInstance(VkInstance handle, const char* name)
    {
        if (std::strcmp(name, "vkCreateInstance") == 0) { assert(handle == VK_NULL_HANDLE); return reinterpret_cast<PFN_vkVoidFunction>(createInstance); }
        assert(handle == inst);
        if (std::strcmp(name, "vkCreateDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(createDevice);
        if (std::strcmp(name, "vkDestroyInstance") == 0) return reinterpret_cast<PFN_vkVoidFunction>(destroyInstance);
        if (std::strcmp(name, "vkGetInstanceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(nextInstance);
        return nextDevice(dev, name);
    }
    VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL nextPhysical(VkInstance handle, const char* name)
    { assert(handle == inst); return std::strcmp(name, "vkUnknownPhysicalExtension") == 0 ? reinterpret_cast<PFN_vkVoidFunction>(dummy) : nullptr; }
    void name(VkObjectType type, std::uint64_t handle, const char* text)
    {
        VkDebugUtilsObjectNameInfoEXT info{};
        info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
        info.objectType = type; info.objectHandle = handle; info.pObjectName = text;
        assert(vkSetDebugUtilsObjectNameEXT(dev, &info) == VK_SUCCESS);
    }
}

int main(int argc, char** argv)
{
    assert(argc == 2 || argc == 3);
#ifdef _WIN32
    assert(_putenv_s("OPENMW_PARTICLE_TRACE_FILE", argv[1]) == 0);
#else
    assert(setenv("OPENMW_PARTICLE_TRACE_FILE", argv[1], 1) == 0);
#endif
    if (argc == 3 && std::strcmp(argv[2], "--cap") == 0)
    {
        const std::string padding = ",\"padding\":\"" + std::string(512 * 1024, 'x') + '"';
        for (unsigned int i = 0; i < 70; ++i) log().write("budget_control", padding);
        log().write("after_cap", "");
        std::cout << "PASS: attempted events beyond bounded output; readback must reject completeness\n";
        return 0;
    }
#ifdef _WIN32
    if (argc == 3)
    {
        HMODULE original = nullptr;
        for (unsigned int round = 0; round < 2; ++round)
        {
            HMODULE module = LoadLibraryA(argv[2]);
            assert(module != nullptr && (round == 0 || module == original));
            original = module;
            const auto negotiate = reinterpret_cast<PFN_vkNegotiateLoaderLayerInterfaceVersion>(GetProcAddress(module, "vkNegotiateLoaderLayerInterfaceVersion"));
            assert(negotiate != nullptr);
            VkNegotiateLayerInterface interface{};
            interface.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT; interface.loaderLayerInterfaceVersion = 2;
            assert(negotiate(&interface) == VK_SUCCESS);
            VkLayerInstanceLink nextLink{};
            nextLink.pfnNextGetInstanceProcAddr = nextInstance; nextLink.pfnNextGetPhysicalDeviceProcAddr = nextPhysical;
            VkLayerInstanceCreateInfo chain{};
            chain.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO; chain.function = VK_LAYER_LINK_INFO; chain.u.pLayerInfo = &nextLink;
            VkInstanceCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO; info.pNext = &chain;
            const auto create = reinterpret_cast<PFN_vkCreateInstance>(interface.pfnGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
            VkInstance actual = VK_NULL_HANDLE;
            assert(create(&info, nullptr, &actual) == VK_SUCCESS && actual == inst);
            const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(interface.pfnGetInstanceProcAddr(actual, "vkDestroyInstance"));
            destroy(actual, nullptr);
            assert(FreeLibrary(module));
            assert(GetModuleHandleA(argv[2]) == original); // pinned for the entire native child
        }
        assert(destroyedInstances == 2);
        std::cout << "PASS: two real DLL reference lifetimes preserve one process trace session\n";
        return 0;
    }
#else
    assert(argc == 2);
#endif
    VkNegotiateLayerInterface negotiation{};
    negotiation.sType = LAYER_NEGOTIATE_INTERFACE_STRUCT;
    negotiation.loaderLayerInterfaceVersion = 1;
    assert(vkNegotiateLoaderLayerInterfaceVersion(&negotiation) == VK_ERROR_INITIALIZATION_FAILED);
    negotiation.loaderLayerInterfaceVersion = 99;
    assert(vkNegotiateLoaderLayerInterfaceVersion(&negotiation) == VK_SUCCESS && negotiation.loaderLayerInterfaceVersion == 2);
    assert(negotiation.pfnGetInstanceProcAddr == vkGetInstanceProcAddr && negotiation.pfnGetDeviceProcAddr == vkGetDeviceProcAddr);
    VkLayerInstanceLink instanceLink{};
    instanceLink.pfnNextGetInstanceProcAddr = nextInstance;
    instanceLink.pfnNextGetPhysicalDeviceProcAddr = nextPhysical;
    VkLayerInstanceCreateInfo instanceChain{};
    instanceChain.sType = VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO;
    instanceChain.function = VK_LAYER_LINK_INFO; instanceChain.u.pLayerInfo = &instanceLink;
    VkInstanceCreateInfo instanceInfo{};
    instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO; instanceInfo.pNext = &instanceChain;
    VkInstance actualInstance = VK_NULL_HANDLE;
    assert(vkCreateInstance(&instanceInfo, nullptr, &actualInstance) == VK_SUCCESS && actualInstance == inst);
    VkLayerDeviceLink deviceLink{};
    deviceLink.pfnNextGetInstanceProcAddr = nextInstance; deviceLink.pfnNextGetDeviceProcAddr = nextDevice;
    VkLayerDeviceCreateInfo deviceChain{};
    deviceChain.sType = VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO;
    deviceChain.function = VK_LAYER_LINK_INFO; deviceChain.u.pLayerInfo = &deviceLink;
    VkDeviceCreateInfo deviceInfo{};
    deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO; deviceInfo.pNext = &deviceChain;
    VkDevice actualDevice = VK_NULL_HANDLE;
    assert(vkCreateDevice(phys, &deviceInfo, nullptr, &actualDevice) == VK_SUCCESS && actualDevice == dev);
    assert(vkGetDeviceProcAddr(dev, "vkDisabledExtension") == nullptr);
    assert(vkGetDeviceProcAddr(dev, "vkUnchangedExtension") == reinterpret_cast<PFN_vkVoidFunction>(dummy));
    assert(vk_layerGetPhysicalDeviceProcAddr(inst, "vkUnknownPhysicalExtension") == reinterpret_cast<PFN_vkVoidFunction>(dummy));
    assert(vk_layerGetPhysicalDeviceProcAddr(inst, "vkQueueSubmit2") == nullptr);
    assert(vkGetDeviceProcAddr(dev, "vkQueueSubmit2KHR") == reinterpret_cast<PFN_vkVoidFunction>(vkQueueSubmit2KHR));
    VkQueue actualQueue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 3, 1, &actualQueue); assert(actualQueue == queue);
    VkDeviceQueueInfo2 queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2; queueInfo.queueFamilyIndex = 3; queueInfo.queueIndex = 1;
    vkGetDeviceQueue2(dev, &queueInfo, &actualQueue); assert(actualQueue == queue);
    name(VK_OBJECT_TYPE_SEMAPHORE, bits(semaphore), "frame timeline");
    name(VK_OBJECT_TYPE_COMMAND_BUFFER, bits(commands), "frame commands 1");
    name(VK_OBJECT_TYPE_QUEUE, bits(queue), "clockwork queue");
    VkSemaphoreSubmitInfo signal{};
    signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO; signal.semaphore = semaphore; signal.value = 2111;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo command{};
    command.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO; command.commandBuffer = commands;
    VkSubmitInfo2 submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2; submit.commandBufferInfoCount = 1; submit.pCommandBufferInfos = &command;
    submit.waitSemaphoreInfoCount = 1; submit.pWaitSemaphoreInfos = &signal;
    submit.signalSemaphoreInfoCount = 1; submit.pSignalSemaphoreInfos = &signal;
    expectedSubmit = &submit;
    assert(vkQueueSubmit2(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
    submitResult = VK_ERROR_DEVICE_LOST;
    assert(vkQueueSubmit2KHR(queue, 1, &submit, VK_NULL_HANDLE) == VK_ERROR_DEVICE_LOST);
    submitResult = VK_SUCCESS;
    assert(vkQueueSubmit(queue, 0, nullptr, VK_NULL_HANDLE) == VK_SUCCESS); // unchanged zero-submit no-op
    assert(submitCalls == 3 && counterCalls == 0 && waitCalls == 0);
    std::uint64_t value = 0;
    assert(vkGetSemaphoreCounterValue(dev, semaphore, &value) == VK_SUCCESS && value == 2110);
    VkSemaphoreWaitInfo waitInfo{};
    waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO; waitInfo.semaphoreCount = 1;
    waitInfo.pSemaphores = &semaphore; waitInfo.pValues = &signal.value;
    expectedWait = &waitInfo;
    assert(vkWaitSemaphores(dev, &waitInfo, expectedTimeout) == VK_TIMEOUT);
    assert(counterCalls == 1 && waitCalls == 1); // observer made no query and did not split/retry the wait
    counterValue = 2111;
    assert(vkGetSemaphoreCounterValueKHR(dev, semaphore, &value) == VK_SUCCESS && value == 2111);
    expectedTimeout = 0; waitResult = VK_SUCCESS;
    assert(vkWaitSemaphoresKHR(dev, &waitInfo, 0) == VK_SUCCESS);
    reenter = true;
    assert(vkWaitSemaphores(dev, &waitInfo, 0) == VK_SUCCESS); // no observer lock held during downstream callback
    reenter = false;
    const auto initialCounters = counterCalls.load();
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) threads.emplace_back([&] { for (int j = 0; j < 100; ++j) { std::uint64_t v = 0; assert(vkGetSemaphoreCounterValue(dev, semaphore, &v) == VK_SUCCESS); } });
    for (auto& thread : threads) thread.join();
    assert(counterCalls == initialCounters + 400);
    assert(vkDeviceWaitIdle(dev) == VK_SUCCESS && vkQueueWaitIdle(queue) == VK_SUCCESS && idleCalls == 2);
    vkDestroySemaphore(dev, semaphore, nullptr);
    name(VK_OBJECT_TYPE_SEMAPHORE, bits(semaphore), "reused timeline");
    assert(previous(device(dev), semaphore, micros()) == "null");
    vkDestroyDevice(VK_NULL_HANDLE, nullptr); vkDestroyInstance(VK_NULL_HANDLE, nullptr);
    assert(destroyedDevices == 0 && destroyedInstances == 0);
    vkDestroyDevice(dev, nullptr); vkDestroyInstance(inst, nullptr);
    assert(destroyedDevices == 1 && destroyedInstances == 1 && destroyedSemaphores == 1);
    assert(waitCalls == 3 && submitCalls == 3);
    std::cout << "PASS: fake driver forwarding, aliases, original waits/results, no extra GPU calls, concurrent observation and teardown\n";
}
