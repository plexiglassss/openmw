#ifndef OPENMW_MISC_SOUNDRESIDENCY_H
#define OPENMW_MISC_SOUNDRESIDENCY_H

#include <cassert>
#include <cstddef>
#include <deque>
#include <string>
#include <unordered_map>

namespace Misc
{
    // Logical sounds retain independent identity and playback parameters. Only
    // immutable PCM storage and its pin count are shared on the sound manager thread.
    class SoundResidency
    {
    public:
        struct Entry
        {
            void* mHandle = nullptr;
            std::size_t mUses = 0;
            Entry* mPrevious = nullptr;
            Entry* mNext = nullptr;
            std::size_t mBytes = 0;
        };

        SoundResidency() = default;
        SoundResidency(const SoundResidency&) = delete;
        SoundResidency& operator=(const SoundResidency&) = delete;

        Entry* acquire(const std::string& path, bool share)
        {
            if (!share)
                return &mEntries.emplace_back();
            auto& slot = mPaths[path];
            if (!slot)
                slot = &mEntries.emplace_back();
            return slot;
        }

        void loaded(Entry& entry, void* handle, std::size_t bytes)
        {
            assert(handle && !entry.mHandle && !entry.mUses);
            entry.mHandle = handle;
            entry.mBytes = bytes;
            mBytes += bytes;
            append(entry);
        }

        void use(Entry& entry)
        {
            assert(entry.mHandle);
            if (entry.mUses++ == 0)
                remove(entry);
        }

        void release(Entry& entry)
        {
            assert(entry.mUses > 0);
            if (--entry.mUses == 0)
                append(entry);
        }

        std::size_t bytes() const { return mBytes; }

        // The newly loaded buffer has not yet been handed to playSound. Keep it
        // alive even if it alone exceeds the budget or the backend refuses playback.
        template <class Unload>
        void trim(std::size_t target, const Entry& incoming, Unload unload)
        {
            while (mOldest && mOldest != &incoming && mBytes > target)
            {
                Entry& entry = *mOldest;
                assert(!entry.mUses && entry.mHandle);
                unload(entry.mHandle);
                remove(entry);
                mBytes -= entry.mBytes;
                entry.mBytes = 0;
                entry.mHandle = nullptr;
            }
        }

        template <class Unload>
        void clear(Unload unload)
        {
            for (auto& entry : mEntries)
                if (entry.mHandle)
                    unload(entry.mHandle);
            mPaths.clear();
            mEntries.clear();
            mOldest = mNewest = nullptr;
            mBytes = 0;
        }

    private:
        void remove(Entry& entry)
        {
            if (entry.mPrevious)
                entry.mPrevious->mNext = entry.mNext;
            else
                mOldest = entry.mNext;
            if (entry.mNext)
                entry.mNext->mPrevious = entry.mPrevious;
            else
                mNewest = entry.mPrevious;
            entry.mPrevious = entry.mNext = nullptr;
        }

        void append(Entry& entry)
        {
            entry.mPrevious = mNewest;
            if (mNewest)
                mNewest->mNext = &entry;
            else
                mOldest = &entry;
            mNewest = &entry;
        }

        std::unordered_map<std::string, Entry*> mPaths;
        std::deque<Entry> mEntries;
        Entry* mOldest = nullptr;
        Entry* mNewest = nullptr;
        std::size_t mBytes = 0;
    };
}

#endif
