#include <components/diagnostics/identity.hpp>

#include <gtest/gtest.h>

#include <cstdlib>
#include <optional>
#include <string>

namespace Diagnostics
{
    namespace
    {
        void setHome(const char* value)
        {
#ifdef _WIN32
            _putenv_s("HOME", value == nullptr ? "" : value);
#else
            if (value == nullptr)
                unsetenv("HOME");
            else
                setenv("HOME", value, 1);
#endif
        }

        /// Sets HOME for one test.
        struct HomeGuard
        {
            std::optional<std::string> mOld;

            explicit HomeGuard(const char* home)
            {
                if (const char* old = std::getenv("HOME"))
                    mOld = old;
                setHome(home);
            }

            ~HomeGuard() { setHome(mOld.has_value() ? mOld->c_str() : nullptr); }
        };

        TEST(DiagnosticsMaskHome, masksWholeHomePaths)
        {
            const HomeGuard home("/home/tom");
            EXPECT_EQ(maskHome("/home/tom/.config/openmw"), "~/.config/openmw");
            EXPECT_EQ(maskHome("/home/tom"), "~");
            EXPECT_EQ(maskHome("/home/tomas/x"), "/home/tomas/x");
            EXPECT_EQ(maskHome("/srv/home/tom/x"), "/srv/home/tom/x");
        }

        TEST(DiagnosticsMaskHome, masksEveryLogLine)
        {
            const HomeGuard home("/home/tom/");
            EXPECT_EQ(maskHome("Logs dir: /home/tom/.local/share\nLoading config file: \"/home/tom/x.cfg\"\n"),
                "Logs dir: ~/.local/share\nLoading config file: \"~/x.cfg\"\n");
        }

        TEST(DiagnosticsRendererIdentity, namesTheRequestAndTheFallback)
        {
            const Runtime saved = runtime();
            runtime().mRendererEntry = "opengl";
            runtime().mRendererRequested = "vulkan 1.4";
            runtime().mRendererReason = "No device runs vulkan 1.4";
            runtime().mFallbackChain = { "vulkan 1.4", "opengl" };
            const std::string text = rendererIdentity();
            runtime() = saved;

            EXPECT_NE(text.find(R"("entry":"opengl")"), std::string::npos) << text;
            EXPECT_NE(text.find(R"("requested":"vulkan 1.4")"), std::string::npos) << text;
            EXPECT_NE(text.find(R"("reason":"No device runs vulkan 1.4")"), std::string::npos) << text;
            EXPECT_NE(text.find(R"("fallback_chain":["vulkan 1.4","opengl"])"), std::string::npos) << text;
        }
    }
}
