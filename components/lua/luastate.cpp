#include "luastate.hpp"

#ifndef NO_LUAJIT
#include <luajit.h>
#endif // NO_LUAJIT

#include <filesystem>
#include <fstream>

#include <components/debug/debuglog.hpp>
#include <components/files/conversion.hpp>
#include <components/misc/combinedperformance.hpp>
#include <components/vfs/manager.hpp>

#include "luastateptr.hpp"
#include "scriptscontainer.hpp"
#include "utf8.hpp"

#if SOL_IS_ON(SOL_PROPAGATE_EXCEPTIONS)
#error SOL_PROPAGATE_EXCEPTIONS inhibits error checking
#endif

namespace LuaUtil
{
    static VFS::Path::Normalized packageNameToVfsPath(std::string_view packageName, const VFS::Manager& vfs)
    {
        std::string pathValue(packageName);
        std::replace(pathValue.begin(), pathValue.end(), '.', '/');
        VFS::Path::Normalized pathWithInit(pathValue + "/init.lua");
        pathValue.append(".lua");
        VFS::Path::Normalized path(pathValue);
        if (vfs.exists(path))
            return path;
        else if (vfs.exists(pathWithInit))
            return pathWithInit;
        else
            throw std::runtime_error("module not found: " + std::string(packageName));
    }

    static std::filesystem::path packageNameToPath(
        std::string_view packageName, const std::vector<std::filesystem::path>& searchDirs)
    {
        std::string path(packageName);
        std::replace(path.begin(), path.end(), '.', '/');
        std::string pathWithInit = path + "/init.lua";
        path.append(".lua");
        for (const auto& base : searchDirs)
        {
            std::filesystem::path p1 = base / path;
            if (std::filesystem::exists(p1))
                return p1;
            std::filesystem::path p2 = base / pathWithInit;
            if (std::filesystem::exists(p2))
                return p2;
        }
        throw std::runtime_error("module not found: " + std::string(packageName));
    }

    static const std::string safeFunctions[] = { "assert", "error", "ipairs", "next", "pairs", "pcall", "select",
        "tonumber", "tostring", "type", "unpack", "xpcall", "rawequal", "rawget", "rawset", "setmetatable" };
    static const std::string safePackages[] = { "coroutine", "math", "string", "table", "utf8" };

    static constexpr int64_t countHookStep = 1000;

    bool LuaState::sProfilerEnabled = true;

    void LuaState::countHook(lua_State* state, lua_Debug* /*ar*/)
    {
        LuaState* self;
        (void)lua_getallocf(state, reinterpret_cast<void**>(&self));
        if (self->mActiveScriptIdStack.empty())
            return;
        const ScriptId& activeScript = self->mActiveScriptIdStack.back();
        activeScript.mContainer->addInstructionCount(activeScript.mIndex, countHookStep);
        self->mWatchdogInstructionCounter += countHookStep;
        if (self->mSettings.mInstructionLimit > 0
            && self->mWatchdogInstructionCounter > self->mSettings.mInstructionLimit)
        {
            lua_pushstring(state,
                "Lua instruction count exceeded, probably an infinite loop in a script. "
                "To change the limit set \"[Lua] instruction limit per call\" in settings.cfg");
            lua_error(state);
        }
    }

