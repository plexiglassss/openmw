#include <components/files/conversion.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/testing/util.hpp>

#include <fstream>
#include <chrono>

#include <osgViewer/Viewer>

#include <gtest/gtest.h>

namespace
{
    using namespace testing;
    using namespace Shader;

    struct ShaderManagerTest : Test
    {
        ShaderManager mManager;
        ShaderManager::DefineMap mDefines;

        ShaderManagerTest() { mManager.setShaderPath(TestingOpenMW::outputDir()); }

        template <class F>
        void withShaderFile(const std::string& content, F&& f)
        {
            withShaderFile("", content, std::forward<F>(f));
        }

        template <class F>
        void withShaderFile(const std::string& suffix, const std::string& content, F&& f)
        {
            auto subdir = std::filesystem::path("lib")
                / std::filesystem::path(
                    std::string(UnitTest::GetInstance()->current_test_info()->name()) + suffix + ".vert");
            auto path = TestingOpenMW::outputFilePathWithSubDir(subdir);
            {
                std::ofstream stream(path);
                stream << content;
                stream.close();
            }

            f(subdir);
        }
    };

    TEST_F(ShaderManagerTest, optional_shader_template_must_be_a_file_in_the_active_directory)
    {
        withShaderFile("void main() {}\n", [&](const std::filesystem::path& path) {
            const auto name = Files::pathToUnicodeString(path);
            EXPECT_TRUE(mManager.hasShaderTemplate(name));
            EXPECT_FALSE(mManager.hasShaderTemplate(name + ".missing"));
            EXPECT_FALSE(mManager.hasShaderTemplate(Files::pathToUnicodeString(path.parent_path())));
            mManager.setShaderPath(TestingOpenMW::outputDir() / path.filename());
            EXPECT_FALSE(mManager.hasShaderTemplate(name));
        });
    }

    TEST_F(ShaderManagerTest, global_defines_invalidate_existing_compile_readiness)
    {
        ShaderManager::DefineMap defines{ { "value", "1" } };
        mManager.setGlobalDefines(defines);
        withShaderFile("const int value = @value;\n", [&](const std::filesystem::path& path) {
            auto shader = mManager.getShader(Files::pathToUnicodeString(path));
            ASSERT_TRUE(shader);
            auto revision = mManager.compileRevision();
            auto program = mManager.getProgram(shader, nullptr);
            EXPECT_EQ(mManager.compileRevision(), revision);
            defines["value"] = "2";
            mManager.setGlobalDefines(defines);
            EXPECT_GT(mManager.compileRevision(), revision);
            EXPECT_EQ(shader->getShaderSource(), "const int value = 2;\n");
            EXPECT_EQ(mManager.getProgram(shader, nullptr), program);
        });
    }

    TEST_F(ShaderManagerTest, graphics_release_and_template_changes_invalidate_compile_readiness)
    {
        auto revision = mManager.compileRevision();
        mManager.releaseGLObjects(nullptr);
        EXPECT_GT(mManager.compileRevision(), revision);
        revision = mManager.compileRevision();
        osg::ref_ptr<osg::Program> program = new osg::Program;
        mManager.setProgramTemplate(program);
        EXPECT_GT(mManager.compileRevision(), revision);
        revision = mManager.compileRevision();
        mManager.setShaderPath(TestingOpenMW::outputDir() / "different");
        EXPECT_GT(mManager.compileRevision(), revision);
    }

    TEST_F(ShaderManagerTest, hot_reload_invalidates_existing_compile_readiness)
    {
        withShaderFile("void original() {}\n", [&](const std::filesystem::path& path) {
            auto shader = mManager.getShader(Files::pathToUnicodeString(path));
            ASSERT_TRUE(shader);
            const auto revision = mManager.compileRevision();
            const auto absolute = TestingOpenMW::outputDir() / path;
            {
                std::ofstream stream(absolute);
                stream << "void changed() {}\n";
            }
            // Ensure a new timestamp even on filesystems with coarse resolution.
            std::filesystem::last_write_time(absolute,
                std::filesystem::file_time_type::clock::now() + std::chrono::seconds(2));
            osgViewer::Viewer viewer;
            viewer.setThreadingModel(osgViewer::Viewer::SingleThreaded);
            mManager.triggerShaderReload();
            mManager.update(viewer);
            EXPECT_GT(mManager.compileRevision(), revision);
            EXPECT_EQ(shader->getShaderSource(), "void changed() {}\n");
            const auto after = mManager.compileRevision();
            mManager.update(viewer);
            EXPECT_EQ(mManager.compileRevision(), after);
        });
    }

