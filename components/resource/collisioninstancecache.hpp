#ifndef OPENMW_COMPONENTS_RESOURCE_COLLISIONINSTANCECACHE_H
#define OPENMW_COMPONENTS_RESOURCE_COLLISIONINSTANCECACHE_H

#include <cmath>
#include <functional>
#include <string_view>
#include <unordered_map>
#include <map>
#include <mutex>
#include <vector>

#include "bulletshape.hpp"
#include "cachestats.hpp"
#include <components/misc/combinedperformance.hpp>
#include <components/vfs/pathutil.hpp>

namespace Resource
{
    // Detached instances are single-use: taking one removes it from the cache.
    // Scale is exact, not quantized. Different runtime scales safely miss.
    class CollisionInstanceCache
    {
        struct KeyView
        {
            VFS::Path::NormalizedView mName;
            float mScale;
        };
        struct Key
        {
            VFS::Path::Normalized mName;
            float mScale;
            operator KeyView() const { return { mName, mScale }; }
        };
        struct Compare
        {
            using is_transparent = void;
            bool operator()(KeyView a, KeyView b) const
            {
                if (a.mName != b.mName)
                    return a.mName < b.mName;
                return a.mScale < b.mScale;
            }
        };
        using Entries = std::multimap<Key, std::shared_ptr<BulletShapeInstance>, Compare>;
        Entries mEntries;

        // Store the path once per exact (mesh, scale) group. The former
        // multimap consumes equal entries in insertion order. Preserve that
        // order, including across a sweep of unreferenced instances.
        struct Hash
        {
            using is_transparent = void;
            std::size_t operator()(KeyView key) const noexcept
            {
                const std::size_t h = std::hash<std::string_view>{}(key.mName.value());
                return h ^ (std::hash<float>{}(key.mScale) + 0x9e3779b9u + (h << 6) + (h >> 2));
            }
        };
        struct Equal
        {
            using is_transparent = void;
            bool operator()(KeyView a, KeyView b) const noexcept
            {
                return a.mScale == b.mScale && a.mName == b.mName;
            }
        };
        struct Queue
        {
            std::vector<std::shared_ptr<BulletShapeInstance>> mItems;
            std::size_t mFirst = 0;
        };
        using Groups = std::unordered_map<Key, Queue, Hash, Equal>;
        Groups mGroups;
        std::size_t mSize = 0;
        const bool mIndexed = Misc::useInsertion();
        mutable std::mutex mMutex;
        std::size_t mGet = 0;
        std::size_t mHit = 0;
        std::size_t mExpired = 0;

    public:
        void add(VFS::Path::NormalizedView name, float scale, std::shared_ptr<BulletShapeInstance> instance)
        {
            if (!instance || !std::isfinite(scale))
                return;
            std::lock_guard lock(mMutex);
            if (!mIndexed)
            {
                mEntries.emplace(Key{ VFS::Path::Normalized(name), scale }, std::move(instance));
                return;
            }
            auto it = mGroups.find(KeyView{ name, scale });
            if (it == mGroups.end())
            {
                Queue fresh;
                fresh.mItems.push_back(std::move(instance));
                mGroups.emplace(Key{ VFS::Path::Normalized(name), scale }, std::move(fresh));
            }
            else
            {
                auto& [items, first] = it->second;
                // Compact consumed slots only when enough space can be reclaimed.
                if (items.size() == items.capacity() && first >= items.size() - first)
                {
                    items.erase(items.begin(), items.begin() + first);
                    first = 0;
                }
                items.push_back(std::move(instance));
            }
            ++mSize;
        }

        std::shared_ptr<BulletShapeInstance> take(VFS::Path::NormalizedView name, float scale)
        {
            std::lock_guard lock(mMutex);
            ++mGet;
            if (!std::isfinite(scale))
                return {};
            if (mIndexed)
            {
                const auto found = mGroups.find(KeyView{ name, scale });
                if (found == mGroups.end())
                    return {};
                auto& [items, first] = found->second;
                auto result = std::move(items[first++]);
                if (first == items.size())
                    mGroups.erase(found);
                --mSize;
                ++mHit;
                return result;
            }
            const auto it = mEntries.find(KeyView{ name, scale });
            if (it == mEntries.end())
                return {};
            auto instance = std::move(it->second);
            mEntries.erase(it);
            ++mHit;
            return instance;
        }

        void removeUnreferencedObjectsInCache()
        {
            std::vector<std::shared_ptr<BulletShapeInstance>> retired;
            {
                std::lock_guard lock(mMutex);
                if (mIndexed)
                {
                    // Complete allocation before changing any queue indices.
                    retired.reserve(mSize);
                    for (auto it = mGroups.begin(); it != mGroups.end();)
                    {
                        auto& [items, first] = it->second;
                        std::size_t write = 0;
                        for (std::size_t read = first; read < items.size(); ++read)
                        {
                            if (items[read].use_count() <= 1)
                            {
                                retired.push_back(std::move(items[read]));
                                --mSize;
                                ++mExpired;
                            }
                            else
                            {
                                if (write != read)
                                    items[write] = std::move(items[read]);
                                ++write;
                            }
                        }
                        items.resize(write);
                        first = 0;
                        if (items.empty())
                            it = mGroups.erase(it);
                        else
                            ++it;
                    }
                    return;
                }
                for (auto it = mEntries.begin(); it != mEntries.end();)
                {
                    if (it->second.use_count() <= 1)
                    {
                        retired.push_back(std::move(it->second));
                        it = mEntries.erase(it);
                        ++mExpired;
                    }
                    else
                        ++it;
                }
            }
            // Destruction stays outside the lock, on the existing cache worker.
        }

        void clear()
        {
            Entries retired;
            Groups retiredGroups;
            {
                std::lock_guard lock(mMutex);
                retired.swap(mEntries);
                retiredGroups.swap(mGroups);
                mSize = 0;
            }
        }

        CacheStats getStats() const
        {
            std::lock_guard lock(mMutex);
            return { .mSize = mIndexed ? mSize : mEntries.size(), .mGet = mGet, .mHit = mHit, .mExpired = mExpired };
        }
    };
}

#endif
