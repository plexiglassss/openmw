#ifndef OPENMW_COMPONENTS_TESTING_EXPECTERROR_H
#define OPENMW_COMPONENTS_TESTING_EXPECTERROR_H

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <exception>
#include <string_view>
#include <utility>

namespace TestingOpenMW
{
    template <class Operation>
    ::testing::AssertionResult expectError(Operation&& operation, std::string_view expectedSubstring)
    {
        try
        {
            std::forward<Operation>(operation)();
        }
        catch (const std::exception& error)
        {
            const std::string_view message(error.what());
            if (message.find(expectedSubstring) != std::string_view::npos)
                return ::testing::AssertionSuccess();
            return ::testing::AssertionFailure()
                << "Expected an error containing '" << expectedSubstring << "', got '" << message << "'";
        }
        return ::testing::AssertionFailure() << "Expected an error containing '" << expectedSubstring << "'";
    }
}

#define EXPECT_ERROR(X, ERR_SUBSTR)                                                                                    \
    try                                                                                                                \
    {                                                                                                                  \
        X;                                                                                                             \
        FAIL() << "Expected error";                                                                                    \
    }                                                                                                                  \
    catch (const std::exception& e)                                                                                    \
    {                                                                                                                  \
        EXPECT_THAT(e.what(), ::testing::HasSubstr(ERR_SUBSTR));                                                       \
    }

#endif
