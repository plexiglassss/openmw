#include <components/misc/textinputkeys.hpp>
#include <cstdlib>
#include <iostream>
using Keys = Misc::TextInputKeys<512>;
int main()
{
    Keys keys;
    int checks = 0;
    const auto check = [&](bool v, const char* title) {
        if (!v) { std::cerr << "FAIL " << title << '\n'; std::exit(1); }
        ++checks; std::cout << "PASS " << title << '\n';
    };
    constexpr int letter=4, ctrl=224, native=41, other=5;
    keys.keyDown(letter,false,true);
    check(!keys.poll(letter,true,true),"typed key hidden from poll");
    check(!keys.poll(letter,true,false),"typed key still hidden after blur");
    keys.keyDown(letter,true,false);
    check(keys.blocked(letter),"repeat after blur stays blocked");
    const auto typed=keys.keyUp(letter,false);
    check(typed.suppressLua && !typed.releaseNative,"typed up suppressed, no orphan or spurious ICS release");
    keys.keyDown(letter,false,false);
    keys.luaPressed(letter); keys.nativePressed(letter);
    check(keys.poll(letter,true,false),"fresh press restored");
    check(keys.focusEntered().test(letter),"focus entry resets actual held native key");
    check(keys.focusEntered().none(),"duplicate focus callback no duplicate release");
    check(!keys.poll(letter,true,false),"pre-focus key cannot reappear after blur");
    const auto held=keys.keyUp(letter,true);
    check(!held.suppressLua && !held.releaseNative,"pre-focus Lua key gets matched up but native already reset");
    keys.keyDown(ctrl,false,true);
    check(!keys.poll(ctrl,true,false),"typed modifier remains masked after blur");
    keys.keyDown(other,false,false);
    check(keys.poll(other,true,false),"unrelated shortcut works immediately after blur");
    keys.keyUp(ctrl);
    keys.keyDown(ctrl,false,false);
    check(keys.poll(ctrl,true,false),"fresh modifier restores");
    keys.keyUp(ctrl);
    keys.keyUp(other);
    keys.keyDown(native,false,true); keys.nativePressed(native);
    const auto escape=keys.keyUp(native);
    check(escape.suppressLua && escape.releaseNative,"native-only Escape retains release");
    check(keys.keyUp(letter,true).suppressLua,"orphan key-up while editing suppressed");
    keys.keyDown(letter,false,false);
    keys.focusEntered();
    check(keys.keyUp(letter,false).suppressLua,"GUI-consumed pre-focus key has no orphan release after blur");
    keys.keyDown(letter,false,false);
    keys.claim(letter);
    check(keys.keyUp(letter,false).suppressLua,"focus acquisition or capture claims key");
    check(!keys.poll(-1,true,false) && !keys.poll(512,true,false),"invalid codes safe");
    check(!keys.poll(letter,false,false),"physically released key not pressed");
    std::cout << "TEXT_INPUT_OWNERSHIP_PASS " << checks << '\n';
}
