#include "keyboardmanager.hpp"

#include <cctype>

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
        if (mConsumedActivate != SDL_SCANCODE_UNKNOWN
            || MWBase::Environment::get().getInputManager()->isCapturingBinding())
            return;
        MyGUI::UString ustring(&arg.text[0]);
        MyGUI::UString::utf32string utf32string = ustring.asUTF32();
        for (MyGUI::UString::utf32string::const_iterator it = utf32string.begin(); it != utf32string.end(); ++it)
            MyGUI::InputManager::getInstance().injectKeyPress(MyGUI::KeyCode::None, *it);
    }

    void KeyboardManager::keyPressed(const SDL_KeyboardEvent& arg)
    {
        auto* input = MWBase::Environment::get().getInputManager();
        if (input->captureBinding(0, arg.keysym.scancode, true))
            return;
        if (mConsumedActivate == arg.keysym.scancode)
            return;

        // Keep Escape and the existing console-close binding native. All other
        // keys starting in an edit field belong to the GUI until key-up.
        const bool consoleToggle = mBindingsManager->getKeyBinding(A_Console) == arg.keysym.scancode
            && (arg.keysym.mod & KMOD_SHIFT) == 0 && MWBase::Environment::get().getWindowManager()->isConsoleMode();
        const bool textOwned = SDL_IsTextInputActive() && !consoleToggle
            && arg.keysym.scancode != SDL_SCANCODE_ESCAPE;
        input->textInputKeys().keyDown(arg.keysym.scancode, arg.repeat != 0, textOwned);
        if (!textOwned && !arg.repeat && mBindingsManager->getKeyBinding(A_Activate) == arg.keysym.scancode
            && !(arg.keysym.mod & (KMOD_CTRL | KMOD_ALT | KMOD_SHIFT | KMOD_GUI))
            && MWBase::Environment::get().getWindowManager()->onActivateKey())
        {
            mConsumedActivate = arg.keysym.scancode;
            return;
        }
        // HACK: to make default keybinding for the console work without printing an extra "^" upon closing
        // This assumes that SDL_TextInput events always come *after* the key event
        // (which is somewhat reasonable, and hopefully true for all SDL platforms)
        auto kc = SDLUtil::sdlKeyToMyGUI(arg.keysym.sym);
        if (consoleToggle)
            SDL_StopTextInput();

        bool consumed = textOwned || (SDL_IsTextInputActive() && // Little trick to check if key is printable
            (!(SDLK_SCANCODE_MASK & arg.keysym.sym) &&
                // Don't trust isprint for symbols outside the extended ASCII range
                ((kc == MyGUI::KeyCode::None && arg.keysym.sym > 0xff)
                    || (arg.keysym.sym >= 0 && arg.keysym.sym <= 255 && std::isprint(arg.keysym.sym)))));
        if (kc != MyGUI::KeyCode::None && !mBindingsManager->isDetectingBindingState())
        {
            if (MWBase::Environment::get().getWindowManager()->injectKeyPress(kc, 0, arg.repeat))
                consumed = true;
            mBindingsManager->setPlayerControlsEnabled(!consumed);
        }

        if (arg.repeat)
            return;

        if (!input->controlsDisabled() && !consumed)
            mBindingsManager->keyPressed(arg);

        if (!consumed)
        {
            MWBase::Environment::get().getLuaManager()->inputEvent(
                { MWBase::LuaManager::InputEvent::KeyPressed, arg.keysym });
        }

        input->setJoystickLastUsed(false);
    }

    void KeyboardManager::keyReleased(const SDL_KeyboardEvent& arg)
    {
        auto* input = MWBase::Environment::get().getInputManager();
        const bool textOwned = input->textInputKeys().keyUp(arg.keysym.scancode);
        if (mConsumedActivate == arg.keysym.scancode)
        {
            mConsumedActivate = SDL_SCANCODE_UNKNOWN;
            return;
        }
        if (MWBase::Environment::get().getInputManager()->captureBinding(0, arg.keysym.scancode, false))
        {
            // The corresponding down may predate capture. Always clear native held state.
            mBindingsManager->keyReleased(arg);
            MyGUI::InputManager::getInstance().injectKeyRelease(SDLUtil::sdlKeyToMyGUI(arg.keysym.sym));
            return;
        }
        MWBase::Environment::get().getInputManager()->setJoystickLastUsed(false);
        auto kc = SDLUtil::sdlKeyToMyGUI(arg.keysym.sym);

        if (!mBindingsManager->isDetectingBindingState())
            mBindingsManager->setPlayerControlsEnabled(!MyGUI::InputManager::getInstance().injectKeyRelease(kc));
        mBindingsManager->keyReleased(arg);
        // Always clear native and GUI held state above. Do not deliver an
        // orphan Lua key-up for a key-down that belonged to text entry.
        if (!textOwned)
            MWBase::Environment::get().getLuaManager()->inputEvent(
                { MWBase::LuaManager::InputEvent::KeyReleased, arg.keysym });
    }
}
