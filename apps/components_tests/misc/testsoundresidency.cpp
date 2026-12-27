#include <components/misc/soundresidency.hpp>
#include <gtest/gtest.h>

namespace
{
    TEST(SoundResidency, AliasesStayPinnedUntilLastRelease)
    {
        Misc::SoundResidency pool;
        auto* a = pool.acquire("sound/hit.wav", true);
        auto* b = pool.acquire("sound/hit.wav", true);
        ASSERT_EQ(a, b);
        auto* c = pool.acquire("sound/other.wav", true);
        ASSERT_NE(a, c);
        pool.loaded(*a, a, 50);
        pool.use(*a);
        pool.use(*b);
        pool.release(*a);
        pool.loaded(*c, c, 20);
        int unloaded = 0;
        auto unload = [&](void*) { ++unloaded; };
        pool.trim(0, *c, unload);
        EXPECT_EQ(unloaded, 0);
        EXPECT_EQ(pool.bytes(), 70u);
        pool.release(*b);
        pool.use(*c);
        pool.release(*c);
        pool.trim(0, *c, unload);
        EXPECT_EQ(unloaded, 1);
        EXPECT_EQ(b->mHandle, nullptr);
        EXPECT_EQ(pool.bytes(), 20u);
        pool.loaded(*b, b, 40);
        EXPECT_EQ(a->mHandle, b);
        pool.clear(unload);
        pool.clear(unload);
        EXPECT_EQ(unloaded, 3);
        EXPECT_EQ(pool.bytes(), 0u);
    }

    TEST(SoundResidency, LegacyIsolationRetryAndEvictionOrder)
    {
        Misc::SoundResidency pool;
        auto* a = pool.acquire("hit", false);
        auto* b = pool.acquire("hit", false);
        ASSERT_NE(a, b);
        auto* c = pool.acquire("miss", true);
        EXPECT_EQ(c->mHandle, nullptr);
        EXPECT_EQ(pool.acquire("miss", true), c);
        pool.loaded(*a, a, 12);
        pool.loaded(*b, b, 8);
        pool.use(*a);
        pool.release(*a);
        pool.loaded(*c, c, 64);
        pool.trim(76, *c, [&](void* p) { EXPECT_EQ(p, b); });
        EXPECT_EQ(pool.bytes(), 76u);
        EXPECT_EQ(b->mHandle, nullptr);
        pool.trim(0, *c, [&](void* p) { EXPECT_EQ(p, a); });
        EXPECT_EQ(c->mHandle, c);
        pool.clear([&](void* p) { EXPECT_EQ(p, c); });
    }
}
