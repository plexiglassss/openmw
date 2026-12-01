// Diagnostic only: observe the original Vulkan call chain without adding GPU calls or waits.
#define VK_NO_PROTOTYPES
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define PSAPI_VERSION 2
#include <psapi.h>
#include <tlhelp32.h>
#define TRACE_EXPORT extern "C" __declspec(dllexport)
#else
#include <unistd.h>
#define TRACE_EXPORT extern "C" __attribute__((visibility("default")))
#endif

TRACE_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance, const char*);
TRACE_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice, const char*);

namespace ParticleTrace
{
    using Clock = std::chrono::steady_clock;
    const auto origin = Clock::now();
    std::atomic<std::uint64_t> calls{ 1 };
    constexpr std::uint64_t maxBytes = 32ull * 1024 * 1024;
    constexpr std::uint64_t payloadLimit = maxBytes - 512; // reserve header-independent room for terminal records
    constexpr std::uint32_t maxItems = 256;

    std::uint64_t micros()
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - origin).count());
    }
    std::uint64_t threadId()
    {
#ifdef _WIN32
        return GetCurrentThreadId();
#else
        return std::hash<std::thread::id>{}(std::this_thread::get_id());
#endif
    }
    std::uint64_t processId()
    {
#ifdef _WIN32
        return GetCurrentProcessId();
#else
        return static_cast<std::uint64_t>(getpid());
#endif
    }
    template <class Handle> std::uint64_t bits(Handle handle)
    {
        if constexpr (std::is_pointer_v<Handle>)
            return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
        else
            return static_cast<std::uint64_t>(handle);
    }
    template <class Handle> void* key(Handle handle) { return handle == VK_NULL_HANDLE ? nullptr : *reinterpret_cast<void**>(handle); }
    std::string quote(const char* value)
    {
        std::ostringstream out;
        out << '"';
        for (const unsigned char c : std::string(value == nullptr ? "" : value).substr(0, 160))
        {
            if (c == '"' || c == '\\') out << '\\' << static_cast<char>(c);
            else if (c >= 32 && c < 127) out << static_cast<char>(c);
            else out << '?';
        }
        out << '"';
        return out.str();
    }

    class Log
    {
        std::mutex mMutex;
        FILE* mFile = nullptr;
        std::uint64_t mBytes = 0;
        std::uint64_t mEvents = 0;
        std::atomic<bool> mComplete{ true };
        bool mCapped = false;
    public:
        Log()
        {
            const char* path = std::getenv("OPENMW_PARTICLE_TRACE_FILE");
            if (path != nullptr) mFile = std::fopen(path, "wb");
            if (mFile == nullptr) { mComplete = false; return; }
            bool pinned = false;
            bool timezoneAvailable = false;
            long utcOffsetSeconds = 0;
#ifdef _WIN32
            HMODULE module = nullptr;
            pinned = GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCSTR>(reinterpret_cast<std::uintptr_t>(&vkGetInstanceProcAddr)), &module) != 0;
            if (!pinned) mComplete = false;
            TIME_ZONE_INFORMATION timezone{};
            const DWORD zone = GetTimeZoneInformation(&timezone);
            timezoneAvailable = zone != TIME_ZONE_ID_INVALID;
            if (timezoneAvailable)
                utcOffsetSeconds = -60 * (timezone.Bias + (zone == TIME_ZONE_ID_DAYLIGHT ? timezone.DaylightBias
                    : zone == TIME_ZONE_ID_STANDARD ? timezone.StandardBias : 0));
#endif
            const auto epoch = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            std::ostringstream header;
            header << "{\"event\":\"trace_start\",\"schema\":1,\"passive\":true,\"sampler\":false,\"extra_waits_or_counter_queries\":0,\"max_bytes\":33554432,\"process\":"
                << processId() << ",\"epoch_us\":" << epoch << ",\"monotonic_us\":" << micros()
                << ",\"module_pinned\":" << (pinned ? "true" : "false")
                << ",\"local_utc_offset_seconds\":" << utcOffsetSeconds << ",\"local_timezone_available\":" << (timezoneAvailable ? "true" : "false") << "}\n";
            const std::string first = header.str();
            mBytes = first.size();
            if (std::fwrite(first.data(), 1, first.size(), mFile) != first.size()) mComplete = false;
        }
        ~Log()
        {
            if (mFile == nullptr) return;
            std::fprintf(mFile, "{\"event\":\"trace_end\",\"complete\":%s,\"events\":%llu}\n",
                mComplete.load() ? "true" : "false", static_cast<unsigned long long>(mEvents));
            std::fclose(mFile);
        }
        void write(const char* event, const std::string& fields, bool complete = true) noexcept
        {
            try
            {
                std::lock_guard<std::mutex> lock(mMutex);
                if (mFile == nullptr) return;
                if (!complete) mComplete = false;
                if (mCapped) { mComplete = false; return; }
                std::ostringstream out;
                out << "{\"event\":" << quote(event) << ",\"us\":" << micros() << ",\"thread\":" << threadId()
                    << ",\"sequence\":" << ++mEvents << fields << "}\n";
                const std::string text = out.str();
                if (mBytes >= payloadLimit || mBytes + text.size() > payloadLimit)
                {
                    mComplete = false;
                    const char* truncated = "{\"event\":\"trace_truncated\"}\n";
                    std::fputs(truncated, mFile);
                    mBytes += std::strlen(truncated);
                    mCapped = true;
                    return;
                }
                if (std::fwrite(text.data(), 1, text.size(), mFile) != text.size()) mComplete = false;
                mBytes += text.size();
                // Bounded stdio buffering, no fsync or queue synchronization.
            }
            catch (...) { mComplete = false; }
        }
    };
    Log& log() { static Log value; return value; }
    template <class Function> void observe(const char* event, Function fields) noexcept
    {
        try { log().write(event, fields()); }
        catch (...) { log().write("observer_error", "", false); }
    }

    struct Instance
    {
        VkInstance handle = VK_NULL_HANDLE;
        PFN_vkGetInstanceProcAddr next = nullptr;
        PFN_GetPhysicalDeviceProcAddr physical = nullptr;
        PFN_vkDestroyInstance destroy = nullptr;
    };
    struct Counter { std::uint64_t value; std::uint64_t us; std::uint64_t call; };
    struct Device
    {
        VkDevice handle = VK_NULL_HANDLE;
        PFN_vkGetDeviceProcAddr next = nullptr;
        std::map<std::string, PFN_vkVoidFunction> functions;
        std::mutex mutex;
        std::map<std::pair<VkObjectType, std::uint64_t>, std::string> names;
        std::unordered_map<std::uint64_t, Counter> counters;
    };
    std::mutex statesMutex;
    std::unordered_map<void*, std::shared_ptr<Instance>> instances;
    std::unordered_map<void*, std::shared_ptr<Device>> devices;
    template <class Handle> std::shared_ptr<Device> device(Handle handle)
    {
        std::lock_guard<std::mutex> lock(statesMutex);
        const auto found = devices.find(key(handle));
        return found == devices.end() ? nullptr : found->second;
    }
    template <class Handle> std::shared_ptr<Instance> instance(Handle handle)
    {
        std::lock_guard<std::mutex> lock(statesMutex);
        const auto found = instances.find(key(handle));
        return found == instances.end() ? nullptr : found->second;
    }
    template <class Function> Function next(const std::shared_ptr<Device>& state, const char* name)
    {
        return reinterpret_cast<Function>(state->functions.at(name));
    }
    std::string named(const std::shared_ptr<Device>& state, VkObjectType type, std::uint64_t handle)
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        const auto found = state->names.find({ type, handle });
        std::ostringstream out;
        out << "{\"handle\":" << handle << ",\"name\":" << quote(found == state->names.end() ? "" : found->second.c_str()) << '}';
        return out.str();
    }
    std::string previous(const std::shared_ptr<Device>& state, VkSemaphore semaphore, std::uint64_t now)
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        const auto found = state->counters.find(bits(semaphore));
        if (found == state->counters.end()) return "null";
        std::ostringstream out;
        out << "{\"value\":" << found->second.value << ",\"call\":" << found->second.call
            << ",\"observed_us\":" << found->second.us << ",\"age_us\":" << (now >= found->second.us ? now - found->second.us : 0)
            << ",\"concurrent_observation_after_hook_entry\":" << (now < found->second.us ? "true" : "false")
            << ",\"source\":\"last_original_counter_call\"}";
        return out.str();
    }
    template <class T> T* link(const void* first, VkStructureType type)
    {
        auto* value = static_cast<const VkBaseInStructure*>(first);
        for (unsigned int i = 0; value != nullptr && i < 64; ++i, value = value->pNext)
            if (value->sType == type)
            {
                auto* found = const_cast<T*>(reinterpret_cast<const T*>(value));
                if (found->function == VK_LAYER_LINK_INFO) return found;
            }
        return nullptr;
    }
    const VkTimelineSemaphoreSubmitInfo* timeline(const void* first)
    {
        auto* value = static_cast<const VkBaseInStructure*>(first);
        for (unsigned int i = 0; value != nullptr && i < 64; ++i, value = value->pNext)
            if (value->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO)
                return reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(value);
        return nullptr;
    }
    template <class Function> std::string array(std::uint32_t count, Function value)
    {
        std::ostringstream out;
        out << '[';
        for (std::uint32_t i = 0; i < std::min(count, maxItems); ++i)
        {
            if (i != 0) out << ',';
            out << value(i);
        }
        out << ']';
        if (count > maxItems) log().write("array_truncated", ",\"count\":" + std::to_string(count), false);
        return out.str();
    }
    std::string submit2(const std::shared_ptr<Device>& state, const VkSubmitInfo2& info)
    {
        const auto semaphore = [&](const VkSemaphoreSubmitInfo& entry) {
            std::ostringstream out;
            out << "{\"semaphore\":" << named(state, VK_OBJECT_TYPE_SEMAPHORE, bits(entry.semaphore))
                << ",\"value\":" << entry.value << ",\"stage\":" << entry.stageMask << ",\"device_index\":" << entry.deviceIndex << '}';
            return out.str();
        };
        std::ostringstream out;
        out << "{\"flags\":" << info.flags << ",\"wait_count\":" << info.waitSemaphoreInfoCount << ",\"waits\":"
            << array(info.pWaitSemaphoreInfos ? info.waitSemaphoreInfoCount : 0, [&](std::uint32_t i) { return semaphore(info.pWaitSemaphoreInfos[i]); })
            << ",\"command_count\":" << info.commandBufferInfoCount << ",\"commands\":"
            << array(info.pCommandBufferInfos ? info.commandBufferInfoCount : 0, [&](std::uint32_t i) {
                return named(state, VK_OBJECT_TYPE_COMMAND_BUFFER, bits(info.pCommandBufferInfos[i].commandBuffer)); })
            << ",\"signal_count\":" << info.signalSemaphoreInfoCount << ",\"signals\":"
            << array(info.pSignalSemaphoreInfos ? info.signalSemaphoreInfoCount : 0, [&](std::uint32_t i) { return semaphore(info.pSignalSemaphoreInfos[i]); }) << '}';
        return out.str();
    }
    std::string submit1(const std::shared_ptr<Device>& state, const VkSubmitInfo& info)
    {
        const auto* values = timeline(info.pNext);
        std::ostringstream out;
        out << "{\"wait_count\":" << info.waitSemaphoreCount << ",\"waits\":"
            << array(info.pWaitSemaphores ? info.waitSemaphoreCount : 0, [&](std::uint32_t i) {
                std::ostringstream item;
                item << "{\"semaphore\":" << named(state, VK_OBJECT_TYPE_SEMAPHORE, bits(info.pWaitSemaphores[i]))
                    << ",\"stage\":" << (info.pWaitDstStageMask ? info.pWaitDstStageMask[i] : 0) << ",\"value\":";
                if (values && values->pWaitSemaphoreValues && i < values->waitSemaphoreValueCount) item << values->pWaitSemaphoreValues[i];
                else item << "null";
                item << '}'; return item.str(); })
            << ",\"command_count\":" << info.commandBufferCount << ",\"commands\":"
            << array(info.pCommandBuffers ? info.commandBufferCount : 0, [&](std::uint32_t i) { return named(state, VK_OBJECT_TYPE_COMMAND_BUFFER, bits(info.pCommandBuffers[i])); })
            << ",\"signal_count\":" << info.signalSemaphoreCount << ",\"signals\":"
            << array(info.pSignalSemaphores ? info.signalSemaphoreCount : 0, [&](std::uint32_t i) {
                std::ostringstream item;
                item << "{\"semaphore\":" << named(state, VK_OBJECT_TYPE_SEMAPHORE, bits(info.pSignalSemaphores[i])) << ",\"value\":";
                if (values && values->pSignalSemaphoreValues && i < values->signalSemaphoreValueCount) item << values->pSignalSemaphoreValues[i];
                else item << "null";
                item << '}'; return item.str(); }) << '}';
        return out.str();
    }
    void timeoutProcess(std::uint64_t call)
    {
        observe("timeout_process", [&] {
            std::ostringstream out;
            out << ",\"call\":" << call << ",\"process\":" << processId();
#ifdef _WIN32
            PROCESS_MEMORY_COUNTERS_EX memory{};
            memory.cb = static_cast<DWORD>(sizeof(memory));
            const bool gotMemory = GetProcessMemoryInfo(GetCurrentProcess(),
                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), static_cast<DWORD>(sizeof(memory))) != 0;
            const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            std::uint64_t threads = 0;
            bool gotThreads = false;
            if (snapshot != INVALID_HANDLE_VALUE)
            {
                THREADENTRY32 entry{};
                entry.dwSize = static_cast<DWORD>(sizeof(entry));
                gotThreads = Thread32First(snapshot, &entry) != 0;
                if (gotThreads) do { if (entry.th32OwnerProcessID == GetCurrentProcessId()) ++threads; } while (Thread32Next(snapshot, &entry));
                CloseHandle(snapshot);
            }
            out << ",\"memory_available\":" << (gotMemory ? "true" : "false") << ",\"thread_count_available\":" << (gotThreads ? "true" : "false")
                << ",\"working_set_bytes\":" << memory.WorkingSetSize << ",\"private_bytes\":" << memory.PrivateUsage
                << ",\"peak_working_set_bytes\":" << memory.PeakWorkingSetSize << ",\"thread_count\":" << threads;
#else
            out << ",\"memory_available\":false,\"thread_count_available\":false";
#endif
            return out.str(); });
    }
    template <class Function> VkResult resultCall(const char* api, std::uint64_t call, Function function, bool captureTimeout = false)
    {
        const auto start = micros();
        const VkResult result = function();
        const auto end = micros();
        observe("call_return", [&] {
            return ",\"api\":" + quote(api) + ",\"call\":" + std::to_string(call)
                + ",\"result\":" + std::to_string(result) + ",\"driver_call_us\":" + std::to_string(end - start)
                + ",\"actual_device_lost\":" + (result == VK_ERROR_DEVICE_LOST ? "true" : "false"); });
        if (captureTimeout && result == VK_TIMEOUT) timeoutProcess(call);
        return result;
    }
}

