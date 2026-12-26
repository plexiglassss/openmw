#include <tuple>
#include <components/widgets/windowsnap.hpp>
#include "uibindings.hpp"
#include <components/lua_ui/input.hpp>
#include <SDL_keyboard.h>

#include <unordered_map>
#include <utility>
#include <vector>

#include <components/lua/util.hpp>
#include <components/lua_ui/alignment.hpp>
#include <components/lua_ui/content.hpp>
#include <components/lua_ui/element.hpp>
#include <components/lua_ui/layers.hpp>
#include <components/lua_ui/registerscriptsettings.hpp>
#include <components/lua_ui/scriptsettings.hpp>
#include <components/lua_ui/resources.hpp>
#include <components/lua_ui/util.hpp>

#include <components/misc/finitevalues.hpp>
#include <components/misc/strings/format.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/esm3/loadspel.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>

#include <cmath>
#include <numbers>

#include "bartersalefilterbindings.hpp"
#include "context.hpp"
#include "luamanagerimp.hpp"

#include "../mwbase/environment.hpp"
#include "../mwbase/inputmanager.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwworld/esmstore.hpp"

#include <format>

namespace sol
{
    template <>
    struct is_automagical<LuaUi::Layer> : std::false_type
    {
    };
}

namespace MWLua
{
    namespace
    {
        constexpr int sMaxCursorSize = 128;

        const std::unordered_map<MWGui::GuiMode, std::string_view> modeToName{
            { MWGui::GM_Inventory, "Interface" },
            { MWGui::GM_Container, "Container" },
            { MWGui::GM_Companion, "Companion" },
            { MWGui::GM_MainMenu, "MainMenu" },
            { MWGui::GM_Journal, "Journal" },
            { MWGui::GM_Scroll, "Scroll" },
            { MWGui::GM_Book, "Book" },
            { MWGui::GM_Alchemy, "Alchemy" },
            { MWGui::GM_Repair, "Repair" },
            { MWGui::GM_Dialogue, "Dialogue" },
            { MWGui::GM_Barter, "Barter" },
            { MWGui::GM_Rest, "Rest" },
            { MWGui::GM_SpellBuying, "SpellBuying" },
            { MWGui::GM_Travel, "Travel" },
            { MWGui::GM_SpellCreation, "SpellCreation" },
            { MWGui::GM_Enchanting, "Enchanting" },
            { MWGui::GM_Recharge, "Recharge" },
            { MWGui::GM_Training, "Training" },
            { MWGui::GM_MerchantRepair, "MerchantRepair" },
            { MWGui::GM_Levelup, "LevelUp" },
            { MWGui::GM_Name, "ChargenName" },
            { MWGui::GM_Race, "ChargenRace" },
            { MWGui::GM_Birth, "ChargenBirth" },
            { MWGui::GM_Class, "ChargenClass" },
            { MWGui::GM_ClassGenerate, "ChargenClassGenerate" },
            { MWGui::GM_ClassPick, "ChargenClassPick" },
            { MWGui::GM_ClassCreate, "ChargenClassCreate" },
            { MWGui::GM_Review, "ChargenClassReview" },
            { MWGui::GM_Loading, "Loading" },
            { MWGui::GM_LoadingWallpaper, "LoadingWallpaper" },
            { MWGui::GM_Jail, "Jail" },
            { MWGui::GM_QuickKeysMenu, "QuickKeysMenu" },
        };

        bool isAllowedWithoutGame(MWGui::GuiMode mode)
        {
            return mode == MWGui::GM_MainMenu || mode == MWGui::GM_Loading || mode == MWGui::GM_LoadingWallpaper;
        }

        const auto nameToMode = [] {
            std::unordered_map<std::string_view, MWGui::GuiMode> res;
            for (const auto& [mode, name] : modeToName)
                res[name] = mode;
            return res;
        }();
    }

