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

#include <components/misc/pcmwave.hpp>
#include <sstream>

namespace
{
    TEST(PcmWave, ReadSimpleAndRejectUnsupportedWithoutPublishing)
    {
        const char wave[] = "RIFF\x28\0\0\0WAVEfmt \x10\0\0\0\x01\0\x01\0"
                            "\x44\xac\0\0\x88\x58\x01\0\x02\0\x10\0data\x04\0\0\0\x01\x02\x03\x04";
        const std::string good(wave, sizeof(wave) - 1);
        std::vector<char> output;
        int rate = 0;
        int channels = 0;
        std::istringstream input(good);
        ASSERT_TRUE(Misc::readPcmWave(input, output, rate, channels));
        EXPECT_EQ(rate, 44100);
        EXPECT_EQ(channels, 1);
        EXPECT_EQ(output, (std::vector<char>{ 1, 2, 3, 4 }));
        const auto reject = [](const std::string& bytes) {
            std::istringstream test(bytes);
            std::vector<char> prior{ 'x' };
            int hz = 123;
            int count = 456;
            EXPECT_FALSE(Misc::readPcmWave(test, prior, hz, count));
            EXPECT_EQ(prior, (std::vector<char>{ 'x' }));
            EXPECT_EQ(hz, 123);
            EXPECT_EQ(count, 456);
        };
        for (std::size_t n = 0; n < good.size(); ++n)
            reject(good.substr(0, n));
        reject(good + "trailing");
        for (const int index : { 0, 4, 8, 12, 16, 20, 22, 24, 28, 32, 34, 36, 40, 43 })
        {
            auto bad = good;
            bad[index] = static_cast<char>(0xff);
            reject(bad);
        }
    }
}
