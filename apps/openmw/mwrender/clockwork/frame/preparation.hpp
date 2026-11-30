#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_PREPARATION_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_PREPARATION_H

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string_view>

#include <components/debug/debuglog.hpp>

namespace MWRender::Clockwork
{
    class PreparationError : public std::runtime_error
    {
    public:
        PreparationError()
            : std::runtime_error("Shader preparation failed. Try OpenGL; see openmw.log.")
        {
        }
    };

    enum class Compiles : std::uint8_t
    {
        Allowed,
        Reported,
        Rejected,
    };

    /// Names the caller in unprepared shader lines.
    class CompileSite
    {
    public:
        explicit CompileSite(const char* name)
            : mPrevious(sName)
        {
            sName = name;
        }

        ~CompileSite() { sName = mPrevious; }

        CompileSite(const CompileSite&) = delete;
        CompileSite& operator=(const CompileSite&) = delete;

        static const char* name() { return sName; }

    private:
        inline static thread_local const char* sName = "other";
        const char* mPrevious;
    };

    class CompileScope
    {
    public:
        explicit CompileScope(Compiles mode)
            : mPrevious(sMode)
        {
            sMode = mode;
        }

        explicit CompileScope(bool allowed)
            : CompileScope(allowed ? Compiles::Allowed : Compiles::Rejected)
        {
        }

        ~CompileScope() { sMode = mPrevious; }

        CompileScope(const CompileScope&) = delete;
        CompileScope& operator=(const CompileScope&) = delete;

        static bool allowed() { return sMode == Compiles::Allowed; }

        static bool rejected() { return sMode == Compiles::Rejected; }

        static std::uint64_t misses() { return sMisses.load(std::memory_order_relaxed); }

        /// OPENMW_STRICT_COMPILES rejects gameplay misses instead of logging.
        static Compiles gameplay()
        {
            static const bool strict = std::getenv("OPENMW_STRICT_COMPILES") != nullptr;
            return strict ? Compiles::Rejected : Compiles::Reported;
        }

        static void require(std::string_view name)
        {
            if (sMode == Compiles::Allowed)
                return;
            // Reported misses still compile; the first ones are named.
            const auto misses = sMisses.fetch_add(1, std::memory_order_relaxed);
            if (sMode == Compiles::Rejected || misses < 64)
                Log(Debug::Error) << "Unprepared shader: " << name << " at " << CompileSite::name();
            if (sMode == Compiles::Rejected)
                throw PreparationError{};
        }

    private:
        inline static thread_local Compiles sMode = Compiles::Allowed;
        inline static std::atomic<std::uint64_t> sMisses{ 0 };
        Compiles mPrevious;
    };

    [[noreturn]] inline void rethrowPreparation(const std::exception_ptr& error)
    {
        try
        {
            std::rethrow_exception(error);
        }
        catch (const PreparationError&)
        {
            throw;
        }
        catch (const std::exception& exception)
        {
            Log(Debug::Error) << "Shader preparation failed: " << exception.what();
        }
        catch (...)
        {
            Log(Debug::Error) << "Shader preparation failed with an unknown exception";
        }
        throw PreparationError{};
    }
}

#endif