    void* LuaState::trackingAllocator(void* ud, void* ptr, size_t osize, size_t nsize)
    {
        LuaState* self = static_cast<LuaState*>(ud);
        const uint64_t smallAllocSize = self->mSettings.mSmallAllocMaxSize;
        const uint64_t memoryLimit = self->mSettings.mMemoryLimit;

        if (!ptr)
            osize = 0;
        int64_t smallAllocDelta = 0, bigAllocDelta = 0;
        if (osize <= smallAllocSize)
            smallAllocDelta -= osize;
        else
            bigAllocDelta -= osize;
        if (nsize <= smallAllocSize)
            smallAllocDelta += nsize;
        else
            bigAllocDelta += nsize;

        if (bigAllocDelta > 0 && memoryLimit > 0 && self->mTotalMemoryUsage + nsize - osize > memoryLimit)
        {
            Log(Debug::Error) << "Lua realloc " << osize << "->" << nsize
                              << " is blocked because Lua memory limit (configurable in settings.cfg) is exceeded";
            return nullptr;
        }

        void* newPtr = nullptr;
        if (nsize == 0)
            free(ptr);
        else
        {
            newPtr = realloc(ptr, nsize);
            if (!newPtr)
            {
                Log(Debug::Error) << "Lua realloc " << osize << "->" << nsize << " failed";
                return nullptr;
            }
        }
        self->mTotalMemoryUsage += smallAllocDelta + bigAllocDelta;
        self->mSmallAllocMemoryUsage += smallAllocDelta;

        if (bigAllocDelta != 0)
        {
            auto it = osize > smallAllocSize ? self->mBigAllocOwners.find(ptr) : self->mBigAllocOwners.end();
            ScriptId id;
            if (it != self->mBigAllocOwners.end())
            {
                if (it->second.mContainer)
                    id = ScriptId{ *it->second.mContainer, it->second.mScriptIndex };
                if (ptr != newPtr || nsize <= smallAllocSize)
                    self->mBigAllocOwners.erase(it);
            }
            else if (bigAllocDelta > 0)
            {
                if (!self->mActiveScriptIdStack.empty())
                    id = self->mActiveScriptIdStack.back();
                bigAllocDelta = nsize;
            }
            if (id.mIndex >= 0)
            {
                if (static_cast<size_t>(id.mIndex) >= self->mMemoryUsage.size())
                    self->mMemoryUsage.resize(id.mIndex + 1);
                self->mMemoryUsage[id.mIndex] += bigAllocDelta;
            }
            if (id.mContainer)
            {
                id.mContainer->addMemoryUsage(id.mIndex, bigAllocDelta);
                if (newPtr && nsize > smallAllocSize)
                    self->mBigAllocOwners.emplace(newPtr, AllocOwner{ id.mContainer->mThis, id.mIndex });
            }
        }

        return newPtr;
    }

    LuaStatePtr LuaState::createLuaRuntime(LuaState* luaState)
    {
        if (sProfilerEnabled)
        {
            Log(Debug::Info) << "Initializing LuaUtil::LuaState with profiler";
            LuaStatePtr state(lua_newstate(&trackingAllocator, luaState));
            if (state != nullptr)
                return state;
            sProfilerEnabled = false;
            Log(Debug::Error) << "Failed to initialize LuaUtil::LuaState with custom allocator; disabling Lua profiler";
        }
        Log(Debug::Info) << "Initializing LuaUtil::LuaState without profiler";
        LuaStatePtr state(luaL_newstate());
        if (state == nullptr)
            throw std::runtime_error("Failed to create Lua runtime");
        return state;
    }

