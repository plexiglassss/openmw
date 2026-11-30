#include "identity.hpp"

#include "json.hpp"

#include <components/misc/thread.hpp>
#include <components/version/version.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>

#ifndef _WIN32
#include <sys/utsname.h>
#endif

#ifdef __linux__
#include <link.h>
#endif

#ifdef _WIN32
#include <components/misc/windows.hpp>

#include <psapi.h>

#include <cstring>
#include <format>

#ifdef _MSC_VER
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "psapi.lib")
#endif
#endif

#ifndef OPENMW_DIAGNOSTICS_BUILD_TYPE
#define OPENMW_DIAGNOSTICS_BUILD_TYPE "unknown"
#endif

#ifndef OPENMW_DIAGNOSTICS_BRANCH
#define OPENMW_DIAGNOSTICS_BRANCH "unknown"
#endif

namespace Diagnostics
{
    namespace
    {
        std::string compilerName()
        {
#if defined(__clang__)
            return "clang " + std::string(__clang_version__);
#elif defined(_MSC_VER)
            return "msvc " + std::to_string(_MSC_VER);
#elif defined(__GNUC__)
            return "gcc " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__);
#else
            return "unknown";
#endif
        }

#ifdef __linux__
        int collectBuildId(dl_phdr_info* info, std::size_t, void* out)
        {
            if (info->dlpi_name != nullptr && info->dlpi_name[0] != '\0')
                return 0;
            for (int i = 0; i < info->dlpi_phnum; ++i)
            {
                const ElfW(Phdr)& header = info->dlpi_phdr[i];
                if (header.p_type != PT_NOTE)
                    continue;
                const unsigned char* at = reinterpret_cast<const unsigned char*>(info->dlpi_addr + header.p_vaddr);
                const unsigned char* end = at + header.p_memsz;
                while (at + sizeof(ElfW(Nhdr)) <= end)
                {
                    const ElfW(Nhdr)* note = reinterpret_cast<const ElfW(Nhdr)*>(at);
                    const unsigned char* name = at + sizeof(ElfW(Nhdr));
                    const unsigned char* descriptor = name + ((note->n_namesz + 3) & ~3u);
                    if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4
                        && std::string_view(reinterpret_cast<const char*>(name), 3) == "GNU")
                    {
                        std::string& id = *static_cast<std::string*>(out);
                        std::array<char, 4> hex{};
                        for (std::size_t byte = 0; byte < note->n_descsz; ++byte)
                        {
                            std::snprintf(hex.data(), hex.size(), "%02x", descriptor[byte]);
                            id += hex.data();
                        }
                        return 1;
                    }
                    at = descriptor + ((note->n_descsz + 3) & ~3u);
                }
            }
            return 1;
        }
#endif

#ifdef _WIN32
        // The PDB's GUID and age, as symbol stores key it.
        std::string pdbDebugId()
        {
            const auto* base = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            const auto* headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            const IMAGE_DATA_DIRECTORY& directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
            const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base + directory.VirtualAddress);
            for (std::size_t i = 0; i < directory.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i)
            {
                const unsigned char* record = base + entries[i].AddressOfRawData;
                if (entries[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || entries[i].SizeOfData < 24
                    || std::memcmp(record, "RSDS", 4) != 0)
                    continue;
                GUID guid{};
                DWORD age = 0;
                std::memcpy(&guid, record + 4, sizeof(guid));
                std::memcpy(&age, record + 20, sizeof(age));
                std::string id = std::format("{:08X}{:04X}{:04X}", guid.Data1, guid.Data2, guid.Data3);
                for (const unsigned char byte : guid.Data4)
                    id += std::format("{:02X}", byte);
                return id + std::format("{:X}", age);
            }
            return {};
        }
#endif

#ifdef _WIN32
        // GetVersionEx reports an older version without a manifest.
        std::string windowsVersion()
        {
            using GetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
            const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            if (ntdll == nullptr)
                return "unknown";
            const auto getVersion = reinterpret_cast<GetVersion>(GetProcAddress(ntdll, "RtlGetVersion"));
            OSVERSIONINFOW info{};
            info.dwOSVersionInfoSize = sizeof(info);
            if (getVersion == nullptr || getVersion(&info) != 0)
                return "unknown";
            SYSTEM_INFO system{};
            GetNativeSystemInfo(&system);
            std::string_view machine = "unknown";
            switch (system.wProcessorArchitecture)
            {
                case PROCESSOR_ARCHITECTURE_AMD64:
                    machine = "x86_64";
                    break;
                case PROCESSOR_ARCHITECTURE_ARM64:
                    machine = "aarch64";
                    break;
                case PROCESSOR_ARCHITECTURE_INTEL:
                    machine = "x86";
                    break;
                default:
                    break;
            }
            return std::format(
                "Windows {}.{}.{} {}", info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber, machine);
        }
