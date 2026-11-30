#include <gtest/gtest.h>

#include "apps/openmw/mwgui/loadingscreen.hpp"

#include <cstring>
#include <memory>
#include <vector>

namespace MWGui
{
    namespace
    {
        TEST(MWGuiLoadingScreenTest, shownLoadReturnsFreedHeap)
        {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
            GTEST_SKIP() << "Sanitizers replace the glibc heap";
#endif
            // Freed blocks between live ones stay with glibc.
            constexpr std::size_t blockSize = std::size_t{ 64 } << 10;
            constexpr std::size_t blocks = 1024;
            std::vector<std::unique_ptr<char[]>> live;
            std::vector<std::unique_ptr<char[]>> freed;
            for (std::size_t i = 0; i < blocks; ++i)
            {
                for (std::vector<std::unique_ptr<char[]>>* list : { &freed, &live })
                {
                    list->push_back(std::make_unique_for_overwrite<char[]>(blockSize));
                    std::memset(list->back().get(), 1, blockSize);
                }
            }
            freed.clear();
            const std::optional<HeapTrim> trim = trimAfterLoad(true);
#ifdef __GLIBC__
            ASSERT_TRUE(trim.has_value());
            EXPECT_GE(trim->mReturnedBytes, static_cast<std::int64_t>(blocks * blockSize / 2));
#else
            EXPECT_FALSE(trim.has_value());
#endif
        }

        TEST(MWGuiLoadingScreenTest, unseenLoadKeepsHeap)
        {
            EXPECT_FALSE(trimAfterLoad(false).has_value());
        }
    }
}
