#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include <dlfcn.h>
#include <unistd.h>

#include <SDL.h>

#include <MyGUI_Button.h>
#include <MyGUI_ComboBox.h>
#include <MyGUI_Gui.h>
#include <MyGUI_LayerManager.h>
#include <MyGUI_ScrollBar.h>
#include <MyGUI_TabControl.h>
#include <MyGUI_TabItem.h>
#include <MyGUI_TextBox.h>

#include <components/diagnostics/identity.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/settings/renderers.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>

#include <apps/openmw/mwbase/environment.hpp>
#include <apps/openmw/mwbase/windowmanager.hpp>
#include <apps/openmw/mwbase/world.hpp>
#include <apps/openmw/mwrender/capture.hpp>
#include <apps/openmw/mwrender/fogmanager.hpp>
#include <apps/openmw/mwrender/renderingmanager.hpp>

namespace
{
    void printMessages(MyGUI::Widget* widget)
    {
        if (widget->getInheritedVisible() && widget->getName().ends_with("message"))
            if (const auto* text = widget->castType<MyGUI::TextBox>(false))
                std::printf("DIAG_MESSAGE\t%s\t%s\n", widget->getName().c_str(), text->getCaption().asUTF8().c_str());
        auto children = widget->getEnumerator();
        while (children.next())
            printMessages(children.current());
    }

    void inspectCapture()
    {
        auto& manager = MWBase::Environment::get().getWorld()->getRenderingManager()->getCaptureManager();
        const auto status = manager.status(manager.lastId());
        const auto state = Diagnostics::captureStateName(status.mState);
        std::printf("DIAG_STATUS\t%s\t%.*s\t%s\n", manager.lastId().c_str(), static_cast<int>(state.size()),
            state.data(), status.mPath.c_str());
        auto roots = MyGUI::Gui::getInstance().getEnumerator();
        while (roots.next())
            printMessages(roots.current());
        std::printf("DIAG_END\n");
        std::fflush(stdout);
    }

    void findSetting(
        MyGUI::Widget* widget, std::string_view category, std::string_view name, std::vector<MyGUI::Widget*>& matches)
    {
        if (category.empty()
                ? widget->getName().ends_with(name)
                : widget->getUserString("SettingCategory") == category && widget->getUserString("SettingName") == name)
            matches.push_back(widget);
        auto children = widget->getEnumerator();
        while (children.next())
            findSetting(children.current(), category, name, matches);
    }

