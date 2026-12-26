#ifndef COMPONENTS_MISC_TEXTINPUTKEYS_HPP
#define COMPONENTS_MISC_TEXTINPUTKEYS_HPP
#include <bitset>
#include <cstddef>

namespace Misc
{
    // Physical keyboard ownership, independent of menu mode, controller and mouse.
    // A key taken by an editor stays unavailable to shortcuts until physical up.
    // A pre-focus Lua press keeps its matching release.
    template <std::size_t KeyCount>
    class TextInputKeys
    {
    public:
        struct Release
        {
            bool suppressLua = false;
            bool releaseNative = true;
        };

        void keyDown(int key, bool repeat, bool owned)
        {
            if (!valid(key) || repeat)
                return;
            mDown.set(key);
            mBlocked.set(key, owned);
            mOwned.set(key, owned);
            mNative.reset(key);
            mLua.reset(key);
            mNativeCancelled.reset(key);
        }

        // For intentional binding capture or a GUI focus change during dispatch.
        void claim(int key)
        {
            if (!valid(key))
                return;
            mBlocked.set(key);
            mOwned.set(key);
        }

        bool blocked(int key) const { return valid(key) && mBlocked.test(key); }
        bool poll(int key, bool physicalDown, bool textActive) const
        {
            return valid(key) && physicalDown && !textActive && !blocked(key);
        }

        void nativePressed(int key)
        {
            if (valid(key))
                mNative.set(key);
        }

        void luaPressed(int key)
        {
            if (valid(key))
                mLua.set(key);
        }

        // Only on a focus transition, not per frame. Reset actual held keyboard
        // bindings, never controller channels; keep Lua release ownership intact.
        std::bitset<KeyCount> focusEntered()
        {
            mBlocked |= mDown;
            const auto native = mNative;
            mNativeCancelled |= native;
            mNative.reset();
            return native;
        }

        Release keyUp(int key, bool textActive = false)
        {
            if (!valid(key))
                return {};
            Release release{ mOwned.test(key) || ((textActive || mBlocked.test(key)) && !mLua.test(key)), !mNativeCancelled.test(key)
                    && (!mOwned.test(key) || mNative.test(key)) };
            mDown.reset(key);
            mBlocked.reset(key);
            mOwned.reset(key);
            mLua.reset(key);
            mNative.reset(key);
            mNativeCancelled.reset(key);
            return release;
        }

    private:
        static bool valid(int key) { return key >= 0 && static_cast<std::size_t>(key) < KeyCount; }
        std::bitset<KeyCount> mDown, mBlocked, mOwned, mNative, mNativeCancelled, mLua;
    };
}
#endif
