#include <apps/openmw/mwrender/gpuscenekeys.hpp>
#include <apps/openmw/mwrender/gpuscenematerial.hpp>

#include <components/sceneutil/morphgeometry.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/testing/graphics.hpp>
#include <components/testing/util.hpp>

#include <gtest/gtest.h>

#include <osg/Depth>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/ImageStream>
#include <osg/LOD>
#include <osg/Sequence>
#include <osg/Switch>
#include <osg/Texture2D>
#include <osg/Uniform>
#include <osg/observer_ptr>
#include <osgParticle/ParticleSystem>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <tuple>

namespace
{
    using MWRender::samplerKey;
    using MWRender::storage;
    using MWRender::StorageKey;

    struct TextureCase
    {
        const char* mName;
        void (*mEdit)(osg::Texture2D&);
    };

    osg::ref_ptr<osg::Texture2D> makeTexture(osg::Image* image)
    {
        const osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
        texture->setUseHardwareMipMapGeneration(false);
        return texture;
    }

    class NullSubload : public osg::Texture2D::SubloadCallback
    {
    public:
        void load(const osg::Texture2D&, osg::State&) const override {}
        void subload(const osg::Texture2D&, osg::State&) const override {}
    };

    TEST(GpuSceneKeysTest, MergesSurfaceBins)
    {
        for (const auto& [parentMode, childMode, nested, childWins] :
            { std::tuple{ osg::StateSet::USE_RENDERBIN_DETAILS, osg::StateSet::USE_RENDERBIN_DETAILS, true, false },
                std::tuple{ osg::StateSet::USE_RENDERBIN_DETAILS, osg::StateSet::USE_RENDERBIN_DETAILS, false, true },
                std::tuple{
                    osg::StateSet::OVERRIDE_RENDERBIN_DETAILS, osg::StateSet::USE_RENDERBIN_DETAILS, false, false },
                std::tuple{ osg::StateSet::OVERRIDE_RENDERBIN_DETAILS, osg::StateSet::PROTECTED_RENDERBIN_DETAILS,
                    false, true } })
        {
            SCOPED_TRACE(::testing::PrintToString(std::tuple{ parentMode, childMode, nested }));
            const osg::ref_ptr<osg::StateSet> parent = new osg::StateSet;
            parent->setRenderingHint(osg::StateSet::OPAQUE_BIN);
            parent->setRenderBinDetails(-10, "RenderBin", parentMode);
            parent->setMode(GL_DEPTH_TEST, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
            const osg::ref_ptr<osg::StateSet> child = new osg::StateSet;
            child->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
            child->setRenderBinDetails(20, "DepthSortedBin", childMode);
            child->setNestRenderBins(nested);
            child->setMode(GL_DEPTH_TEST, osg::StateAttribute::ON);
            const osg::StateSet* path[] = { parent.get(), child.get() };
            const osg::ref_ptr<osg::StateSet> merged = MWRender::mergeSurfaceState(path);
            const osg::StateSet& expected = childWins ? *child : *parent;
            EXPECT_EQ(merged->getRenderingHint(), expected.getRenderingHint());
            EXPECT_EQ(merged->getBinNumber(), expected.getBinNumber());
            EXPECT_EQ(merged->getBinName(), expected.getBinName());
            EXPECT_EQ(merged->getRenderBinMode(), expected.getRenderBinMode());
            EXPECT_EQ(merged->getNestRenderBins(), expected.getNestRenderBins());
            EXPECT_EQ(merged->getMode(GL_DEPTH_TEST), osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        }
    }

    class MaterialRecipeTest : public testing::Test
    {
    protected:
        Shader::ShaderManager mShaders;
        osg::ref_ptr<osg::Program> mProgram;

        void SetUp() override
        {
            const std::filesystem::path directory = TestingOpenMW::currentTestDirPath();
            std::filesystem::create_directories(directory / "lib");
            for (const char* name : { "material.vert", "material.frag" })
                std::ofstream(directory / "lib" / name) << "#version 120\nvoid main() {}\n";
            mShaders.setShaderPath(directory);
            mProgram = mShaders.getProgram("lib/material",
                { { "diffuseMap", "1" }, { "normalMap", "1" }, { "normalMapUV", "1" } }, nullptr, {},
                Shader::ProgramCapability::Instanced | Shader::ProgramCapability::ArrayMaterial
                    | Shader::ProgramCapability::UberMaterial);
            ASSERT_NE(mProgram, nullptr);
        }

        osg::ref_ptr<osg::Group> makeRoot()
        {
            osg::ref_ptr<osg::Group> root = new osg::Group;
            root->getOrCreateStateSet()->setAttributeAndModes(mProgram, osg::StateAttribute::ON);
            return root;
        }
    };

    TEST_F(MaterialRecipeTest, KeepsInheritedState)
    {
        const osg::ref_ptr<osg::Group> root = makeRoot();
        root->addChild(new osg::Geometry);
        const osg::ref_ptr<osg::StateSet> parent = new osg::StateSet;
        parent->setRenderBinDetails(42, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
        parent->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        const auto recipes = MWRender::collectMaterials(
            *root, mShaders, Shader::MaterialMode::Bindless, true, false, { parent.get() });
        ASSERT_EQ(recipes.size(), 1u);
        EXPECT_EQ(recipes[0].mState->getBinNumber(), 42);
        EXPECT_EQ(recipes[0].mState->getBinName(), "DepthClear");
        EXPECT_EQ(recipes[0].mState->getMode(GL_CULL_FACE), osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        EXPECT_FALSE(root->getStateSet()->useRenderBinDetails());
    }

    TEST_F(MaterialRecipeTest, KeepsFactoryDefaultsPrivate)
    {
        class Defaults : public SceneUtil::StateSetUpdater
        {
        public:
            explicit Defaults(osg::Program* program)
                : mProgram(program)
            {
            }
            void setDefaults(osg::StateSet* state) override
            {
                state->setAttributeAndModes(mProgram, osg::StateAttribute::ON);
                auto* depth = static_cast<osg::Depth*>(state->getAttribute(osg::StateAttribute::DEPTH));
                depth->setWriteMask(false);
            }

        private:
            osg::ref_ptr<osg::Program> mProgram;
        };
        const osg::ref_ptr<osg::Group> root = new osg::Group;
        const osg::ref_ptr<osg::Depth> depth = new osg::Depth;
        root->getOrCreateStateSet()->setAttribute(depth);
        root->setUpdateCallback(new Defaults(mProgram));
        root->addChild(new osg::Geometry);
        EXPECT_TRUE(MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless).empty());
        const auto recipes
            = MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless, false, false, {}, true);
        ASSERT_EQ(recipes.size(), 1u);
        const auto* prepared
            = static_cast<const osg::Depth*>(recipes[0].mState->getAttribute(osg::StateAttribute::DEPTH));
        ASSERT_NE(prepared, nullptr);
        EXPECT_FALSE(prepared->getWriteMask());
        EXPECT_TRUE(depth->getWriteMask());
        EXPECT_EQ(root->getStateSet()->getAttribute(osg::StateAttribute::PROGRAM), nullptr);
    }

    TEST_F(MaterialRecipeTest, ReadsFactoryCullDefaults)
    {
        class Defaults : public SceneUtil::StateSetUpdater
        {
        public:
            explicit Defaults(osg::Program* program)
                : mProgram(program)
            {
            }
            void setDefaults(osg::StateSet* state) override
            {
                state->setAttributeAndModes(mProgram, osg::StateAttribute::ON);
                state->setRenderBinDetails(10, "DepthSortedBin");
                state->setAttribute(new osg::Depth(osg::Depth::LEQUAL, 0.0, 1.0, false));
            }

        private:
            osg::ref_ptr<osg::Program> mProgram;
        };
        const osg::ref_ptr<osg::Group> root = new osg::Group;
        root->setCullCallback(new Defaults(mProgram));
        root->addChild(new osg::Geometry);
        const auto recipes
            = MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless, false, false, {}, true);
        ASSERT_EQ(recipes.size(), 1u);
        EXPECT_EQ(recipes[0].mState->getBinName(), "DepthSortedBin");
        const auto* depth = static_cast<const osg::Depth*>(recipes[0].mState->getAttribute(osg::StateAttribute::DEPTH));
        ASSERT_NE(depth, nullptr);
        EXPECT_FALSE(depth->getWriteMask());
        EXPECT_EQ(root->getStateSet(), nullptr);
    }

    TEST_F(MaterialRecipeTest, CollectsInactiveDrawables)
    {
        const osg::ref_ptr<osg::Group> root = makeRoot();
        const osg::ref_ptr<osg::Switch> switched = new osg::Switch;
        switched->addChild(new osg::Geometry, false);
        const osg::ref_ptr<osg::LOD> lod = new osg::LOD;
        lod->addChild(new osg::Geometry, 0.f, 10.f);
        lod->addChild(new osg::Geometry, 10.f, 20.f);
        const osg::ref_ptr<osg::Sequence> sequence = new osg::Sequence;
        sequence->addChild(new osg::Geometry);
        sequence->addChild(new osg::Geometry);
        sequence->setNodeMask(0);
        root->addChild(switched);
        root->addChild(lod);
        root->addChild(sequence);
        root->addChild(new osgParticle::ParticleSystem);

        const auto recipes = MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless, true, true);
        ASSERT_EQ(recipes.size(), 6u);
        for (const MWRender::MaterialRecipe& recipe : recipes)
        {
            EXPECT_NE(recipe.mProgram, nullptr);
            EXPECT_TRUE(recipe.mActor);
            EXPECT_TRUE(recipe.mGrass);
        }
    }