    LuaState::LuaState(const VFS::Manager* vfs, const ScriptsConfiguration* conf, const LuaStateSettings& settings)
        : mSettings(settings)
        , mLuaState([&] {
            LuaStatePtr state = createLuaRuntime(this);
            sol::set_default_state(state.get());
            return state;
        }())
        , mSol(mLuaState.get())
        , mConf(conf)
        , mVFS(vfs)
    {
        if (sProfilerEnabled)
            lua_sethook(mLuaState.get(), &countHook, LUA_MASKCOUNT, countHookStep);

        protectedCall([&](LuaView& view) {
            auto& sol = view.sol();
            sol.open_libraries(sol::lib::base, sol::lib::coroutine, sol::lib::math, sol::lib::bit32, sol::lib::string,
                sol::lib::table, sol::lib::os, sol::lib::debug);

#ifndef NO_LUAJIT
            sol.open_libraries(sol::lib::jit);
#endif // NO_LUAJIT

            sol["math"]["randomseed"](static_cast<unsigned>(std::time(nullptr)));
            sol["math"]["randomseed"] = [] {};

            sol["utf8"] = LuaUtf8::initUtf8Package(sol);

            sol["writeToLog"] = [](std::string_view s) { Log(Debug::Level::Info) << s; };

            sol["setEnvironment"]
                = [](const sol::environment& env, const sol::function& fn) { sol::set_environment(env, fn); };
            sol["loadFromVFS"]
                = [this](std::string_view packageName) { return loadScriptAndCache(resolveModulePath(packageName)); };
            sol["loadInternalLib"] = [this](std::string_view packageName) { return loadInternalLib(packageName); };

            // Some fixes for compatibility between different Lua versions
            if (sol["unpack"] == sol::nil)
                sol["unpack"] = sol["table"]["unpack"];
            else if (sol["table"]["unpack"] == sol::nil)
                sol["table"]["unpack"] = sol["unpack"];
            if (LUA_VERSION_NUM <= 501)
            {
                sol.script(R"(
                    local _pairs = pairs
                    local _ipairs = ipairs
                    -- script environments, sandboxed strings and ui.content set __metatable, so
                    -- getmetatable returns false here rather than nil or a table
                    pairs = function(v)
                        local meta = getmetatable(v)
                        local override = meta and rawget(meta, '__pairs')
                        return (override or _pairs)(v)
                    end
                    ipairs = function(v)
                        local meta = getmetatable(v)
                        local override = meta and rawget(meta, '__ipairs')
                        return (override or _ipairs)(v)
                    end
                )");
            }

            sol.script(R"(
                local printToLog = function(...)
                    local strs = {}
                    for i = 1, select('#', ...) do
                        strs[i] = tostring(select(i, ...))
                    end
                    return writeToLog(table.concat(strs, '\t'))
                end
                printGen = function(name) return function(...) return printToLog(name, ...) end end

                function requireGen(env, loaded, loadFn, packages, asyncFactory, hidden)
                    return function(packageName)
                        local p
                        if loaded then p = loaded[packageName] end
                        if p == nil and packages then p = packages[packageName] end
                        if p == nil then
                            if not loaded then loaded = {} end
                            if asyncFactory and packageName == 'openmw.async' then
                                -- Only the engine's side-effect-free AsyncPackageId.
                                -- Both the hidden data and the result are private.
                                p = asyncFactory(hidden)
                                asyncFactory, hidden = nil, nil
                            else
                                local loader = loadFn(packageName)
                                setEnvironment(env, loader)
                                p = loader(packageName)
                            end
                            loaded[packageName] = p
                        end
                        return p
                    end
                end

                -- Only immutable fallback bindings are shared. Each script gets
                -- fresh globals, private require results and its own print prefix.
                local sandboxMeta
                function makeScriptEnvironment(base, name, loaded, packages, asyncFactory, hidden)
                    if not sandboxMeta then
                        sandboxMeta = { __index = base, __metatable = false }
                    end
                    local env = { print = printGen(name), _G = false, require = false }
                    env._G = env
                    env.require = requireGen(env, loaded, loadFromVFS, packages, asyncFactory, hidden)
                    return setmetatable(env, sandboxMeta)
                end

                function createStrictIndexFn(tbl)
                    return function(_, key)
                        local res = tbl[key]
                        if res ~= nil then
                            return res
                        else
                            error('Key not found: '..tostring(key), 2)
                        end
                    end
                end
                function pairsForReadOnly(v)
                    local nextFn, t, firstKey = pairs(getmetatable(v).t)
                    return function(_, k) return nextFn(t, k) end, v, firstKey
                end
                function ipairsForReadOnly(v)
                    local nextFn, t, firstKey = ipairs(getmetatable(v).t)
                    return function(_, k) return nextFn(t, k) end, v, firstKey
                end
                function lenForReadOnly(v)
                    return #getmetatable(v).t
                end
                local function nextForArray(array, index)
                    index = (index or 0) + 1
                    if index <= #array then
                        return index, array[index]
                    end
                end
                function ipairsForArray(array)
                    return nextForArray, array, 0
                end

                getmetatable('').__metatable = false
                getSafeMetatable = function(v)
                    if type(v) ~= 'table' then error('getmetatable is allowed only for tables', 2) end
                    return getmetatable(v)
                end
            )");

            mSandboxEnv = sol::table(sol, sol::create);
            mSandboxEnv["_VERSION"] = sol["_VERSION"];
            for (const std::string& s : safeFunctions)
            {
                if (sol[s] == sol::nil)
                    throw std::logic_error("Lua function not found: " + s);
                mSandboxEnv[s] = sol[s];
            }
            for (const std::string& s : safePackages)
            {
                if (sol[s] == sol::nil)
                    throw std::logic_error("Lua package not found: " + s);
                mCommonPackages[s] = mSandboxEnv[s] = makeReadOnly(sol[s]);
            }
            mSandboxEnv["getmetatable"] = sol["getSafeMetatable"];
            mCommonPackages["os"] = mSandboxEnv["os"]
                = makeReadOnly(tableFromPairs<std::string_view, sol::function>(sol,
                    { { "date", sol["os"]["date"] }, { "difftime", sol["os"]["difftime"] },
                        { "time", sol["os"]["time"] } }));
        });
    }

