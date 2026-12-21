#ifndef OPENMW_MWLUA_WEATHERTRACE_HPP
#define OPENMW_MWLUA_WEATHERTRACE_HPP

#include <sol/sol.hpp>
#include <string>
#include <string_view>

namespace MWLua
{
    // Inspect Lua debug frames without executing Lua code or modifying its stack.
    // Capture the actual calling coroutine via sol::this_state, not the main state.
    inline std::string weatherTraceLuaSource(sol::this_state state)
    {
        lua_State* lua = state;
        std::string result = "lua";
        lua_Debug frame{};
        for (int level = 0; level < 16 && lua_getstack(lua, level, &frame); ++level)
        {
            if (!lua_getinfo(lua, "Sl", &frame))
                continue;
            if (frame.what && std::string_view(frame.what) == "C")
                continue;
            const char* name = frame.source;
            if (!name || (*name != '@' && *name != '='))
                name = frame.short_src;
            std::string location(name ? name : "?");
            for (char& c : location)
                if (c == '\n' || c == '\r')
                    c = ' ';
            result += " <- " + location + ":" + std::to_string(frame.currentline);
        }
        return result;
    }
}
#endif