    TEST_F(MaterialRecipeTest, PreservesParticleDepth)
    {
        const osg::ref_ptr<osg::Group> root = makeRoot();
        root->getStateSet()->setAttribute(new osg::Depth(osg::Depth::GREATER, 0.25, 0.75, true),
            osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        const osg::ref_ptr<osgParticle::ParticleSystem> particles = new osgParticle::ParticleSystem;
        particles->getOrCreateStateSet()->setAttribute(new osg::Depth(osg::Depth::LESS, 0.0, 1.0, true));
        root->addChild(particles);
        auto recipes = MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless);
        ASSERT_EQ(recipes.size(), 1u);
        const auto* depth
            = dynamic_cast<const osg::Depth*>(recipes[0].mState->getAttribute(osg::StateAttribute::DEPTH));
        ASSERT_NE(depth, nullptr);
        EXPECT_EQ(depth->getFunction(), osg::Depth::GREATER);
        EXPECT_EQ(depth->getZNear(), 0.25);
        EXPECT_EQ(depth->getZFar(), 0.75);
        EXPECT_FALSE(depth->getWriteMask());
        EXPECT_EQ(recipes[0].mState->getRenderingHint(), osg::StateSet::TRANSPARENT_BIN);
        EXPECT_EQ(recipes[0].mState->getBinName(), "DepthSortedBin");
        EXPECT_EQ(MWRender::particleDepthState({ root->getStateSet(), particles->getStateSet() }, recipes[0].mState),
            nullptr);

        root->getStateSet()->setRenderBinDetails(42, "TraversalOrderBin");
        recipes = MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless);
        ASSERT_EQ(recipes.size(), 1u);
        EXPECT_EQ(recipes[0].mState->getBinNumber(), 42);
        EXPECT_EQ(recipes[0].mState->getBinName(), "TraversalOrderBin");
    }

    TEST_F(MaterialRecipeTest, UsesSourceCoordinates)
    {
        const osg::ref_ptr<osg::Group> root = makeRoot();
        const osg::ref_ptr<osg::Geometry> shared
            = osg::createTexturedQuadGeometry(osg::Vec3(), osg::Vec3(1, 0, 0), osg::Vec3(0, 1, 0));
        const osg::ref_ptr<osg::Geometry> own = static_cast<osg::Geometry*>(shared->clone(osg::CopyOp::DEEP_COPY_ALL));
        shared->setTexCoordArray(1, new osg::Vec2Array(*static_cast<osg::Vec2Array*>(shared->getTexCoordArray(0))));
        const osg::ref_ptr<osg::Vec2Array> separate
            = new osg::Vec2Array(*static_cast<osg::Vec2Array*>(own->getTexCoordArray(0)));
        (*separate)[0].x() = 0.5f;
        own->setTexCoordArray(1, separate);
        const osg::ref_ptr<SceneUtil::RigGeometry> rig = new SceneUtil::RigGeometry;
        rig->setSourceGeometry(shared);
        const osg::ref_ptr<SceneUtil::MorphGeometry> morph = new SceneUtil::MorphGeometry;
        morph->setSourceGeometry(own);
        root->addChild(rig);
        root->addChild(morph);

        const auto recipes = MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless);
        ASSERT_EQ(recipes.size(), 2u);
        EXPECT_EQ(
            recipes[0].mProgram, mShaders.getInstancedProgram(*mProgram, Shader::MaterialMode::Bindless, false, true));
        EXPECT_EQ(
            recipes[1].mProgram, mShaders.getInstancedProgram(*mProgram, Shader::MaterialMode::Bindless, false, false));
        EXPECT_NE(recipes[0].mProgram, recipes[1].mProgram);
    }

    TEST_F(MaterialRecipeTest, ReleasesMaterialImages)
    {
        osg::ref_ptr<osg::Group> root = makeRoot();
        root->addChild(new osg::Geometry);
        osg::ref_ptr<osg::Image> image = TestingOpenMW::makeImage(4, 4);
        const osg::observer_ptr<osg::Image> watched = image.get();
        root->getStateSet()->setTextureAttributeAndModes(0, new osg::Texture2D(image), osg::StateAttribute::ON);
        root->getStateSet()->setUserData(image);
        root->getStateSet()->addUniform(new osg::Uniform("diffuseMap", 0));
        const auto recipes = MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless);
        ASSERT_EQ(recipes.size(), 1u);
        EXPECT_TRUE(recipes[0].mState->getTextureAttributeList().empty());
        EXPECT_TRUE(recipes[0].mState->getUniformList().empty());
        EXPECT_EQ(recipes[0].mState->getUserDataContainer(), nullptr);
        image = nullptr;
        root = nullptr;
        EXPECT_FALSE(watched.valid());
    }

    TEST_F(MaterialRecipeTest, SkipsUnsupportedPrograms)
    {
        const osg::ref_ptr<osg::Group> root = makeRoot();
        root->addChild(new osg::Geometry);
        root->getStateSet()->setAttributeAndModes(new osg::Program, osg::StateAttribute::ON);
        EXPECT_TRUE(MWRender::collectMaterials(*root, mShaders, Shader::MaterialMode::Bindless).empty());
    }

    TEST(GpuSceneKeysTest, RejectsUnsupportedStorage)
    {
        const TextureCase cases[] = {
            { "no image data", [](osg::Texture2D& t) { t.setImage(nullptr); } },
            { "dynamic image", [](osg::Texture2D& t) { t.getImage()->setDataVariance(osg::Object::DYNAMIC); } },
            { "dynamic texture", [](osg::Texture2D& t) { t.setDataVariance(osg::Object::DYNAMIC); } },
            { "texture border", [](osg::Texture2D& t) { t.setBorderWidth(1); } },
            { "subload callback", [](osg::Texture2D& t) { t.setSubloadCallback(new NullSubload); } },
            { "image stream",
                [](osg::Texture2D& t) {
                    const osg::ref_ptr<osg::ImageStream> stream = new osg::ImageStream;
                    stream->allocateImage(4, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE);
                    t.setImage(stream);
                } },
            { "reinterpret",
                [](osg::Texture2D& t) {
                    t.setImage(TestingOpenMW::makeImage(8, 8, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT));
                    t.getImage()->setInternalTextureFormat(0x84EE);
                } },
        };
        for (const auto& [reason, edit] : cases)
        {
            SCOPED_TRACE(reason);
            const auto texture = makeTexture(TestingOpenMW::makeImage(4, 4));
            StorageKey key;
            ASSERT_TRUE(storage(*texture, key));
            edit(*texture);
            const char* actual = nullptr;
            EXPECT_FALSE(storage(*texture, key, &actual));
            EXPECT_STREQ(actual, reason);
        }
    }

    TEST(GpuSceneKeysTest, SizesMipStorage)
    {
        for (const auto& [levels, generated, expectedLevels, bytes] : { std::tuple{ 1u, false, 1u, 256u },
                 { 2u, false, 2u, 320u }, { 4u, false, 4u, 340u }, { 1u, true, 4u, 340u } })
        {
            SCOPED_TRACE(::testing::PrintToString(std::tuple{ levels, generated }));
            const auto texture = makeTexture(TestingOpenMW::makeImage(8, 8, GL_RGBA, levels));
            texture->setUseHardwareMipMapGeneration(generated);
            StorageKey key;
            ASSERT_TRUE(storage(*texture, key));
            EXPECT_EQ(key.mWidth, 8);
            EXPECT_EQ(key.mHeight, 8);
            EXPECT_EQ(key.mInternal, GL_RGBA8);
            EXPECT_EQ(key.mImageInternal, GL_RGBA);
            EXPECT_EQ(key.mFormat, GL_RGBA);
            EXPECT_EQ(key.mType, GL_UNSIGNED_BYTE);
            EXPECT_EQ(key.mPacking, 1u);
            EXPECT_EQ(key.mGenerated, generated);
            EXPECT_EQ(key.mLevels, expectedLevels);
            EXPECT_EQ(key.mBytes, bytes);
        }
    }

    TEST(GpuSceneKeysTest, ConvertsStorageFormats)
    {
        for (const auto& [format, internal, upload, levels, bytes] : { std::tuple{ GL_ALPHA, GL_R8, GL_RED, 1u, 64u },
                 { GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,
                     1u, 32u },
                 { GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT,
                     4u, 56u } })
        {
            SCOPED_TRACE(::testing::PrintToString(std::tuple{ format, levels }));
            StorageKey key;
            ASSERT_TRUE(storage(*makeTexture(TestingOpenMW::makeImage(8, 8, format, levels)), key));
            EXPECT_EQ(key.mInternal, internal);
            EXPECT_EQ(key.mImageInternal, format);
            EXPECT_EQ(key.mFormat, upload);
            EXPECT_EQ(key.mBytes, bytes);
            if (format == GL_ALPHA)
            {
                EXPECT_EQ(key.mSwizzle, (std::array<int, 4>{ GL_ONE, GL_ONE, GL_ONE, GL_RED }));
            }
        }
    }

    TEST(GpuSceneKeysTest, KeepsBc7Storage)
    {
        constexpr std::array formats{ GL_COMPRESSED_RGBA_BPTC_UNORM, GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM };
        for (const unsigned int format : formats)
        {
            if (osg::Image::computeImageSizeInBytes(4, 4, 1, format, GL_UNSIGNED_BYTE, 1) != 16)
                GTEST_SKIP() << "OpenSceneGraph lacks BC7 compression";
            for (const unsigned int levels : { 1u, 2u })
            {
                SCOPED_TRACE(::testing::PrintToString(std::tuple{ format, levels }));
                osg::ref_ptr<osg::Image> image = new osg::Image;
                image->setImage(4, 4, 1, format, format, GL_UNSIGNED_BYTE, new unsigned char[16 * levels]{},
                    osg::Image::USE_NEW_DELETE);
                if (levels == 2)
                    image->setMipmapLevels({ 16 });
                const auto texture = makeTexture(image);
                texture->setUseHardwareMipMapGeneration(true);
                StorageKey key;
                ASSERT_TRUE(storage(*texture, key));
                EXPECT_EQ(key.mInternal, format);
                EXPECT_EQ(key.mImageInternal, format);
                EXPECT_EQ(key.mFormat, format);
                EXPECT_FALSE(key.mGenerated);
                EXPECT_EQ(key.mLevels, levels);
                EXPECT_EQ(key.mBytes, 16u * levels);
            }
        }
    }

    TEST(GpuSceneKeysTest, SeparatesStorage)
    {
        const TextureCase cases[] = {
            { "width", [](osg::Texture2D& t) { t.setImage(TestingOpenMW::makeImage(8, 4)); } },
            { "height", [](osg::Texture2D& t) { t.setImage(TestingOpenMW::makeImage(4, 8)); } },
            { "format", [](osg::Texture2D& t) { t.setImage(TestingOpenMW::makeImage(4, 4, GL_RGB)); } },
            { "mipmaps", [](osg::Texture2D& t) { t.setImage(TestingOpenMW::makeImage(4, 4, GL_RGBA, 2)); } },
            { "packing", [](osg::Texture2D& t) { t.getImage()->setPacking(4); } },
            { "resize", [](osg::Texture2D& t) { t.setResizeNonPowerOfTwoHint(false); } },
            { "swizzle", [](osg::Texture2D& t) { t.setSwizzle(osg::Vec4i(GL_RED, GL_RED, GL_RED, GL_ALPHA)); } },
        };
        StorageKey base;
        ASSERT_TRUE(storage(*makeTexture(TestingOpenMW::makeImage(4, 4)), base));
        for (const auto& [name, edit] : cases)
        {
            SCOPED_TRACE(name);
            const auto texture = makeTexture(TestingOpenMW::makeImage(4, 4));
            StorageKey key;
            ASSERT_TRUE(storage(*texture, key));
            EXPECT_FALSE(base < key);
            EXPECT_FALSE(key < base);
            edit(*texture);
            ASSERT_TRUE(storage(*texture, key));
            EXPECT_NE(base < key, key < base);
        }
    }

    TEST(GpuSceneKeysTest, SeparatesSamplers)
    {
        const TextureCase cases[] = {
            { "wrap s", [](osg::Texture2D& t) { t.setWrap(osg::Texture::WRAP_S, osg::Texture::REPEAT); } },
            { "wrap t", [](osg::Texture2D& t) { t.setWrap(osg::Texture::WRAP_T, osg::Texture::REPEAT); } },
            { "wrap r", [](osg::Texture2D& t) { t.setWrap(osg::Texture::WRAP_R, osg::Texture::REPEAT); } },
            { "minification", [](osg::Texture2D& t) { t.setFilter(osg::Texture::MIN_FILTER, osg::Texture::NEAREST); } },
            { "magnification",
                [](osg::Texture2D& t) { t.setFilter(osg::Texture::MAG_FILTER, osg::Texture::NEAREST); } },
            { "anisotropy", [](osg::Texture2D& t) { t.setMaxAnisotropy(8.f); } },
            { "min lod", [](osg::Texture2D& t) { t.setMinLOD(1.f); } },
            { "max lod", [](osg::Texture2D& t) { t.setMaxLOD(4.f); } },
            { "lod bias", [](osg::Texture2D& t) { t.setLODBias(0.5f); } },
            { "border", [](osg::Texture2D& t) { t.setBorderColor(osg::Vec4d(1, 0, 0, 1)); } },
            { "comparison", [](osg::Texture2D& t) { t.setShadowComparison(true); } },
            { "compare function", [](osg::Texture2D& t) { t.setShadowCompareFunc(osg::Texture::GEQUAL); } },
            { "compare mode", [](osg::Texture2D& t) { t.setShadowTextureMode(osg::Texture::INTENSITY); } },
        };
        const osg::ref_ptr<osg::Texture2D> plain = new osg::Texture2D;
        const auto base = samplerKey(*plain);
        for (const auto& [name, edit] : cases)
        {
            SCOPED_TRACE(name);
            const osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
            EXPECT_EQ(base, samplerKey(*texture));
            edit(*texture);
            const auto key = samplerKey(*texture);
            EXPECT_NE(base, key);
            EXPECT_NE(base < key, key < base);
        }
    }
}