    sol::table makeReadOnly(const sol::table& table, bool strictIndex)
    {
        if (table == sol::nil)
            return table;
        if (table.is<sol::userdata>())
            return table; // it is already userdata, no sense to wrap it again

        lua_State* luaState = table.lua_state();
        sol::state_view lua(luaState);
        sol::table meta(lua, sol::create);
        meta["t"] = table;
        if (strictIndex)
            meta[sol::meta_method::index] = lua["createStrictIndexFn"](table);
        else
            meta[sol::meta_method::index] = table;
        meta[sol::meta_method::pairs] = lua["pairsForReadOnly"];
        meta[sol::meta_method::ipairs] = lua["ipairsForReadOnly"];
        meta[sol::meta_method::length] = lua["lenForReadOnly"];
        meta[sol::meta_method::type] = "ReadOnlyTable";

        lua_newuserdata(luaState, 0);
        sol::stack::push(luaState, meta);
        lua_setmetatable(luaState, -2);
        return sol::stack::pop<sol::table>(luaState);
    }

    sol::table getMutableFromReadOnly(const sol::userdata& ro)
    {
        return ro[sol::metatable_key].get<sol::table>()["t"];
    }

    void LuaState::addCommonPackage(std::string packageName, sol::object package, bool pureAsyncFactory)
    {
        if (!package.is<sol::function>())
            package = makeReadOnly(std::move(package));
        if (packageName == "openmw.async")
            mPureAsyncFactory = pureAsyncFactory && package.is<sol::function>();
        mCommonPackages.insert_or_assign(std::move(packageName), std::move(package));
        ++mCommonPackagesRevision;
    }

    std::shared_ptr<LuaState::SharedPackages> LuaState::shareLocalPackages(
        const std::map<std::string, sol::object>& packages)
    {
        static const bool enabled = Misc::enabledUnlessZero("OPENMW_LOCAL_PACKAGE_BINDINGS");
        if (!enabled || !Misc::useSharedSandboxPackages())
            return {};
        auto result = std::make_shared<SharedPackages>();
        for (const auto& [name, package] : packages)
        {
            // Only the engine's common local API set belongs here. Preserve the
            // original per-container path if a private binding is ever added.
            if (name == "openmw.self" || name == "openmw.interfaces" || !package.is<sol::userdata>())
                return {};
            result->mBindings.emplace(name, package);
        }
        return result;
    }