    sol::table registerUiApi(const Context& context)
    {
        sol::state_view lua = context.sol();
        bool menu = context.mType == Context::Menu;

        MWBase::WindowManager* windowManager = MWBase::Environment::get().getWindowManager();

        sol::table api(lua, sol::create);
        api["CursorMode"]
            = LuaUtil::makeStrictReadOnly(LuaUtil::tableFromPairs<std::string_view, MWBase::CursorMode>(lua,
                { { "CONFINED", MWBase::CursorMode::Confined }, { "FREE", MWBase::CursorMode::Free },
                    { "LOCKED", MWBase::CursorMode::Locked } }));
        api["setCursorMode"] = [luaManager = context.mLuaManager](MWBase::CursorMode mode) {
            luaManager->addAction([mode] { MWBase::Environment::get().getInputManager()->setCursorMode(mode); });
        };
        api["getCursorMode"] = []() { return MWBase::Environment::get().getInputManager()->getCursorMode(); };
        api["setCursorPosition"] = [luaManager = context.mLuaManager](const Misc::FiniteVec2f& position) {
            luaManager->addAction(
                [position] { MWBase::Environment::get().getInputManager()->setCursorPosition(position); });
        };
        api["getCursorPosition"] = []() { return MWBase::Environment::get().getInputManager()->getCursorPosition(); };
        api["setCursorVisible"] = [luaManager = context.mLuaManager](bool visible) {
            luaManager->addAction(
                [visible] { MWBase::Environment::get().getWindowManager()->setCursorVisible(visible); });
        };
        api["getCursorVisible"] = [windowManager]() { return windowManager->getCursorVisible(); };
        api["_setHudVisibility"] = [luaManager = context.mLuaManager](bool state) {
            luaManager->addAction([state] { MWBase::Environment::get().getWindowManager()->setHudVisibility(state); });
        };
        api["_isHudVisible"] = []() -> bool { return MWBase::Environment::get().getWindowManager()->isHudVisible(); };
        api["_getDefaultFontSize"] = []() -> int { return Settings::gui().mFontSize; };
        api["showMessage"]
            = [luaManager = context.mLuaManager](std::string_view message, const sol::optional<sol::table>& options) {
                  MWGui::ShowInDialogueMode mode = MWGui::ShowInDialogueMode_IfPossible;
                  if (options.has_value())
                  {
                      auto showInDialogue = options->get<sol::optional<bool>>("showInDialogue");
                      if (showInDialogue.has_value())
                      {
                          if (*showInDialogue)
                              mode = MWGui::ShowInDialogueMode_Only;
                          else
                              mode = MWGui::ShowInDialogueMode_Never;
                      }
                  }
                  luaManager->addUIMessage(message, mode);
              };

        api["_showInteractiveMessage"] = [windowManager](std::string_view message, sol::optional<sol::table>) {
            windowManager->interactiveMessageBox(message, { "#{Interface:OK}" });
        };
        api["CONSOLE_COLOR"] = LuaUtil::makeStrictReadOnly(LuaUtil::tableFromPairs<std::string, Misc::Color>(lua,
            {
                { "Default", Misc::Color::fromHex(MWBase::WindowManager::sConsoleColor_Default.substr(1)) },
                { "Error", Misc::Color::fromHex(MWBase::WindowManager::sConsoleColor_Error.substr(1)) },
                { "Success", Misc::Color::fromHex(MWBase::WindowManager::sConsoleColor_Success.substr(1)) },
                { "Info", Misc::Color::fromHex(MWBase::WindowManager::sConsoleColor_Info.substr(1)) },
            }));
        api["printToConsole"] = [luaManager = context.mLuaManager](std::string_view message, const Misc::Color& color) {
            luaManager->addInGameConsoleMessage(std::format("{}\n", message), color);
        };
        api["setConsoleMode"] = [luaManager = context.mLuaManager, windowManager](std::string_view mode) {
            luaManager->addAction([mode = std::string(mode), windowManager] { windowManager->setConsoleMode(mode); });
        };
        api["getConsoleMode"] = [windowManager]() -> std::string_view { return windowManager->getConsoleMode(); };
        api["setConsoleSelectedObject"] = [luaManager = context.mLuaManager, windowManager](const sol::object& obj) {
            if (obj == sol::nil)
                luaManager->addAction([windowManager] { windowManager->setConsoleSelectedObject(MWWorld::Ptr()); });
            else
            {
                if (!obj.is<LObject>())
                    throw std::runtime_error("Game object expected");
                luaManager->addAction(
                    [windowManager, obj = obj.as<LObject>()] { windowManager->setConsoleSelectedObject(obj.ptr()); });
            }
        };
        if (!menu)
        {
            api["BARTER_SALE_FILTER_VERSION"] = 1;
            api["setBarterSaleFilter"] = [luaManager = context.mLuaManager](
                                             const sol::object& id, const sol::table& rule) {
                std::string name = readBarterSaleFilterId(id);
                // Parse and validate the complete table before replacing the old rule. Publishing
                // copied rule data is immediate and does not run Lua from the native GUI thread.
                BarterSaleFilter filter = readBarterSaleFilter(rule);
                luaManager->setBarterSaleFilter(std::move(name), std::move(filter));
            };
            api["removeBarterSaleFilter"] = [luaManager = context.mLuaManager](const sol::object& id) {
                luaManager->removeBarterSaleFilter(readBarterSaleFilterId(id));
            };
            api["getInteractiveMessageBox"] = [windowManager](
                sol::this_state state, sol::optional<double> previousId) -> sol::object {
                std::optional<MWGui::MessageBoxId> lastId;
                if (previousId)
                    lastId = MWGui::checkedMessageBoxId(*previousId);
                const auto info = windowManager->getInteractiveMessageBoxInfo(lastId);
                if (!info)
                    return sol::nil;
                sol::table result(state, sol::create);
                result["id"] = info->mId;
                result["message"] = info->mMessage;
                sol::table buttons(state, sol::create);
                for (std::size_t i = 0; i < info->mButtons.size(); ++i)
                    buttons[LuaUtil::toLuaIndex(i)] = info->mButtons[i];
                result["buttons"] = buttons;
                if (!info->mSourceScriptId.empty())
                    result["sourceScriptId"] = info->mSourceScriptId;
                return result;
            };
            api["setMessageBoxButtonSpellTooltips"] = [luaManager = context.mLuaManager, windowManager](
                double generation, const sol::table& requested) {
                const auto id = MWGui::checkedMessageBoxId(generation);
                const auto info = windowManager->getInteractiveMessageBoxInfo();
                if (!info || info->mId != id)
                    return;
                MWGui::MessageBoxSpellTooltips tooltips;
                const auto& spells = MWBase::Environment::get().getESMStore()->get<ESM::Spell>();
                for (const auto& [key, value] : requested)
                {
                    if (key.get_type() != sol::type::number || value.get_type() != sol::type::string)
                        throw std::invalid_argument("Message box tooltips must map 1-based button indices to spell IDs");
                    const auto index = MWGui::checkedMessageBoxButtonIndex(key.as<double>(), info->mButtons.size());
                    const auto spellId = ESM::RefId::deserializeText(value.as<std::string>());
                    if (spellId.empty() || !spells.search(spellId))
                        throw std::invalid_argument("Message box tooltip spell does not exist: " + spellId.serializeText());
                    tooltips.emplace(index, spellId.serialize());
                }
                luaManager->addAction(
                    [windowManager, id, tooltips = std::move(tooltips)] {
                        windowManager->setMessageBoxButtonSpellTooltips(id, tooltips);
                    },
                    "Set message box button spell tooltips");
            };
            api["getWorldTooltipObject"] = [windowManager](sol::this_state state) -> sol::object {
                const auto object = windowManager->getWorldTooltipObject();
                if (object.isEmpty())
                    return sol::nil;
                return sol::make_object(state, LObject(object));
            };
            api["worldTooltipSuppressionSupported"] = true;
            api["setWorldTooltip"] = [luaManager = context.mLuaManager, windowManager](sol::optional<LObject> object,
                                         sol::optional<std::shared_ptr<LuaUi::Element>> element) {
                luaManager->addAction(
                    [windowManager, object, element] {
                        windowManager->setWorldTooltip(
                            object ? object->ptrOrEmpty() : MWWorld::Ptr(), element.value_or(nullptr));
                    },
                    "Set world tooltip");
            };
        }
        api["snapWindow"] = [](const std::shared_ptr<LuaUi::Element>& element,
                                  const osg::Vec2f& position, const osg::Vec2f& size) {
            if (!element || !element->mRoot)
                return position;
            const auto point = Gui::snapWindow(element->mRoot->widget(),
                MyGUI::IntCoord(int(position.x()), int(position.y()), int(size.x()), int(size.y())));
            return osg::Vec2f(float(point.left), float(point.top));
        };
        api["snapWindowResize"] = [](const std::shared_ptr<LuaUi::Element>& element,
            const osg::Vec2f& position, const osg::Vec2f& size, int edges, const osg::Vec2f& minimum) {
            auto r = MyGUI::IntCoord(int(position.x()), int(position.y()), int(size.x()), int(size.y()));
            if (element && element->mRoot)
                r = Gui::snapResizeWindow(element->mRoot->widget(), r, edges, int(minimum.x()), int(minimum.y()));
            return std::make_tuple(osg::Vec2f(float(r.left), float(r.top)), osg::Vec2f(float(r.width), float(r.height)));
        };
        api["content"] = LuaUi::loadContentConstructor(context.mLua);

        api["create"]
            = [luaManager = context.mLuaManager, menu](const sol::table& layout, sol::optional<sol::table> options) {
                  auto element = LuaUi::Element::make(layout, menu, options, luaManager->uiResourceManager());
                  if (!options || !options->raw_get<sol::optional<bool>>("deferUntilAttached").value_or(false))
                      luaManager->addAction([element] { element->create(); }, "Create UI");
                  return element;
              };

        api["getElements"] = [menu](sol::this_state thisState, sol::optional<std::string_view> layer) {
            sol::table res(thisState, sol::create);
            std::unordered_map<MyGUI::ILayerNode*, std::vector<std::shared_ptr<LuaUi::Element>>> elementsByLayerNode;
            LuaUi::Element::forEachShared(menu, [&](const std::shared_ptr<LuaUi::Element>& element) {
                if ((element->mState != LuaUi::Element::Created && element->mState != LuaUi::Element::Update)
                    || element->mRoot == nullptr)
                    return;

                MyGUI::ILayer* elementLayer = nullptr;
                MyGUI::ILayerNode* layerNode = nullptr;
                for (LuaUi::WidgetExtension* ext = element->mRoot; ext != nullptr && elementLayer == nullptr;
                     ext = ext->getParent())
                {
                    elementLayer = ext->widget()->getLayer();
                    layerNode = ext->widget()->getLayerNode();
                }

                if (!elementLayer)
                    return;

                if (layer && elementLayer->getName() != *layer)
                    return;

                elementsByLayerNode[layerNode].push_back(element);
            });

            size_t index = 1;
            const auto appendLayer = [&](MyGUI::ILayer* currentLayer) {
                for (size_t nodeIndex = 0; nodeIndex < currentLayer->getLayerNodeCount(); ++nodeIndex)
                {
                    const auto it = elementsByLayerNode.find(currentLayer->getLayerNodeAt(nodeIndex));
                    if (it == elementsByLayerNode.end())
                        continue;
                    for (std::shared_ptr<LuaUi::Element>& element : it->second)
                        res[index++] = std::move(element);
                    elementsByLayerNode.erase(it);
                }
            };

            MyGUI::LayerManager& layerManager = MyGUI::LayerManager::getInstance();
            for (size_t layerIndex = 0; layerIndex < layerManager.getLayerCount(); ++layerIndex)
            {
                MyGUI::ILayer* currentLayer = layerManager.getLayer(layerIndex);
                if (!layer || currentLayer->getName() == *layer)
                    appendLayer(currentLayer);
            }

            // A layer node may be absent or disappear between a UI update and this query. Preserve these Elements
            // rather than omitting them, but their render order is no longer available
            for (auto& [_, elements] : elementsByLayerNode)
                for (std::shared_ptr<LuaUi::Element>& element : elements)
                    res[index++] = std::move(element);
            return res;
        };

        api["updateAll"] = [luaManager = context.mLuaManager, menu]() {
            luaManager->addAction([menu]() { LuaUi::Element::forEach(menu, [](LuaUi::Element* e) { e->update(); }); },
                "Update all menu UI elements");
            LuaUi::Element::forEach(menu, [](LuaUi::Element* e) { e->requestUpdate(nullptr, [] {}); });
        };
        api["_getMenuTransparency"] = []() -> float { return Settings::gui().mMenuTransparency; };

        sol::table layersTable(lua, sol::create);
        layersTable["indexOf"] = [](std::string_view name) -> sol::optional<size_t> {
            size_t index = LuaUi::Layer::indexOf(name);
            if (index == LuaUi::Layer::count())
                return sol::nullopt;
            else
                return LuaUtil::toLuaIndex(index);
        };
        layersTable["insertAfter"] = [context](std::string afterName, std::string name, const sol::object& opt) {
            LuaUi::Layer::Options options;
            options.mInteractive = LuaUtil::getValueOrDefault(LuaUtil::getFieldOrNil(opt, "interactive"), true);
            context.mLuaManager->addAction(
                [afterName = std::move(afterName), name = std::move(name), options]() {
                    size_t index = LuaUi::Layer::indexOf(afterName);
                    if (index == LuaUi::Layer::count())
                        throw std::logic_error(std::format("Couldn't insert after non-existent layer {}", afterName));
                    LuaUi::Layer::insert(index + 1, name, options);
                },
                "Insert after UI layer");
        };
        layersTable["insertBefore"] = [context](std::string beforeName, std::string name, const sol::object& opt) {
            LuaUi::Layer::Options options;
            options.mInteractive = LuaUtil::getValueOrDefault(LuaUtil::getFieldOrNil(opt, "interactive"), true);
            context.mLuaManager->addAction(
                [beforeName = std::move(beforeName), name = std::move(name), options]() {
                    size_t index = LuaUi::Layer::indexOf(beforeName);
                    if (index == LuaUi::Layer::count())
                        throw std::logic_error(std::format("Couldn't insert before non-existent layer {}", beforeName));
                    LuaUi::Layer::insert(index, name, options);
                },
                "Insert before UI layer");
        };
        sol::table layers = LuaUtil::makeReadOnly(layersTable);
        sol::table layersMeta = layers[sol::metatable_key];
        layersMeta[sol::meta_function::length] = []() { return LuaUi::Layer::count(); };
        layersMeta[sol::meta_function::index] = sol::overload(
            [](const sol::object& self, size_t index) {
                index = LuaUtil::fromLuaIndex(index);
                return LuaUi::Layer(index);
            },
            [layersTable](
                const sol::object& self, std::string_view key) { return layersTable.raw_get<sol::object>(key); });
        {
            auto pairs = [layers](const sol::object&) {
                auto next = [](const sol::table& l, size_t i) -> sol::optional<std::tuple<size_t, LuaUi::Layer>> {
                    if (i < LuaUi::Layer::count())
                        return std::make_tuple(i + 1, LuaUi::Layer(i));
                    else
                        return sol::nullopt;
                };
                return std::make_tuple(next, layers, 0);
            };
            layersMeta[sol::meta_function::pairs] = pairs;
            layersMeta[sol::meta_function::ipairs] = pairs;
        }
        api["layers"] = layers;

        sol::table typeTable(lua, sol::create);
        for (const auto& it : LuaUi::widgetTypeToName())
            typeTable.set(it.second, it.first);
        api["TYPE"] = LuaUtil::makeStrictReadOnly(typeTable);

        api["ALIGNMENT"] = LuaUtil::makeStrictReadOnly(LuaUtil::tableFromPairs<std::string_view, LuaUi::Alignment>(lua,
            { { "Start", LuaUi::Alignment::Start }, { "Center", LuaUi::Alignment::Center },
                { "End", LuaUi::Alignment::End } }));

        if (!menu)
            api["registerUiActionHandler"] = [](std::string id, const sol::table& callback) {
                LuaUi::registerUiActionHandler(std::move(id), LuaUtil::Callback::fromLua(callback));
            };
        api["isTextInputActive"] = []() { return SDL_IsTextInputActive() == SDL_TRUE; };
        api["registerSettingsPage"] = &LuaUi::registerSettingsPage;
        api["_controlsPageVisible"] = &LuaUi::controlsPageVisible;
        api["_controlsPageWidth"] = &LuaUi::controlsPageWidth;
        api["_resetControlsPageScroll"] = &LuaUi::resetControlsPageScroll;
        api["removeSettingsPage"] = &LuaUi::removeSettingsPage;

        api["texture"] = [luaManager = context.mLuaManager](const sol::table& options) {
            LuaUi::TextureData data;
            sol::object path = LuaUtil::getFieldOrNil(options, "path");
            if (path.is<std::string>())
                data.mPath = VFS::Path::Normalized(path.as<std::string>());
            if (data.mPath.empty())
                throw std::logic_error("Invalid texture path");
            sol::object offset = LuaUtil::getFieldOrNil(options, "offset");
            if (offset.is<osg::Vec2f>())
                data.mOffset = offset.as<osg::Vec2f>();
            sol::object size = LuaUtil::getFieldOrNil(options, "size");
            if (size.is<osg::Vec2f>())
                data.mSize = size.as<osg::Vec2f>();
            return luaManager->uiResourceManager()->registerTexture(std::move(data));
        };

        api["cursor"] = [luaManager = context.mLuaManager, menu](const sol::table& options) {
            LuaUi::CursorData data;
            data.mName = options.get_or("name", std::string());
            sol::object path = LuaUtil::getFieldOrNil(options, "path");
            if (path.is<std::string>())
                data.mPath = VFS::Path::Normalized(path.as<std::string>());
            if (data.mPath.empty())
                throw std::logic_error("Invalid cursor path");
            if (!MWBase::Environment::get().getResourceSystem()->getVFS()->exists(data.mPath))
                throw std::logic_error("Cursor texture does not exist: " + std::string(data.mPath));

            sol::object size = LuaUtil::getFieldOrNil(options, "size");
            sol::object hotspot = LuaUtil::getFieldOrNil(options, "hotspot");
            if (!size.is<osg::Vec2f>() || !hotspot.is<osg::Vec2f>())
                throw std::logic_error("Cursor size and hotspot must be vectors");
            data.mSize = size.as<osg::Vec2f>();
            data.mHotspot = hotspot.as<osg::Vec2f>();
            data.mPersistent = menu;

            sol::optional<Misc::FiniteDouble> rotation = options.get<sol::optional<Misc::FiniteDouble>>("rotation");
            if (rotation)
            {
                constexpr double fullTurn = 2 * std::numbers::pi;
                data.mRotation = std::fmod(static_cast<double>(*rotation), fullTurn);
                if (data.mRotation < 0)
                    data.mRotation += fullTurn;
            }

            auto integral = [](float value) { return std::isfinite(value) && std::floor(value) == value; };
            if (!integral(data.mSize.x()) || !integral(data.mSize.y()) || !integral(data.mHotspot.x())
                || !integral(data.mHotspot.y()) || data.mSize.x() <= 0 || data.mSize.y() <= 0 || data.mHotspot.x() < 0
                || data.mHotspot.y() < 0 || data.mHotspot.x() >= data.mSize.x() || data.mHotspot.y() >= data.mSize.y())
                throw std::logic_error("Invalid cursor size or hotspot");
            if (data.mSize.x() > sMaxCursorSize || data.mSize.y() > sMaxCursorSize)
                throw std::logic_error("Cursor size cannot exceed 128 pixels");

            auto cursor = luaManager->uiResourceManager()->registerCursor(std::move(data));
            luaManager->addAction([cursor] {
                MWBase::Environment::get().getWindowManager()->createLuaCursor(cursor->resourceName(),
                    std::string(cursor->mPath), static_cast<int>(cursor->mSize.x()),
                    static_cast<int>(cursor->mSize.y()), static_cast<int>(cursor->mHotspot.x()),
                    static_cast<int>(cursor->mHotspot.y()), -cursor->mRotation * 180.0 / std::numbers::pi);
                auto updateCursors = [](LuaUi::Element* element) {
                    if (element->mRoot)
                        element->mRoot->updateCursors();
                };
                LuaUi::Element::forEach(true, updateCursors);
                LuaUi::Element::forEach(false, updateCursors);
                LuaUi::WidgetExtension::refreshCursor();
            });
            return cursor;
        };

        api["setCursor"] = [luaManager = context.mLuaManager](const sol::object& value) {
            std::shared_ptr<LuaUi::CursorResource> cursor;
            if (value != sol::nil)
            {
                // The check of a by-value shared_ptr reads the destructor slot of a unique usertype before it
                // compares the metatable, past the end of a smaller userdata. The check of a reference does not.
                if (!value.is<const std::shared_ptr<LuaUi::CursorResource>&>())
                    throw std::runtime_error("CursorResource or nil expected");
                cursor = value.as<const std::shared_ptr<LuaUi::CursorResource>&>();
            }
            luaManager->addAction([cursor = std::move(cursor)] {
                MWBase::Environment::get().getWindowManager()->setLuaCursorOverride(
                    cursor ? cursor->resourceName() : "");
            });
        };
        api["getCursor"] = [luaManager = context.mLuaManager, windowManager, menu]() {
            auto cursor = luaManager->uiResourceManager()->findCursor(windowManager->getCurrentCursorName());
            return cursor && (!menu || cursor->mPersistent) ? std::move(cursor) : nullptr;
        };

        api["screenSize"] = []() {
            return osg::Vec2f(
                static_cast<float>(Settings::video().mResolutionX), static_cast<float>(Settings::video().mResolutionY));
        };

        api["_getAllUiModes"] = [](sol::this_state thisState) {
            sol::table res(thisState, sol::create);
            for (const auto& [_, name] : modeToName)
                res[name] = name;
            return res;
        };
        api["_getUiModeStack"] = [windowManager](sol::this_state thisState) {
            sol::table res(thisState, sol::create);
            int i = 1;
            for (MWGui::GuiMode m : windowManager->getGuiModeStack())
                res[i++] = modeToName.at(m);
            return res;
        };
        api["_setUiModeStack"]
            = [windowManager, luaManager = context.mLuaManager](sol::table modes, sol::optional<LObject> arg) {
                  std::vector<MWGui::GuiMode> newStack(modes.size());
                  for (unsigned i = 0; i < newStack.size(); ++i)
                      newStack[i] = nameToMode.at(LuaUtil::cast<std::string_view>(modes[LuaUtil::toLuaIndex(i)]));
                  if (MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame)
                      for (MWGui::GuiMode mode : newStack)
                          if (!isAllowedWithoutGame(mode))
                              throw std::logic_error(
                                  std::format("Can't open UI mode {} when no game is loaded", modeToName.at(mode)));
                  luaManager->addAction(
                      [windowManager, newStack = std::move(newStack), arg = std::move(arg)]() {
                          MWWorld::Ptr ptr;
                          if (arg.has_value())
                              ptr = arg->ptr();
                          const std::vector<MWGui::GuiMode>& stack = windowManager->getGuiModeStack();
                          size_t common = 0;
                          while (common < std::min(stack.size(), newStack.size()) && stack[common] == newStack[common])
                              common++;
                          // TODO: Maybe disallow opening/closing special modes (main menu, settings, loading screen)
                          // from player scripts. Add new Lua context "menu" that can do it.
                          for (size_t i = stack.size() - common; i > 0; i--)
                              windowManager->popGuiMode(true);
                          if (common == newStack.size() && !newStack.empty() && arg.has_value())
                              windowManager->pushGuiMode(newStack.back(), ptr);
                          for (size_t i = common; i < newStack.size(); ++i)
                              windowManager->pushGuiMode(newStack[i], ptr);
                      },
                      "Set UI modes");
              };
        api["_getAllWindowIds"] = [windowManager](sol::this_state thisState) {
            sol::table res(thisState, sol::create);
            for (std::string_view name : windowManager->getAllWindowIds())
                res[name] = name;
            return res;
        };
        api["_getAllowedWindows"] = [windowManager](sol::this_state thisState, std::string_view mode) {
            sol::table res(thisState, sol::create);
            for (std::string_view name : windowManager->getAllowedWindowIds(nameToMode.at(mode)))
                res[name] = name;
            return res;
        };
        api["_setWindowDisabled"]
            = [windowManager, luaManager = context.mLuaManager](std::string window, bool disabled) {
                  luaManager->addAction(
                      [=, window = std::move(window)]() { windowManager->setDisabledByLua(window, disabled); });
              };
        api["_isWindowVisible"]
            = [windowManager](std::string_view window) { return windowManager->isWindowVisible(window); };

        // TODO
        // api["_showMouseCursor"] = [](bool) {};

        return api;
    }

