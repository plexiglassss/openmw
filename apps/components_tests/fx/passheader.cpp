#include <gtest/gtest.h>

#include <components/fx/pass.hpp>
#include <components/fx/technique.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/settings/values.hpp>
#include <components/testing/util.hpp>

#include <osg/Program>
#include <osg/StateSet>

#include <array>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>

namespace
{
    using namespace Fx;

    constexpr std::array<std::string_view, 4> sShipped
        = { "adjustments", "bloomlinear", "debug", "internal_distortion" };

    std::string readShipped(std::string_view name)
    {
        const std::filesystem::path path = std::filesystem::path{ OPENMW_PROJECT_SOURCE_DIR } / "files" / "data"
            / "shaders" / (std::string(name) + ".omwfx");
        std::ifstream stream(path, std::ios::binary);
        std::stringstream buffer;
        buffer << stream.rdbuf();
        return buffer.str();
    }

    // A revision bump is not a header change.
    std::uint64_t hashSource(const std::string& source)
    {
        static const std::regex revision("#define OMW_API_VERSION [0-9]+");
        const std::string masked = std::regex_replace(source, revision, "#define OMW_API_VERSION N");
        std::uint64_t hash = 14695981039346656037ull;
        for (const char c : masked)
        {
            hash ^= static_cast<unsigned char>(c);
            hash *= 1099511628211ull;
        }
        return hash;
    }

    // Program stages keyed by technique, block form, pass and stage.
    std::map<std::string, std::uint64_t> compileShipped()
    {
        std::map<std::string, std::uint64_t> hashes;
        for (const std::string_view name : sShipped)
        {
            TestingOpenMW::VFSTestFile file(readShipped(name));
            const VFS::Path::Normalized path = Technique::makeFileName(name);
            const std::unique_ptr<VFS::Manager> vfs = TestingOpenMW::createTestVFS({ { path, &file } });
            Resource::ImageManager images(vfs.get(), 0);
            for (const bool ubo : { true, false })
            {
                Technique technique(*vfs, images, path, std::string(name), 1920, 1080, ubo, true);
                EXPECT_TRUE(technique.compile()) << name;
                for (const auto& pass : technique.getPasses())
                {
                    osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
                    pass->prepareStateSet(state, technique.getName());
                    const auto* const program
                        = static_cast<const osg::Program*>(state->getAttribute(osg::StateAttribute::PROGRAM));
                    for (unsigned index = 0; index < program->getNumShaders(); ++index)
                    {
                        const osg::Shader* const shader = program->getShader(index);
                        const std::string key = std::format("{}/{}/{}/{}", name, ubo ? "ubo" : "loose", pass->getName(),
                            shader->getType() == osg::Shader::VERTEX ? "vertex" : "fragment");
                        hashes[key] = hashSource(shader->getShaderSource());
                    }
                }
            }
        }
        return hashes;
    }

    TEST(FxPassHeader, opengl_sources_of_the_shipped_techniques_are_pinned)
    {
        // These donor snapshots were made with both fog modes enabled. Keep
        // those explicit inputs without changing the custom host's defaults.
        struct FogModes
        {
            bool radial = Settings::fog().mRadialFog;
            bool exponential = Settings::fog().mExponentialFog;
            ~FogModes()
            {
                Settings::fog().mRadialFog.set(radial);
                Settings::fog().mExponentialFog.set(exponential);
            }
        } restore;
        Settings::fog().mRadialFog.set(true);
        Settings::fog().mExponentialFog.set(true);
        const std::map<std::string, std::uint64_t> expected = {
            { "adjustments/loose/main/fragment", 0xc3dadfa11f1ca3f4ull },
            { "adjustments/loose/main/vertex", 0x56ad8bdbc5c365deull },
            { "adjustments/ubo/main/fragment", 0xe92a7468e64e7187ull },
            { "adjustments/ubo/main/vertex", 0x0f92b0bc424108f3ull },
            { "bloomlinear/loose/final/fragment", 0x175d8843458114d1ull },
            { "bloomlinear/loose/final/vertex", 0xa6d3d68983ef5604ull },
            { "bloomlinear/loose/horizontal/fragment", 0x1cf60bc5edc07b53ull },
            { "bloomlinear/loose/horizontal/vertex", 0x8b23fecb2b52c9adull },
            { "bloomlinear/loose/nomipmap/fragment", 0x5f46aada44a80be9ull },
            { "bloomlinear/loose/nomipmap/vertex", 0xa9bbd1a6a7169ecfull },
            { "bloomlinear/loose/vertical/fragment", 0xdf8f60942a6bfb3eull },
            { "bloomlinear/loose/vertical/vertex", 0xa38eca8c042e14a6ull },
            { "bloomlinear/ubo/final/fragment", 0x970f8ccef65fbaeeull },
            { "bloomlinear/ubo/final/vertex", 0x558d8b781e5afbdbull },
            { "bloomlinear/ubo/horizontal/fragment", 0xc8c1e95cc06167ceull },
            { "bloomlinear/ubo/horizontal/vertex", 0x134fd37cf8eccb9aull },
            { "bloomlinear/ubo/nomipmap/fragment", 0xb3e041e73bb51d52ull },
            { "bloomlinear/ubo/nomipmap/vertex", 0x8a7d88f93d589f7eull },
            { "bloomlinear/ubo/vertical/fragment", 0x253672270da7dd63ull },
            { "bloomlinear/ubo/vertical/vertex", 0xc2431b49871d1b7dull },
            { "debug/loose/main/fragment", 0xf7df3bae87210e7eull },
            { "debug/loose/main/vertex", 0x9c591e1ecb036c6eull },
            { "debug/ubo/main/fragment", 0x6dcd166ea5b710dbull },
            { "debug/ubo/main/vertex", 0xce58eb23ce00cbe3ull },
            { "internal_distortion/loose/main/fragment", 0xfa1367844230292cull },
            { "internal_distortion/loose/main/vertex", 0x0471a0948251b581ull },
            { "internal_distortion/ubo/main/fragment", 0x4ad4613a8797c7a9ull },
            { "internal_distortion/ubo/main/vertex", 0x1a360190f6633a92ull },
        };

        const std::map<std::string, std::uint64_t> actual = compileShipped();
        std::string listing;
        for (const auto& [key, hash] : actual)
            listing += std::format("            {{ \"{}\", 0x{:016x}ull }},\n", key, hash);
        EXPECT_EQ(actual, expected) << listing;
    }
}