using namespace ParticleTrace;

TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkCreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* allocator, VkInstance* output)
{
    auto* chain = link<VkLayerInstanceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
    if (chain == nullptr || chain->u.pLayerInfo == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    auto state = std::make_shared<Instance>();
    state->next = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    state->physical = chain->u.pLayerInfo->pfnNextGetPhysicalDeviceProcAddr;
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(state->next(VK_NULL_HANDLE, "vkCreateInstance"));
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    const VkResult result = create(info, allocator, output);
    if (result == VK_SUCCESS)
    {
        state->handle = *output;
        state->destroy = reinterpret_cast<PFN_vkDestroyInstance>(state->next(*output, "vkDestroyInstance"));
        std::lock_guard<std::mutex> lock(statesMutex);
        instances[key(*output)] = state;
    }
    observe("instance_create", [&] { return ",\"instance\":" + std::to_string(result == VK_SUCCESS ? bits(*output) : 0) + ",\"result\":" + std::to_string(result); });
    return result;
}

TRACE_EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroyInstance(VkInstance handle, const VkAllocationCallbacks* allocator)
{
    if (handle == VK_NULL_HANDLE) return;
    const auto state = instance(handle);
    const auto destroy = state->destroy;
    observe("instance_destroy", [&] { return ",\"instance\":" + std::to_string(bits(handle)); });
    { std::lock_guard<std::mutex> lock(statesMutex); instances.erase(key(handle)); }
    destroy(handle, allocator);
}

TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkCreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* allocator, VkDevice* output)
{
    const auto parent = instance(physical);
    auto* chain = link<VkLayerDeviceCreateInfo>(info->pNext, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
    if (parent == nullptr || chain == nullptr || chain->u.pLayerInfo == nullptr) return VK_ERROR_INITIALIZATION_FAILED;
    auto state = std::make_shared<Device>();
    state->next = chain->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    const auto create = reinterpret_cast<PFN_vkCreateDevice>(chain->u.pLayerInfo->pfnNextGetInstanceProcAddr(parent->handle, "vkCreateDevice"));
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    const VkResult result = create(physical, info, allocator, output);
    if (result == VK_SUCCESS)
    {
        state->handle = *output;
        for (const char* name : { "vkDestroyDevice", "vkGetDeviceQueue", "vkGetDeviceQueue2", "vkSetDebugUtilsObjectNameEXT",
            "vkQueueSubmit", "vkQueueSubmit2", "vkQueueSubmit2KHR", "vkWaitSemaphores", "vkWaitSemaphoresKHR",
            "vkGetSemaphoreCounterValue", "vkGetSemaphoreCounterValueKHR", "vkDestroySemaphore", "vkDeviceWaitIdle", "vkQueueWaitIdle" })
            state->functions[name] = state->next(*output, name);
        std::lock_guard<std::mutex> lock(statesMutex);
        devices[key(*output)] = state;
    }
    observe("device_create", [&] { return ",\"device\":" + std::to_string(result == VK_SUCCESS ? bits(*output) : 0)
        + ",\"physical\":" + std::to_string(bits(physical)) + ",\"instance\":" + std::to_string(bits(parent->handle)) + ",\"result\":" + std::to_string(result); });
    return result;
}

TRACE_EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroyDevice(VkDevice handle, const VkAllocationCallbacks* allocator)
{
    if (handle == VK_NULL_HANDLE) return;
    const auto state = device(handle);
    const auto destroy = next<PFN_vkDestroyDevice>(state, "vkDestroyDevice");
    observe("device_destroy", [&] { return ",\"device\":" + std::to_string(bits(handle)); });
    { std::lock_guard<std::mutex> lock(statesMutex); devices.erase(key(handle)); }
    destroy(handle, allocator);
}

TRACE_EXPORT VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue(VkDevice handle, std::uint32_t family, std::uint32_t index, VkQueue* output)
{
    const auto state = device(handle);
    next<PFN_vkGetDeviceQueue>(state, "vkGetDeviceQueue")(handle, family, index, output);
    observe("queue", [&] { return ",\"device\":" + std::to_string(bits(handle)) + ",\"queue\":" + std::to_string(bits(*output))
        + ",\"family\":" + std::to_string(family) + ",\"index\":" + std::to_string(index); });
}
TRACE_EXPORT VKAPI_ATTR void VKAPI_CALL vkGetDeviceQueue2(VkDevice handle, const VkDeviceQueueInfo2* info, VkQueue* output)
{
    const auto state = device(handle);
    next<PFN_vkGetDeviceQueue2>(state, "vkGetDeviceQueue2")(handle, info, output);
    observe("queue", [&] { return ",\"device\":" + std::to_string(bits(handle)) + ",\"queue\":" + std::to_string(bits(*output))
        + ",\"family\":" + std::to_string(info->queueFamilyIndex) + ",\"index\":" + std::to_string(info->queueIndex); });
}
TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkSetDebugUtilsObjectNameEXT(VkDevice handle, const VkDebugUtilsObjectNameInfoEXT* info)
{
    const auto state = device(handle);
    const VkResult result = next<PFN_vkSetDebugUtilsObjectNameEXT>(state, "vkSetDebugUtilsObjectNameEXT")(handle, info);
    if (result == VK_SUCCESS && info != nullptr && (info->objectType == VK_OBJECT_TYPE_SEMAPHORE
        || info->objectType == VK_OBJECT_TYPE_COMMAND_BUFFER || info->objectType == VK_OBJECT_TYPE_QUEUE))
        observe("object_name", [&] {
            const std::string name(info->pObjectName ? info->pObjectName : "");
            { std::lock_guard<std::mutex> lock(state->mutex); state->names[{ info->objectType, info->objectHandle }] = name.substr(0, 160); }
            return ",\"device\":" + std::to_string(bits(handle)) + ",\"type\":" + std::to_string(info->objectType)
                + ",\"object\":" + std::to_string(info->objectHandle) + ",\"name\":" + quote(name.c_str()); });
    return result;
}

TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL vkQueueSubmit(VkQueue queue, std::uint32_t count, const VkSubmitInfo* infos, VkFence fence)
{
    const auto state = device(queue);
    const auto call = calls++;
    observe("submit", [&] { return ",\"api\":\"vkQueueSubmit\",\"call\":" + std::to_string(call)
        + ",\"device\":" + std::to_string(bits(state->handle)) + ",\"queue\":" + std::to_string(bits(queue))
        + ",\"fence\":" + std::to_string(bits(fence)) + ",\"count\":" + std::to_string(count)
        + ",\"submits\":" + array(infos ? count : 0, [&](std::uint32_t i) { return submit1(state, infos[i]); }); });
    return resultCall("vkQueueSubmit", call, [&] { return next<PFN_vkQueueSubmit>(state, "vkQueueSubmit")(queue, count, infos, fence); });
}
#define SUBMIT2(NAME) \
TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL NAME(VkQueue queue, std::uint32_t count, const VkSubmitInfo2* infos, VkFence fence) \
{ \
    const auto state = device(queue); const auto call = calls++; \
    observe("submit", [&] { return ",\"api\":" + quote(#NAME) + ",\"call\":" + std::to_string(call) \
        + ",\"device\":" + std::to_string(bits(state->handle)) + ",\"queue\":" + std::to_string(bits(queue)) \
        + ",\"fence\":" + std::to_string(bits(fence)) + ",\"count\":" + std::to_string(count) \
        + ",\"submits\":" + array(infos ? count : 0, [&](std::uint32_t i) { return submit2(state, infos[i]); }); }); \
    return resultCall(#NAME, call, [&] { return next<PFN_vkQueueSubmit2>(state, #NAME)(queue, count, infos, fence); }); \
}
SUBMIT2(vkQueueSubmit2)
SUBMIT2(vkQueueSubmit2KHR)
#undef SUBMIT2

#define WAIT(NAME) \
TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL NAME(VkDevice handle, const VkSemaphoreWaitInfo* info, std::uint64_t timeout) \
{ \
    const auto state = device(handle); const auto call = calls++; const auto now = micros(); \
    observe("wait", [&] { return ",\"api\":" + quote(#NAME) + ",\"call\":" + std::to_string(call) \
        + ",\"device\":" + std::to_string(bits(handle)) + ",\"timeout_ns\":" + std::to_string(timeout) \
        + ",\"flags\":" + std::to_string(info ? info->flags : 0) + ",\"count\":" + std::to_string(info ? info->semaphoreCount : 0) \
        + ",\"semaphores\":" + array(info && info->pSemaphores && info->pValues ? info->semaphoreCount : 0, [&](std::uint32_t i) { \
            return "{\"semaphore\":" + named(state, VK_OBJECT_TYPE_SEMAPHORE, bits(info->pSemaphores[i])) \
                + ",\"target\":" + std::to_string(info->pValues[i]) + ",\"last_observed_counter\":" + previous(state, info->pSemaphores[i], now) + '}'; }); }); \
    return resultCall(#NAME, call, [&] { return next<PFN_vkWaitSemaphores>(state, #NAME)(handle, info, timeout); }, timeout != 0); \
}
WAIT(vkWaitSemaphores)
WAIT(vkWaitSemaphoresKHR)
#undef WAIT

#define COUNTER(NAME) \
TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL NAME(VkDevice handle, VkSemaphore semaphore, std::uint64_t* output) \
{ \
    const auto state = device(handle); const auto call = calls++; \
    const VkResult result = next<PFN_vkGetSemaphoreCounterValue>(state, #NAME)(handle, semaphore, output); \
    observe("counter", [&] { \
        if (result == VK_SUCCESS && output) { std::lock_guard<std::mutex> lock(state->mutex); state->counters[bits(semaphore)] = { *output, micros(), call }; } \
        return ",\"api\":" + quote(#NAME) + ",\"call\":" + std::to_string(call) + ",\"device\":" + std::to_string(bits(handle)) \
            + ",\"semaphore\":" + named(state, VK_OBJECT_TYPE_SEMAPHORE, bits(semaphore)) + ",\"result\":" + std::to_string(result) \
            + ",\"value\":" + (result == VK_SUCCESS && output ? std::to_string(*output) : "null"); }); \
    return result; \
}
COUNTER(vkGetSemaphoreCounterValue)
COUNTER(vkGetSemaphoreCounterValueKHR)
#undef COUNTER

TRACE_EXPORT VKAPI_ATTR void VKAPI_CALL vkDestroySemaphore(VkDevice handle, VkSemaphore semaphore, const VkAllocationCallbacks* allocator)
{
    const auto state = device(handle);
    observe("semaphore_destroy", [&] { return ",\"device\":" + std::to_string(bits(handle)) + ",\"semaphore\":" + named(state, VK_OBJECT_TYPE_SEMAPHORE, bits(semaphore)); });
    { std::lock_guard<std::mutex> lock(state->mutex); state->counters.erase(bits(semaphore)); state->names.erase({ VK_OBJECT_TYPE_SEMAPHORE, bits(semaphore) }); }
    next<PFN_vkDestroySemaphore>(state, "vkDestroySemaphore")(handle, semaphore, allocator);
}

#define IDLE(NAME, HANDLE) \
TRACE_EXPORT VKAPI_ATTR VkResult VKAPI_CALL NAME(HANDLE handle) \
{ \
    const auto state = device(handle); const auto call = calls++; \
    observe("idle_wait", [&] { return ",\"api\":" + quote(#NAME) + ",\"call\":" + std::to_string(call) \
        + ",\"device\":" + std::to_string(bits(state->handle)) + ",\"handle\":" + std::to_string(bits(handle)); }); \
    return resultCall(#NAME, call, [&] { return next<PFN_##NAME>(state, #NAME)(handle); }); \
}
IDLE(vkDeviceWaitIdle, VkDevice)
IDLE(vkQueueWaitIdle, VkQueue)
#undef IDLE

namespace ParticleTrace
{
    PFN_vkVoidFunction intercepted(const char* name)
    {
#define ENTRY(NAME) if (std::strcmp(name, #NAME) == 0) return reinterpret_cast<PFN_vkVoidFunction>(NAME)
        ENTRY(vkCreateInstance); ENTRY(vkDestroyInstance); ENTRY(vkCreateDevice); ENTRY(vkDestroyDevice);
        ENTRY(vkGetInstanceProcAddr); ENTRY(vkGetDeviceProcAddr); ENTRY(vkGetDeviceQueue); ENTRY(vkGetDeviceQueue2);
        ENTRY(vkSetDebugUtilsObjectNameEXT); ENTRY(vkQueueSubmit); ENTRY(vkQueueSubmit2); ENTRY(vkQueueSubmit2KHR);
        ENTRY(vkWaitSemaphores); ENTRY(vkWaitSemaphoresKHR); ENTRY(vkGetSemaphoreCounterValue); ENTRY(vkGetSemaphoreCounterValueKHR);
        ENTRY(vkDestroySemaphore);
        ENTRY(vkDeviceWaitIdle); ENTRY(vkQueueWaitIdle);
#undef ENTRY
        return nullptr;
    }
}
TRACE_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance handle, const char* name)
{
    if (name == nullptr) return nullptr;
    if (std::strcmp(name, "vkCreateInstance") == 0 || std::strcmp(name, "vkGetInstanceProcAddr") == 0) return intercepted(name);
    const auto state = instance(handle);
    if (state == nullptr) return nullptr;
    const auto original = state->next(handle, name);
    if (original == nullptr) return nullptr;
    const auto hook = intercepted(name);
    return hook ? hook : original;
}
TRACE_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice handle, const char* name)
{
    if (name == nullptr) return nullptr;
    const auto state = device(handle);
    if (state == nullptr) return nullptr;
    const auto original = state->next(handle, name);
    if (original == nullptr) return nullptr;
    const auto hook = intercepted(name);
    return hook ? hook : original;
}
TRACE_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_layerGetPhysicalDeviceProcAddr(VkInstance handle, const char* name)
{
    if (name == nullptr || intercepted(name) != nullptr) return nullptr;
    const auto state = instance(handle);
    return state && state->physical ? state->physical(handle, name) : nullptr;
}
// vk_layer.h declares this entry point already; export it at link time without changing its DLL linkage.
extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* info)
{
    if (info == nullptr || info->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT || info->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    info->loaderLayerInterfaceVersion = 2;
    info->pfnGetInstanceProcAddr = vkGetInstanceProcAddr;
    info->pfnGetDeviceProcAddr = vkGetDeviceProcAddr;
    info->pfnGetPhysicalDeviceProcAddr = vk_layerGetPhysicalDeviceProcAddr;
    return VK_SUCCESS;
}