    void LuaState::preparePackages(PreparedPackages& result, const std::map<std::string, sol::main_object>& packages,
        SharedPackages* shared)
    {
        if (result.mCommonRevision == mCommonPackagesRevision)
            return;
        PreparedPackages next;
        if (shared)
        {
            if (shared->mPrepared.mCommonRevision != mCommonPackagesRevision)
            {
                PreparedPackages base;
                preparePackages(base, shared->mBindings);
                sol::table lookup = sol::table::create(mSol.lua_state(), 0, 1);
                lookup[sol::meta_method::index] = base.mValues;
                shared->mLookup = std::move(lookup);
                shared->mPrepared = std::move(base);
            }
            // This path is used only by ScriptsContainer, whose addPackage
            // accepts read-only userdata. Self and interfaces stay private.
            // Never put loaded modules, async results or globals in the base.
            next.mValues = sol::table::create(mSol.lua_state(), 0, static_cast<int>(packages.size()));
            for (const auto& [key, value] : packages)
                next.mValues[key] = value;
            next.mValues[sol::metatable_key] = shared->mLookup;
            next.mLoaders = shared->mPrepared.mLoaders;
            for (auto& loader : next.mLoaders)
                if (packages.find(loader.mName) != packages.end())
                    loader.mPublish = false;
            next.mCommonRevision = mCommonPackagesRevision;
            result = std::move(next);
            return;
        }
        next.mValues = sol::table(mSol, sol::create);
        for (const auto& [key, value] : mCommonPackages)
        {
            if (value.is<sol::function>())
            {
                const auto override = packages.find(key);
                const bool publish = override == packages.end() || override->second.is<sol::function>();
                next.mLoaders.push_back({ key, value, publish });
            }
            else
                next.mValues[key] = value;
        }
        for (const auto& [key, value] : packages)
        {
            if (value.is<sol::function>())
            {
                next.mValues[key] = sol::nil;
                next.mLoaders.push_back({ key, value, true });
            }
            else
                next.mValues[key] = value;
        }
        next.mCommonRevision = mCommonPackagesRevision;
        result = std::move(next);
    }

    sol::protected_function_result LuaState::runInNewSandbox(const VFS::Path::Normalized& path,
        const std::string& envName, const std::map<std::string, sol::main_object>& packages,
        const sol::main_object& hiddenData, PreparedPackages* prepared, SharedPackages* shared)
    {
        Diagnostics::Scope timing("lua-load", path.value(), "sandbox");
        // TODO
        sol::protected_function script = loadScriptAndCache(path);

        ScriptId scriptId;
        if (hiddenData.is<sol::table>())
            scriptId = hiddenData.as<sol::table>()
                           .get<sol::optional<ScriptId>>(ScriptsContainer::sScriptIdKey)
                           .value_or(ScriptId{});

        auto maybeRunLoader = [&hiddenData, scriptId](const sol::object& package) -> sol::object {
            if (package.is<sol::function>())
                return call(scriptId, package.as<sol::function>(), hiddenData);
            else
                return package;
        };
        if (prepared && Misc::useSharedSandboxPackages())
        {
            preparePackages(*prepared, packages, shared);
            // A prepared local script normally has a single pure async factory.
            // Preserve eager evaluation for any override or additional factory.
            // Allocate the module table only on the first private require.
            if (mPureAsyncFactory && Misc::useLazyAsyncPackage() && prepared->mLoaders.size() == 1
                && prepared->mLoaders.front().mName == "openmw.async" && prepared->mLoaders.front().mPublish
                && hiddenData.is<sol::table>())
            {
                sol::environment env = call(mSol["makeScriptEnvironment"], mSandboxEnv, envName + ":", sol::nil,
                    prepared->mValues, prepared->mLoaders.front().mFunction, hiddenData).get<sol::environment>();
                sol::set_environment(env, script);
                return call(scriptId, script);
            }
            sol::table loaded = sol::table::create(mSol.lua_state(), 0, static_cast<int>(prepared->mLoaders.size()));
            for (const auto& loader : prepared->mLoaders)
            {
                // Preserve eager factory execution and its order even when a local
                // binding overrides the result. Only immutable bindings are shared.
                sol::object value = maybeRunLoader(loader.mFunction);
                if (loader.mPublish)
                    loaded[loader.mName] = value;
            }
            sol::environment env = call(mSol["makeScriptEnvironment"], mSandboxEnv, envName + ":", loaded,
                prepared->mValues).get<sol::environment>();
            sol::set_environment(env, script);
            return call(scriptId, script);
        }

        sol::environment env(mSol, sol::create, mSandboxEnv);
        env["print"] = mSol["printGen"](envName + ":");
        env["_G"] = env;
        env[sol::metatable_key]["__metatable"] = false;

        sol::table loaded(mSol, sol::create);
        for (const auto& [key, value] : mCommonPackages)
            loaded[key] = maybeRunLoader(value);
        for (const auto& [key, value] : packages)
            loaded[key] = maybeRunLoader(value);
        env["require"] = mSol["requireGen"](env, loaded, mSol["loadFromVFS"]);
        sol::set_environment(env, script);
        return call(scriptId, script);
    }

