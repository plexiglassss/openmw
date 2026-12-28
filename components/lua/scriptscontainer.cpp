#include "scriptscontainer.hpp"

#include <algorithm>
#include <cmath>

#include "scripttracker.hpp"
#include "util.hpp"

#include <components/diagnostics/loading.hpp>
#include <components/esm/luascripts.hpp>
#include <components/misc/combinedperformance.hpp>

namespace
{
    struct ScriptInfo
    {
        std::string_view mInitData;
        const ESM::LuaScript* mSavedData;
    };

    // At save-file import the IDs still need remapping. Once stored in a container
    // they are already current. Only an exact ordered match can bypass merging.
    bool matchesPlan(const LuaUtil::SharedScriptIds& plan, const std::vector<ESM::LuaScript>& saved,
        const LuaUtil::ScriptsConfiguration* remap = nullptr)
    {
        static const bool enabled = Misc::enabledUnlessZero("OPENMW_SAVED_SCRIPT_RESTORE");
        if (!enabled || !Misc::useCombinedPerformance() || !plan || plan->size() != saved.size() || saved.empty())
            return false;
        return std::equal(plan->begin(), plan->end(), saved.begin(), [remap](const auto& entry, const auto& script) {
            return remap ? remap->mapId(script.mScriptId) == entry.first : script.mScriptId == entry.first;
        });
    }

    struct RestorePlan
    {
        // Keep the immutable plan alive across callbacks. Per-object state and
        // timers always come from this object's save, never from another object.
        LuaUtil::SharedScriptIds mMatched;
        std::map<int, ScriptInfo> mMerged;

        template <class F>
        void forEach(const std::vector<ESM::LuaScript>& saved, F&& visit) const
        {
            if (mMatched)
            {
                std::size_t index = 0;
                for (const auto& [id, init] : *mMatched)
                    visit(id, ScriptInfo{ init, &saved[index++] });
            }
            else
            {
                for (const auto& [id, info] : mMerged)
                    visit(id, info);
            }
        }
    };
}

namespace LuaUtil
{
    std::string_view timingScriptName(ScriptId id)
    {
        return id.mContainer ? id.mContainer->timingName(id.mIndex) : std::string_view("unattributed");
    }

    static constexpr std::string_view ENGINE_HANDLERS = "engineHandlers";
    static constexpr std::string_view EVENT_HANDLERS = "eventHandlers";

    static constexpr std::string_view INTERFACE_NAME = "interfaceName";
    static constexpr std::string_view INTERFACE = "interface";

    static constexpr std::string_view HANDLER_INIT = "onInit";
    static constexpr std::string_view HANDLER_SAVE = "onSave";
    static constexpr std::string_view HANDLER_LOAD = "onLoad";
    static constexpr std::string_view HANDLER_INTERFACE_OVERRIDE = "onInterfaceOverride";

    int64_t ScriptsContainer::sInstanceCount = 0;

    ScriptsContainer::ScriptsContainer(
        LuaUtil::LuaState* lua, std::string_view namePrefix, ScriptTracker* tracker, bool load)
        : mNamePrefix(namePrefix)
        , mLua(*lua)
        , mThis(std::make_shared<ScriptsContainer*>(this))
        , mTracker(tracker)
    {
        sInstanceCount++;
        registerEngineHandlers({ &mUpdateHandlers });
        if (load)
        {
            LoadedData& data = mData.emplace<LoadedData>();
            mLua.protectedCall([&](LuaView& view) {
                data.mPublicInterfaces = sol::table(view.sol(), sol::create);
                addPackage("openmw.interfaces", makeReadOnly(data.mPublicInterfaces));
            });
        }
    }

    void ScriptsContainer::printError(int scriptId, std::string_view msg, const std::exception& e) const
    {
        Log(Debug::Error) << mNamePrefix << "[" << scriptPath(scriptId) << "] " << msg << ": " << e.what();
    }

    void ScriptsContainer::addPackage(std::string packageName, sol::main_object package)
    {
        if (!package.is<sol::userdata>())
            throw std::logic_error("Expected package to be read-only: " + packageName);
        mAPI.insert_or_assign(std::move(packageName), std::move(package));
        mPreparedPackages = {};
    }

    bool ScriptsContainer::addCustomScript(int scriptId, std::string_view initData)
    {
        assert(mLua.getConfiguration().isCustomScript(scriptId));
        bool ok = false;
        mLua.protectedCall([&](LuaView& view) {
            std::optional<sol::function> onInit, onLoad;
            ok = addScript(view, scriptId, onInit, onLoad);
            if (ok && onInit)
                callOnInit(view, scriptId, *onInit, initData);
        });
        return ok;
    }

