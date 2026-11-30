#include <components/diagnostics/json.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

namespace Diagnostics
{
    namespace
    {
        std::string written(double number)
        {
            Json json;
            json.value(number);
            return json.text();
        }

        TEST(DiagnosticsJson, writesLargeIntegersExactly)
        {
            EXPECT_EQ(written(1048577.0), "1048577");
            EXPECT_EQ(written(4294967295.0), "4294967295");
            EXPECT_EQ(written(9007199254740992.0), "9007199254740992");
        }

        TEST(DiagnosticsJson, readsEveryNumberBackUnchanged)
        {
            for (const double number : { 0.1, 1.0 / 3.0, 6.30443e9 + 0.5, 1e-7, 1e300, -2.5 })
                EXPECT_EQ(std::strtod(written(number).c_str(), nullptr), number) << written(number);
        }

        TEST(DiagnosticsJson, keepsShortNumbersShort)
        {
            EXPECT_EQ(written(0.1), "0.1");
            EXPECT_EQ(written(600.0), "600");
            EXPECT_EQ(written(100000.0), "100000");
            EXPECT_EQ(written(-3e15), "-3000000000000000");
        }

        std::string quoted(std::string_view text)
        {
            Json json;
            json.value(text);
            return json.text();
        }

        TEST(DiagnosticsJson, replacesInvalidUtf8)
        {
            EXPECT_EQ(
                quoted("Vivec \xd0\x92\xe2\x82\xac\xf0\x9f\x99\x82"), "\"Vivec \xd0\x92\xe2\x82\xac\xf0\x9f\x99\x82\"");
            // Latin-1, a lone continuation, an overlong and a surrogate.
            EXPECT_EQ(quoted("caf\xe9"), "\"caf\xef\xbf\xbd\"");
            EXPECT_EQ(quoted("\x80"), "\"\xef\xbf\xbd\"");
            EXPECT_EQ(quoted("\xc0\xaf"), "\"\xef\xbf\xbd\xef\xbf\xbd\"");
            EXPECT_EQ(quoted("\xed\xa0\x80"), "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\"");
            EXPECT_EQ(quoted("\xe2\x82"), "\"\xef\xbf\xbd\xef\xbf\xbd\"");
        }
    }
}