    TEST_F(ShaderManagerTest, get_program_with_null_vertex_shader_does_not_dereference)
    {
        osg::ref_ptr<osg::Shader> fragment = new osg::Shader(osg::Shader::FRAGMENT);
        fragment->setShaderSource("#version 120\nvoid main() {}\n");

        EXPECT_NO_THROW({
            const osg::ref_ptr<osg::Program> program = mManager.getProgram(nullptr, fragment, nullptr, {});
            EXPECT_TRUE(program);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_with_empty_content_should_succeed)
    {
        const std::string content;

        withShaderFile(content, [this](const std::filesystem::path& templateName) {
            EXPECT_TRUE(mManager.getShader(Files::pathToUnicodeString(templateName)));
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_not_change_source_without_template_parameters)
    {
        const std::string content
            = "#version 120\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            EXPECT_EQ(shader->getShaderSource(), content);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_replace_includes_with_content)
    {
        const std::string content0 = "void foo() {}\n";

        withShaderFile("_0", content0, [&](const std::filesystem::path& templateName0) {
            const std::string content1 =
                "#include \"" + Files::pathToUnicodeString(templateName0) + "\"\n"
                "void bar() { foo() }\n";

            withShaderFile("_1", content1, [&](const std::filesystem::path& templateName1) {
                const std::string content2 =
                    "#version 120\n"
                    "#include \"" + Files::pathToUnicodeString(templateName1) + "\"\n"
                    "void main() { bar() }\n";

                withShaderFile(content2, [&](const std::filesystem::path& templateName2) {
                    const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName2), mDefines);
                    ASSERT_TRUE(shader);
                    const std::string expected
                        = "#version 120\n"
                          "#line 0 1\n"
                          "#line 0 2\n"
                          "void foo() {}\n"
                          "\n"
                          "#line 0 0\n"
                          "\n"
                          "void bar() { foo() }\n"
                          "\n"
                          "#line 1 0\n"
                          "\n"
                          "void main() { bar() }\n";
                    EXPECT_EQ(shader->getShaderSource(), expected);
                });
            });
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_replace_defines)
    {
        const std::string content
            = "#version 120\n"
              "#define FLAG @flag\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            mDefines["flag"] = "1";
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string expected
                = "#version 120\n"
                  "#define FLAG 1\n"
                  "void main() {}\n";
            EXPECT_EQ(shader->getShaderSource(), expected);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_expand_loop)
    {
        const std::string content
            = "#version 120\n"
              "@foreach index @list\n"
              "    varying vec4 foo@index;\n"
              "@endforeach\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            mDefines["list"] = "1,2,3";
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string expected
                = "#version 120\n"
                  "    varying vec4 foo1;\n"
                  "    varying vec4 foo2;\n"
                  "    varying vec4 foo3;\n"
                  "\n"
                  "#line 5\n"
                  "void main() {}\n";
            EXPECT_EQ(shader->getShaderSource(), expected);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_replace_loops_with_conditions)
    {
        const std::string content
            = "#version 120\n"
              "@foreach index @list\n"
              "    varying vec4 foo@index;\n"
              "@endforeach\n"
              "void main()\n"
              "{\n"
              "#ifdef BAR\n"
              "@foreach index @list\n"
              "    foo@index = vec4(1.0);\n"
              "@endforeach\n"
              "#elif BAZ\n"
              "@foreach index @list\n"
              "    foo@index = vec4(2.0);\n"
              "@endforeach\n"
              "#else\n"
              "@foreach index @list\n"
              "    foo@index = vec4(3.0);\n"
              "@endforeach\n"
              "#endif\n"
              "}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            mDefines["list"] = "1,2,3";
            const auto shader = mManager.getShader(Files::pathToUnicodeString(templateName), mDefines);
            ASSERT_TRUE(shader);
            const std::string expected
                = "#version 120\n"
                  "    varying vec4 foo1;\n"
                  "    varying vec4 foo2;\n"
                  "    varying vec4 foo3;\n"
                  "\n"
                  "#line 5\n"
                  "void main()\n"
                  "{\n"
                  "#ifdef BAR\n"
                  "    foo1 = vec4(1.0);\n"
                  "    foo2 = vec4(1.0);\n"
                  "    foo3 = vec4(1.0);\n"
                  "\n"
                  "#line 11\n"
                  "#elif BAZ\n"
                  "#line 12\n"
                  "    foo1 = vec4(2.0);\n"
                  "    foo2 = vec4(2.0);\n"
                  "    foo3 = vec4(2.0);\n"
                  "\n"
                  "#line 15\n"
                  "#else\n"
                  "#line 16\n"
                  "    foo1 = vec4(3.0);\n"
                  "    foo2 = vec4(3.0);\n"
                  "    foo3 = vec4(3.0);\n"
                  "\n"
                  "#line 19\n"
                  "#endif\n"
                  "#line 20\n"
                  "}\n";
            EXPECT_EQ(shader->getShaderSource(), expected);
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_fail_on_absent_template_parameters_in_single_line_comments)
    {
        const std::string content
            = "#version 120\n"
              "// #define FLAG @flag\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            EXPECT_FALSE(mManager.getShader(Files::pathToUnicodeString(templateName), mDefines));
        });
    }

    TEST_F(ShaderManagerTest, get_shader_should_fail_on_absent_template_parameter_in_multi_line_comments)
    {
        const std::string content
            = "#version 120\n"
              "/* #define FLAG @flag */\n"
              "void main() {}\n";

        withShaderFile(content, [&](const std::filesystem::path& templateName) {
            EXPECT_FALSE(mManager.getShader(Files::pathToUnicodeString(templateName), mDefines));
        });
    }
}