    void ScriptsContainer::addAutoStartedScripts()
    {
        if (getAutoStartConf().empty())
            return;
        // addScript would only find existing IDs, leaving this object unloaded.
        if (const auto* saved = std::get_if<UnloadedData>(&mData);
            saved && matchesPlan(mAutoStartScripts, saved->mScripts))
            return;
        mLua.protectedCall([&](LuaView& view) {
            for (const auto& [scriptId, data] : getAutoStartConf())
            {
                std::optional<sol::function> onInit, onLoad;
                bool ok = addScript(view, scriptId, onInit, onLoad);
                if (ok && onInit)
                    callOnInit(view, scriptId, *onInit, data);
            }
        });
    }

    bool ScriptsContainer::addScript(
        LuaView& view, int scriptId, std::optional<sol::function>& onInit, std::optional<sol::function>& onLoad)
    {
        assert(scriptId >= 0 && scriptId < static_cast<int>(mLua.getConfiguration().size()));
        // An unloaded save can already own the attachment. Loading can also
        // install it recursively. Keep that order and probe the live map once.
        if (std::holds_alternative<UnloadedData>(mData) && hasScript(scriptId))
            return false;
        LoadedData& data = ensureLoaded();
        const auto [scriptIt, inserted] = data.mScripts.try_emplace(scriptId);
        if (!inserted)
            return false;

        const VFS::Path::Normalized& path = scriptPath(scriptId);
        std::string debugName = mNamePrefix;
        debugName.push_back('[');
        debugName.append(path);
        debugName.push_back(']');

        Script& script = scriptIt->second;
        script.mHiddenData = sol::table::create(view.sol().lua_state(), 0, 2);
        script.mHiddenData[sScriptIdKey] = ScriptId{ this, scriptId };
        script.mHiddenData[sScriptDebugNameKey] = debugName;
        script.mPath = path;
        script.mStats.mAvgInstructionCount = 0;

        const auto oldMemoryUsageIt = mRemovedScriptsMemoryUsage.find(scriptId);
        if (oldMemoryUsageIt != mRemovedScriptsMemoryUsage.end())
        {
            script.mStats.mMemoryUsage = oldMemoryUsageIt->second;
            mRemovedScriptsMemoryUsage.erase(oldMemoryUsageIt);
        }
        else
            script.mStats.mMemoryUsage = 0;

        try
        {
            sol::object scriptOutput = mLua.runInNewSandbox(
                path, debugName, mAPI, script.mHiddenData, &mPreparedPackages, mSharedLocalPackages.get());
            if (scriptOutput == sol::nil)
                return true;
            sol::object engineHandlers = sol::nil, eventHandlers = sol::nil;
            for (const auto& [key, value] : cast<sol::table>(scriptOutput))
            {
                std::string_view sectionName = cast<std::string_view>(key);
                if (sectionName == ENGINE_HANDLERS)
                    engineHandlers = value;
                else if (sectionName == EVENT_HANDLERS)
                    eventHandlers = value;
                else if (sectionName == INTERFACE_NAME)
                    script.mInterfaceName = cast<std::string>(value);
                else if (sectionName == INTERFACE)
                    script.mInterface = cast<sol::table>(value);
                else
                    Log(Debug::Error) << "Not supported section '" << sectionName << "' in " << debugName;
            }
            if (engineHandlers != sol::nil)
            {
                for (const auto& [key, handler] : cast<sol::table>(engineHandlers))
                {
                    std::string_view handlerName = cast<std::string_view>(key);
                    sol::function fn = cast<sol::function>(handler);
                    if (handlerName == HANDLER_INIT)
                        onInit = std::move(fn);
                    else if (handlerName == HANDLER_LOAD)
                        onLoad = std::move(fn);
                    else if (handlerName == HANDLER_SAVE)
                        script.mOnSave = std::move(fn);
                    else if (handlerName == HANDLER_INTERFACE_OVERRIDE)
                        script.mOnOverride = std::move(fn);
                    else
                    {
                        auto it = mEngineHandlers.find(handlerName);
                        if (it == mEngineHandlers.end())
                            Log(Debug::Error) << "Not supported handler '" << handlerName << "' in " << debugName;
                        else
                        {
                            // A single new cell fans out to many activation callbacks.
                            // Reuse the same protected-call setup as onUpdate. Dispatch
                            // order, argument lifetime and the first update stay unchanged.
                            const bool hot = it->second == &mUpdateHandlers || handlerName == "onObjectActive"
                                || handlerName == "onActorActive" || handlerName == "onItemActive"
                                || handlerName == "onActive" || handlerName == "onInactive";
                            lua_State* prepareOn = hot && Misc::useTownFrameUpdates() ? mLua.unsafeState() : nullptr;
                            insertHandler(it->second->mList, scriptId, std::move(fn), prepareOn);
                        }
                    }
                }
            }
            if (eventHandlers != sol::nil)
            {
                for (const auto& [key, fn] : cast<sol::table>(eventHandlers))
                {
                    std::string_view eventName = cast<std::string_view>(key);
                    auto it = data.mEventHandlers.find(eventName);
                    if (it == data.mEventHandlers.end())
                        it = data.mEventHandlers.emplace(std::string(eventName), EventHandlerList()).first;
                    insertHandler(it->second, scriptId, cast<sol::function>(fn));
                }
            }

            if (script.mInterfaceName.empty() == script.mInterface.has_value())
            {
                Log(Debug::Error) << debugName << ": 'interfaceName' should always be used together with 'interface'";
                script.mInterfaceName.clear();
                script.mInterface = sol::nil;
            }
            else if (script.mInterface)
            {
                script.mInterface = makeReadOnly(*script.mInterface);
                insertInterface(scriptId, script);
            }

            return true;
        }
        catch (std::exception& e)
        {
            auto iter = data.mScripts.find(scriptId);
            mRemovedScriptsMemoryUsage[scriptId] = iter->second.mStats.mMemoryUsage;
            data.mScripts.erase(iter);
            Log(Debug::Error) << "Can't start " << debugName << "; " << e.what();
            return false;
        }
    }

