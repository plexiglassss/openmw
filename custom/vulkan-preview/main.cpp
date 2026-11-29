// SPDX-License-Identifier: GPL-3.0-or-later
#include "model.hpp"
#include "renderer.hpp"

#include <charconv>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <components/debug/debuglog.hpp>
#include <components/files/conversion.hpp>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace
{
    std::filesystem::path executableDirectory(const char* argument)
    {
#ifdef _WIN32
        std::wstring path(1024, L'\0');
        while (path.size() <= 32768)
        {
            const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
            if (length == 0)
                break;
            if (length < path.size())
            {
                path.resize(length);
                return std::filesystem::path(path).parent_path();
            }
            path.resize(path.size() * 2);
        }
#elif defined(__APPLE__)
        std::uint32_t length = 0;
        _NSGetExecutablePath(nullptr, &length);
        std::vector<char> path(length);
        if (_NSGetExecutablePath(path.data(), &length) == 0)
            return std::filesystem::weakly_canonical(path.data()).parent_path();
#else
        for (const char* proc : {"/proc/self/exe", "/proc/curproc/file", "/proc/curproc/exe"})
        {
            std::error_code error;
            const auto path = std::filesystem::read_symlink(proc, error);
            if (!error && path.is_absolute())
                return path.parent_path();
        }
#endif
        const auto fallback = std::filesystem::absolute(Files::pathFromUnicodeString(argument));
        if (std::filesystem::is_regular_file(fallback))
            return std::filesystem::weakly_canonical(fallback).parent_path();
        throw std::runtime_error("Cannot locate the executable's shader directory; specify --shaders explicitly");
    }

    int positiveInteger(std::string_view text)
    {
        int value = 0;
        const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
        if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value <= 0 || value > 16384)
            throw std::runtime_error("Expected an integer between 1 and 16384");
        return value;
    }

    constexpr const char* help = R"(OpenMW experimental Vulkan asset preview
Usage: openmw-vulkan-preview [--bsa ARCHIVE] [--data DIRECTORY]... --model meshes/path.nif [options]

Sources are read-only and listed from lowest to highest priority; the last source wins.
This previews static Morrowind NIF geometry. It is not a playable Vulkan OpenMW build.
It never reads game configuration, plugins, Lua, or saved games.

  --inspect              Parse the asset and print JSON; do not create a Vulkan device
  --offscreen FILE.ppm   Render a real Vulkan frame and read it back to a PPM file
  --validate             Require Khronos validation layers; fail on validation errors
  --width N --height N   Image/window dimensions (default 640 x 480)
  --front                Front orthographic view (also useful for reproducible captures)
  --frames N             Exit an interactive window after N frames
  --shaders DIRECTORY   Override the adjacent shaders directory
  --help                Print this help

The default opens an orbitable window. Escape closes it.
Materials are unlit and two-sided. Animated, skinned, particle, alpha-tested,
alpha-blended, multi-textured, billboard and LOD assets are not supported.
)";
}

int main(int argc, char** argv)
{
    try
    {
        Log::sMinDebugLevel = Debug::Error;
        std::vector<Preview::Source> sources;
        std::string modelPath;
        bool inspectOnly = false;
        Preview::RenderOptions options;
        for (int i = 1; i < argc; ++i)
        {
            const std::string_view arg(argv[i]);
            auto value = [&]() -> const char* {
                if (++i >= argc)
                    throw std::runtime_error("Missing argument after " + std::string(arg));
                return argv[i];
            };
            if (arg == "--help" || arg == "-h")
            {
                std::cout << help;
                return 0;
            }
            if (arg == "--data" || arg == "--bsa")
                sources.push_back({Files::pathFromUnicodeString(value()), arg == "--bsa"});
            else if (arg == "--model")
                modelPath = value();
            else if (arg == "--inspect")
                inspectOnly = true;
            else if (arg == "--validate")
                options.validation = true;
            else if (arg == "--front")
                options.front = true;
            else if (arg == "--offscreen")
                options.output = Files::pathFromUnicodeString(value());
            else if (arg == "--shaders")
                options.shaders = Files::pathFromUnicodeString(value());
            else if (arg == "--width")
                options.width = positiveInteger(value());
            else if (arg == "--height")
                options.height = positiveInteger(value());
            else if (arg == "--frames")
                options.frames = positiveInteger(value());
            else
                throw std::runtime_error("Unknown option: " + std::string(arg));
        }
        if (sources.empty() || modelPath.empty())
            throw std::runtime_error("At least one --data/--bsa source and --model are required; see --help");
        if (inspectOnly && !options.output.empty())
            throw std::runtime_error("--inspect and --offscreen select different modes");
        const auto model = Preview::load(sources, modelPath);
        if (inspectOnly)
            Preview::inspect(model, std::cout);
        else
        {
            if (options.shaders.empty())
                options.shaders = executableDirectory(argv[0]) / "shaders";
            std::cerr << "EXPERIMENTAL: unlit, opaque, two-sided asset preview; game renderer parity is unfinished.\n";
            for (const auto& warning : model.warnings)
                std::cerr << "Preview limitation: " << warning << '\n';
            Preview::render(model, options);
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "openmw-vulkan-preview: " << e.what() << '\n';
        return 1;
    }
}
