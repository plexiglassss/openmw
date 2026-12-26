#include "keyboardmanager.hpp"

#include <SDL_keyboard.h>

#include <MyGUI_InputManager.h>

#include <components/sdlutil/sdlmappings.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/inputmanager.hpp"
#include "../mwbase/luamanager.hpp"
#include "../mwbase/windowmanager.hpp"

#include "actions.hpp"
#include "bindingsmanager.hpp"

namespace MWInput
{
    KeyboardManager::KeyboardManager(BindingsManager* bindingsManager)
        : mBindingsManager(bindingsManager)
    {
    }

    void KeyboardManager::textInput(const SDL_TextInputEvent& arg)
    {
        if (!SDL_IsTextInputActive() || mConsumedActivate != SDL_SCANCODE_UNKNOWN
            || MWBase::Environment::get().getInputManager()->isCapturingBinding())
            return;
        MyGUI::UString ustring(&arg.text[0]);
        MyGUI::UString::utf32string utf32string = ustring.asUTF32();
        for (MyGUI::UString::utf32string::const_iterator it = utf32string.begin(); it != utf32string.end(); ++it)
            MyGUI::InputManager::getInstance().injectKeyPress(MyGUI::KeyCode::None, *it);
    }

    namespace
    {
        // Text-owned modifiers must not leak into a fresh Lua shortcut after focus leaves.
        SDL_Keysym shortcutKey(SDL_Keysym key, const Misc::TextInputKeys<SDL_NUM_SCANCODES>& keys)
        {
            if (keys.blocked(SDL_SCANCODE_LSHIFT)) key.mod &= ~KMOD_LSHIFT;
            if (keys.blocked(SDL_SCANCODE_RSHIFT)) key.mod &= ~KMOD_RSHIFT;
            if (keys.blocked(SDL_SCANCODE_LCTRL)) key.mod &= ~KMOD_LCTRL;
            if (keys.blocked(SDL_SCANCODE_RCTRL)) key.mod &= ~KMOD_RCTRL;
            if (keys.blocked(SDL_SCANCODE_LALT)) key.mod &= ~KMOD_LALT;
            if (keys.blocked(SDL_SCANCODE_RALT)) key.mod &= ~KMOD_RALT;
            if (keys.blocked(SDL_SCANCODE_LGUI)) key.mod &= ~KMOD_LGUI;
            if (keys.blocked(SDL_SCANCODE_RGUI)) key.mod &= ~KMOD_RGUI;
            return key;
        }
    }

    void KeyboardManager::keyPressed(const SDL_KeyboardEvent& arg)
    {
        auto input = MWBase::Environment::get().getInputManager();
        auto& keys = input->textInputKeys();
        const auto code = arg.keysym.scancode;
        const bool editing = SDL_IsTextInputActive() == SDL_TRUE;
        const bool detecting = mBindingsManager->isDetectingBindingState();
        keys.keyDown(code, arg.repeat != 0, editing || input->isCapturingBinding() || detecting);
        if (input->captureBinding(0, code, true))
        {
            keys.claim(code);
            return;
        }
        if (mConsumedActivate == code)
            return;
        if (detecting)
        {
            // Explicit native rebinding takes priority over an editor behind the prompt.
            if (!arg.repeat)
                mBindingsManager->keyPressed(arg);
            return;
        }
        if (!editing && keys.blocked(code))
            return; // no repeat or shortcut when an editor/capture-owned key outlives focus

        auto window = MWBase::Environment::get().getWindowManager();
        const bool consoleToggle = mBindingsManager->getKeyBinding(A_Console) == code
            && (arg.keysym.mod & KMOD_SHIFT) == 0 && window->isConsoleMode();
        const bool nativeEscape = code == SDL_SCANCODE_ESCAPE && mBindingsManager->getKeyBinding(A_GameMenu) == code;
        if (!editing && !arg.repeat && mBindingsManager->getKeyBinding(A_Activate) == code
            && !(shortcutKey(arg.keysym, keys).mod & (KMOD_CTRL | KMOD_ALT | KMOD_SHIFT | KMOD_GUI))
            && window->onActivateKey())
        {
            mConsumedActivate = code;
            keys.claim(code);
            return;
        }

        // Keep the normal Escape and console-close actions, but never dispatch
        // their text-owned keyboard events as Lua shortcuts.
        if (consoleToggle)
            SDL_StopTextInput();

        bool consumed = editing && !(nativeEscape || consoleToggle);
        const auto kc = SDLUtil::sdlKeyToMyGUI(arg.keysym.sym);
        if (kc != MyGUI::KeyCode::None)
        {
            if (window->injectKeyPress(kc, 0, arg.repeat))
                consumed = true;
            if (!editing || nativeEscape || consoleToggle)
                mBindingsManager->setPlayerControlsEnabled(!consumed);
        }
        if (arg.repeat)
            return;

        // Example: Tab moves focus into an edit widget during GUI dispatch.
        if (!editing && SDL_IsTextInputActive())
        {
            keys.claim(code);
            consumed = true;
        }
        if (!input->controlsDisabled() && !consumed)
        {
            keys.nativePressed(code);
            mBindingsManager->keyPressed(arg);
        }
        if (!consumed && !editing)
        {
            keys.luaPressed(code);
            MWBase::Environment::get().getLuaManager()->inputEvent(
                { MWBase::LuaManager::InputEvent::KeyPressed, shortcutKey(arg.keysym, keys) });
        }
        input->setJoystickLastUsed(false);
    }

    bool KeyboardManager::allowGlobalKeyDown(SDL_Scancode code) const
    {
        auto input = MWBase::Environment::get().getInputManager();
        return !SDL_IsTextInputActive() && !input->isCapturingBinding()
            && !input->textInputKeys().blocked(code);
    }

    void KeyboardManager::keyReleased(const SDL_KeyboardEvent& arg)
    {
        auto input = MWBase::Environment::get().getInputManager();
        auto& keys = input->textInputKeys();
        const auto release = keys.keyUp(arg.keysym.scancode, SDL_IsTextInputActive() == SDL_TRUE);
        if (mConsumedActivate == arg.keysym.scancode)
        {
            mConsumedActivate = SDL_SCANCODE_UNKNOWN;
            return;
        }
        if (input->captureBinding(0, arg.keysym.scancode, false))
        {
            if (release.releaseNative)
                mBindingsManager->keyReleased(arg);
            MyGUI::InputManager::getInstance().injectKeyRelease(SDLUtil::sdlKeyToMyGUI(arg.keysym.sym));
            return;
        }
        input->setJoystickLastUsed(false);
        const auto kc = SDLUtil::sdlKeyToMyGUI(arg.keysym.sym);
        if (!mBindingsManager->isDetectingBindingState())
        {
            const bool guiConsumed = MyGUI::InputManager::getInstance().injectKeyRelease(kc);
            if (!SDL_IsTextInputActive() && !release.suppressLua)
                mBindingsManager->setPlayerControlsEnabled(!guiConsumed);
        }
        if (release.releaseNative)
            mBindingsManager->keyReleased(arg);
        if (!release.suppressLua)
            MWBase::Environment::get().getLuaManager()->inputEvent(
                { MWBase::LuaManager::InputEvent::KeyReleased, shortcutKey(arg.keysym, keys) });
    }
}