    bool ScriptsContainer::hasScript(int scriptId) const
    {
        return std::visit(
            [&](auto&& variant) {
                using T = std::decay_t<decltype(variant)>;
                if constexpr (std::is_same_v<T, UnloadedData>)
                {
                    for (const ESM::LuaScript& script : variant.mScripts)
                    {
                        if (script.mScriptId == scriptId)
                            return true;
                    }
                    return false;
                }
                else
                {
                    static_assert(std::is_same_v<T, LoadedData>, "Non-exhaustive visitor");
                    return variant.mScripts.count(scriptId) != 0;
                }
            },
            mData);
    }

    void ScriptsContainer::removeScript(int scriptId)
    {
        LoadedData& data = ensureLoaded();
        auto scriptIter = data.mScripts.find(scriptId);
        if (scriptIter == data.mScripts.end())
            return; // no such script
        Script& script = scriptIter->second;
        if (script.mInterface)
            removeInterface(scriptId, script);
        mRemovedScriptsMemoryUsage[scriptId] = script.mStats.mMemoryUsage;
        data.mScripts.erase(scriptIter);
        for (auto& [_, handlers] : mEngineHandlers)
            removeHandler(handlers->mList, scriptId);
        for (auto& [_, handlers] : data.mEventHandlers)
            removeHandler(handlers, scriptId);
    }

    void ScriptsContainer::insertInterface(int scriptId, const Script& script)
    {
        assert(script.mInterface);
        const Script* prev = nullptr;
        const Script* next = nullptr;
        int nextId = 0;
        LoadedData& data = ensureLoaded();
        for (const auto& [otherId, otherScript] : data.mScripts)
        {
            if (scriptId == otherId || script.mInterfaceName != otherScript.mInterfaceName)
                continue;
            if (otherId < scriptId)
                prev = &otherScript;
            else
            {
                next = &otherScript;
                nextId = otherId;
                break;
            }
        }
        if (prev && script.mOnOverride)
        {
            try
            {
                LuaUtil::call({ this, scriptId }, *script.mOnOverride, *prev->mInterface);
            }
            catch (std::exception& e)
            {
                printError(scriptId, "onInterfaceOverride failed", e);
            }
        }
        if (next && next->mOnOverride)
        {
            try
            {
                LuaUtil::call({ this, nextId }, *next->mOnOverride, *script.mInterface);
            }
            catch (std::exception& e)
            {
                printError(nextId, "onInterfaceOverride failed", e);
            }
        }
        if (next == nullptr)
            data.mPublicInterfaces[script.mInterfaceName] = *script.mInterface;
    }

    void ScriptsContainer::removeInterface(int scriptId, const Script& script)
    {
        assert(script.mInterface);
        const Script* prev = nullptr;
        const Script* next = nullptr;
        int nextId = 0;
        LoadedData& data = ensureLoaded();
        for (const auto& [otherId, otherScript] : data.mScripts)
        {
            if (scriptId == otherId || script.mInterfaceName != otherScript.mInterfaceName)
                continue;
            if (otherId < scriptId)
                prev = &otherScript;
            else
            {
                next = &otherScript;
                nextId = otherId;
                break;
            }
        }
        if (next)
        {
            if (next->mOnOverride)
            {
                sol::main_object prevInterface = sol::nil;
                if (prev)
                    prevInterface = *prev->mInterface;
                try
                {
                    LuaUtil::call({ this, nextId }, *next->mOnOverride, prevInterface);
                }
                catch (std::exception& e)
                {
                    printError(nextId, "onInterfaceOverride failed", e);
                }
            }
        }
        else if (prev)
            data.mPublicInterfaces[script.mInterfaceName] = *prev->mInterface;
        else
            data.mPublicInterfaces[script.mInterfaceName] = sol::nil;
    }

