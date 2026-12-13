#ifndef OPENMW_DIAGNOSTICS_WEATHERTRACE_HPP
#define OPENMW_DIAGNOSTICS_WEATHERTRACE_HPP

#include <components/debug/debuglog.hpp>

#include <chrono>
#include <map>
#include <string>
#include <string_view>
#include <utility>

// Temporary diagnostic build: no changes to weather selection, RNG, saves or settings.
namespace WeatherTrace
{
    inline thread_local std::string_view activeSource;
    class SourceScope
    {
        std::string mSource;
        std::string_view mPrevious;

    public:
        explicit SourceScope(std::string source)
            : mSource(std::move(source))
            , mPrevious(activeSource)
        {
            activeSource = mSource;
        }
        ~SourceScope() { activeSource = mPrevious; }
        SourceScope(const SourceScope&) = delete;
        SourceScope& operator=(const SourceScope&) = delete;
    };

    inline std::string_view source()
    {
        return activeSource.empty() ? std::string_view("native/unattributed") : activeSource;
    }

    // Coalesce identical high-frequency commands (per source, region, and arguments).
    // The first request is always recorded; subsequent log rows include the number
    // of identical calls since the previous row. Changed arguments get separate rows.
    inline void request(std::string_view event, const std::string& region, const std::string& details,
        int day, float hour)
    {
        using Clock = std::chrono::steady_clock;
        struct Entry
        {
            Clock::time_point last{};
            unsigned long long suppressed = 0;
            bool seen = false;
        };
        static thread_local std::map<std::string, Entry> entries;
        std::string key(source());
        key += '\n';
        key += event;
        key += '\n';
        key += region;
        key += '\n';
        key += details;
        auto& entry = entries[key];
        const auto now = Clock::now();
        if (entry.seen && now - entry.last < std::chrono::seconds(1))
        {
            ++entry.suppressed;
            return;
        }
        Log(Debug::Info) << "[WeatherTrace] REQUEST " << event << " source=" << source()
                         << " region=" << region << " day=" << day << " hour=" << hour
                         << ' ' << details << " identical_since_previous=" << entry.suppressed + 1;
        entry.seen = true;
        entry.last = now;
        entry.suppressed = 0;
    }
}

#endif