#endif

#ifdef __linux__
        /// The field's value in bytes, if the line names it.
        std::optional<std::uint64_t> statusBytes(std::string_view line, std::string_view field)
        {
            if (!line.starts_with(field) || line.size() <= field.size() || line[field.size()] != ':')
                return std::nullopt;
            line.remove_prefix(field.size() + 1);
            const std::size_t start = line.find_first_not_of(" \t");
            if (start == std::string_view::npos)
                return std::nullopt;
            std::uint64_t kibibytes = 0;
            const std::from_chars_result result
                = std::from_chars(line.data() + start, line.data() + line.size(), kibibytes);
            if (result.ec != std::errc())
                return std::nullopt;
            return kibibytes * 1024;
        }
#endif

        std::string cpuModel()
        {
#ifdef _WIN32
            std::array<char, 256> name{};
            DWORD size = static_cast<DWORD>(name.size());
            if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                    "ProcessorNameString", RRF_RT_REG_SZ, nullptr, name.data(), &size)
                == ERROR_SUCCESS)
            {
                // Some brands pad the name with spaces.
                std::string_view text(name.data());
                const std::size_t start = text.find_first_not_of(' ');
                if (start != std::string_view::npos)
                    return std::string(text.substr(start, text.find_last_not_of(' ') - start + 1));
            }
#else
            std::ifstream stream("/proc/cpuinfo");
            std::string line;
            while (std::getline(stream, line))
            {
                const std::size_t colon = line.find(':');
                if (colon == std::string::npos)
                    continue;
                if (line.compare(0, 10, "model name") != 0)
                    continue;
                // A blank brand reads as unknown.
                const std::size_t start = line.find_first_not_of(" \t", colon + 1);
                if (start != std::string::npos)
                    return line.substr(start);
            }