    void ScriptsContainer::insertHandler(std::vector<Handler>& list, int scriptId, sol::function fn, lua_State* prepareOnState)
    {
        size_t pos = list.size();
        list.emplace_back();
        while (pos > 0 && list[pos - 1].mScriptId > scriptId)
        {
            list[pos] = std::move(list[pos - 1]);
            pos--;
        }
        list[pos].mScriptId = scriptId;
        if (prepareOnState)
            list[pos].mFn.emplace<sol::protected_function>(prepareOnState, fn);
        else
            list[pos].mFn.emplace<sol::main_function>(std::move(fn));
    }

    void ScriptsContainer::removeHandler(std::vector<Handler>& list, int scriptId)
    {
        list.erase(
            std::remove_if(list.begin(), list.end(), [scriptId](const Handler& h) { return h.mScriptId == scriptId; }),
            list.end());
    }

    void ScriptsContainer::receiveEvent(std::string_view eventName, std::string_view eventData)
    {
        LoadedData& data = ensureLoaded();
        auto it = data.mEventHandlers.find(eventName);
        if (it == data.mEventHandlers.end())
            return;
        mLua.protectedCall([&](LuaView& view) {
            sol::object object;
            try
            {
                object = LuaUtil::deserialize(view.sol(), eventData, mSerializer);
            }
            catch (std::exception& e)
            {
                Log(Debug::Error) << mNamePrefix << " can not parse eventData for '" << eventName << "': " << e.what();
                return;
            }
            EventHandlerList& list = it->second;
            for (size_t i = list.size(); i > 0; --i)
            {
                const Handler& h = list[i - 1];
                try
                {
                    Diagnostics::Callback timingCallback(eventName);
                    sol::object res = h.call(this, object);
                    if (res.is<bool>() && !res.as<bool>())
                        break; // Skip other handlers if 'false' was returned.
                }
                catch (std::exception& e)
                {
                    Log(Debug::Error) << mNamePrefix << "[" << scriptPath(h.mScriptId) << "] eventHandler[" << eventName
                                      << "] failed. " << e.what();
                }
            }
        });
    }

    void ScriptsContainer::registerEngineHandlers(std::initializer_list<EngineHandlerList*> handlers)
    {
        for (EngineHandlerList* h : handlers)
            mEngineHandlers[h->mName] = h;
    }

    void ScriptsContainer::callOnInit(LuaView& view, int scriptId, const sol::function& onInit, std::string_view data)
    {
        Diagnostics::Callback timingCallback("onInit");
        try
        {
            LuaUtil::call({ this, scriptId }, onInit, deserialize(view.sol(), data, mSerializer));
        }
        catch (std::exception& e)
        {
            printError(scriptId, "onInit failed", e);
        }
    }

    void ScriptsContainer::save(ESM::LuaScripts& data)
    {
        if (const UnloadedData* unloadedData = std::get_if<UnloadedData>(&mData))
        {
            data.mScripts = unloadedData->mScripts;
            return;
        }
        mLua.protectedCall([&](LuaView& view) { save(view, data); });
    }

    void ScriptsContainer::save(LuaView&, ESM::LuaScripts& data)
    {
        if (const UnloadedData* unloadedData = std::get_if<UnloadedData>(&mData))
        {
            data.mScripts = unloadedData->mScripts;
            return;
        }
        const auto& loadedData = std::get<LoadedData>(mData);
        const double currentRealTime = getRealTime();
        std::map<int, std::vector<ESM::LuaTimer>> timers;
        auto saveTimerFn = [&](const Timer& timer, TimerType timerType) {
            if (!timer.mSerializable)
                return;
            ESM::LuaTimer savedTimer;
            savedTimer.mTime = timer.mTime;
            if (timerType == TimerType::REAL_TIME)
                savedTimer.mTime = timer.mTime > currentRealTime ? (timer.mTime - currentRealTime) : 0.0;
            savedTimer.mType = timerType;
            savedTimer.mCallbackName = std::get<std::string>(timer.mCallback);
            savedTimer.mCallbackArgument = timer.mSerializedArg;
            timers[timer.mScriptId].push_back(std::move(savedTimer));
        };
        for (const Timer& timer : loadedData.mSimulationTimersQueue)
            saveTimerFn(timer, TimerType::SIMULATION_TIME);
        for (const Timer& timer : loadedData.mGameTimersQueue)
            saveTimerFn(timer, TimerType::GAME_TIME);
        for (const Timer& timer : loadedData.mRealTimeTimersQueue)
            saveTimerFn(timer, TimerType::REAL_TIME);
        data.mScripts.clear();
        for (auto& [scriptId, script] : loadedData.mScripts)
        {
            ESM::LuaScript savedScript;
            savedScript.mScriptId = scriptId;
            if (script.mOnSave)
            {
                try
                {
                    Diagnostics::Callback timingCallback("onSave");
                    sol::object state = LuaUtil::call({ this, scriptId }, *script.mOnSave);
                    savedScript.mData = serialize(state, mSerializer);
                }
                catch (std::exception& e)
                {
                    printError(scriptId, "onSave failed", e);
                }
            }
            auto timersIt = timers.find(scriptId);
            if (timersIt != timers.end())
                savedScript.mTimers = std::move(timersIt->second);
            data.mScripts.push_back(std::move(savedScript));
        }
    }