    sol::table initUserInterfacePackage(const Context& context)
    {
        if (context.initializeOnce("openmw_ui_usertypes"))
        {
            auto textureResource = context.sol().new_usertype<LuaUi::TextureResource>("TextureResource");
            textureResource[sol::meta_function::to_string] = [](const LuaUi::TextureResource& resource) {
                return std::format("TextureResource[{}]", resource.mPath.value());
            };
            textureResource["path"] = sol::readonly_property(
                [](const LuaUi::TextureResource& resource) -> std::string_view { return resource.mPath; });
            textureResource["offset"]
                = sol::readonly_property([](const LuaUi::TextureResource& resource) { return resource.mOffset; });
            textureResource["size"]
                = sol::readonly_property([](const LuaUi::TextureResource& resource) { return resource.mSize; });

            auto cursorResource = context.sol().new_usertype<LuaUi::CursorResource>("CursorResource");
            cursorResource[sol::meta_function::equal_to] = &LuaUi::CursorResource::operator==;
            cursorResource[sol::meta_function::to_string]
                = [](const LuaUi::CursorResource& resource) { return "CursorResource[" + resource.mName + "]"; };
            cursorResource["name"] = sol::readonly_property(
                [](const LuaUi::CursorResource& resource) -> std::string_view { return resource.mName; });
            cursorResource["path"] = sol::readonly_property(
                [](const LuaUi::CursorResource& resource) -> std::string_view { return resource.mPath; });
            cursorResource["size"]
                = sol::readonly_property([](const LuaUi::CursorResource& resource) { return resource.mSize; });
            cursorResource["hotspot"]
                = sol::readonly_property([](const LuaUi::CursorResource& resource) { return resource.mHotspot; });
            cursorResource["rotation"]
                = sol::readonly_property([](const LuaUi::CursorResource& resource) { return resource.mRotation; });

            auto uiElement = context.sol().new_usertype<LuaUi::Element>("UiElement");
            uiElement[sol::meta_function::to_string] = [](const LuaUi::Element& element) {
                std::stringstream res;
                res << "UiElement";
                if (element.mLayer != "")
                    res << "[" << element.mLayer << "]";
                return res.str();
            };
            uiElement["layout"] = sol::property([](const LuaUi::Element& element) { return element.mLayout; },
                [](LuaUi::Element& element, const sol::main_table& layout) { element.mLayout = layout; });
            const auto scheduleUpdate = [luaManager = context.mLuaManager](
                const std::shared_ptr<LuaUi::Element>& element, const sol::table* changed) {
                element->requestUpdate(changed, [&] {
                    luaManager->addAction([element] { element->update(); }, "Update UI");
                });
            };
            uiElement["update"] = [scheduleUpdate](const std::shared_ptr<LuaUi::Element>& element) {
                scheduleUpdate(element, nullptr);
            };
            uiElement["updateProperties"] = [scheduleUpdate](
                const std::shared_ptr<LuaUi::Element>& element, const sol::table& changed) {
                scheduleUpdate(element, &changed);
            };
            uiElement["destroy"] = [luaManager = context.mLuaManager](const std::shared_ptr<LuaUi::Element>& element) {
                if (element->mState == LuaUi::Element::Destroyed)
                    return;
                luaManager->addAction([element] { LuaUi::Element::erase(element.get()); }, "Destroy UI");
                element->mState = LuaUi::Element::Destroy;
            };

            auto uiLayer = context.sol().new_usertype<LuaUi::Layer>("UiLayer");
            uiLayer["name"]
                = sol::readonly_property([](LuaUi::Layer& self) -> std::string_view { return self.name(); });
            uiLayer["size"] = sol::readonly_property([](LuaUi::Layer& self) { return self.size(); });
            uiLayer[sol::meta_function::to_string]
                = [](LuaUi::Layer& self) { return std::format("UiLayer({})", self.name()); };
        }

        sol::object cached = context.getTypePackage("openmw_ui");
        if (cached != sol::nil)
            return cached;
        else
        {
            sol::table api = LuaUtil::makeReadOnly(registerUiApi(context));
            return context.setTypePackage(api, "openmw_ui");
        }
    }
}