    sol::environment LuaState::newInternalLibEnvironment()
    {
        // TODO
        sol::environment env(mSol, sol::create, mSandboxEnv);
        sol::table loaded(mSol, sol::create);
        for (const std::string& s : safePackages)
            loaded[s] = static_cast<sol::object>(mSandboxEnv[s]);
        env["require"] = mSol["requireGen"](env, loaded, mSol["loadInternalLib"]);
        return env;
    }

    sol::protected_function_result LuaState::throwIfError(sol::protected_function_result&& res)
    {
        if (!res.valid())
            throw std::runtime_error(std::string("Lua error: ") += res.get<sol::error>().what());
        else
            return std::move(res);
    }

    sol::function LuaState::loadScriptAndCache(const VFS::Path::Normalized& path)
    {
        updateVfsRevision();
        auto iter = mCompiledScripts.find(path);
        if (iter != mCompiledScripts.end())
        {
#ifndef NO_LUAJIT
            auto& cached = iter->second;
            if (cached.mPendingSource)
            {
                auto source = std::move(*cached.mPendingSource);
                cached.mPendingSource.reset();
                mPendingSourceBytes -= source.size();
                // Attempt promotion once; unsupported source keeps its bytecode.
                auto factory = makeScriptFactory(path, source);
                if (factory.valid())
                {
                    auto fresh = call(factory).get<sol::function>();
                    cached.mFactory = std::move(factory);
                    cached.mBytecode = {};
                    return fresh;
                }
            }
#endif
            if (iter->second.mFactory.valid())
                return call(iter->second.mFactory).get<sol::function>();
            sol::load_result res = mSol.load(iter->second.mBytecode.as_string_view(), path.value(), sol::load_mode::binary);
            // Unless we have memory corruption issues, the bytecode is valid at this point, but loading might still
            // fail because we've hit our Lua memory cap
            if (!res.valid())
                throw std::runtime_error("Lua error: " + res.get<std::string>());
            return res;
        }
        std::string fileContent(std::istreambuf_iterator<char>(*mVFS->get(path)), {});
        sol::load_result loaded = mSol.load(fileContent, path.value(), sol::load_mode::text);
        if (!loaded.valid())
            throw std::runtime_error(std::string("Lua error: ") += loaded.get<sol::error>().what());
        sol::function res = loaded;
        CachedScript cached;
        cached.mBytecode = res.dump();
#ifndef NO_LUAJIT
        // Promote on first reuse so one-off startup modules pay only their usual
        // parse. Bound the additional retained source independently of Lua memory.
        constexpr std::size_t pendingSourceBudget = 16ull * 1024 * 1024;
        if (Misc::useLuaPrototypeCache() && fileContent.size() <= pendingSourceBudget - mPendingSourceBytes)
            cached.mPendingSource = std::move(fileContent);
#endif
        const auto inserted = mCompiledScripts.emplace(path, std::move(cached)).first;
        if (inserted->second.mPendingSource)
            mPendingSourceBytes += inserted->second.mPendingSource->size();
        return res;
    }

#ifndef NO_LUAJIT
    sol::function LuaState::makeScriptFactory(const VFS::Path::Normalized& path, std::string_view body)
    {
        // The caller retains only source already accepted as a standalone text
        // chunk. Never run a source-constructed wrapper without that validation.
        if (body.starts_with("\xEF\xBB\xBF"))
            body.remove_prefix(3);
        // Newer LuaJIT versions also accept first-line source directives.
        // Leave those on the bytecode path rather than altering debug locations.
        if (!body.starts_with('#') || body.starts_with("#!"))
        {
            std::string factorySource("return function(...) ");
            // LuaJIT accepts a first-line shebang. Turn it into a comment, keeping
            // all source newlines so runtime errors retain their original lines.
            if (body.starts_with("#!"))
            {
                factorySource += "--";
                body.remove_prefix(1);
            }
            factorySource.append(body);
            factorySource += "\nend";
            sol::load_result factory = mSol.load(factorySource, path.value(), sol::load_mode::text);
            if (factory.valid())
            {
                sol::function result = factory;
                sol::set_environment(sol::environment(mSol, sol::create), result);
                return result;
            }
        }
        // Scripts at a parser nesting limit retain the original bytecode path.
        return {};
    }
#endif