    void ScriptsContainer::load(const ESM::LuaScripts& data)
    {
        removeAllScripts();
        const ScriptsConfiguration& cfg = mLua.getConfiguration();

        const bool matched = matchesPlan(mAutoStartScripts, data.mScripts, &cfg);
        RestorePlan plan;
        if (matched)
            plan.mMatched = mAutoStartScripts;
        else
        {
            auto& scripts = plan.mMerged;
            for (const auto& [scriptId, initData] : getAutoStartConf())
                scripts[scriptId] = { initData, nullptr };
            for (const ESM::LuaScript& s : data.mScripts)
            {
                std::optional<int> scriptId = cfg.mapId(s.mScriptId);
                if (!scriptId)
                {
                    Log(Debug::Verbose) << "Ignoring " << mNamePrefix << "[" << s.mScriptId << "]; script not registered";
                    continue;
                }
                auto it = scripts.find(*scriptId);
                if (it != scripts.end())
                    it->second.mSavedData = &s;
                else if (cfg.isCustomScript(*scriptId))
                    scripts[*scriptId] = { cfg[*scriptId].mInitializationData, &s };
                else
                    Log(Debug::Verbose) << "Ignoring " << mNamePrefix << "[" << cfg[*scriptId].mScriptPath
                                        << "]; this script is not allowed here";
            }
        }

        mLua.protectedCall([&](LuaView& view) {
            UnloadedData& container = ensureUnloaded(view);

            if (matched)
                container.mScripts.reserve(data.mScripts.size());
            plan.forEach(data.mScripts, [&](int scriptId, const ScriptInfo& scriptInfo) {
                if (scriptInfo.mSavedData == nullptr)
                    return;
                ESM::LuaScript& script = container.mScripts.emplace_back(*scriptInfo.mSavedData);
                script.mScriptId = scriptId;
                if (!script.mData.empty())
                {
                    try
                    {
                        sol::object state = deserialize(view.sol(), script.mData, mSavedDataDeserializer);
                        script.mData = serialize(state, mSerializer);
                    }
                    catch (std::exception& e)
                    {
                        printError(scriptId, "onLoad failed", e);
                        script.mData.clear();
                    }
                }
                for (auto it = script.mTimers.begin(); it != script.mTimers.end();)
                {
                    try
                    {
                        sol::object arg = deserialize(view.sol(), it->mCallbackArgument, mSavedDataDeserializer);
                        // It is important if the order of content files was changed. The deserialize-serialize
                        // procedure updates refnums, so timer.mSerializedArg may be not equal to
                        // savedTimer.mCallbackArgument.
                        it->mCallbackArgument = serialize(arg, mSerializer);
                        ++it;
                    }
                    catch (std::exception& e)
                    {
                        printError(scriptId, "can not load timer", e);
                        it = script.mTimers.erase(it);
                    }
                }
            });
        });
    }

