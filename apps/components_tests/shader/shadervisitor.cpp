#include <components/resource/imagemanager.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/sceneutil/texturetype.hpp>
#include <components/sceneutil/util.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/shadervisitor.hpp>
#include <components/testing/util.hpp>
#include <components/vfs/manager.hpp>

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>

#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/NodeVisitor>
#include <osg/Program>
#include <osg/Texture2D>

#include <gtest/gtest.h>

namespace
{
    using namespace Shader;

    // The template writes its forcePPL value into a comment.
    std::string lightingDefine(const std::string& prefix, std::initializer_list<const char*> maps)
    {
        const std::filesystem::path dir = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(dir / "compatibility");
        for (const char* stage : { ".vert", ".frag" })
            std::ofstream(dir / "compatibility" / (prefix + stage)) << "#version 120\n// forcePPL @forcePPL\n";

        ShaderManager manager;
        manager.setShaderPath(dir);
        ShaderManager::DefineMap globals{ { "forcePPL", "1" } };
        manager.setGlobalDefines(globals);
        VFS::Manager vfs;
        Resource::ImageManager images(&vfs, 0);
        ShaderVisitor visitor(manager, images, prefix);

        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        unsigned int unit = 0;
        for (const char* name : maps)
        {
            osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
            texture->setName(name);
            geometry->getOrCreateStateSet()->setTextureAttributeAndModes(unit++, texture);
        }
        geometry->accept(visitor);

        const auto* program
            = static_cast<const osg::Program*>(geometry->getStateSet()->getAttribute(osg::StateAttribute::PROGRAM));
        if (program == nullptr || program->getNumShaders() == 0)
            return "none";
        const std::string source = program->getShader(0)->getShaderSource();
        const std::string marker = "// forcePPL ";
        const std::size_t at = source.find(marker);
        return at == std::string::npos ? "none" : source.substr(at + marker.size(), 1);
    }

    TEST(ShaderVisitorTest, groundcoverLightsPerPixelForNormalMapsOnly)
    {
        EXPECT_EQ(lightingDefine("groundcover", { "diffuseMap" }), "0");
        EXPECT_EQ(lightingDefine("groundcover", { "diffuseMap", "specularMap" }), "0");
        EXPECT_EQ(lightingDefine("groundcover", { "diffuseMap", "normalMap" }), "1");
    }

    TEST(ShaderVisitorTest, objectsLightPerPixelForLightingMaps)
    {
        EXPECT_EQ(lightingDefine("objects", { "diffuseMap", "specularMap" }), "1");
        EXPECT_EQ(lightingDefine("objects", { "diffuseMap", "normalMap" }), "1");
    }

    TEST(ShaderVisitorTest, reusesExpiredGlowRequests)
    {
        const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
        std::filesystem::create_directories(directory / "compatibility");
        for (const char* stage : { ".vert", ".frag" })
            std::ofstream(directory / "compatibility" / (std::string("objects") + stage))
                << "#version 120\n// glow @envMap @envMapUV\nvoid main() {}\n";
        VFS::Manager vfs;
        Resource::ResourceSystem resources(&vfs, 0, nullptr);
        Resource::SceneManager& scenes = *resources.getSceneManager();
        scenes.setShaderPath(directory);

        osg::ref_ptr<osg::Group> root = new osg::Group;
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->getOrCreateStateSet();
        root->addChild(geometry);
        osg::ref_ptr<osg::Texture2D> diffuse = new osg::Texture2D;
        osg::ref_ptr<osg::Texture2D> environment = new osg::Texture2D;
        osg::ref_ptr<SceneUtil::TextureType> environmentType = new SceneUtil::TextureType("envMap");
        root->getOrCreateStateSet()->setTextureAttribute(0, diffuse);
        root->getOrCreateStateSet()->setTextureAttribute(1, environment);
        root->getOrCreateStateSet()->setTextureAttribute(1, environmentType);
        scenes.recreateShaders(root);
        const auto program = [&]() {
            return osg::ref_ptr<const osg::Program>(
                dynamic_cast<const osg::Program*>(geometry->getStateSet()->getAttribute(osg::StateAttribute::PROGRAM)));
        };
        const auto original = program();
        ASSERT_NE(original, nullptr);
        ASSERT_EQ(original->getNumShaders(), 2u);
        EXPECT_NE(original->getShader(0)->getShaderSource().find("// glow 1 1"), std::string::npos);

        osg::ref_ptr<const osg::Program> glowing;
        osg::ref_ptr<osg::FrameStamp> stamp = new osg::FrameStamp;
        osg::NodeVisitor visitor(osg::NodeVisitor::UPDATE_VISITOR, osg::NodeVisitor::TRAVERSE_ALL_CHILDREN);
        visitor.setFrameStamp(stamp);
        for (unsigned int cast = 0; cast < 3; ++cast)
        {
            SCOPED_TRACE(cast);
            auto updater = SceneUtil::addEnchantedGlow(root, &resources, osg::Vec4f(1, 1, 1, 1), 0.25f);
            ASSERT_NE(program(), nullptr);
            EXPECT_EQ(root->getStateSet()->getTextureAttributeList().size(), 3u);
            EXPECT_NE(program()->getShader(0)->getShaderSource().find("// glow 1 2"), std::string::npos);
            if (glowing == nullptr)
                glowing = program();
            EXPECT_EQ(program(), glowing);

            visitor.setTraversalNumber(cast * 2);
            stamp->setSimulationTime(1.0 + cast);
            (*updater)(root, &visitor);
            visitor.setTraversalNumber(cast * 2 + 1);
            stamp->setSimulationTime(1.5 + cast);
            (*updater)(root, &visitor);
            ASSERT_TRUE(updater->isDone());
            root->removeUpdateCallback(updater);

            const osg::StateSet& state = *root->getStateSet();
            EXPECT_EQ(state.getTextureAttributeList().size(), 2u);
            EXPECT_EQ(state.getTextureAttribute(0, osg::StateAttribute::TEXTURE), diffuse);
            EXPECT_EQ(state.getTextureAttribute(1, osg::StateAttribute::TEXTURE), environment);
            EXPECT_EQ(state.getTextureAttribute(1, SceneUtil::TextureType::AttributeType), environmentType);
            EXPECT_EQ(program(), original);
        }
    }

} // namespace
