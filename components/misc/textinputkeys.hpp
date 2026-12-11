#ifndef COMPONENTS_MISC_TEXTINPUTKEYS_HPP
#define COMPONENTS_MISC_TEXTINPUTKEYS_HPP

#include <bitset>
#include <cstddef>

namespace Misc
{
    // Track ownership of a physical key from its first down to its release.
    // The polling latch is separate: a pre-focus key still needs its matching
    // Lua release even if polling was suppressed during the text edit.
    template <std::size_t KeyCount>
    class TextInputKeys
    {
    public:
        void keyDown(int key, bool repeat, bool textOwned)
        {
            if (!valid(key) || repeat)
                return;
            mOwned.set(key, textOwned);
            mPollBlocked.set(key, textOwned);
        }

        bool keyUp(int key)
        {
            if (!valid(key))
                return false;
            const bool textOwned = mOwned.test(key);
            mOwned.reset(key);
            mPollBlocked.reset(key);
            return textOwned;
        }

        bool poll(int key, bool physicalDown, bool textActive)
        {
            if (!valid(key))
                return false;
            if (!physicalDown)
            {
                mPollBlocked.reset(key);
                return false;
            }
            if (textActive)
                mPollBlocked.set(key);
            return !textActive && !mOwned.test(key) && !mPollBlocked.test(key);
        }

    private:
        static bool valid(int key) { return key >= 0 && static_cast<std::size_t>(key) < KeyCount; }
        std::bitset<KeyCount> mOwned;
        std::bitset<KeyCount> mPollBlocked;
    };
}

#endif