    ScriptsContainer::LoadedData& ScriptsContainer::ensureLoaded()
    {
        mRequiredLoading = true;
        if (LoadedData* data = std::get_if<LoadedData>(&mData))
            return *data;
        Diagnostics::Loading::Timer startup(Diagnostics::Loading::Stage::LuaContainerStartup);
        UnloadedData& unloadedData = std::get<UnloadedData>(mData);
        std::vector<ESM::LuaScript> savedScripts = std::move(unloadedData.mScripts);
        LoadedData& data = mData.emplace<LoadedData>();

        const ScriptsConfiguration& cfg = mLua.getConfiguration();

        // Fresh actors start the same immutable, already ordered attachment plan.
        // Saved objects restore per-instance state in the same ID order below.
        if (savedScripts.empty())
        {
            mLua.protectedCall([&](LuaView& view) {
                data.mPublicInterfaces = sol::table(view.sol(), sol::create);
                addPackage("openmw.interfaces", makeReadOnly(data.mPublicInterfaces));
                for (const auto& [scriptId, initData] : getAutoStartConf())
                {
                    std::optional<sol::function> onInit, onLoad;
                    if (addScript(view, scriptId, onInit, onLoad) && onInit)
                        callOnInit(view, scriptId, *onInit, initData);
                }
            });
        }

        else
        {
            const bool matched = matchesPlan(mAutoStartScripts, savedScripts);
            Diagnostics::Scope timing("lua-arrival", "ScriptsContainer", matched ? "restoreMatched" : "restoreMerged");
            RestorePlan plan;
            if (matched)
                plan.mMatched = mAutoStartScripts;
            else
            {
                auto& scripts = plan.mMerged;
                for (const auto& [scriptId, initData] : getAutoStartConf())
                    scripts[scriptId] = { initData, nullptr };
                for (const ESM::LuaScript& s : savedScripts)
                {
                    auto it = scripts.find(s.mScriptId);
                    if (it != scripts.end())
                        it->second.mSavedData = &s;
                    else if (cfg.isCustomScript(s.mScriptId))
                        scripts[s.mScriptId] = { cfg[s.mScriptId].mInitializationData, &s };
                }
            }

            mLua.protectedCall([&](LuaView& view) {
                data.mPublicInterfaces = sol::table(view.sol(), sol::create);
                addPackage("openmw.interfaces", makeReadOnly(data.mPublicInterfaces));

                const double currentRealTime = getRealTime();

                plan.forEach(savedScripts, [&](int scriptId, const ScriptInfo& scriptInfo) {
                    std::optional<sol::function> onInit, onLoad;
                    if (!addScript(view, scriptId, onInit, onLoad))
                        return;
                    if (scriptInfo.mSavedData == nullptr)
                    {
                        if (onInit)
                            callOnInit(view, scriptId, *onInit, scriptInfo.mInitData);
                        return;
                    }
                    if (onLoad)
                    {
                        try
                        {
                            sol::object state = deserialize(view.sol(), scriptInfo.mSavedData->mData, mSerializer);
                            sol::object initializationData = deserialize(view.sol(), scriptInfo.mInitData, mSerializer);
                            Diagnostics::Callback timingCallback("onLoad");
                            LuaUtil::call({ this, scriptId }, *onLoad, state, initializationData);
                        }
                        catch (std::exception& e)
                        {
                            printError(scriptId, "onLoad failed", e);
                        }
                    }
                    for (const ESM::LuaTimer& savedTimer : scriptInfo.mSavedData->mTimers)
                    {
                        Timer timer;
                        timer.mCallback = savedTimer.mCallbackName;
                        timer.mSerializable = true;
                        timer.mScriptId = scriptId;
                        timer.mTime = savedTimer.mType == TimerType::REAL_TIME
                            ? currentRealTime + savedTimer.mTime : savedTimer.mTime;

                        try
                        {
                            timer.mArg
                                = sol::main_object(deserialize(view.sol(), savedTimer.mCallbackArgument, mSerializer));
                            // It is important if the order of content files was changed. The deserialize-serialize
                            // procedure updates refnums, so timer.mSerializedArg may be not equal to
                            // savedTimer.mCallbackArgument.
                            timer.mSerializedArg = serialize(timer.mArg, mSerializer);

                            if (savedTimer.mType == TimerType::GAME_TIME)
                                data.mGameTimersQueue.push_back(std::move(timer));
                            else if (savedTimer.mType == TimerType::REAL_TIME)
                                data.mRealTimeTimersQueue.push_back(std::move(timer));
                            else
                                data.mSimulationTimersQueue.push_back(std::move(timer));
                        }
                        catch (std::exception& e)
                        {
                            printError(scriptId, "can not load timer", e);
                        }
                    }
                });
            });
        }

        std::make_heap(data.mSimulationTimersQueue.begin(), data.mSimulationTimersQueue.end());
        std::make_heap(data.mGameTimersQueue.begin(), data.mGameTimersQueue.end());
        std::make_heap(data.mRealTimeTimersQueue.begin(), data.mRealTimeTimersQueue.end());

        if (mTracker)
            mTracker->onLoad(*this);

        return data;
    }

    ScriptsContainer::UnloadedData& ScriptsContainer::ensureUnloaded(LuaView& view)
    {
        if (UnloadedData* data = std::get_if<UnloadedData>(&mData))
            return *data;
        UnloadedData data;
        save(view, data);
        mAPI.erase("openmw.interfaces");
        mPreparedPackages = {};
        UnloadedData& out = mData.emplace<UnloadedData>(std::move(data));
        for (auto& [_, handlers] : mEngineHandlers)
            handlers->mList.clear();
        mRequiredLoading = false;
        return out;
    }

    ScriptsContainer::~ScriptsContainer()
    {
        sInstanceCount--;
        *mThis = nullptr;
    }