#endif
            return "unknown";
        }

        double memoryMegabytes()
        {
            return static_cast<double>(Misc::getPhysicalMemoryBytes()) / (1024.0 * 1024.0);
        }

        std::string osDescription()
        {
#ifdef _WIN32
            return windowsVersion();
#else
            utsname name{};
            if (uname(&name) == 0)
                return std::string(name.sysname) + " " + name.release + " " + name.machine;
            return "unknown";
#endif
        }

        // The build id of the running executable.
        std::string executableDebugId()
        {
            std::string id;
#ifdef __linux__
            dl_iterate_phdr(&collectBuildId, &id);
#elif defined(_WIN32)
            id = pdbDebugId();
#endif
            return id.empty() ? "unknown" : id;
        }
    }

    Runtime& runtime()
    {
        static Runtime sRuntime;
        return sRuntime;
    }

    ProcessMemory processMemory()
    {
        ProcessMemory memory;
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX counters{};
        counters.cb = sizeof(counters);
        if (GetProcessMemoryInfo(
                GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
        {
            memory.mWorkingSet = counters.WorkingSetSize;
            memory.mPrivate = counters.PrivateUsage;
        }
#elif defined(__linux__)
        std::ifstream stream("/proc/self/status");
        std::string line;
        while (std::getline(stream, line))
        {
            if (const std::optional<std::uint64_t> resident = statusBytes(line, "VmRSS"))
                memory.mWorkingSet = *resident;
            else if (const std::optional<std::uint64_t> anonymous = statusBytes(line, "RssAnon"))
                memory.mPrivate += *anonymous;
            else if (const std::optional<std::uint64_t> swapped = statusBytes(line, "VmSwap"))
                memory.mPrivate += *swapped;
        }
#endif
        return memory;
    }

    std::string buildIdentity()
    {
        Json json;
        json.beginObject();
        json.pair("version", Version::getVersion());
        json.pair("commit", Version::getCommitHash());
        json.pair("tag_commit", Version::getTagHash());
        json.pair("branch", OPENMW_DIAGNOSTICS_BRANCH);
        json.pair("build_type", OPENMW_DIAGNOSTICS_BUILD_TYPE);
        json.pair("build_date", __DATE__ " " __TIME__);
        json.pair("compiler", compilerName());
        json.key("lua_api_revision").value(static_cast<double>(Version::getLuaApiRevision()));
        json.pair("debug_id", executableDebugId());
        json.endObject();
        return json.text();
    }

    std::string hostIdentity()
    {
        Json json;
        json.beginObject();
        json.pair("os", osDescription());
        json.pair("cpu", cpuModel());
        json.key("cores").value(static_cast<double>(std::thread::hardware_concurrency()));
        json.key("memory_mb").value(memoryMegabytes());
        json.key("headless").value(runtime().mHeadless);
        json.endObject();
        return json.text();
    }

    std::string rendererIdentity()
    {
        const Runtime& facts = runtime();
        Json json;
        json.beginObject();
        json.pair("entry", facts.mRendererEntry);
        json.pair("requested", facts.mRendererRequested);
        // Why an earlier entry did not start.
        json.pair("reason", facts.mRendererReason);
        json.pair("vendor", facts.mGlVendor);
        json.pair("renderer", facts.mGlRenderer);
        json.pair("version", facts.mGlVersion);
        json.pair("shading_language", facts.mGlShadingLanguage);
        json.key("context_flags").value(static_cast<double>(facts.mGlContextFlags));
        if (!facts.mFallbackChain.empty())
        {
            json.key("fallback_chain").beginArray();
            for (const std::string& entry : facts.mFallbackChain)
                json.value(entry);
            json.endArray();
        }
        if (!facts.mDeviceJson.empty())
            json.key("device").raw(facts.mDeviceJson);
        json.endObject();
        return json.text();
    }

    std::string buildStamp()
    {
        std::string commit(Version::getCommitHash());
        return "openmw " + std::string(Version::getVersion()) + " "
            + commit.substr(0, std::min<std::size_t>(7, commit.size())) + " " + OPENMW_DIAGNOSTICS_BRANCH + " "
            + OPENMW_DIAGNOSTICS_BUILD_TYPE + " " + __DATE__;
    }

    std::size_t maskHomeInPlace(std::span<char> text, std::size_t used)
    {
        const char* home = std::getenv("HOME");
#ifdef _WIN32
        if (home == nullptr)
            home = std::getenv("USERPROFILE");
#endif
        if (home == nullptr || *home == '\0')
            return used;
        std::string_view prefix(home);
        while (prefix.size() > 1 && (prefix.back() == '/' || prefix.back() == '\\'))
            prefix.remove_suffix(1);
        const auto same = [](char left, char right) {
#ifdef _WIN32
            // Windows paths ignore case and take either separator.
            const auto lower = [](char c) {
                if (c == '\\')
                    return '/';
                return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            };
            return lower(left) == lower(right);
#else
            return left == right;
#endif
        };
        // Names continue through these characters.
        const auto name = [](char c) {
            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' || c == '-'
                || c == '.' || static_cast<unsigned char>(c) >= 0x80;
        };
        // The tilde is shorter, so writes never pass the reads.
        std::size_t kept = 0;
        std::size_t at = 0;
        while (at < used)
        {
            const std::size_t end = at + prefix.size();
            // A path starts the match and a separator ends it.
            if (end <= used && std::equal(prefix.begin(), prefix.end(), text.begin() + at, same)
                && (at == 0 || (!name(text[at - 1]) && text[at - 1] != '/' && text[at - 1] != '\\'))
                && (end == used || !name(text[end])))
            {
                text[kept++] = '~';
                at = end;
                continue;
            }
            text[kept++] = text[at++];
        }
        return kept;
    }

    std::string maskHome(std::string_view text)
    {
        std::string result(text);
        result.resize(maskHomeInPlace(result, result.size()));
        return result;
    }

    std::size_t writeUtcNow(std::span<char> room)
    {
        const std::time_t now = std::time(nullptr);
        std::tm utc{};
#ifdef _WIN32
        gmtime_s(&utc, &now);
#else
        gmtime_r(&now, &utc);
#endif
        return std::strftime(room.data(), room.size(), "%Y-%m-%dT%H:%M:%SZ", &utc);
    }

    std::string utcTimestamp()
    {
        std::array<char, 32> buffer{};
        return std::string(buffer.data(), writeUtcNow(buffer));
    }
}