    void showWidget(MyGUI::Widget* widget)
    {
        std::vector<MyGUI::TabItem*> tabs;
        for (auto* parent = widget->getParent(); parent != nullptr; parent = parent->getParent())
            if (auto* tab = parent->castType<MyGUI::TabItem>(false))
                tabs.push_back(tab);
        for (auto it = tabs.rbegin(); it != tabs.rend(); ++it)
            if ((*it)->getEnabled())
                (*it)->getParent()->castType<MyGUI::TabControl>()->setItemSelected(*it);
        const auto bounds = widget->getAbsoluteRect();
        bool clipped = false;
        for (auto* parent = widget->getCroppedParent(); parent != nullptr; parent = parent->getCroppedParent())
        {
            const auto clip = parent->getAbsoluteRect();
            clipped = clipped || bounds.left < clip.left || bounds.top < clip.top || bounds.right > clip.right
                || bounds.bottom > clip.bottom;
        }
        auto* hit = MyGUI::LayerManager::getInstance().getWidgetFromPoint(
            (bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2);
        while (hit != nullptr && hit != widget)
            hit = hit->getParent();
        std::printf("SETTINGS_WIDGET\t%d\t%d\t%d\t%d\t%d\t%d\n", widget->getInheritedEnabled(), clipped,
            widget->getAbsoluteLeft(), widget->getAbsoluteTop(), widget->getInheritedVisible(), hit == widget);
    }

    void clickSetting(const std::string& name)
    {
        std::vector<MyGUI::Widget*> matches;
        auto roots = MyGUI::Gui::getInstance().getEnumerator();
        while (roots.next())
            findSetting(roots.current(), {}, name, matches);
        if (matches.size() != 1)
            std::printf("SETTINGS_ACTION\t%s\tmissing\n", name.c_str());
        else
        {
            auto* widget = matches.front();
            showWidget(widget);
            if (widget->getInheritedEnabled())
                widget->castType<MyGUI::Button>()->eventMouseButtonClick(widget);
            std::printf("SETTINGS_ACTION\t%s\t%d\n", name.c_str(), widget->getInheritedEnabled());
        }
        std::fflush(stdout);
    }

    unsigned long long defineGeneration()
    {
#ifdef OPENMW_USE_VULKAN
        auto& shaders = MWBase::Environment::get().getResourceSystem()->getSceneManager()->getShaderManager();
        return shaders.getDefineGeneration();
#else
        // Builds without Vulkan track no define generation.
        return 0;
#endif
    }

    void printValue(const std::string& command)
    {
        const auto first = command.find('\t');
        const auto second = command.find('\t', first + 1);
        const std::string category = command.substr(0, first);
        const std::string name = command.substr(first + 1, second - first - 1);
        const bool boolean = command.substr(second + 1) == "bool";
        const std::string value = boolean ? (Settings::get<bool>(category, name) ? "true" : "false")
                                          : std::to_string(Settings::get<float>(category, name).get());
        std::printf(
            "SETTINGS_VALUE\t%s\t%s\t%s\t%llu\n", category.c_str(), name.c_str(), value.c_str(), defineGeneration());
        std::fflush(stdout);
    }

    MyGUI::Widget* namedWidget(std::string_view name)
    {
        std::vector<MyGUI::Widget*> matches;
        auto roots = MyGUI::Gui::getInstance().getEnumerator();
        while (roots.next())
            findSetting(roots.current(), {}, name, matches);
        return matches.size() == 1 ? matches.front() : nullptr;
    }

    void inspectRenderer()
    {
        auto* widget = namedWidget("RendererList");
        auto* notice = namedWidget("RendererNotice");
        if (widget == nullptr || notice == nullptr)
        {
            std::puts("RENDERER_MISSING");
            std::fflush(stdout);
            return;
        }
        showWidget(widget);
        auto* list = widget->castType<MyGUI::ComboBox>();
        std::printf("RENDERER_LIST\t%d\t%zu\t%zu\t%s\t%s\n", list->getInheritedEnabled(), list->getItemCount(),
            list->getIndexSelected(), std::string(Settings::rendererLabel(Settings::video().mRenderer)).c_str(),
            Diagnostics::runtime().mRendererEntry.c_str());
        for (std::size_t i = 0; i < list->getItemCount(); ++i)
            std::printf("RENDERER_ITEM\t%s\n", list->getItemNameAt(i).asUTF8().c_str());
        auto* text = notice->castType<MyGUI::TextBox>();
        const auto bounds = notice->getAbsoluteRect();
        bool clipped = false;
        for (auto* parent = notice->getCroppedParent(); parent != nullptr; parent = parent->getCroppedParent())
        {
            const auto clip = parent->getAbsoluteRect();
            clipped = clipped || bounds.left < clip.left || bounds.top < clip.top || bounds.right > clip.right
                || bounds.bottom > clip.bottom;
        }
        std::printf("RENDERER_NOTICE\t%d\t%d\t%d\t%d\n", notice->getInheritedVisible(), notice->getHeight(),
            text->getTextSize().height, clipped);
        std::string caption = text->getCaption().asUTF8();
        for (auto& character : caption)
            if (character == '\n')
                character = '|';
        std::printf("RENDERER_TEXT\t%s\n", caption.c_str());
        std::puts("RENDERER_END");
        std::fflush(stdout);
    }

    void editSetting(const std::string& command)
    {
        const auto first = command.find('\t');
        const auto second = command.find('\t', first + 1);
        const std::string category = command.substr(0, first);
        const std::string name = command.substr(first + 1, second - first - 1);
        const std::string requested = command.substr(second + 1);
        std::vector<MyGUI::Widget*> matches;
        auto roots = MyGUI::Gui::getInstance().getEnumerator();
        while (roots.next())
            findSetting(roots.current(), category, name, matches);
        if (matches.size() != 1)
        {
            std::printf("SETTINGS_MISSING\t%s\t%s\t%zu\n", category.c_str(), name.c_str(), matches.size());
            std::fflush(stdout);
            return;
        }
        MyGUI::Widget* widget = matches.front();
        showWidget(widget);
        if (requested != "read")
        {
            if (auto* slider = widget->castType<MyGUI::ScrollBar>(false))
            {
                const auto minimum = widget->getUserString("SettingMin");
                const auto maximum = widget->getUserString("SettingMax");
                const double low = minimum.empty() ? 0.0 : std::stod(std::string(minimum));
                const double high = maximum.empty() ? 1.0 : std::stod(std::string(maximum));
                const auto position = static_cast<std::size_t>(
                    std::lround((std::stod(requested) - low) / (high - low) * (slider->getScrollRange() - 1)));
                slider->setScrollPosition(position);
                slider->eventScrollChangePosition(slider, position);
            }
            else
            {
                auto* button = widget->castType<MyGUI::Button>();
                const bool wanted = requested == "true";
                if (Settings::get<bool>(category, name).get() != wanted)
                    button->eventMouseButtonClick(button);
            }
        }
        MWRender::FogManager fog;
        fog.configure(81920.f, 0.5f, 0.7f, 0.75f, 0.1f, osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        std::printf("SETTINGS_FOG\t%.6f\t%.6f\t%.6f\t%.6f\n", fog.getFogStart(false), fog.getFogEnd(false),
            fog.getFogStart(true), fog.getFogEnd(true));
        const bool boolean = widget->getUserString("SettingType") == "CheckButton";
        const std::string effective = boolean ? (Settings::get<bool>(category, name) ? "true" : "false")
                                              : std::to_string(Settings::get<float>(category, name).get());
        std::printf("SETTINGS_DEFINES\t%llu\n", defineGeneration());
        std::printf("SETTINGS_APPLIED\t%s\t%s\t%s\t%s\t%d\t%d\t%d\n", category.c_str(), name.c_str(), requested.c_str(),
            effective.c_str(), widget->getInheritedVisible(), widget->getWidth(), widget->getHeight());
        std::fflush(stdout);
    }
}

extern "C" int SDL_PollEvent(SDL_Event* event)
{
    static const auto next = reinterpret_cast<decltype(&SDL_PollEvent)>(dlsym(RTLD_NEXT, "SDL_PollEvent"));
    static const char* descriptorText = std::getenv("OPENMW_INPUT_FD");
    static const int descriptor = descriptorText == nullptr ? -1 : std::atoi(descriptorText);
    if (next(event))
        return 1;
    static std::string command;
    char character;
    while (read(descriptor, &character, 1) == 1)
    {
        if (character != '\n')
        {
            command += character;
            continue;
        }
        *event = {};
        if (command == "quit")
            event->type = SDL_QUIT;
        else if (command == "window")
        {
            const auto window = MWBase::Environment::get().getWindowManager();
            const bool closing = window->isSettingsWindowVisible();
            if (!closing)
                window->pushGuiMode(MWGui::GM_MainMenu);
            window->toggleSettingsWindow();
            if (closing)
                window->removeGuiMode(MWGui::GM_MainMenu);
            std::printf("SETTINGS_WINDOW\t%d\n", window->isSettingsWindowVisible());
            std::fflush(stdout);
        }
        else if (command.starts_with("click\t"))
            clickSetting(command.substr(6));
        else if (command.starts_with("value\t"))
            printValue(command.substr(6));
        else if (command == "renderers")
            inspectRenderer();
        else if (command == "inspect")
            inspectCapture();
        else if (command == "capture" || command == "release")
        {
            const bool pressed = command == "capture";
            event->type = pressed ? SDL_KEYDOWN : SDL_KEYUP;
            event->key.state = pressed ? SDL_PRESSED : SDL_RELEASED;
            const char* key = std::getenv("OPENMW_CAPTURE_KEY");
            event->key.keysym.scancode = SDL_GetScancodeFromName(key == nullptr ? "F7" : key);
            event->key.keysym.sym = SDL_GetKeyFromScancode(event->key.keysym.scancode);
        }
        else
            editSetting(command);
        command.clear();
        return event->type == 0 ? 0 : 1;
    }
    return 0;
}