    // Note: shouldn't be called from destructor because mEngineHandlers has pointers on
    // external objects that are already removed during child class destruction.
    void ScriptsContainer::removeAllScripts()
    {
        std::visit(
            [&](auto&& variant) {
                using T = std::decay_t<decltype(variant)>;
                if constexpr (std::is_same_v<T, UnloadedData>)
                {
                    variant.mScripts.clear();
                }
                else if constexpr (std::is_same_v<T, LoadedData>)
                {
                    for (auto& [id, script] : variant.mScripts)
                    {
                        mRemovedScriptsMemoryUsage[id] = script.mStats.mMemoryUsage;
                    }
                    variant.mScripts.clear();
                    for (auto& [_, handlers] : mEngineHandlers)
                        handlers->mList.clear();
                    variant.mEventHandlers.clear();
                    variant.mSimulationTimersQueue.clear();
                    variant.mGameTimersQueue.clear();
                    variant.mRealTimeTimersQueue.clear();
                    variant.mPublicInterfaces.clear();
                }
            },
            mData);
    }

    ScriptsContainer::Script& ScriptsContainer::getScript(int scriptId)
    {
        LoadedData& data = ensureLoaded();
        auto it = data.mScripts.find(scriptId);
        if (it == data.mScripts.end())
            throw std::logic_error("Script doesn't exist");
        return it->second;
    }

    void ScriptsContainer::registerTimerCallback(
        int scriptId, std::string_view callbackName, sol::main_protected_function callback)
    {
        getScript(scriptId).mRegisteredCallbacks.emplace(std::string(callbackName), std::move(callback));
    }

    void ScriptsContainer::insertTimer(std::vector<Timer>& timerQueue, Timer&& t)
    {
        timerQueue.push_back(std::move(t));
        std::push_heap(timerQueue.begin(), timerQueue.end());
    }

    void ScriptsContainer::setupSerializableTimer(
        TimerType type, double time, int scriptId, std::string_view callbackName, sol::main_object callbackArg)
    {
        Timer t;
        t.mCallback = std::string(callbackName);
        t.mScriptId = scriptId;
        t.mSerializable = true;
        t.mTime = time;
        t.mArg = std::move(callbackArg);
        t.mSerializedArg = serialize(t.mArg, mSerializer);
        LoadedData& data = ensureLoaded();

        if (type == TimerType::REAL_TIME)
            insertTimer(data.mRealTimeTimersQueue, std::move(t));
        else
            insertTimer(
                type == TimerType::GAME_TIME ? data.mGameTimersQueue : data.mSimulationTimersQueue, std::move(t));
    }

    void ScriptsContainer::setupUnsavableTimer(
        TimerType type, double time, int scriptId, sol::main_protected_function callback)
    {
        Timer t;
        t.mScriptId = scriptId;
        t.mSerializable = false;
        t.mTime = time;

        t.mCallback = mTemporaryCallbackCounter;
        getScript(t.mScriptId).mTemporaryCallbacks.emplace(mTemporaryCallbackCounter, std::move(callback));
        mTemporaryCallbackCounter++;
        LoadedData& data = ensureLoaded();

        if (type == TimerType::REAL_TIME)
            insertTimer(data.mRealTimeTimersQueue, std::move(t));
        else
            insertTimer(
                type == TimerType::GAME_TIME ? data.mGameTimersQueue : data.mSimulationTimersQueue, std::move(t));
    }

    void ScriptsContainer::callTimer(const Timer& t)
    {
        Diagnostics::Callback timingCallback("timer");
        try
        {
            Script& script = getScript(t.mScriptId);
            if (t.mSerializable)
            {
                const std::string& callbackName = std::get<std::string>(t.mCallback);
                auto it = script.mRegisteredCallbacks.find(callbackName);
                if (it == script.mRegisteredCallbacks.end())
                    throw std::logic_error("Callback '" + callbackName + "' doesn't exist");
                LuaUtil::call({ this, t.mScriptId }, it->second, t.mArg);
            }
            else
            {
                int64_t id = std::get<int64_t>(t.mCallback);
                LuaUtil::call({ this, t.mScriptId }, script.mTemporaryCallbacks.at(id));
                script.mTemporaryCallbacks.erase(id);
            }
        }
        catch (std::exception& e)
        {
            printError(t.mScriptId, "callTimer failed", e);
        }
    }

    void ScriptsContainer::updateTimerQueue(std::vector<Timer>& timerQueue, double time)
    {
        // Timers set up by these callbacks wait for the next update, even with no delay. Running them
        // here would never end for a callback that sets itself up again.
        std::vector<Timer> dueTimers;
        while (!timerQueue.empty() && timerQueue.front().mTime <= time)
        {
            std::pop_heap(timerQueue.begin(), timerQueue.end());
            dueTimers.push_back(std::move(timerQueue.back()));
            timerQueue.pop_back();
        }
        for (const Timer& timer : dueTimers)
            callTimer(timer);
    }