    void LuaState::updateVfsRevision()
    {
        const auto revision = mVFS->getIndexRevision();
        if (revision != mVfsRevision)
        {
            dropScriptCache();
            mVfsRevision = revision;
        }
    }

    VFS::Path::Normalized LuaState::resolveModulePath(std::string_view name)
    {
        updateVfsRevision();
        if (const auto found = mModulePaths.find(name); found != mModulePaths.end())
            return found->second;
        auto path = packageNameToVfsPath(name, *mVFS);
        // Bound this lookup cache independently of user-supplied module names.
        if (mModulePaths.size() < 4096)
            mModulePaths.emplace(name, path);
        return path;
    }

    sol::function LuaState::loadFromVFS(const VFS::Path::Normalized& path)
    {
        std::string fileContent(std::istreambuf_iterator<char>(*mVFS->get(path)), {});
        sol::load_result res = mSol.load(fileContent, path.value(), sol::load_mode::text);
        if (!res.valid())
            throw std::runtime_error(std::string("Lua error: ") += res.get<sol::error>().what());
        return res;
    }

    sol::function LuaState::loadInternalLib(std::string_view libName)
    {
        const auto path = packageNameToPath(libName, mLibSearchPaths);
        std::ifstream stream(path);
        std::string fileContent(std::istreambuf_iterator<char>(stream), {});
        sol::load_result res = mSol.load(fileContent, Files::pathToUnicodeString(path), sol::load_mode::text);
        if (!res.valid())
            throw std::runtime_error("Lua error: " + res.get<std::string>());
        return res;
    }

    std::string getLuaVersion()
    {
#ifdef NO_LUAJIT
        return LUA_RELEASE;
#else
        return LUA_RELEASE " (" LUAJIT_VERSION ")";
#endif
    }

    std::string toString(const sol::object& obj)
    {
        if (obj == sol::nil)
            return "nil";
        else if (obj.get_type() == sol::type::string)
            return "\"" + obj.as<std::string>() + "\"";
        else
            return call(sol::state_view(obj.lua_state())["tostring"], obj);
    }

    std::string Internal::formatCastingError(const sol::object& obj, const std::type_info& t)
    {
        const char* typeName = t.name();
        if (t == typeid(int))
            typeName = "int";
        else if (t == typeid(unsigned))
            typeName = "uint32";
        else if (t == typeid(size_t))
            typeName = "size_t";
        else if (t == typeid(float))
            typeName = "float";
        else if (t == typeid(double))
            typeName = "double";
        else if (t == typeid(sol::table))
            typeName = "sol::table";
        else if (t == typeid(sol::function) || t == typeid(sol::protected_function))
            typeName = "sol::function";
        else if (t == typeid(std::string) || t == typeid(std::string_view))
            typeName = "string";
        return std::string("Value \"") + toString(obj) + std::string("\" can not be casted to ") + typeName;
    }
}
