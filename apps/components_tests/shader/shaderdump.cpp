#include "shadertemplates.hpp"

#include <components/shader/materialmode.hpp>
#include <components/shader/shadermanager.hpp>

#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <osg/Program>
#include <osg/Shader>

#include <gtest/gtest.h>

namespace
{
    using namespace Shader;

    void writeProgram(const std::filesystem::path& path, const osg::Program& program)
    {
        std::ofstream stream(path);
        for (unsigned int i = 0; i < program.getNumShaders(); ++i)
        {
            const osg::Shader* shader = program.getShader(i);
            stream << "// ==== " << shader->getTypename() << ' ' << i << '\n';
            stream << shader->getShaderSource() << '\n';
        }
    }

    // OPENMW_SHADER_DUMP_DIR receives one file per program.
    TEST(ShaderDump, write_gl120_sources)
    {
        const char* shaderDir = std::getenv("OPENMW_TEST_SHADER_DIR");
        const char* dumpDir = std::getenv("OPENMW_SHADER_DUMP_DIR");
        if (shaderDir == nullptr || dumpDir == nullptr)
            GTEST_SKIP() << "OPENMW_TEST_SHADER_DIR and OPENMW_SHADER_DUMP_DIR are not both set";
        const std::filesystem::path target(dumpDir);
        std::filesystem::create_directories(target);

        ShaderManager manager;
        manager.setShaderPath(shaderDir);
        ShaderManager::DefineMap globals = TestingOpenMW::collectShaderDefaults(shaderDir);
        manager.setGlobalDefines(globals);

        const std::vector<TestingOpenMW::ShaderTemplate>& templates = TestingOpenMW::shaderTemplates();
        for (std::size_t index = 0; index < templates.size(); ++index)
        {
            const TestingOpenMW::ShaderTemplate& entry = templates[index];
            const std::string stem = TestingOpenMW::shaderTemplateLabel(entry) + "__" + std::to_string(index);
            SCOPED_TRACE(stem);
            const osg::ref_ptr<osg::Shader> vertex = manager.getShader(entry.mVertex, entry.mDefines);
            const osg::ref_ptr<osg::Shader> fragment = manager.getShader(entry.mFragment, entry.mDefines);
            EXPECT_TRUE(vertex);
            EXPECT_TRUE(fragment);
            if (vertex == nullptr || fragment == nullptr)
                continue;
            const osg::ref_ptr<osg::Program> classic
                = manager.getProgram(vertex, fragment, nullptr, {}, entry.mCapabilities);
            ASSERT_TRUE(classic);
            writeProgram(target / (stem + ".txt"), *classic);

            if (entry.mCapabilities == ProgramCapability::None)
                continue;
            for (const auto& [mode, name] :
                { std::make_pair(MaterialMode::Legacy, "legacy"), std::make_pair(MaterialMode::Bindless, "bindless") })
            {
                const osg::ref_ptr<osg::Program> twin = manager.getInstancedProgram(*classic, mode);
                if (twin == nullptr)
                    continue;
                writeProgram(target / (stem + "_" + name + ".txt"), *twin);
            }
        }
    }
}