    void ScriptsContainer::processTimers(double simulationTime, double gameTime, double realTime, bool isPaused)
    {
        const auto hasDueTimer = [](const std::vector<Timer>& queue, double time) {
            return !queue.empty() && queue.front().mTime <= time;
        };
        if (const auto* data = std::get_if<LoadedData>(&mData);
            data && !hasDueTimer(data->mRealTimeTimersQueue, realTime)
            && (isPaused || (!hasDueTimer(data->mSimulationTimersQueue, simulationTime)
                && !hasDueTimer(data->mGameTimersQueue, gameTime))))
        {
            // Match ensureLoaded's activity mark even though no Lua work is
            // needed. The tracker must retain a container that is still used.
            mRequiredLoading = true;
            return;
        }
        mLua.protectedCall([&](LuaView& view) {
            LoadedData& data = ensureLoaded();
            if (!isPaused)
            {
                updateTimerQueue(data.mSimulationTimersQueue, simulationTime);
                updateTimerQueue(data.mGameTimersQueue, gameTime);
            }
            updateTimerQueue(data.mRealTimeTimersQueue, realTime);
        });
    }

    static constexpr float instructionCountAvgCoef = 1.0f / 30; // averaging over approximately 30 frames

    float ScriptsContainer::decayedInstructionCount(const Script& script) const
    {
        // averageValue = averageValue * (1-c) + newValue * c, once per frame. Frames the script
        // sat out only decay it, so they fold into a single power instead of being walked.
        constexpr float decayPerFrame = 1 - instructionCountAvgCoef;
        const int64_t frames = mStatsFrame - script.mStatsFrame;
        if (frames <= 0 || script.mStats.mAvgInstructionCount == 0)
            return script.mStats.mAvgInstructionCount;
        const float decay = frames == 1 ? decayPerFrame : std::pow(decayPerFrame, static_cast<float>(frames));
        const float decayed = script.mStats.mAvgInstructionCount * decay;
        return decayed < 5 ? 0 : decayed; // speeding up converge to zero if newValue is zero
    }

    void ScriptsContainer::addInstructionCount(int scriptId, int64_t instructionCount)
    {
        if (LoadedData* data = std::get_if<LoadedData>(&mData))
        {
            auto it = data->mScripts.find(scriptId);
            if (it != data->mScripts.end())
            {
                Script& script = it->second;
                script.mStats.mAvgInstructionCount = decayedInstructionCount(script);
                script.mStatsFrame = mStatsFrame;
                script.mStats.mAvgInstructionCount += instructionCount * instructionCountAvgCoef;
            }
        }
    }

    void ScriptsContainer::addMemoryUsage(int scriptId, int64_t memoryDelta)
    {
        int64_t* usage = std::visit(
            [&](auto&& variant) {
                using T = std::decay_t<decltype(variant)>;
                if constexpr (std::is_same_v<T, LoadedData>)
                {
                    auto it = variant.mScripts.find(scriptId);
                    if (it != variant.mScripts.end())
                        return &it->second.mStats.mMemoryUsage;
                }
                auto [rIt, _] = mRemovedScriptsMemoryUsage.emplace(scriptId, 0);
                return &rIt->second;
            },
            mData);
        *usage += memoryDelta;

        if (mLua.getSettings().mLogMemoryUsage)
        {
            int64_t after = *usage;
            int64_t before = after - memoryDelta;
            // Logging only if one of the most significant bits of used memory size was changed.
            // Otherwise it is too verbose.
            if ((before ^ after) * 8 > after)
                Log(Debug::Verbose) << mNamePrefix << "[" << scriptPath(scriptId) << "] memory usage " << before
                                    << " -> " << after;
        }
    }

    void ScriptsContainer::collectStats(std::vector<ScriptStats>& stats) const
    {
        stats.resize(mLua.getConfiguration().size());
        if (const LoadedData* data = std::get_if<LoadedData>(&mData))
        {
            for (auto& [id, script] : data->mScripts)
            {
                stats[id].mAvgInstructionCount += decayedInstructionCount(script);
                stats[id].mMemoryUsage += script.mStats.mMemoryUsage;
            }
        }
        for (auto& [id, mem] : mRemovedScriptsMemoryUsage)
            stats[id].mMemoryUsage += mem;
    }

    ScriptsContainerWeakPtr ScriptsContainer::getWeakPointer() const
    {
        return ScriptsContainerWeakPtr(mThis);
    }

    ScriptsContainer::Script::~Script()
    {
        if (mHiddenData != sol::nil)
            mHiddenData[sScriptIdKey] = sol::nil;
    }
}
