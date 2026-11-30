#include <components/nif/niffile.hpp>
#include <components/nif/nifstream.hpp>
#include <components/nif/recordptr.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>

namespace Nif
{
    namespace
    {
        constexpr VFS::Path::NormalizedView path("test");

        TEST(NifStreamTest, shouldRejectOversizedCount)
        {
            NIFFile file(path);
            Reader reader(file, nullptr);
            // A record list claiming every index, then one index.
            std::string bytes(8, '\0');
            const std::uint32_t count = 0xffffffff;
            std::memcpy(bytes.data(), &count, sizeof(count));
            NIFStream stream(reader, std::make_unique<std::istringstream>(bytes), nullptr);
            RecordListT<NiProperty> list;
            EXPECT_THROW(readRecordList(&stream, list), std::runtime_error);
            EXPECT_EQ(list.capacity(), 0u);
        }
    }
}
