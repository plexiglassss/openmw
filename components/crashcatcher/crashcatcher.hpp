#ifndef OPENMW_COMPONENTS_CRASHCATCHER_CRASHCATCHER_HPP
#define OPENMW_COMPONENTS_CRASHCATCHER_CRASHCATCHER_HPP

#include <filesystem>
#include <span>

#if (defined(__APPLE__) || (defined(__linux) && !defined(ANDROID)) || (defined(__unix) && !defined(ANDROID))           \
    || defined(__posix))
void crashCatcherInstall(int argc, char** argv, const std::filesystem::path& crashLogPath);
/// Only writes the crash capture, then lets the signal kill.
void crashCaptureInstall();
#else
inline void crashCatcherInstall(int /*argc*/, char** /*argv*/, const std::filesystem::path& /*crashLogPath*/) {}
inline void crashCaptureInstall() {}
#endif

#ifdef _WIN32
/// Lets the crash monitor copy the arena; empty withdraws it.
void crashArenaPublish(std::span<const char> bytes);
#else
inline void crashArenaPublish(std::span<const char> /*bytes*/) {}
#endif

#endif
