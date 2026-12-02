#include "gpuscenevkfixture.hpp"

#include <apps/components_tests/shader/shadertemplates.hpp>
#include <apps/openmw/mwrender/clockwork/device/renderer.hpp>
#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>

#include <components/sceneutil/riggeometryosgaextension.hpp>
#include <components/sceneutil/attach.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/resource/scenemanager.hpp>
#include <components/vfs/manager.hpp>
#include <osgUtil/UpdateVisitor>
#include <components/shader/shadermanager.hpp>
#include <components/settings/classic.hpp>
#include <components/terrain/terraindrawable.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/buffers.hpp>
#include <components/vulkan/commands.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <SDL.h>

#include <osg/FrameStamp>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/PolygonOffset>
#include <osg/Program>
#include <osg/Stats>
#include <osg/Texture2D>
#include <osg/Stencil>
#include <osgAnimation/Bone>
#include <osgAnimation/RigGeometry>
#include <osgAnimation/Skeleton>
#include <osgAnimation/VertexInfluence>
#include <osgUtil/SceneView>
#include <osgViewer/Viewer>

namespace MWRender::Clockwork
{
    // Inspect the real target, after its queue and device have finished.
    struct FrameDriverTestAccess
    {
        static const ViewTarget* target(FrameDriver& driver, const osg::Texture* texture)
        {
            driver.quiesce();
            driver.mRenderer.ring().waitAll();
            return driver.mViewTargets->find(texture);
        }

        static void queueGui(FrameDriver& driver, FramePacket packet,
            std::span<const MyGUIPlatform::GuiBatch> batches)
        {
            driver.quiesce();
            driver.mGui->collect(batches, packet.mGui);
            {
                const std::lock_guard lock(driver.mMutex);
                driver.mPackets.push_back(std::move(packet));
            }
            driver.mQueued.notify_one();
            driver.quiesce();
            driver.mRenderer.ring().waitAll();
            driver.checkPreparation();
        }
    };
}

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    class MWRenderFrameDriver : public MWRenderGpuSceneVk
    {
    protected:
        void SetUp() override
        {
            MWRenderGpuSceneVk::SetUp();
            if (HasFatalFailure() || IsSkipped())
                return;
            const char* window = std::getenv("OPENMW_TEST_FRAME_WINDOW");
            if (window != nullptr && std::string_view(window) == "1")
            {
                SDL_SetMainReady();
                mVideo = SDL_InitSubSystem(SDL_INIT_VIDEO) == 0;
                ASSERT_TRUE(mVideo) << SDL_GetError();
                mWindow = SDL_CreateWindow(
                    "Frame error test", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 64, 64, SDL_WINDOW_VULKAN);
                ASSERT_NE(mWindow, nullptr) << SDL_GetError();
            }
            else if (!Vulkan::hasInstanceExtension(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME))
                GTEST_SKIP() << "Headless surface unavailable";
            Clockwork::RendererOptions options;
            options.mWindow = mWindow;
            options.mWidth = 64;
            options.mHeight = 64;
            options.mEntry = Settings::RendererEntry::Vulkan12;
            options.mValidation.mCore = true;
            options.mValidation.mSync = true;
            options.mCachePath = std::filesystem::temp_directory_path() / "frame-error-cache";
            mRenderer = Clockwork::Renderer::create(options);
            ASSERT_NE(mRenderer, nullptr);
            mScene = std::make_unique<Scene>(shared(), Shader::SpirvTarget::Vulkan12);
            mScene->mScene->detachDevice();
            mScene->mScene->attachDevice(mRenderer->sceneDevice());
            mRenderer->setScene(mScene->mScene.get(), &mScene->mShaders);
            mViewer.setThreadingModel(osgViewer::Viewer::SingleThreaded);
            mViewer.setSceneData(mScene->mScene->getNode());
            mViewer.getCamera()->setViewport(0, 0, 64, 64);
            mViewer.getCamera()->setProjectionMatrixAsOrtho(-100., 100., -100., 100., -100., 100.);
            mViewer.getCamera()->setViewMatrix(osg::Matrixd::identity());
            mScene->mScene->setPrepassCamera(mViewer.getCamera());
            ASSERT_NO_THROW(frame(Clockwork::FrameKind::Loading));
            ASSERT_NO_THROW(driver().checkPreparation());
            mRenderer->ring().waitAll();
            ASSERT_GT(mRenderer->ring().submitted(), 0u);
        }

        void TearDown() override
        {
            if (mRenderer != nullptr)
            {
                EXPECT_NO_THROW(mRenderer->stop(false));
                EXPECT_NO_THROW(mRenderer->ring().waitAll());
                EXPECT_EQ(vuidMessages(mRenderer->device().instance()), 0u);
                EXPECT_EQ(syncHazards(mRenderer->device().instance()), 0u);
                mScene.reset();
                mRenderer.reset();
            }
            if (mWindow != nullptr)
                SDL_DestroyWindow(mWindow);
            if (mVideo)
                SDL_QuitSubSystem(SDL_INIT_VIDEO);
            MWRenderGpuSceneVk::TearDown();
        }

        Clockwork::FrameDriver& driver() { return *mRenderer->sceneDevice().mDriver; }

        void frame(Clockwork::FrameKind kind)
        {
            if (mWindow != nullptr)
                SDL_PumpEvents();
            mViewer.getFrameStamp()->setFrameNumber(++mFrame);
            mViewer.getFrameStamp()->setSimulationTime(mFrame * 0.01);
            driver().frame(mViewer, kind);
            driver().quiesce();
        }

        std::vector<std::byte> readCopy(const osg::Texture* texture)
        {
            const Clockwork::ViewTarget* target = Clockwork::FrameDriverTestAccess::target(driver(), texture);
            if (target == nullptr)
                return {};
            const Vulkan::ImageHandle& image = target->mColour;
            Vulkan::Device& device = mRenderer->device();
            Vulkan::FrameRing& ring = mRenderer->ring();
            const VkDeviceSize bytes = VkDeviceSize{ image.mWidth } * image.mHeight * 4;
            Vulkan::BufferHandle buffer;
            Vulkan::requireBuffer(device,
                { .mBytes = bytes, .mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .mHost = Vulkan::HostAccess::Random },
                "frame copy regression readback", buffer);
            ring.begin(0);
            const auto barrier = [&](VkImageLayout from, VkImageLayout to) {
                // This renderer has its own device and command dispatch. The
                // shared scene fixture can use a different Vulkan API entry.
                device.commands().barrier(ring.commands(), Vulkan::imageBarrier(image.mImage,
                    { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }, from, to,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
            };
            barrier(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy2 region{};
            region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.imageExtent = { image.mWidth, image.mHeight, 1 };
            VkCopyImageToBufferInfo2 copy{};
            copy.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2;
            copy.srcImage = image.mImage;
            copy.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            copy.dstBuffer = buffer.mBuffer;
            copy.regionCount = 1;
            copy.pRegions = &region;
            device.commands().copyImageToBuffer(ring.commands(), &copy);
            barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            ring.submit({}, {});
            ring.waitAll();
            Vulkan::check(vmaInvalidateAllocation(device.allocator(), buffer.mMemory, 0, bytes),
                "vmaInvalidateAllocation");
            std::vector<std::byte> result(static_cast<std::size_t>(bytes));
            std::memcpy(result.data(), buffer.mMapped, result.size());
            Vulkan::destroyBuffer(device.allocator(), buffer);
            // Assertions below use RGBA irrespective of the surface's channel order.
            if (image.mFormat == VK_FORMAT_B8G8R8A8_UNORM || image.mFormat == VK_FORMAT_B8G8R8A8_SRGB)
                for (std::size_t offset = 0; offset < result.size(); offset += 4)
                    std::swap(result[offset], result[offset + 2]);
            return result;
        }

        static std::array<int, 4> pixel(const std::vector<std::byte>& pixels, std::size_t x, std::size_t y)
        {
            const std::size_t at = (y * 64 + x) * 4;
            if (pixels.size() < at + 4)
                return {};
            return { std::to_integer<int>(pixels[at]), std::to_integer<int>(pixels[at + 1]),
                std::to_integer<int>(pixels[at + 2]), std::to_integer<int>(pixels[at + 3]) };
        }

        static std::array<int, 4> centre(const std::vector<std::byte>& pixels)
        {
            return pixel(pixels, 32, 32);
        }

        void recordError(std::function<void()> error)
        {
            const auto submitted = mRenderer->ring().submitted();
            // Retired work runs inside the record thread's exception handler.
            mRenderer->ring().retire(
                [this, error = std::move(error)] {
                    if (std::exchange(mInjected, true))
                        return;
                    mRecordThread = std::this_thread::get_id();
                    error();
                },
                submitted);
            frame(Clockwork::FrameKind::Game);
            ASSERT_TRUE(mInjected);
            EXPECT_NE(mRecordThread, std::this_thread::get_id());
            EXPECT_EQ(mRenderer->ring().submitted(), submitted);
        }

        void verifyFirstVisibleMaterial(bool dropFirstGame)
        {
            const auto misses = Clockwork::CompileScope::misses();
            const auto revision = mScene->mScene->materialRevision();
            auto program = makeColdProgram(*mScene);
            auto surface = makeColdSurface(*program, -0.8f, 1.f);
            const std::array points{ osg::Vec3(-0.8f, -0.8f, 0.f), osg::Vec3(0.8f, -0.8f, 0.f),
                osg::Vec3(0.8f, 0.8f, 0.f), osg::Vec3(-0.8f, 0.8f, 0.f) };
            surface.mGeometry->setVertexArray(new osg::Vec3Array(points.begin(), points.end()));
            auto* material = dynamic_cast<SceneUtil::Material*>(
                surface.mGeometry->getOrCreateStateSet()->getAttribute(osg::StateAttribute::MATERIAL));
            ASSERT_NE(material, nullptr);
            material->setEmission(osg::Vec4f(0.5f, 0.25f, 0.1f, 1.f));
            material->setStateSet(surface.mGeometry->getOrCreateStateSet());
            auto chunk = makeSurfaceChunk(*mScene, surface);
            ASSERT_NE(chunk.mNode, nullptr);
            ASSERT_GT(mScene->mScene->materialRevision(), revision);
            osg::ref_ptr<osg::Group> hidden = new osg::Group;
            hidden->addChild(chunk.mNode);
            hidden->setNodeMask(0u);
            mScene->mScene->getNode()->addChild(hidden);
            mViewer.getCamera()->setProjectionMatrixAsOrtho(-1., 1., -1., 1., -100., 100.);
            mViewer.getCamera()->setClearColor(osg::Vec4(0.f, 0.f, 0.f, 1.f));

            // Registration happened during a load, but neither non-game frame
            // sees the hidden object. They cannot certify its colour/depth keys.
            ASSERT_NO_THROW(frame(Clockwork::FrameKind::Loading));
            ASSERT_NO_THROW(frame(Clockwork::FrameKind::Discover));
            hidden->setNodeMask(~0u);
            if (dropFirstGame)
            {
                // Fail the real acquire path after refresh, before any draw work.
                // The next frame must recover the surface and still build this
                // revision before its first visible pixels.
                bool dropped = false;
                mRenderer->ring().retire([&] {
                    dropped = mRenderer->swapchain().noteResult(
                        VK_ERROR_SURFACE_LOST_KHR, Diagnostics::DriverCall::Acquire);
                }, mRenderer->ring().submitted());
                ASSERT_NO_THROW(frame(Clockwork::FrameKind::Game));
                ASSERT_TRUE(dropped);
                ASSERT_EQ(mRenderer->swapchain().state(), Vulkan::SwapchainState::Lost);
            }
            osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
            ASSERT_TRUE(driver().copyFrameToTexture(texture, mFrame + 1, true));
            bool checkedScope = false;
            bool compilesAllowed = false;
            mRenderer->ring().retire([&] {
                checkedScope = true;
                compilesAllowed = Clockwork::CompileScope::allowed();
            }, mRenderer->ring().submitted());
            ASSERT_NO_THROW(frame(Clockwork::FrameKind::Game));
            EXPECT_TRUE(checkedScope);
            EXPECT_TRUE(compilesAllowed);
            EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
            const auto pixels = readCopy(texture);
            ASSERT_EQ(pixels.size(), 64u * 64u * 4u);
            const auto colour = centre(pixels);
            EXPECT_GT(colour[0], 10);
            EXPECT_GT(colour[0], colour[2]);
            const auto builds = mScene->mScene->pipelines()->progress().mQueued;
            checkedScope = false;
            compilesAllowed = true;
            mRenderer->ring().retire([&] {
                checkedScope = true;
                compilesAllowed = Clockwork::CompileScope::allowed();
            }, mRenderer->ring().submitted());
            ASSERT_NO_THROW(frame(Clockwork::FrameKind::Game));
            EXPECT_TRUE(checkedScope);
            EXPECT_FALSE(compilesAllowed);
            EXPECT_EQ(mScene->mScene->pipelines()->progress().mQueued, builds);
            EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        }

        void verifyPagedReplacementAcrossLoading(bool keepCachedNode)
        {
            auto program = makeColdProgram(*mScene);
            auto surface = makeColdSurface(*program, -0.8f, 1.f);
            const std::array points{ osg::Vec3(-0.8f, -0.8f, 0.f), osg::Vec3(0.8f, -0.8f, 0.f),
                osg::Vec3(0.8f, 0.8f, 0.f), osg::Vec3(-0.8f, 0.8f, 0.f) };
            surface.mGeometry->setVertexArray(new osg::Vec3Array(points.begin(), points.end()));
            auto* material = dynamic_cast<SceneUtil::Material*>(
                surface.mGeometry->getOrCreateStateSet()->getAttribute(osg::StateAttribute::MATERIAL));
            ASSERT_NE(material, nullptr);
            material->setEmission(osg::Vec4f(0.5f, 0.25f, 0.1f, 1.f));
            material->setStateSet(surface.mGeometry->getOrCreateStateSet());
            const auto makePaged = [&]() -> osg::ref_ptr<osg::Node> {
                auto source = mScene->mScene->extract(*surface.mRoot, ~0u, false);
                if (source == nullptr)
                    return nullptr;
                std::vector<GpuSceneVkFixture::SceneInstance> instances;
                mScene->mScene->appendInstances(
                    *source, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
                return mScene->mScene->createChunk(
                    std::move(instances), surface.mGeometry->getBound(), false, GpuProducer::Paged);
            };
            auto* root = mScene->mScene->getNode();
            auto old = makePaged();
            ASSERT_NE(old, nullptr);
            const auto* oldChunk = dynamic_cast<GpuChunkNode*>(old.get());
            ASSERT_NE(oldChunk, nullptr);
            const ChunkFades::Key oldKey{ oldChunk->getSlot(), oldChunk->getGeneration() };
            root->addChild(old);
            mViewer.getCamera()->setProjectionMatrixAsOrtho(-1., 1., -1., 1., -100., 100.);
            mViewer.getCamera()->setClearColor(osg::Vec4(0.f, 0.f, 0.f, 1.f));
            bool checkRetention = false;
            const auto drawWorld = [&]() {
                mViewer.getFrameStamp()->setReferenceTime(mFrame * 0.05);
                // Match the host's world update before the native cull/record.
                GpuSceneVkFixture::update(*mScene->mScene, mFrame + 1);
                if (checkRetention)
                {
                    EXPECT_EQ(GpuSceneVkFixture::chunks(*mScene->mScene)[oldKey.first].mGeneration, oldKey.second);
                }
                osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
                EXPECT_TRUE(driver().copyFrameToTexture(texture, mFrame + 1, true));
                frame(Clockwork::FrameKind::Game);
                return readCopy(texture);
            };
            // SetUp has already rendered an empty view. Let this initial paged
            // arrival finish fading before testing its later replacement.
            for (unsigned int i = 0; i < 8; ++i)
                drawWorld();
            const auto original = drawWorld();
            ASSERT_EQ(original.size(), 64u * 64u * 4u);
            ASSERT_GT(centre(original)[0], 10);
            const auto expectCoverage = [&](const std::vector<std::byte>& pixels) {
                ASSERT_EQ(pixels.size(), original.size());
                unsigned int changed = 0;
                for (std::size_t y = 12; y < 52; ++y)
                    for (std::size_t x = 12; x < 52; ++x)
                        changed += pixel(pixels, x, y) != pixel(original, x, y);
                EXPECT_EQ(changed, 0u) << "interior pixels lost during scenery replacement, frame " << mFrame;
            };

            osg::ref_ptr<osg::Node> cached = keepCachedNode ? old : nullptr;
            ASSERT_TRUE(root->removeChild(old));
            old = nullptr;
            auto replacement = makePaged();
            ASSERT_NE(replacement, nullptr);
            root->addChild(replacement);
            const auto mask = root->getNodeMask();
            root->setNodeMask(0u);
            // Loading renders only the GUI, advances frame numbers, and retires
            // prior frame captures. It does not advance the world's update.
            for (unsigned int i = 0; i < Vulkan::sFramesInFlight + 3; ++i)
                ASSERT_NO_THROW(frame(Clockwork::FrameKind::Loading));
            mRenderer->ring().waitAll();
            root->setNodeMask(mask);
            checkRetention = true;
            const auto resumed = drawWorld();
            checkRetention = false;
            // Both chunks depict the same scenery. Every interior pixel must
            // remain covered throughout their complementary crossfade.
            expectCoverage(resumed);
            EXPECT_TRUE(GpuSceneVkFixture::fades(*mScene->mScene).holds(oldKey));
            cached = nullptr;
            for (unsigned int i = 0; i < 12; ++i)
                ASSERT_NO_FATAL_FAILURE(expectCoverage(drawWorld()));
            mRenderer->ring().waitAll();
            GpuSceneVkFixture::update(*mScene->mScene, mFrame + 1);
            const auto& chunks = GpuSceneVkFixture::chunks(*mScene->mScene);
            EXPECT_NE(chunks[oldKey.first].mGeneration, oldKey.second);
            EXPECT_FALSE(GpuSceneVkFixture::fades(*mScene->mScene).holds(oldKey));
        }

        std::unique_ptr<Clockwork::Renderer> mRenderer;
        std::unique_ptr<Scene> mScene;
        osgViewer::Viewer mViewer;
        unsigned int mFrame = 0;
        bool mInjected = false;
        std::thread::id mRecordThread;
        SDL_Window* mWindow = nullptr;
        bool mVideo = false;
    };

    TEST_F(MWRenderFrameDriver, discovers_materials_introduced_after_initial_loading)
    {
        const auto misses = Clockwork::CompileScope::misses();
        auto program = makeColdProgram(*mScene);
        auto surface = makeColdSurface(*program, -0.8f, 1.f);
        const std::array points{ osg::Vec3(-0.8f, -0.8f, 0.f), osg::Vec3(0.8f, -0.8f, 0.f),
            osg::Vec3(0.8f, 0.8f, 0.f), osg::Vec3(-0.8f, 0.8f, 0.f) };
        surface.mGeometry->setVertexArray(new osg::Vec3Array(points.begin(), points.end()));
        auto* material = dynamic_cast<SceneUtil::Material*>(
            surface.mGeometry->getOrCreateStateSet()->getAttribute(osg::StateAttribute::MATERIAL));
        ASSERT_NE(material, nullptr);
        material->setEmission(osg::Vec4f(0.5f, 0.25f, 0.1f, 1.f));
        material->setStateSet(surface.mGeometry->getOrCreateStateSet());
        struct FirstCull final : osg::NodeCallback
        {
            std::function<void(osg::Group&)> mCreate;
            bool mCreated = false;
            void operator()(osg::Node* node, osg::NodeVisitor* visitor) override
            {
                if (!std::exchange(mCreated, true))
                    mCreate(*node->asGroup());
                traverse(node, visitor);
            }
        };
        osg::ref_ptr<osg::Group> holder = new osg::Group;
        // The chunk is born inside culling, but the empty holder must already
        // have visible bounds for OSG versions that cull invalid bounds early.
        ASSERT_TRUE(surface.mGeometry->getBound().valid());
        holder->setInitialBound(surface.mGeometry->getBound());
        ASSERT_EQ(holder->getNumChildren(), 0u);
        osg::ref_ptr<FirstCull> firstCull = new FirstCull;
        firstCull->mCreate = [&](osg::Group& group) {
            auto chunk = makeSurfaceChunk(*mScene, surface);
            ASSERT_NE(chunk.mNode, nullptr);
            group.addChild(chunk.mNode);
        };
        holder->setCullCallback(firstCull);
        mScene->mScene->getNode()->addChild(holder);
        mViewer.getCamera()->setProjectionMatrixAsOrtho(-1., 1., -1., 1., -100., 100.);
        mViewer.getCamera()->setClearColor(osg::Vec4(0.f, 0.f, 0.f, 1.f));
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        ASSERT_TRUE(driver().copyFrameToTexture(texture, mFrame + 1, true));
        ASSERT_NO_THROW(frame(Clockwork::FrameKind::Game));
        EXPECT_TRUE(firstCull->mCreated);
        holder->setCullCallback(nullptr);
        EXPECT_NO_THROW(driver().checkPreparation());
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        const auto pixels = readCopy(texture);
        ASSERT_EQ(pixels.size(), 64u * 64u * 4u);
        const auto colour = centre(pixels);
        EXPECT_GT(colour[0], 10);
        EXPECT_GT(colour[0], colour[2]);
        const auto builds = mScene->mScene->pipelines()->progress().mQueued;
        bool checkedScope = false;
        bool compilesAllowed = true;
        mRenderer->ring().retire([&] {
            checkedScope = true;
            compilesAllowed = Clockwork::CompileScope::allowed();
        }, mRenderer->ring().submitted());
        ASSERT_NO_THROW(frame(Clockwork::FrameKind::Game));
        EXPECT_TRUE(checkedScope);
        EXPECT_FALSE(compilesAllowed);
        EXPECT_EQ(mScene->mScene->pipelines()->progress().mQueued, builds);
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
    }

    TEST_F(MWRenderFrameDriver, prepares_hidden_materials_on_the_first_visible_game_frame)
    {
        verifyFirstVisibleMaterial(false);
    }

    TEST_F(MWRenderFrameDriver, prepares_materials_after_a_dropped_first_game_frame)
    {
        verifyFirstVisibleMaterial(true);
    }

    TEST_F(MWRenderFrameDriver, preserves_paged_scenery_across_loading_frames)
    {
        verifyPagedReplacementAcrossLoading(false);
    }

    TEST_F(MWRenderFrameDriver, preserves_cached_paged_scenery_across_loading_frames)
    {
        verifyPagedReplacementAcrossLoading(true);
    }

    TEST_F(MWRenderFrameDriver, renders_named_attached_skin_with_inherited_material)
    {
        VFS::Manager vfs;
        Resource::ResourceSystem resources(&vfs, 0, nullptr);
        auto& scenes = *resources.getSceneManager();
        scenes.setRetainRigState(true);
        auto program = makeColdProgram(*mScene);
        auto rig = makeRig(*program, false);
        rig->setName("Tri Chest");
        osg::ref_ptr<osg::Group> owner = new osg::Group;
        owner->setName("Unmatched material owner");
        owner->setStateSet(rig->getStateSet());
        rig->setStateSet(nullptr);
        osg::ref_ptr<SceneUtil::Material> material = new SceneUtil::Material;
        material->setDiffuse(osg::Vec4f(0.f, 0.f, 0.f, 1.f));
        material->setEmission(osg::Vec4f(0.6f, 0.15f, 0.05f, 1.f));
        owner->getOrCreateStateSet()->setAttributeAndModes(material);
        material->setStateSet(owner->getOrCreateStateSet());
        owner->getOrCreateStateSet()->setMode(GL_CULL_FACE, osg::StateAttribute::OFF | osg::StateAttribute::OVERRIDE);
        owner->addChild(rig);
        osg::ref_ptr<SceneUtil::Skeleton> source = new SceneUtil::Skeleton;
        source->addChild(owner);
        osg::ref_ptr<SceneUtil::Skeleton> skeleton = new SceneUtil::Skeleton;
        osg::ref_ptr<osg::MatrixTransform> bone = new osg::MatrixTransform;
        bone->setName("bone");
        skeleton->addChild(bone);
        auto attached = SceneUtil::attach(osg::ref_ptr<const osg::Node>(source), skeleton,
            "Chest", skeleton, &scenes, nullptr);
        ASSERT_NE(attached, nullptr);
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> actor = new SceneUtil::PositionAttitudeTransform;
        actor->addChild(skeleton);
        mScene->mScene->captureActor(*actor, *actor);
        EXPECT_EQ(GpuSceneVkFixture::failedSurfaces(*mScene->mScene), 0u);
        EXPECT_EQ(GpuSceneVkFixture::skinMeshes(*mScene->mScene), 1u);
        mScene->mScene->getNode()->addChild(actor);
        mViewer.getCamera()->setProjectionMatrixAsOrtho(-0.5, 1.5, -0.5, 1.5, -100., 100.);
        mViewer.getCamera()->setClearColor(osg::Vec4f(0.f, 0.f, 0.f, 1.f));
        const auto capture = [&] {
            osgUtil::UpdateVisitor update;
            osg::ref_ptr<osg::FrameStamp> stamp = new osg::FrameStamp;
            stamp->setFrameNumber(mFrame + 1);
            update.setFrameStamp(stamp);
            update.setTraversalNumber(mFrame + 1);
            actor->accept(update);
            osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
            EXPECT_TRUE(driver().copyFrameToTexture(texture, mFrame + 1, true));
            frame(Clockwork::FrameKind::Game);
            driver().checkPreparation();
            return readCopy(texture);
        };
        auto first = capture();
        ASSERT_EQ(first.size(), 64u * 64u * 4u);
        // Readback orientation differs between surface formats. Compare the
        // rendered silhouette and its bone-driven displacement in image space.
        const auto silhouette = [](const std::vector<std::byte>& pixels) {
            std::array<double, 5> result{}; // count, x, y, red, blue
            for (int y = 0; y < 64; ++y)
                for (int x = 0; x < 64; ++x)
                {
                    const auto colour = pixel(pixels, x, y);
                    if (colour[0] <= 10)
                        continue;
                    result[0] += 1;
                    result[1] += x;
                    result[2] += y;
                    result[3] += colour[0];
                    result[4] += colour[2];
                }
            if (result[0] > 0)
                for (std::size_t i = 1; i < result.size(); ++i)
                    result[i] /= result[0];
            return result;
        };
        const auto originalShape = silhouette(first);
        ASSERT_GT(originalShape[0], 100);
        EXPECT_GT(originalShape[3], originalShape[4]);
        bone->setMatrix(osg::Matrixf::translate(0.6f, 0.f, 0.f));
        auto moved = capture();
        ASSERT_EQ(moved.size(), first.size());
        const auto movedShape = silhouette(moved);
        ASSERT_GT(movedShape[0], 100);
        EXPECT_GT(movedShape[3], movedShape[4]);
        EXPECT_NEAR(movedShape[0], originalShape[0], 32.);
        EXPECT_NEAR(movedShape[1] - originalShape[1], 0.6 * 32., 1.);
        EXPECT_NEAR(movedShape[2], originalShape[2], 1.);
        EXPECT_EQ(rig->getStateSet(), nullptr);
    }

    TEST_F(MWRenderFrameDriver, loading_copy_waits_for_the_requested_frame)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        const unsigned int wanted = mFrame + 2;
        ASSERT_TRUE(driver().copyFrameToTexture(texture, wanted, true));
        mViewer.getCamera()->setClearColor(osg::Vec4(1.f, 0.f, 0.f, 1.f));
        frame(Clockwork::FrameKind::Loading);
        // The older red frame must not populate a request for the next green frame.
        EXPECT_EQ(Clockwork::FrameDriverTestAccess::target(driver(), texture), nullptr);
        mViewer.getCamera()->setClearColor(osg::Vec4(0.f, 1.f, 0.f, 1.f));
        frame(Clockwork::FrameKind::Loading);
        const auto pixels = readCopy(texture);
        ASSERT_EQ(pixels.size(), 64u * 64u * 4u);
        EXPECT_EQ(centre(pixels), (std::array<int, 4>{ 0, 255, 0, 255 }));
        // A later scene change must not replace the named capture.
        mViewer.getCamera()->setClearColor(osg::Vec4(0.f, 0.f, 1.f, 1.f));
        frame(Clockwork::FrameKind::Loading);
        EXPECT_EQ(readCopy(texture), pixels);
        ASSERT_TRUE(driver().copyFrameToTexture(texture, mFrame + 1, true));
        EXPECT_FALSE(driver().copyFrameToTexture(texture, mFrame, true));
        EXPECT_FALSE(driver().copyFrameToTexture(texture, wanted, true));
        EXPECT_FALSE(driver().copyFrameToTexture(nullptr, mFrame + 1, true));
        // Rejected requests must preserve the pending valid capture.
        frame(Clockwork::FrameKind::Loading);
        EXPECT_EQ(centre(readCopy(texture)), (std::array<int, 4>{ 0, 0, 255, 255 }));
    }

    TEST_F(MWRenderFrameDriver, loading_copy_discards_a_skipped_frame)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        ASSERT_TRUE(driver().copyFrameToTexture(texture, mFrame + 2, true));
        mFrame += 2;
        mViewer.getCamera()->setClearColor(osg::Vec4(1.f, 0.f, 0.f, 1.f));
        frame(Clockwork::FrameKind::Loading);
        EXPECT_EQ(Clockwork::FrameDriverTestAccess::target(driver(), texture), nullptr);
        frame(Clockwork::FrameKind::Loading);
        EXPECT_EQ(Clockwork::FrameDriverTestAccess::target(driver(), texture), nullptr);
        ASSERT_TRUE(driver().copyFrameToTexture(texture, mFrame + 1, true));
        mViewer.getCamera()->setClearColor(osg::Vec4(0.f, 1.f, 0.f, 1.f));
        frame(Clockwork::FrameKind::Loading);
        EXPECT_EQ(centre(readCopy(texture)), (std::array<int, 4>{ 0, 255, 0, 255 }));
    }

    TEST_F(MWRenderFrameDriver, loading_copy_accepts_frame_number_wraparound)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        mFrame = std::numeric_limits<unsigned int>::max() - 1;
        frame(Clockwork::FrameKind::Loading);
        ASSERT_EQ(mFrame, std::numeric_limits<unsigned int>::max());
        ASSERT_TRUE(driver().copyFrameToTexture(texture, 0, true));
        EXPECT_FALSE(driver().copyFrameToTexture(texture, mFrame, true));
        EXPECT_FALSE(driver().copyFrameToTexture(texture, mFrame - 1, true));
        mViewer.getCamera()->setClearColor(osg::Vec4(0.f, 1.f, 0.f, 1.f));
        frame(Clockwork::FrameKind::Loading);
        EXPECT_EQ(mFrame, 0u);
        EXPECT_EQ(centre(readCopy(texture)), (std::array<int, 4>{ 0, 255, 0, 255 }));
        mViewer.getCamera()->setClearColor(osg::Vec4(1.f, 0.f, 0.f, 1.f));
        frame(Clockwork::FrameKind::Loading);
        EXPECT_EQ(centre(readCopy(texture)), (std::array<int, 4>{ 0, 255, 0, 255 }));
    }

    TEST_F(MWRenderFrameDriver, loading_copy_observes_the_gui_boundary)
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        osg::ref_ptr<osg::Texture2D> gui = new osg::Texture2D(makePixels(1, 1, GL_RGBA, { 0, 0, 255, 255 }));
        std::array<MyGUIPlatform::GuiVertex, 6> quad{};
        const std::array<std::array<float, 2>, 6> positions{
            std::array{ -1.f, 0.f }, { 1.f, 0.f }, { -1.f, 1.f },
            { -1.f, 1.f }, { 1.f, 0.f }, { 1.f, 1.f } };
        for (std::size_t index = 0; index < quad.size(); ++index)
        {
            quad[index].mPosition[0] = positions[index][0];
            quad[index].mPosition[1] = positions[index][1];
            std::fill_n(quad[index].mColour, 4, std::uint8_t{ 255 });
        }
        const MyGUIPlatform::GuiBatch batch{ gui.get(), quad.data(), quad.size(), MyGUIPlatform::GuiBlend::Over };
        for (const bool afterGui : { false, true })
        {
            Clockwork::FramePacket packet(Settings::classicGroups(Settings::values(), true));
            packet.mKind = Clockwork::FrameKind::Loading;
            packet.mFrame = ++mFrame;
            packet.mFrameCopy = Clockwork::FrameCopy{ texture, packet.mFrame, afterGui };
            auto& view = packet.mViews.emplace_back();
            view.mCamera = mViewer.getCamera();
            view.mView = osg::Matrixd::identity();
            view.mProjection = mViewer.getCamera()->getProjectionMatrix();
            view.mClearColour = osg::Vec4(0.f, 1.f, 0.f, 1.f);
            view.mWidth = 64;
            view.mHeight = 64;
            Clockwork::FrameDriverTestAccess::queueGui(driver(), std::move(packet), { &batch, 1 });
            const auto pixels = readCopy(texture);
            ASSERT_EQ(pixels.size(), 64u * 64u * 4u);
            // The capture uses bottom-up rows for the loading widget. The blue
            // GUI covers the screen's top half; its bottom half stays green.
            EXPECT_EQ(pixel(pixels, 32, 48), (afterGui ? std::array<int, 4>{ 0, 0, 255, 255 }
                                                     : std::array<int, 4>{ 0, 255, 0, 255 }));
            EXPECT_EQ(pixel(pixels, 32, 16), (std::array<int, 4>{ 0, 255, 0, 255 }));
        }
    }

    TEST_F(MWRenderFrameDriver, forwards_device_memory_errors)
    {
        ASSERT_NO_FATAL_FAILURE(recordError(
            [] { Vulkan::check(VK_ERROR_OUT_OF_DEVICE_MEMORY, "injected allocation", "frame target", 4096); }));
        EXPECT_THROW(driver().checkPreparation(), Clockwork::PreparationError);
        EXPECT_THROW(frame(Clockwork::FrameKind::Game), Clockwork::PreparationError);
    }

    TEST_F(MWRenderFrameDriver, forwards_host_memory_errors)
    {
        ASSERT_NO_FATAL_FAILURE(recordError([] { Vulkan::check(VK_ERROR_OUT_OF_HOST_MEMORY, "injected allocation"); }));
        EXPECT_THROW(driver().checkPreparation(), Clockwork::PreparationError);
        EXPECT_THROW(frame(Clockwork::FrameKind::Game), Clockwork::PreparationError);
    }

    TEST_F(MWRenderFrameDriver, tolerates_asset_errors)
    {
        ASSERT_NO_FATAL_FAILURE(recordError([] { throw std::runtime_error("Invalid asset"); }));
        EXPECT_NO_THROW(driver().checkPreparation());
        const auto submitted = mRenderer->ring().submitted();
        ASSERT_NO_THROW(frame(Clockwork::FrameKind::Game));
        EXPECT_NO_THROW(driver().checkPreparation());
        EXPECT_GT(mRenderer->ring().submitted(), submitted);
    }

    TEST_F(MWRenderGpuSceneVk, drops_stale_chunks)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = new osg::Program;
        osg::ref_ptr<osg::StateSet> state = makeBin(10, "DepthSortedBin", true);
        const GpuScene::Id bucket = GpuSceneVkFixture::bucket(*scene.mScene, *state, *program);
        std::vector<GpuSceneVkFixture::Chunk>& chunks = GpuSceneVkFixture::chunks(*scene.mScene);
        chunks.resize(4);
        chunks[0].mGeneration = 7;
        chunks[0].mFirstInstance = 20;
        chunks[0].mOrdered.push_back({ osg::Vec3f(4.f, 0.f, 0.f), 20, bucket });
        chunks[1].mGeneration = 8;
        chunks[1].mOrdered.push_back({ osg::Vec3f(3.f, 0.f, 0.f), 21, bucket });
        chunks[2].mGeneration = 9;
        chunks[2].mFirstInstance = GpuSceneVkFixture::reserve(*scene.mScene, 1);
        chunks[2].mInstanceCount = 1;
        chunks[2].mOrdered.push_back({ osg::Vec3f(2.f, 0.f, 0.f), 22, bucket });
        chunks[3].mGeneration = 10;
        chunks[3].mOrdered.push_back({ osg::Vec3f(1.f, 0.f, 0.f), 23, bucket });

        osg::ref_ptr<GpuChunkNode> node = GpuSceneVkFixture::node(*scene.mScene, 3, 10);
        ASSERT_TRUE(scene.mScene->updateChunk(*node, {}, {}));
        node->detach();
        GpuSceneVkFixture::release(*scene.mScene, 2);

        GpuSceneVkFixture::Record record;
        record.mOrdered = { chunks[0].mOrdered[0], chunks[0].mOrdered[0], chunks[1].mOrdered[0] };
        record.mChunks = {
            { 1, {}, 0, 7, 1 },
            { 2, {}, 0, 7, 1 },
            { 3, {}, 1, 7, 1 },
            { 4, {}, 2, 9, 0 },
            { 5, {}, 3, 10, 0 },
        };
        std::vector<GpuSceneVkFixture::Placement> placements(4);
        std::vector<GpuSceneVkFixture::Item> items;
        GpuSceneVkFixture::chunks(*scene.mScene, record, placements, osg::Vec4f(-1.f, 0.f, 0.f, 0.f), 0, items);
        ASSERT_EQ(items.size(), 1u);
        EXPECT_EQ(items[0].mInstance, 20u);
        EXPECT_EQ(items[0].mIdentity, std::uint64_t{ 1 } << 32);

        record.mChunks.clear();
        items.clear();
        GpuSceneVkFixture::chunks(*scene.mScene, record, placements, osg::Vec4f(-1.f, 0.f, 0.f, 0.f), 0, items);
        EXPECT_TRUE(items.empty());
    }

    TEST_F(MWRenderGpuSceneVk, coalesces_and_prunes_instances)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(makeRig(*program, false));
        std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*root, ~0u, false);
        ASSERT_NE(tmpl, nullptr);

        const auto makeInstances = [&](float marker) {
            std::vector<GpuSceneVkFixture::SceneInstance> result;
            scene.mScene->appendInstances(*tmpl, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, result);
            if (!result.empty())
            {
                result[0].mLodMax = marker;
                result[0].mBox.set(marker, 0.f, 0.f, marker + 1.f, 1.f, 1.f);
            }
            return result;
        };
        const osg::BoundingSphere bound(osg::Vec3f(), 1.f);

        auto firstInstances = makeInstances(1.f);
        auto secondInstances = makeInstances(2.f);
        ASSERT_EQ(firstInstances.size(), 1u);
        ASSERT_EQ(secondInstances.size(), 1u);
        osg::ref_ptr<osg::Node> first
            = scene.mScene->createChunk(std::move(firstInstances), bound, false, GpuProducer::Animation);
        osg::ref_ptr<osg::Node> second
            = scene.mScene->createChunk(std::move(secondInstances), bound, false, GpuProducer::Animation);
        auto* firstChunk = dynamic_cast<GpuChunkNode*>(first.get());
        auto* secondChunk = dynamic_cast<GpuChunkNode*>(second.get());
        ASSERT_NE(firstChunk, nullptr);
        ASSERT_NE(secondChunk, nullptr);
        GpuSceneVkFixture::takeInstances(*scene.mScene);

        auto firstUpdate = makeInstances(3.f);
        auto secondUpdate = makeInstances(8.f);
        auto latestUpdate = makeInstances(4.f);
        ASSERT_TRUE(scene.mScene->updateChunk(*first, firstUpdate, bound));
        ASSERT_TRUE(scene.mScene->updateChunk(*second, secondUpdate, bound));
        ASSERT_TRUE(scene.mScene->updateChunk(*first, latestUpdate, bound));
        std::vector<GpuSceneVkFixture::PendingInstances> pending = GpuSceneVkFixture::takeInstances(*scene.mScene);
        ASSERT_EQ(pending.size(), 2u);
        const auto findPending = [&](GpuScene::Id slot, GpuScene::Id generation) {
            return std::find_if(pending.begin(), pending.end(),
                [&](const auto& item) { return item.mChunk == slot && item.mGeneration == generation; });
        };
        auto firstPending = findPending(firstChunk->getSlot(), firstChunk->getGeneration());
        auto secondPending = findPending(secondChunk->getSlot(), secondChunk->getGeneration());
        ASSERT_NE(firstPending, pending.end());
        ASSERT_NE(secondPending, pending.end());
        ASSERT_EQ(firstPending->mRecords.size(), 1u);
        ASSERT_EQ(firstPending->mOcclusion.size(), 1u);
        EXPECT_FLOAT_EQ(std::bit_cast<float>(firstPending->mRecords[0].mMeta[3]), 4.f);
        EXPECT_FLOAT_EQ(firstPending->mOcclusion[0].mMin[0], 4.f);
        EXPECT_FLOAT_EQ(std::bit_cast<float>(secondPending->mRecords[0].mMeta[3]), 8.f);

        auto staleUpdate = makeInstances(5.f);
        auto liveUpdate = makeInstances(9.f);
        ASSERT_TRUE(scene.mScene->updateChunk(*first, staleUpdate, bound));
        ASSERT_TRUE(scene.mScene->updateChunk(*second, liveUpdate, bound));
        const GpuScene::Id releasedSlot = firstChunk->getSlot();
        const GpuScene::Id releasedGeneration = firstChunk->getGeneration();
        const std::uint32_t releasedFirst = GpuSceneVkFixture::chunks(*scene.mScene)[releasedSlot].mFirstInstance;
        GpuSceneVkFixture::destroy(*scene.mScene, *firstChunk);

        auto reusedInstances = makeInstances(10.f);
        ASSERT_EQ(reusedInstances.size(), 1u);
        osg::ref_ptr<osg::Node> reused
            = scene.mScene->createChunk(std::move(reusedInstances), bound, false, GpuProducer::Animation);
        auto* reusedChunk = dynamic_cast<GpuChunkNode*>(reused.get());
        ASSERT_NE(reusedChunk, nullptr);
        EXPECT_EQ(reusedChunk->getSlot(), releasedSlot);
        EXPECT_NE(reusedChunk->getGeneration(), releasedGeneration);
        EXPECT_EQ(GpuSceneVkFixture::chunks(*scene.mScene)[releasedSlot].mFirstInstance, releasedFirst);

        pending = GpuSceneVkFixture::takeInstances(*scene.mScene);
        ASSERT_EQ(pending.size(), 2u);
        EXPECT_EQ(findPending(releasedSlot, releasedGeneration), pending.end());
        secondPending = findPending(secondChunk->getSlot(), secondChunk->getGeneration());
        auto reusedPending = findPending(reusedChunk->getSlot(), reusedChunk->getGeneration());
        ASSERT_NE(secondPending, pending.end());
        ASSERT_NE(reusedPending, pending.end());
        EXPECT_FLOAT_EQ(std::bit_cast<float>(secondPending->mRecords[0].mMeta[3]), 9.f);
        EXPECT_FLOAT_EQ(std::bit_cast<float>(reusedPending->mRecords[0].mMeta[3]), 10.f);
    }

    TEST_F(MWRenderGpuSceneVk, hides_chunk_instances_in_place)
    {
        Device& value = shared();

        Scene scene(value);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(makeRig(*program, false));
        std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*root, ~0u, false);
        ASSERT_NE(tmpl, nullptr);
        const auto makeInstances = [&](std::size_t count) {
            std::vector<GpuSceneVkFixture::SceneInstance> result;
            for (std::size_t i = 0; i < count; ++i)
                scene.mScene->appendInstances(*tmpl, osg::Matrixd::translate(static_cast<double>(i) * 10.0, 0.0, 0.0),
                    1.f, { 0.f, 1000.f }, false, result);
            return result;
        };
        const osg::BoundingSphere bound(osg::Vec3f(), 100.f);
        osg::ref_ptr<osg::Node> node = scene.mScene->createChunk(makeInstances(3), bound, false, GpuProducer::Paged);
        auto* chunk = dynamic_cast<GpuChunkNode*>(node.get());
        ASSERT_NE(chunk, nullptr);
        const std::uint32_t first = GpuSceneVkFixture::chunks(*scene.mScene)[chunk->getSlot()].mFirstInstance;

        EXPECT_FALSE(scene.mScene->hideInstances(*node, 2, 2));
        EXPECT_FALSE(scene.mScene->hideInstances(*node, 1, 0));
        ASSERT_TRUE(scene.mScene->hideInstances(*node, 1, 1));
        // The full write and the patch both upload, in order.
        scene.mScene->sealFrame(1);
        GpuSceneVkFixture::Work work = GpuSceneVkFixture::takeWork(*scene.mScene, 1);
        ASSERT_EQ(work.mInstances.size(), 2u);
        EXPECT_FALSE(work.mInstances[0].mPatch);
        ASSERT_EQ(work.mInstances[0].mRecords.size(), 3u);
        for (const auto& record : work.mInstances[0].mRecords)
            EXPECT_NE(record.mMeta[2], 0u);
        EXPECT_TRUE(work.mInstances[1].mPatch);
        EXPECT_EQ(work.mInstances[1].mFirst, first + 1);
        ASSERT_EQ(work.mInstances[1].mRecords.size(), 1u);
        EXPECT_EQ(work.mInstances[1].mRecords[0].mMeta[2], 0u);
        EXPECT_TRUE(work.mInstances[1].mOcclusion.empty());

        // A later full write keeps the hidden range dropped.
        ASSERT_TRUE(scene.mScene->hideInstances(*node, 0, 1));
        ASSERT_TRUE(scene.mScene->updateChunk(*node, makeInstances(3), bound));
        scene.mScene->sealFrame(2);
        work = GpuSceneVkFixture::takeWork(*scene.mScene, 2);
        ASSERT_EQ(work.mInstances.size(), 1u);
        EXPECT_FALSE(work.mInstances[0].mPatch);
        ASSERT_EQ(work.mInstances[0].mRecords.size(), 3u);
        EXPECT_EQ(work.mInstances[0].mRecords[0].mMeta[2], 0u);
        EXPECT_EQ(work.mInstances[0].mRecords[1].mMeta[2], 0u);
        EXPECT_NE(work.mInstances[0].mRecords[2].mMeta[2], 0u);

        // Out-of-range work must be discarded before indexing.
        ASSERT_TRUE(scene.mScene->hideInstances(*node, 2, 1));
        scene.mScene->sealFrame(3);
        GpuSceneVkFixture::destroy(*scene.mScene, *chunk);
        GpuSceneVkFixture::chunks(*scene.mScene).clear();
        work = GpuSceneVkFixture::takeWork(*scene.mScene, 3);
        EXPECT_TRUE(work.mInstances.empty());
    }

    TEST_F(MWRenderGpuSceneVk, orders_patches_after_full_writes)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -12.f, 0.25f);
        std::unique_ptr<const GpuTemplate> source = scene.mScene->extract(*surface.mRoot, ~0u, false);
        ASSERT_NE(source, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        for (const double x : { -60.0, 0.0, 60.0 })
            scene.mScene->appendInstances(
                *source, osg::Matrixd::translate(x, 0.0, 0.0), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 3u);
        const osg::BoundingSphere wide(osg::Vec3f(), 200.f);
        osg::ref_ptr<osg::Node> node = scene.mScene->createChunk(std::move(instances), wide, false, GpuProducer::Paged);
        ASSERT_NE(node, nullptr);
        // The patch and the full write share one upload.
        ASSERT_TRUE(scene.mScene->hideInstances(*node, 1, 1));

        osg::Group* root = scene.mScene->getNode();
        root->addChild(node);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 1);
        scene.mScene->sealFrame(1);

        const RenderedScene rendered = renderScene(value, scene, *view, 1, 0);
        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(rendered, -60.f, 40.f, 0.25f);
        expectWorldAlpha(rendered, 0.f, 40.f, 0.73f);
        expectWorldAlpha(rendered, 60.f, 40.f, 0.25f);
    }

    TEST_F(MWRenderGpuSceneVk, owns_queued_chunks)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface moving = makeColdSurface(*program, -12.f, 0.25f);
        setDepthBin(moving, 10, false);
        std::unique_ptr<const GpuTemplate> movingTemplate = scene.mScene->extract(*moving.mRoot, ~0u, false);
        ASSERT_NE(movingTemplate, nullptr);
        TransparencySurface control = makeColdSurface(*program, -12.f, 0.5f);
        std::unique_ptr<const GpuTemplate> controlTemplate = scene.mScene->extract(*control.mRoot, ~0u, false);
        ASSERT_NE(controlTemplate, nullptr);

        const auto instances = [&](const GpuTemplate& source, const osg::Matrixd& matrix) {
            std::vector<GpuSceneVkFixture::SceneInstance> result;
            scene.mScene->appendInstances(source, matrix, 1.f, { 0.f, 1000.f }, false, result);
            EXPECT_EQ(result.size(), 1u);
            return result;
        };
        const osg::BoundingSphere wide(osg::Vec3f(), 200.f);
        osg::ref_ptr<osg::Node> movingNode = scene.mScene->createChunk(
            instances(*movingTemplate, osg::Matrixd::translate(-60.f, 0.f, 0.f)), wide, false, GpuProducer::Animation);
        osg::ref_ptr<osg::Node> controlNode = scene.mScene->createChunk(
            instances(*controlTemplate, osg::Matrixd::translate(68.f, 0.f, 0.f)), wide, false, GpuProducer::Animation);
        ASSERT_NE(movingNode, nullptr);
        ASSERT_NE(controlNode, nullptr);
        auto* movingChunk = dynamic_cast<GpuChunkNode*>(movingNode.get());
        ASSERT_NE(movingChunk, nullptr);
        const GpuScene::Id oldSlot = movingChunk->getSlot();
        const GpuScene::Id oldGeneration = movingChunk->getGeneration();

        osg::Group* root = scene.mScene->getNode();
        root->addChild(movingNode);
        root->addChild(controlNode);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 20);
        scene.mScene->sealFrame(20);

        const osg::Matrixd middle = osg::Matrixd::scale(0.75, 0.5, 1.)
            * osg::Matrixd::rotate(osg::DegreesToRadians(30.), osg::Vec3d(0., 0., 1.))
            * osg::Matrixd::translate(-15., 20., 0.);
        {
            const std::vector<GpuSceneVkFixture::SceneInstance> updated = instances(*movingTemplate, middle);
            ASSERT_TRUE(scene.mScene->updateChunk(*movingNode, updated, wide));
        }
        cullFrame(*root, *view, 21);
        scene.mScene->sealFrame(21);

        const osg::Matrixd final = osg::Matrixd::scale(0.5, 0.25, 1.)
            * osg::Matrixd::rotate(osg::DegreesToRadians(90.), osg::Vec3d(0., 0., 1.))
            * osg::Matrixd::translate(20., 0., 0.);
        {
            const std::vector<GpuSceneVkFixture::SceneInstance> updated = instances(*movingTemplate, final);
            ASSERT_TRUE(scene.mScene->updateChunk(*movingNode, updated, wide));
        }
        cullFrame(*root, *view, 22);
        scene.mScene->sealFrame(22);

        ASSERT_TRUE(root->removeChild(movingNode));
        movingNode = nullptr;
        movingTemplate.reset();
        moving.mRoot = nullptr;
        moving.mGeometry = nullptr;
        moving.mUpdater = nullptr;
        GpuSceneVkFixture::update(*scene.mScene, 24);

        TransparencySurface replacement = makeColdSurface(*program, -12.f, 0.75f);
        setDepthBin(replacement, 10, false);
        std::unique_ptr<const GpuTemplate> replacementTemplate = scene.mScene->extract(*replacement.mRoot, ~0u, false);
        ASSERT_NE(replacementTemplate, nullptr);
        osg::ref_ptr<osg::Node> replacementNode = scene.mScene->createChunk(
            instances(*replacementTemplate, osg::Matrixd::identity()), wide, false, GpuProducer::Animation);
        ASSERT_NE(replacementNode, nullptr);
        root->addChild(replacementNode);
        cullFrame(*root, *view, 25);
        scene.mScene->sealFrame(25);
        scene.mScene->discardFrame(21);

        const RenderedScene first = renderScene(value, scene, *view, 20, 0);
        ASSERT_EQ(first.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(first, -60.f, 40.f, 0.25f);
        expectWorldAlpha(first, 20.f, 0.f, 0.73f);
        expectWorldAlpha(first, 68.f, 40.f, 0.5f);
        EXPECT_EQ(first.mDraws, 2u);

        const RenderedScene second = renderScene(value, scene, *view, 22, 1);
        ASSERT_EQ(second.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(second, -60.f, 40.f, 0.73f);
        expectWorldAlpha(second, -30.f, 0.f, 0.73f);
        expectWorldAlpha(second, 4.f, 0.f, 0.25f);
        expectWorldAlpha(second, 20.f, 0.f, 0.25f);
        expectWorldAlpha(second, 68.f, 40.f, 0.5f);
        EXPECT_EQ(second.mDraws, 2u);

        const RenderedScene third = renderScene(value, scene, *view, 25, 0);
        ASSERT_EQ(third.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectWorldAlpha(third, -60.f, 40.f, 0.73f);
        expectWorldAlpha(third, 20.f, 0.f, 0.73f);
        expectWorldAlpha(third, 0.f, 40.f, 0.75f);
        expectWorldAlpha(third, 68.f, 40.f, 0.5f);
        EXPECT_EQ(third.mDraws, 2u);

        GpuSceneVkFixture::update(*scene.mScene, 27);
        EXPECT_EQ(scene.mScene->state().mChunks, 2u);
        ASSERT_LT(oldSlot, GpuSceneVkFixture::chunks(*scene.mScene).size());
        EXPECT_NE(GpuSceneVkFixture::chunks(*scene.mScene)[oldSlot].mGeneration, oldGeneration);
    }

    TEST_F(MWRenderGpuSceneVk, holds_submitted_chunks)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -12.f, 0.25f);
        std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*surface.mRoot, ~0u, false);
        ASSERT_NE(tmpl, nullptr);
        const auto instances = [&](float x) {
            std::vector<GpuSceneVkFixture::SceneInstance> result;
            scene.mScene->appendInstances(
                *tmpl, osg::Matrixd::translate(x, 0.f, 0.f), 1.f, { 0.f, 1000.f }, false, result);
            EXPECT_EQ(result.size(), 1u);
            return result;
        };
        const osg::BoundingSphere bound(osg::Vec3f(), 100.f);
        osg::ref_ptr<osg::Node> node
            = scene.mScene->createChunk(instances(-40.f), bound, false, GpuProducer::Animation);
        ASSERT_NE(node, nullptr);
        auto* chunkNode = dynamic_cast<GpuChunkNode*>(node.get());
        ASSERT_NE(chunkNode, nullptr);
        const GpuScene::Id slot = chunkNode->getSlot();
        const GpuScene::Id generation = chunkNode->getGeneration();

        osg::Group* root = scene.mScene->getNode();
        root->addChild(node);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 40);
        scene.mScene->sealFrame(40);
        value.mRing->begin(0);
        scene.mScene->recordFrame(40, 0);
        value.mRing->submit({}, {});
        value.mRing->waitAll();
        value.mRing->pollRetired();
        GpuSceneVkFixture::update(*scene.mScene, 42);
        ASSERT_LT(slot, GpuSceneVkFixture::chunks(*scene.mScene).size());
        EXPECT_EQ(GpuSceneVkFixture::chunks(*scene.mScene)[slot].mCaptures, 0u);

        ASSERT_TRUE(scene.mScene->updateChunk(*node, instances(-20.f), bound));
        cullFrame(*root, *view, 43);
        scene.mScene->sealFrame(43);
        value.mRing->begin(0);
        scene.mScene->recordFrame(43, 0);
        value.mRing->submit({}, {});

        ASSERT_TRUE(scene.mScene->updateChunk(*node, instances(20.f), bound));
        cullFrame(*root, *view, 44);
        scene.mScene->sealFrame(44);
        ASSERT_TRUE(root->removeChild(node));
        node = nullptr;
        tmpl.reset();
        surface.mRoot = nullptr;
        surface.mGeometry = nullptr;
        surface.mUpdater = nullptr;
        GpuSceneVkFixture::update(*scene.mScene, 80);
        ASSERT_LT(slot, GpuSceneVkFixture::chunks(*scene.mScene).size());
        EXPECT_EQ(GpuSceneVkFixture::chunks(*scene.mScene)[slot].mGeneration, generation);
        EXPECT_EQ(GpuSceneVkFixture::chunks(*scene.mScene)[slot].mCaptures, 2u);

        value.mRing->begin(1);
        scene.mScene->recordFrame(44, 1);
        value.mRing->submit({}, {});
        EXPECT_EQ(GpuSceneVkFixture::chunks(*scene.mScene)[slot].mGeneration, generation);
        EXPECT_EQ(GpuSceneVkFixture::chunks(*scene.mScene)[slot].mCaptures, 2u);
        value.mRing->waitAll();
        value.mRing->pollRetired();
        GpuSceneVkFixture::update(*scene.mScene, 81);

        EXPECT_EQ(scene.mScene->state().mChunks, 0u);
        EXPECT_NE(GpuSceneVkFixture::chunks(*scene.mScene)[slot].mGeneration, generation);
    }

    TEST_F(MWRenderGpuSceneVk, retains_queued_views)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> source = new osg::Group;
        source->addChild(makeRig(*program, false));
        std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*source, ~0u, false);
        ASSERT_NE(tmpl, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*tmpl, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        ASSERT_EQ(instances.size(), 1u);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
            std::move(instances), osg::BoundingSphere(osg::Vec3f(0.5f, 0.5f, 0.f), 1.f), false, GpuProducer::Animation);
        ASSERT_NE(chunk, nullptr);

        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(scene.mScene->getNode());
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setViewport(0, 0, 64, 64);
        view->setProjectionMatrixAsOrtho(-2.f, 2.f, -2.f, 2.f, -2.f, 2.f);

        const auto cullFrame = [&](unsigned int frame) {
            view->getFrameStamp()->setFrameNumber(frame);
            view->cull();
            scene.mScene->sealFrame(frame);
        };
        const auto recordFrame = [&](unsigned int frame, std::size_t slot) {
            value.mRing->begin(slot);
            scene.mScene->recordFrame(frame, slot);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            std::vector<std::uint32_t> counts;
            device.readCounts(counts);
            return counts;
        };

        cullFrame(10);
        cullFrame(13);
        cullFrame(71);

        EXPECT_EQ(recordFrame(10, 0), std::vector<std::uint32_t>{ 1 });
        EXPECT_EQ(device.mDispatched, 1u);
        EXPECT_EQ(recordFrame(13, 1), std::vector<std::uint32_t>{ 1 });
        EXPECT_FALSE(GpuSceneVkFixture::hasView(*scene.mScene, 10));
        EXPECT_TRUE(GpuSceneVkFixture::hasView(*scene.mScene, 13));
        EXPECT_TRUE(GpuSceneVkFixture::hasView(*scene.mScene, 71));
        EXPECT_EQ(recordFrame(71, 0), std::vector<std::uint32_t>{ 1 });
    }

    TEST_F(MWRenderGpuSceneVk, draws_again_after_a_failed_view_grow)
    {
        Device& value = shared();

        Scene scene(value);
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(*scene.mScene);
        const TestingOpenMW::ShaderTemplate& object = TestingOpenMW::shaderTemplates().front();
        osg::ref_ptr<osg::Program> program
            = scene.mShaders.getProgram("objects", object.mDefines, nullptr, {}, object.mCapabilities);
        ASSERT_NE(program, nullptr);
        osg::ref_ptr<osg::Group> source = new osg::Group;
        source->addChild(makeRig(*program, false));
        std::unique_ptr<const GpuTemplate> tmpl = scene.mScene->extract(*source, ~0u, false);
        ASSERT_NE(tmpl, nullptr);
        std::vector<GpuSceneVkFixture::SceneInstance> instances;
        scene.mScene->appendInstances(*tmpl, osg::Matrixd::identity(), 1.f, { 0.f, 1000.f }, false, instances);
        osg::ref_ptr<osg::Node> chunk = scene.mScene->createChunk(
            std::move(instances), osg::BoundingSphere(osg::Vec3f(0.5f, 0.5f, 0.f), 1.f), false, GpuProducer::Animation);
        ASSERT_NE(chunk, nullptr);

        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(scene.mScene->getNode());
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        view->setViewport(0, 0, 64, 64);
        view->setProjectionMatrixAsOrtho(-2.f, 2.f, -2.f, 2.f, -2.f, 2.f);

        const auto frame = [&](unsigned int number, std::size_t slot) {
            view->getFrameStamp()->setFrameNumber(number);
            view->cull();
            scene.mScene->sealFrame(number);
            value.mRing->begin(slot);
            scene.mScene->recordFrame(number, slot);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
        };

        frame(10, 0);
        ASSERT_EQ(device.mDispatched, 1u);
        // The view arenas cannot grow this frame.
        const VkDeviceSize limit = device.mStorageLimit;
        device.mStorageLimit = 64;
        device.mViewCapacity = 100000;
        frame(11, 1);
        EXPECT_TRUE(scene.mScene->isSupported());
        EXPECT_EQ(device.mDispatched, 0u);

        device.mStorageLimit = limit;
        device.mViewCapacity = 0;
        frame(12, 0);
        EXPECT_EQ(device.mDispatched, 1u);
        EXPECT_FALSE(GpuSceneVkFixture::hasView(*scene.mScene, 11));
    }

    TEST_F(MWRenderGpuSceneVk, owns_holder_frames)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, -12.f, 0.25f);
        const auto& source = *static_cast<const osg::Vec3Array*>(surface.mGeometry->getVertexArray());
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array(static_cast<unsigned int>(source.size()));
        std::fill(normals->begin(), normals->end(), osg::Vec3f(0.f, 0.f, 1.f));
        surface.mGeometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
        osg::ref_ptr<osg::Vec3Array> colors = new osg::Vec3Array(static_cast<unsigned int>(source.size()));
        std::fill(colors->begin(), colors->end(), osg::Vec3f(0.2f, 0.4f, 0.6f));
        surface.mGeometry->setColorArray(colors, osg::Array::BIND_PER_VERTEX);
        const auto& sourceNormals = *static_cast<const osg::Vec3Array*>(surface.mGeometry->getNormalArray());
        const auto& sourceColors = *static_cast<const osg::Vec3Array*>(surface.mGeometry->getColorArray());
        const std::vector<osg::Vec3f> sourcePositions(source.begin(), source.end());
        const std::vector<osg::Vec3f> sourceNormalValues(sourceNormals.begin(), sourceNormals.end());
        const std::vector<osg::Vec3f> sourceColorValues(sourceColors.begin(), sourceColors.end());

        osg::ref_ptr<osgAnimation::RigGeometry> rig = new osgAnimation::RigGeometry;
        rig->setSourceGeometry(surface.mGeometry);
        rig->copyFrom(*surface.mGeometry);
        osg::ref_ptr<osgAnimation::VertexInfluenceMap> influences = new osgAnimation::VertexInfluenceMap;
        osgAnimation::VertexInfluence& influence = (*influences)["bone"];
        influence.setName("bone");
        for (unsigned int i = 0; i < source.size(); ++i)
            influence.emplace_back(i, 1.f);
        rig->setInfluenceMap(influences);

        osg::ref_ptr<SceneUtil::RigGeometryHolder> holder
            = new SceneUtil::RigGeometryHolder(*rig, osg::CopyOp::SHALLOW_COPY);
        holder->setNodeMask(0x1234u);
        osg::ref_ptr<osgAnimation::Bone> bone = new osgAnimation::Bone("bone");
        bone->setInvBindMatrixInSkeletonSpace(osg::Matrix::identity());
        osg::ref_ptr<osgAnimation::Skeleton> skeleton = new osgAnimation::Skeleton;
        skeleton->addChild(bone);
        skeleton->addChild(holder);

        const osg::Node::NodeMask holderMask = holder->getNodeMask();
        const std::array<osg::Node::NodeMask, 2> geometryMasks{ holder->getGeometry(0)->getNodeMask(),
            holder->getGeometry(1)->getNodeMask() };
        scene.mScene->capture(*skeleton, GpuProducer::Animation);
        std::array<osg::Callback*, 2> callbacks{ holder->getGeometry(0)->getCullCallback(),
            holder->getGeometry(1)->getCullCallback() };
        ASSERT_NE(dynamic_cast<GpuCaptureCallback*>(callbacks[0]), nullptr);
        ASSERT_NE(dynamic_cast<GpuCaptureCallback*>(callbacks[1]), nullptr);
        scene.mScene->capture(*skeleton, GpuProducer::Animation);
        EXPECT_EQ(holder->getGeometry(0)->getCullCallback(), callbacks[0]);
        EXPECT_EQ(holder->getGeometry(1)->getCullCallback(), callbacks[1]);
        EXPECT_EQ(holder->getNodeMask(), holderMask);
        EXPECT_EQ(holder->getGeometry(0)->getNodeMask(), geometryMasks[0]);
        EXPECT_EQ(holder->getGeometry(1)->getNodeMask(), geometryMasks[1]);

        TransparencySurface control = makeColdSurface(*program, 56.f, 0.5f);
        const SurfaceChunk controlChunk = makeSurfaceChunk(scene, control);
        ASSERT_EQ(controlChunk.mInstances, 1u);
        ASSERT_NE(controlChunk.mNode, nullptr);

        osg::Group* root = scene.mScene->getNode();
        root->addChild(skeleton);
        root->addChild(controlChunk.mNode);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        bone->setMatrixInSkeletonSpace(osg::Matrix::translate(-40.f, 0.f, 0.f));
        cullFrame(*root, *view, 4);
        const std::vector<GpuSceneVkFixture::Dynamic> firstLive = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(firstLive.size(), 1u);
        EXPECT_EQ(firstLive[0].mKind, GpuKind::Mesh);
        EXPECT_EQ(firstLive[0].mGeometry, holder->getGeometry(0));
        scene.mScene->sealFrame(4);
        const auto firstSealed = GpuSceneVkFixture::sealed(*scene.mScene, 4);
        const std::vector<GpuSceneVkFixture::Dynamic> first = GpuSceneVkFixture::dynamics(*scene.mScene, 4);
        ASSERT_EQ(firstSealed.size(), 1u);
        ASSERT_NE(firstSealed[0], nullptr);
        ASSERT_EQ(first.size(), 1u);
        EXPECT_EQ(first[0].mGeometry, nullptr);
        ASSERT_LT(first[0].mSnapshot, firstSealed[0]->mRanges.size());
        const GpuSceneVkFixture::Vertex firstVertex
            = GpuSceneVkFixture::snapshotVertex(*firstSealed[0], first[0].mSnapshot);
        EXPECT_FLOAT_EQ(firstVertex.mPosition[0], -52.f);
        EXPECT_EQ(firstVertex.mColor[0], 51);
        EXPECT_EQ(firstVertex.mColor[1], 102);
        EXPECT_EQ(firstVertex.mColor[2], 153);
        EXPECT_EQ(firstVertex.mColor[3], 255);
        const std::vector<std::uint8_t> firstBytes = firstSealed[0]->mVertices;

        bone->setMatrixInSkeletonSpace(osg::Matrix::translate(-10.f, 0.f, 0.f));
        cullFrame(*root, *view, 5);
        const std::vector<GpuSceneVkFixture::Dynamic> secondLive = GpuSceneVkFixture::dynamics(*scene.mScene, 5);
        ASSERT_EQ(secondLive.size(), 1u);
        EXPECT_EQ(secondLive[0].mKind, GpuKind::Mesh);
        EXPECT_EQ(secondLive[0].mGeometry, holder->getGeometry(1));
        scene.mScene->sealFrame(5);
        const auto secondSealed = GpuSceneVkFixture::sealed(*scene.mScene, 5);
        const std::vector<GpuSceneVkFixture::Dynamic> second = GpuSceneVkFixture::dynamics(*scene.mScene, 5);
        ASSERT_EQ(secondSealed.size(), 1u);
        ASSERT_NE(secondSealed[0], nullptr);
        ASSERT_EQ(second.size(), 1u);
        EXPECT_EQ(second[0].mGeometry, nullptr);
        ASSERT_LT(second[0].mSnapshot, secondSealed[0]->mRanges.size());
        const GpuSceneVkFixture::Vertex secondVertex
            = GpuSceneVkFixture::snapshotVertex(*secondSealed[0], second[0].mSnapshot);
        EXPECT_FLOAT_EQ(secondVertex.mPosition[0], -22.f);
        EXPECT_NE(secondSealed[0]->mVertices, firstBytes);

        bone->setMatrixInSkeletonSpace(osg::Matrix::translate(20.f, 0.f, 0.f));
        cullFrame(*root, *view, 6);
        EXPECT_EQ(GpuSceneVkFixture::dynamics(*scene.mScene, 6).size(), 1u);
        EXPECT_EQ(firstSealed[0]->mVertices, firstBytes);
        EXPECT_TRUE(std::equal(source.begin(), source.end(), sourcePositions.begin(), sourcePositions.end()));
        EXPECT_TRUE(std::equal(
            sourceNormals.begin(), sourceNormals.end(), sourceNormalValues.begin(), sourceNormalValues.end()));
        EXPECT_TRUE(
            std::equal(sourceColors.begin(), sourceColors.end(), sourceColorValues.begin(), sourceColorValues.end()));

        const RenderedScene firstRendered = renderScene(value, scene, *view, 4, 0);
        ASSERT_EQ(firstRendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(firstRendered, 34, 16, 0.25f);
        expectAlpha(firstRendered, 50, 16, 0.73f);
        expectAlpha(firstRendered, 94, 16, 0.5f);
        EXPECT_EQ(firstRendered.mDraws, 2u);

        const RenderedScene secondRendered = renderScene(value, scene, *view, 5, 1);
        ASSERT_EQ(secondRendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        expectAlpha(secondRendered, 34, 16, 0.73f);
        expectAlpha(secondRendered, 50, 16, 0.25f);
        expectAlpha(secondRendered, 94, 16, 0.5f);
        EXPECT_EQ(secondRendered.mDraws, 2u);
    }

    /// One cold quad's chunk under a cull view.
    struct ColdScene
    {
        Device& mValue;
        Scene& mScene;
        osg::ref_ptr<osg::Program> mProgram;
        TransparencySurface mSurface;
        SurfaceChunk mChunk;
        osg::Group* mRoot = nullptr;
        osg::ref_ptr<osgUtil::SceneView> mView;

        /// @param attach Adds the chunk to the scene's root.
        ColdScene(Device& value, Scene& scene, bool attach = true)
            : mValue(value)
            , mScene(scene)
            , mProgram(makeColdProgram(scene))
            , mRoot(scene.mScene->getNode())
        {
            if (mProgram == nullptr)
                return;
            mSurface = makeColdSurface(*mProgram, 56.f, 0.5f);
            mChunk = makeSurfaceChunk(scene, mSurface);
            if (attach && mChunk.mNode != nullptr)
                mRoot->addChild(mChunk.mNode);
            mView = makeCullView(*mRoot);
        }

        bool ready() const { return mChunk.mNode != nullptr; }

        RenderedScene render(unsigned int frame)
        {
            cullFrame(*mRoot, *mView, frame);
            mScene.mScene->sealFrame(frame);
            return renderScene(mValue, mScene, *mView, frame, frame % Vulkan::sFramesInFlight);
        }
    };

    TEST_F(MWRenderGpuSceneVk, keeps_slice_zero_for_the_main_camera)
    {
        Device& value = shared();

        Scene scene(value);
        ColdScene cold(value, scene);
        ASSERT_TRUE(cold.ready());
        ASSERT_EQ(cold.mChunk.mInstances, 1u);

        osg::Group* root = cold.mRoot;
        osg::ref_ptr<osgUtil::SceneView> first = cold.mView;
        osg::ref_ptr<osgUtil::SceneView> second = makeCullView(*root);
        // Views sort by camera address.
        const bool ahead = std::less<const osg::Camera*>{}(first->getCamera(), second->getCamera());
        osgUtil::SceneView& main = ahead ? *first : *second;
        osgUtil::SceneView& other = ahead ? *second : *first;
        other.setViewMatrix(osg::Matrixd::translate(-24.f, 0.f, 0.f));
        cullFrame(*root, main, 0);
        cullFrame(*root, other, 0);
        scene.mScene->sealFrame(0);

        const RenderedScene rendered = renderScene(value, scene, main, 0, 0);
        ASSERT_EQ(rendered.mPixels.size(), sTransparencyWidth * sTransparencyHeight * 4);
        // The other view's origin would move it.
        expectAlpha(rendered, 94, 16, 0.5f);
        expectAlpha(rendered, 81, 16, 0.73f);
        EXPECT_EQ(rendered.mDraws, 1u);
    }

    TEST_F(MWRenderGpuSceneVk, draws_old_twins_until_the_new_ones_have_pipelines)
    {
        Device& value = shared();

        Scene scene(value);
        ColdScene cold(value, scene);
        ASSERT_TRUE(cold.ready());
        EXPECT_EQ(cold.render(0).mDraws, 1u);

        // The settings window flips it at runtime.
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const std::size_t pipelines = table.size();
        const std::size_t workerBuilds = table.progress().mBuilt;
        unsigned int frame = 1;
        const RenderedScene during = cold.render(frame++);
        EXPECT_FALSE(scene.mScene->twinsCurrent());
        EXPECT_EQ(during.mDraws, 1u);
        expectAlpha(during, 94, 16, 0.5f);
        // An idle-priority worker compiles the twins; slow runners take seconds.
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!scene.mScene->twinsCurrent() && std::chrono::steady_clock::now() < until)
        {
            table.waitDone(std::chrono::seconds(1));
            EXPECT_EQ(cold.render(frame++).mDraws, 1u);
        }
        ASSERT_TRUE(scene.mScene->twinsCurrent());
        // The workers built every added pipeline.
        EXPECT_GT(table.size(), pipelines);
        EXPECT_EQ(table.size() - pipelines, table.progress().mBuilt - workerBuilds);
        expectAlpha(cold.render(frame), 94, 16, 0.5f);
    }

    TEST_F(MWRenderGpuSceneVk, game_frames_leave_twin_rebuilds_to_preparation)
    {
        Device& value = shared();

        Scene scene(value);
        ColdScene cold(value, scene);
        ASSERT_TRUE(cold.ready());
        EXPECT_EQ(cold.render(0).mDraws, 1u);

        // A settings flip starts the rebuild in a discovery frame.
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        unsigned int frame = 1;
        EXPECT_EQ(cold.render(frame++).mDraws, 1u);
        ASSERT_FALSE(scene.mScene->twinsCurrent());
        // A screenshot's game frame lands before it finishes.
        const auto misses = Clockwork::CompileScope::misses();
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            EXPECT_EQ(cold.render(frame++).mDraws, 1u);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_FALSE(scene.mScene->twinsCurrent());
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!scene.mScene->twinsCurrent() && std::chrono::steady_clock::now() < until)
        {
            table.waitDone(std::chrono::seconds(1));
            cold.render(frame++);
        }
        ASSERT_TRUE(scene.mScene->twinsCurrent());
    }

    TEST_F(MWRenderGpuSceneVk, newer_defines_replace_a_running_twin_rebuild)
    {
        Device& value = shared();

        Scene scene(value);
        ColdScene cold(value, scene);
        ASSERT_TRUE(cold.ready());
        EXPECT_EQ(cold.render(0).mDraws, 1u);

        // A slider drag flips the defines twice in a row.
        scene.mScene->postTwins(true);
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        const std::string first = globals["forcePPL"];
        globals["forcePPL"] = first == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        unsigned int frame = 1;
        EXPECT_EQ(cold.render(frame++).mDraws, 1u);
        globals["forcePPL"] = first;
        scene.mShaders.setGlobalDefines(globals);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (scene.mScene->twinsPending() && std::chrono::steady_clock::now() < until)
        {
            table.waitDone(std::chrono::seconds(1));
            EXPECT_EQ(cold.render(frame++).mDraws, 1u);
        }
        EXPECT_FALSE(scene.mScene->twinsPending());
        EXPECT_TRUE(scene.mScene->twinsCurrent());
        expectAlpha(cold.render(frame), 94, 16, 0.5f);
    }

    TEST_F(MWRenderGpuSceneVk, twins_stay_pending_until_preparation_switches_them)
    {
        Device& value = shared();

        Scene scene(value);
        ColdScene cold(value, scene);
        ASSERT_TRUE(cold.ready());
        EXPECT_EQ(cold.render(0).mDraws, 1u);
        EXPECT_FALSE(scene.mScene->twinsPending());

        // A define change waits on preparation frames, not game frames.
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        EXPECT_TRUE(scene.mScene->twinsCurrent());
        EXPECT_TRUE(scene.mScene->twinsPending());
        unsigned int frame = 1;
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            EXPECT_EQ(cold.render(frame++).mDraws, 1u);
        }
        EXPECT_TRUE(scene.mScene->twinsPending());
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (scene.mScene->twinsPending() && std::chrono::steady_clock::now() < until)
        {
            table.waitDone(std::chrono::seconds(1));
            cold.render(frame++);
        }
        EXPECT_FALSE(scene.mScene->twinsPending());
        EXPECT_TRUE(scene.mScene->twinsCurrent());
    }

    TEST_F(MWRenderGpuSceneVk, disabled_scenes_hold_no_twins_pending)
    {
        Device& value = shared();
        Scene scene(value);
        scene.mScene->setEnabled(false);
        // Its frames record nothing, so discovery must not wait.
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        EXPECT_FALSE(scene.mScene->twinsPending());
        scene.mScene->setEnabled(true);
        EXPECT_TRUE(scene.mScene->twinsPending());
    }

    struct GameFrame
    {
        std::vector<std::byte> mPixels;
        std::vector<std::byte> mDepth;
        std::uint32_t mDraws = 0;

        float alpha(std::size_t column, std::size_t row) const
        {
            return std::to_integer<int>(mPixels[(row * sTransparencyWidth + column) * 4 + 3]) / 255.f;
        }

        float depth(std::size_t column, std::size_t row) const
        {
            float result = 0.f;
            std::memcpy(&result, mDepth.data() + (row * sTransparencyWidth + column) * 4, sizeof(result));
            return result;
        }
    };

    /// Records and submits one frame; returns its draws.
    std::uint32_t drawGameFrame(Device& value, Scene& scene, osg::Group& root, osgUtil::SceneView& view,
        unsigned int frame, const DepthTargets& targets, bool prepass, float dt = 1.f)
    {
        advanceFadeFrames(*scene.mScene, dt);
        cullFrame(root, view, frame);
        scene.mScene->sealFrame(frame);
        const std::size_t slot = frame % Vulkan::sFramesInFlight;
        scene.mScene->setPrepassCamera(view.getCamera());
        value.mRing->begin(slot);
        scene.mScene->recordFrame(frame, slot);
        const VkCommandBuffer commands = value.mRing->commands();
        Clockwork::DrawPass pass;
        pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mSunDiffuse = { 1.f, 1.f, 1.f, 1.f };
        pass.mScene.mFogColour = { 0.f, 0.f, 0.f, 1.f };
        pass.mScene.mUnderwaterFogColour = pass.mScene.mFogColour;
        pass.mScene.mFogStart = 1000.f;
        pass.mScene.mFogEnd = 2000.f;
        pass.mScene.mUnderwaterFogStart = 1000.f;
        pass.mScene.mUnderwaterFogEnd = 2000.f;
        pass.mScene.mNear = 1.f;
        pass.mScene.mFar = 1000.f;
        pass.mScene.mPipelines = scene.mPipelines;
        pass.mColourFormat = targets.mColour.mFormat;
        pass.mDepthFormat = targets.mDepth.mFormat;
        pass.mWidth = targets.mColour.mWidth;
        pass.mHeight = targets.mColour.mHeight;
        const VkExtent2D size{ targets.mColour.mWidth, targets.mColour.mHeight };
        if (prepass)
        {
            pass.mPhase = Clockwork::DrawPhase::Prepass;
            Clockwork::drawPrepass(
                value.mDevice->commands(), commands, *scene.mScene, targets.mDepth, size, pass, true);
        }
        pass.mPhase = Clockwork::DrawPhase::All;
        VkClearColorValue clear{};
        clear.float32[3] = 0.73f;
        Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
            targets.mDepth, targets.mOpaque, size, clear, pass, false, prepass);
        const std::uint32_t draws = GpuSceneVkFixture::drawCount(*scene.mScene);
        imageBarrier(commands, targets.mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        imageBarrier(commands, targets.mDepth.mImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        return draws;
    }

    /// The prepass, then the main pass, as a game frame.
    GameFrame renderGameFrame(Device& value, Scene& scene, osg::Group& root, osgUtil::SceneView& view,
        unsigned int frame, const DepthTargets& targets, float dt = 1.f)
    {
        GameFrame result;
        result.mDraws = drawGameFrame(value, scene, root, view, frame, targets, true, dt);
        const std::size_t next = (frame + 1) % Vulkan::sFramesInFlight;
        constexpr std::uint32_t bytes = sTransparencyWidth * sTransparencyHeight * 4;
        result.mPixels = readLevel(value, next, targets.mColour, 0, bytes);
        result.mDepth = readLevel(value, next, targets.mDepth, 0, bytes, VK_IMAGE_ASPECT_DEPTH_BIT);
        return result;
    }

    osg::ref_ptr<osg::Node> addColdChunk(Scene& scene, TransparencySurface& surface)
    {
        osg::ref_ptr<osg::Node> chunk = makeSurfaceChunk(scene, surface).mNode;
        if (chunk != nullptr)
            scene.mScene->getNode()->addChild(chunk);
        return chunk;
    }

    void waitBuilt(const Clockwork::PipelineTable& table)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!table.waitDone(std::chrono::milliseconds(100)) && std::chrono::steady_clock::now() < until)
        {
        }
    }

    /// Built keys without the actor slot code.
    std::size_t emptySlotKeys(const Clockwork::PipelineTable& table)
    {
        const std::vector<Clockwork::PipelineKey> keys = table.keys();
        return static_cast<std::size_t>(std::count_if(
            keys.begin(), keys.end(), [](const Clockwork::PipelineKey& key) { return !key.mLocalSlots; }));
    }

    TEST_F(MWRenderGpuSceneVk, completes_loading_births)
    {
        Device& value = shared();

        // Resident, captured, and pipeline-held births share the loading clock.
        for (int kind = 0; kind < 3; ++kind)
        {
            SCOPED_TRACE(kind);
            Scene scene(value);
            scene.mPipelines = Clockwork::PipelineMode::Async;
            advanceFadeFrames(*scene.mScene, 1.f);
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
            ASSERT_NE(program, nullptr);
            TransparencySurface surface = makeColdSurface(*program, 56.f, 1.f);
            osg::Group* const root = scene.mScene->getNode();
            osg::ref_ptr<SceneUtil::PositionAttitudeTransform> object;
            if (kind == 0)
            {
                osg::ref_ptr<osg::Node> chunk = makeBornChunk(scene, surface);
                ASSERT_NE(chunk, nullptr);
                root->addChild(chunk);
            }
            else if (kind == 1)
            {
                object = new SceneUtil::PositionAttitudeTransform;
                object->addChild(surface.mRoot);
                scene.mScene->captureActor(*object, *object);
                scene.mScene->fadeIn(*object);
                root->addChild(object);
            }
            else
                ASSERT_NE(addColdChunk(scene, surface), nullptr);
            osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
            const DepthTargets targets
                = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);

            // Discovery records while the game clock stays still.
            renderGameFrame(value, scene, *root, *view, 0, targets, 0.f);
            waitBuilt(*scene.mScene->pipelines());
            renderGameFrame(value, scene, *root, *view, 1, targets, 0.f);
            renderGameFrame(value, scene, *root, *view, 2, targets, 0.f);
            scene.mScene->setNightDayMode(1);
            advanceFadeFrames(*scene.mScene, 0.075f);
            const float switched = GpuSceneVkFixture::view(*scene.mScene, {}).mFade.w();
            ASSERT_NEAR(switched, 0.75f, 1e-5f);

            scene.mScene->finishBirths();
            EXPECT_NEAR(GpuSceneVkFixture::view(*scene.mScene, {}).mFade.w(), switched, 1e-5f);
            const GameFrame first = renderGameFrame(value, scene, *root, *view, 3, targets, 0.f);
            int opaque = 0;
            int depth = 0;
            for (std::size_t row = 12; row < 20; ++row)
                for (std::size_t column = 92; column < 96; ++column)
                {
                    opaque += first.alpha(column, row) > 0.99f;
                    depth += first.depth(column, row) > 0.f;
                }
            EXPECT_EQ(opaque, 32);
            EXPECT_EQ(depth, 32);
            dropTargets(value, targets);
        }
    }

    TEST_F(MWRenderGpuSceneVk, holds_a_bucket_out_until_its_pipelines_exist)
    {
        Device& value = shared();

        Scene scene(value, shadowDefines(1));
        scene.mPipelines = Clockwork::PipelineMode::Async;
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, 56.f, 0.5f);
        ASSERT_NE(addColdChunk(scene, surface), nullptr);
        osg::Group* const root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const std::size_t blocks = table.blocks();

        // The prepass and colour keys hold the bucket.
        constexpr std::size_t required = 2;
        // Neither pass draws the bucket yet.
        const GameFrame held = renderGameFrame(value, scene, *root, *view, 0, targets);
        EXPECT_EQ(held.mDraws, 0u);
        EXPECT_EQ(table.progress().mQueued, required);
        EXPECT_NEAR(held.alpha(94, 16), 0.73f, 0.01f);
        EXPECT_EQ(held.depth(94, 16), 0.f);

        waitBuilt(table);
        // A held bucket waits one frame to fade in.
        EXPECT_EQ(renderGameFrame(value, scene, *root, *view, 1, targets).mDraws, 0u);
        const GameFrame drawn = renderGameFrame(value, scene, *root, *view, 2, targets);
        EXPECT_EQ(drawn.mDraws, 2u);
        EXPECT_NEAR(drawn.alpha(94, 16), 0.5f, 0.01f);
        EXPECT_GT(drawn.depth(94, 16), 0.f);
        EXPECT_EQ(table.blocks(), blocks);
        EXPECT_EQ(emptySlotKeys(table), 0u);

        // A stencil bucket shares only the prepass pipeline.
        TransparencySurface stencil = makeColdSurface(*program, 20.f, 0.25f);
        stencil.mGeometry->getOrCreateStateSet()->setAttributeAndModes(new osg::Stencil, osg::StateAttribute::ON);
        ASSERT_NE(addColdChunk(scene, stencil), nullptr);
        // Only its colour key remains cold.
        constexpr std::size_t stencilRequired = 1;
        const GameFrame shared = renderGameFrame(value, scene, *root, *view, 3, targets);
        EXPECT_EQ(shared.mDraws, 2u);
        EXPECT_EQ(table.progress().mQueued, required + stencilRequired);
        EXPECT_NEAR(shared.alpha(78, 16), 0.73f, 0.01f);
        EXPECT_EQ(shared.depth(78, 16), 0.f);
        waitBuilt(table);
        EXPECT_EQ(renderGameFrame(value, scene, *root, *view, 4, targets).mDraws, 2u);
        const GameFrame both = renderGameFrame(value, scene, *root, *view, 5, targets);
        EXPECT_EQ(both.mDraws, 4u);
        EXPECT_NEAR(both.alpha(78, 16), 0.25f, 0.01f);
        EXPECT_GT(both.depth(78, 16), 0.f);
        EXPECT_EQ(table.blocks(), blocks);
        EXPECT_EQ(emptySlotKeys(table), 0u);

        // A test frame builds on the calling thread.
        scene.mPipelines = Clockwork::PipelineMode::Build;
        TransparencySurface biased = makeColdSurface(*program, -20.f, 0.75f);
        biased.mGeometry->getOrCreateStateSet()->setAttributeAndModes(
            new osg::PolygonOffset(-1.f, -1.f), osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE);
        ASSERT_NE(addColdChunk(scene, biased), nullptr);
        const std::size_t pipelines = table.size();
        const GameFrame built = renderGameFrame(value, scene, *root, *view, 6, targets);
        // Both passes build their distinct depth-bias pipelines.
        EXPECT_EQ(built.mDraws, 6u);
        EXPECT_EQ(table.blocks(), blocks + 2);
        EXPECT_EQ(table.size(), pipelines + 2);
        EXPECT_EQ(table.progress().pending(), 0u);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, holds_partly_built_buckets)
    {
        Device& value = shared();

        Scene scene(value, shadowDefines(1));
        scene.mPipelines = Clockwork::PipelineMode::Async;
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface surface = makeColdSurface(*program, 56.f, 0.5f);
        ASSERT_NE(addColdChunk(scene, surface), nullptr);
        osg::Group* const root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const std::size_t blocks = table.blocks();
        // The prepass and colour keys hold the bucket.
        constexpr std::size_t required = 2;

        // Busy workers leave every key queued.
        HeldWorkers workers(table);
        EXPECT_EQ(renderGameFrame(value, scene, *root, *view, 0, targets).mDraws, 0u);
        EXPECT_EQ(table.progress().mQueued, required);
        const auto& needs = GpuSceneVkFixture::device(*scene.mScene).mNeeds;
        ASSERT_EQ(needs.size(), 1u);
        // The main pass's key; the prepass writes no colour.
        const auto colour
            = std::find_if(needs.begin()->second.begin(), needs.begin()->second.end(), [&](const auto& need) {
                  return need.mKey.mColourFormat == static_cast<std::uint32_t>(targets.mColour.mFormat)
                      && need.mKey.mColourMask != 0;
              });
        ASSERT_NE(colour, needs.begin()->second.end());
        const std::shared_ptr<const Shader::SpirvProgram> twin = colour->mProgram;

        // Colour finishes first; the required prepass stays queued.
        const std::size_t built = table.progress().mBuilt;
        ASSERT_NE(table.get(colour->mKey, twin), VK_NULL_HANDLE);
        EXPECT_EQ(table.progress().mBuilt, built + 1);
        EXPECT_EQ(table.progress().pending(), required - 1);
        EXPECT_EQ(emptySlotKeys(table), 0u);
        for (unsigned int frame = 1; frame < 4; ++frame)
            EXPECT_EQ(renderGameFrame(value, scene, *root, *view, frame, targets).mDraws, 0u) << frame;
        EXPECT_EQ(table.progress().pending(), required - 1);
        EXPECT_EQ(table.blocks(), blocks + 1);

        workers.release();
        waitBuilt(table);
        // A held bucket waits one frame to fade in.
        EXPECT_EQ(renderGameFrame(value, scene, *root, *view, 4, targets).mDraws, 0u);
        const GameFrame drawn = renderGameFrame(value, scene, *root, *view, 5, targets);
        EXPECT_EQ(drawn.mDraws, 2u);
        EXPECT_NEAR(drawn.alpha(94, 16), 0.5f, 0.01f);
        EXPECT_GT(drawn.depth(94, 16), 0.f);
        EXPECT_EQ(table.progress().mQueued, required);
        EXPECT_EQ(table.blocks(), blocks + 1);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, keeps_build_frame_buckets)
    {
        Device& value = shared();

        Scene scene(value);
        scene.mPipelines = Clockwork::PipelineMode::Async;
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface control = makeColdSurface(*program, 56.f, 0.5f);
        ASSERT_NE(addColdChunk(scene, control), nullptr);
        osg::Group* const root = scene.mScene->getNode();
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        unsigned int frame = 0;
        renderGameFrame(value, scene, *root, *view, frame++, targets);
        waitBuilt(table);
        // A held bucket waits one frame to fade in.
        renderGameFrame(value, scene, *root, *view, frame++, targets);
        EXPECT_NEAR(renderGameFrame(value, scene, *root, *view, frame++, targets).alpha(94, 16), 0.5f, 0.01f);

        // Water upgrades swap the water material and the defines.
        Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
        globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
        scene.mShaders.setGlobalDefines(globals);
        TransparencySurface swapped = makeColdSurface(*program, 20.f, 0.25f);
        swapped.mGeometry->getOrCreateStateSet()->setAttributeAndModes(new osg::Stencil, osg::StateAttribute::ON);
        ASSERT_NE(addColdChunk(scene, swapped), nullptr);
        scene.mPipelines = Clockwork::PipelineMode::Build;
        EXPECT_NEAR(renderGameFrame(value, scene, *root, *view, frame++, targets).alpha(78, 16), 0.25f, 0.01f);

        // Game frames keep it through the twin rebuild.
        scene.mPipelines = Clockwork::PipelineMode::Async;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        bool current = false;
        while (!current && std::chrono::steady_clock::now() < until)
        {
            current = scene.mScene->twinsCurrent();
            EXPECT_NEAR(renderGameFrame(value, scene, *root, *view, frame, targets).alpha(78, 16), 0.25f, 0.01f)
                << "frame " << frame;
            ++frame;
            table.waitDone(std::chrono::milliseconds(100));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        EXPECT_TRUE(current);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, requests_a_captured_buckets_pipelines_early)
    {
        Device& value = shared();

        Scene scene(value, shadowDefines(1));
        scene.mPipelines = Clockwork::PipelineMode::Async;
        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Clockwork::PassProfile profile;
        profile.mColourFormat = targets.mColour.mFormat;
        profile.mDepthFormat = targets.mDepth.mFormat;
        profile.mPrepass = true;
        // Casters draw with caster programs, never the bucket's.
        profile.mShadowFormat = VK_FORMAT_D32_SFLOAT;
        scene.mScene->setPassProfile(profile);
        ColdScene cold(value, scene, false);
        ASSERT_TRUE(cold.ready());
        osg::Group* const root = cold.mRoot;
        osg::ref_ptr<osgUtil::SceneView> view = cold.mView;
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        const std::size_t blocks = table.blocks();

        // Static and dynamic depth and prepassed colour, three unprepassed.
        constexpr std::size_t required = 7;
        // The bucket is captured but out of view.
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        value.mRing->begin(0);
        scene.mScene->recordFrame(0, 0);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        EXPECT_EQ(table.progress().mQueued, required);

        waitBuilt(table);
        EXPECT_EQ(table.size(), required);
        EXPECT_EQ(emptySlotKeys(table), 0u);
        root->addChild(cold.mChunk.mNode);
        // Drawing reuses the prepared keys.
        EXPECT_EQ(renderGameFrame(value, scene, *root, *view, 1, targets).mDraws, 2u);
        EXPECT_EQ(table.progress().mQueued, required);
        waitBuilt(table);
        const GameFrame first = renderGameFrame(value, scene, *root, *view, 2, targets);
        EXPECT_EQ(first.mDraws, 2u);
        EXPECT_NEAR(first.alpha(94, 16), 0.5f, 0.01f);
        EXPECT_GT(first.depth(94, 16), 0.f);
        EXPECT_EQ(table.progress().mQueued, required);
        EXPECT_EQ(table.blocks(), blocks);
        EXPECT_EQ(emptySlotKeys(table), 0u);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, game_frames_draw_slots_over_unprepared_slotless_keys)
    {
        Device& value = shared();

        // Local shadow slots keep the empty-slot variant apart.
        Scene scene(value, shadowDefines(1));
        scene.mPipelines = Clockwork::PipelineMode::Async;
        const DepthTargets targets = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        Clockwork::PassProfile profile;
        profile.mColourFormat = targets.mColour.mFormat;
        profile.mDepthFormat = targets.mDepth.mFormat;
        profile.mPrepass = true;
        scene.mScene->setPassProfile(profile);
        ColdScene cold(value, scene, false);
        ASSERT_TRUE(cold.ready());
        osg::Group* const root = cold.mRoot;
        osg::ref_ptr<osgUtil::SceneView> view = cold.mView;
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();

        // Settle prepares the slot keys of the captured bucket.
        cullFrame(*root, *view, 0);
        scene.mScene->sealFrame(0);
        value.mRing->begin(0);
        scene.mScene->recordFrame(0, 0);
        value.mRing->submit({}, {});
        value.mDevice->waitIdle();
        waitBuilt(table);
        const std::size_t queued = table.progress().mQueued;
        EXPECT_EQ(emptySlotKeys(table), 0u);
        root->addChild(cold.mChunk.mNode);
        // A view without local lights finds no slotless key.
        const auto misses = Clockwork::CompileScope::misses();
        {
            Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
            const GameFrame drawn = renderGameFrame(value, scene, *root, *view, 1, targets);
            EXPECT_EQ(drawn.mDraws, 2u);
            EXPECT_NEAR(drawn.alpha(94, 16), 0.5f, 0.01f);
        }
        EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
        EXPECT_EQ(table.progress().mQueued, queued);
        EXPECT_EQ(emptySlotKeys(table), 0u);
        dropTargets(value, targets);
    }

    TEST_F(MWRenderGpuSceneVk, profiles_multisampled_prepass_attachments)
    {
        Device& value = shared();

        Scene scene(value);
        scene.mPipelines = Clockwork::PipelineMode::Async;
        Clockwork::PassProfile profile;
        profile.mColourFormat = VK_FORMAT_R8G8B8A8_UNORM;
        profile.mDepthFormat = VK_FORMAT_D32_SFLOAT;
        profile.mSamples = VK_SAMPLE_COUNT_4_BIT;
        profile.mPrepass = true;
        scene.mScene->setPassProfile(profile);
        ColdScene cold(value, scene, false);
        ASSERT_TRUE(cold.ready());
        osg::Group* const root = cold.mRoot;
        osg::ref_ptr<osgUtil::SceneView> view = cold.mView;
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        // Static and dynamic depth and prepassed colour, three unprepassed.
        constexpr std::size_t required = 7;

        for (unsigned int frame = 0; frame < 2; ++frame)
        {
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const std::size_t slot = frame % Vulkan::sFramesInFlight;
            value.mRing->begin(slot);
            scene.mScene->recordFrame(frame, slot);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
            if (frame == 0)
            {
                EXPECT_EQ(table.progress().mQueued, required);
                waitBuilt(table);
            }
        }
        EXPECT_EQ(emptySlotKeys(table), 0u);

        const bool attached = value.mDevice->caps().mEntry == Vulkan::Entry::Vulkan12;
        const std::uint32_t colour = attached ? profile.mColourFormat : VK_FORMAT_UNDEFINED;
        const std::uint32_t mask = attached ? 0 : Clockwork::PipelineKey{}.mColourMask;
        const std::vector<Clockwork::PipelineKey> keys = table.keys();
        EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [&](const Clockwork::PipelineKey& key) {
            return key.mColourFormat == colour && key.mDepthFormat == static_cast<std::uint32_t>(profile.mDepthFormat)
                && key.mSamples == static_cast<std::uint32_t>(profile.mSamples) && key.mColourMask == mask
                && key.mDepthWrite;
        }));
    }

    TEST_F(MWRenderGpuSceneVk, counts_what_a_counted_frame_submits)
    {
        Device& value = shared();

        Scene scene(value);
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface captured = makeColdSurface(*program, -72.f, 0.25f);
        TransparencySurface control = makeColdSurface(*program, 56.f, 0.5f);
        scene.mScene->capture(*captured.mRoot, GpuProducer::Animation);
        const SurfaceChunk chunk = makeSurfaceChunk(scene, control);
        ASSERT_EQ(chunk.mInstances, 1u);
        ASSERT_NE(chunk.mNode, nullptr);
        osg::Group* root = scene.mScene->getNode();
        root->addChild(captured.mRoot);
        root->addChild(chunk.mNode);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);

        // Frames 2 and 3 read frames 0 and 1 back.
        for (unsigned int frame = 0; frame < 4; ++frame)
        {
            scene.mScene->setCounting(frame != 1);
            cullFrame(*root, *view, frame);
            scene.mScene->sealFrame(frame);
            const RenderedScene rendered = renderScene(value, scene, *view, frame, frame % Vulkan::sFramesInFlight);
            EXPECT_EQ(rendered.mDraws, 2u);
        }

        // A static and a dynamic quad, 4 vertices each.
        osg::Stats& stats = *scene.mStats;
        double count = 0;
        ASSERT_TRUE(stats.getAttribute(0, "drawn_instances", count));
        EXPECT_EQ(count, 2.0);
        ASSERT_TRUE(stats.getAttribute(0, "drawn_commands", count));
        EXPECT_EQ(count, 2.0);
        ASSERT_TRUE(stats.getAttribute(0, "drawn_vertices", count));
        EXPECT_EQ(count, 8.0);
        ASSERT_TRUE(stats.getAttribute(0, "drawn_triangles", count));
        EXPECT_EQ(count, 4.0);
        ASSERT_TRUE(stats.getAttribute(0, "drawn_ordered", count));
        EXPECT_EQ(count, 0.0);
        ASSERT_TRUE(stats.getAttribute(0, "view_lights", count));
        EXPECT_EQ(count, 0.0);
        // The one view is the main one; no view casts.
        for (const char* name : { "main_static", "main_static_commands", "main_dynamic", "main_dynamic_commands" })
        {
            ASSERT_TRUE(stats.getAttribute(0, name, count)) << name;
            EXPECT_EQ(count, 1.0) << name;
        }
        ASSERT_TRUE(stats.getAttribute(0, "shadow_instances", count));
        EXPECT_EQ(count, 0.0);
        ASSERT_TRUE(stats.getAttribute(0, "shadow_commands", count));
        EXPECT_EQ(count, 0.0);
        EXPECT_FALSE(stats.getAttribute(1, "drawn_instances", count));
    }

    osg::ref_ptr<osg::Geometry> makeTriangles(unsigned int vertices)
    {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry;
        geometry->setVertexArray(new osg::Vec3Array(vertices));
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(vertices)));
        return geometry;
    }

    TEST_F(MWRenderGpuSceneVk, bounds_shared_texture_budgets)
    {
        constexpr std::size_t mib = std::size_t{ 1 } << 20;
        // Discrete cards keep three quarters with no bounds.
        EXPECT_EQ(GpuScene::deviceTextureMib(22952 * mib, false), 17214u);
        EXPECT_EQ(GpuScene::deviceTextureMib(3461 * mib, false), 2595u);
        EXPECT_EQ(GpuScene::deviceTextureMib(1800 * mib, false), 1350u);
        EXPECT_EQ(GpuScene::deviceTextureMib(512 * mib, false), 384u);
        // The Steam Deck's planned 3712 MiB.
        EXPECT_EQ(GpuScene::deviceTextureMib(3712 * mib, true), 2784u);
        // Small shared budgets reserve memory for other allocations.
        EXPECT_EQ(GpuScene::deviceTextureMib(256 * mib, true), 192u);
        EXPECT_EQ(GpuScene::deviceTextureMib(512 * mib, true), 384u);
        EXPECT_EQ(GpuScene::deviceTextureMib(1024 * mib, true), 768u);
        EXPECT_EQ(GpuScene::deviceTextureMib(1875 * mib, true), 1406u);
        // Large shared memory meets the cap.
        EXPECT_EQ(GpuScene::deviceTextureMib(16384 * mib, true), 4096u);
        // No reading falls back later.
        EXPECT_EQ(GpuScene::deviceTextureMib(0, true), 0u);
    }

    TEST_F(MWRenderGpuSceneVk, refills_a_freed_mesh_pool)
    {
        Device& value = shared();

        Scene scene(value);
        GpuScene& gpu = *scene.mScene;
        // A 4 MiB texture budget evicts toward 512 KiB.
        gpu.setTextureBudget(4);
        GpuSceneVkFixture::resolveTextures(gpu, 0);
        GpuSceneVkFixture::update(gpu, 10);
        constexpr unsigned int vertices = 2040;
        std::vector<osg::ref_ptr<osg::Geometry>> meshes(9);
        for (osg::ref_ptr<osg::Geometry>& mesh : meshes)
            mesh = makeTriangles(vertices);

        for (int i = 0; i < 4; ++i)
            EXPECT_NE(gpu.getMesh(*meshes[i]), GpuScene::sInvalid) << i;
        // Every mesh is inside its grace frames.
        EXPECT_EQ(gpu.getMesh(*meshes[4]), GpuScene::sInvalid);
        EXPECT_EQ(gpu.state().mMeshRefusals, 1u);

        GpuSceneVkFixture::update(gpu, 20);
        for (int i = 5; i < 9; ++i)
            EXPECT_NE(gpu.getMesh(*meshes[i]), GpuScene::sInvalid) << i;
        EXPECT_EQ(gpu.state().mMeshRefusals, 1u);
    }

    TEST_F(MWRenderGpuSceneVk, uploads_a_mesh_a_failed_grow_left)
    {
        Device& value = shared();

        Scene scene(value);
        GpuScene& gpu = *scene.mScene;
        GpuSceneVkFixture::Device& device = GpuSceneVkFixture::device(gpu);
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(gpu.getNode());
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto frame = [&](unsigned int number, std::size_t slot) {
            view->getFrameStamp()->setFrameNumber(number);
            view->cull();
            gpu.sealFrame(number);
            value.mRing->begin(slot);
            gpu.recordFrame(number, slot);
            value.mRing->submit({}, {});
            value.mDevice->waitIdle();
        };

        osg::ref_ptr<osg::Geometry> first = makeTriangles(2040);
        ASSERT_NE(gpu.getMesh(*first), GpuScene::sInvalid);
        frame(10, 0);
        // Past the arena and a 4 MiB budget's grow limit.
        const auto capacity = static_cast<unsigned int>(device.mVertex.mCapacity / sizeof(SceneUtil::PackedVertex));
        osg::ref_ptr<osg::Geometry> second = makeTriangles((capacity + 9363) / 3 * 3 + 3);
        const GpuScene::Id mesh = gpu.getMesh(*second);
        ASSERT_NE(mesh, GpuScene::sInvalid);
        gpu.setTextureBudget(4);
        frame(11, 1);
        EXPECT_TRUE(GpuSceneVkFixture::meshFailed(gpu, mesh));

        gpu.setTextureBudget(-1);
        frame(12, 0);
        GpuSceneVkFixture::update(gpu, 13);
        frame(13, 1);
        EXPECT_FALSE(GpuSceneVkFixture::meshFailed(gpu, mesh));
        EXPECT_EQ(gpu.state().mMeshRefusals, 0u);
    }

    TEST_F(MWRenderGpuSceneVk, builds_a_refused_terrain_chunk_later)
    {
        Device& value = shared();

        Scene scene(value);
        GpuScene& gpu = *scene.mScene;
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // The pool holds 256 KiB under a 1 MiB budget.
        gpu.setTextureBudget(1);
        GpuSceneVkFixture::resolveTextures(gpu, 0);
        GpuSceneVkFixture::update(gpu, 10);
        osg::ref_ptr<osg::Geometry> filler = makeTriangles(2340);
        ASSERT_NE(gpu.getMesh(*filler), GpuScene::sInvalid);

        osg::ref_ptr<Terrain::TerrainDrawable> terrain = new Terrain::TerrainDrawable;
        terrain->setVertexArray(new osg::Vec3Array(3));
        terrain->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 3));
        osg::ref_ptr<osg::StateSet> pass = new osg::StateSet;
        pass->setAttributeAndModes(program, osg::StateAttribute::ON);
        terrain->setPasses({ pass });
        osg::ref_ptr<osg::Node> chunk = gpu.createTerrainChunk(*terrain, osg::Vec3d(), false);
        auto* retry = dynamic_cast<GpuTerrainRetry*>(chunk.get());
        ASSERT_NE(retry, nullptr);
        EXPECT_EQ(retry->getNumChildren(), 0u);
        EXPECT_EQ(gpu.state().mMeshRefusals, 1u);

        // The filler is past its grace frames by then.
        osg::ref_ptr<osg::Group> root = new osg::Group;
        root->addChild(gpu.getNode());
        root->addChild(chunk);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        cullFrame(*root, *view, 20);
        ASSERT_EQ(retry->getNumChildren(), 1u);
        EXPECT_NE(dynamic_cast<GpuChunkNode*>(retry->getChild(0)), nullptr);
    }

    /// Triangles that count the index reads of each pack.
    class CountedTriangles : public osg::DrawArrays
    {
    public:
        explicit CountedTriangles(GLsizei count)
            : osg::DrawArrays(GL_TRIANGLES, 0, count)
        {
        }

        unsigned int index(unsigned int pos) const override
        {
            ++mReads;
            return osg::DrawArrays::index(pos);
        }

        mutable std::size_t mReads = 0;
    };

    TEST_F(MWRenderGpuSceneVk, packs_a_refused_capture_once)
    {
        Device& value = shared();

        Scene scene(value);
        GpuScene& gpu = *scene.mScene;
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        // A 4 MiB budget refuses inserts past 1 MiB.
        gpu.setTextureBudget(4);
        GpuSceneVkFixture::resolveTextures(gpu, 0);
        GpuSceneVkFixture::update(gpu, 10);
        constexpr unsigned int vertices = 2040;
        osg::ref_ptr<osg::Group> captured = new osg::Group;
        captured->getOrCreateStateSet()->setAttributeAndModes(program, osg::StateAttribute::ON);
        for (int i = 0; i < 4; ++i)
            captured->addChild(GpuSceneVkTest::makeTriangles(vertices, -50.f));
        osg::ref_ptr<osg::Geometry> refused = GpuSceneVkTest::makeTriangles(vertices, -50.f);
        osg::ref_ptr<CountedTriangles> triangles = new CountedTriangles(vertices);
        refused->setPrimitiveSet(0, triangles);
        captured->addChild(refused);
        gpu.capture(*captured, GpuProducer::Animation);
        osg::Group* root = gpu.getNode();
        root->addChild(captured);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        const auto frame = [&](unsigned int number) {
            cullFrame(*root, *view, number);
            const std::size_t recorded = GpuSceneVkFixture::dynamics(gpu, number).size();
            gpu.sealFrame(number);
            return recorded;
        };

        // Four held meshes fill the pool; the fifth waits.
        for (unsigned int number = 11; number < 20; ++number)
            frame(number);
        EXPECT_EQ(frame(20), 4u);
        EXPECT_EQ(gpu.state().mMeshRefusals, 10u);
        EXPECT_LE(triangles->mReads, vertices);

        // A larger budget takes it.
        gpu.setTextureBudget(8);
        GpuSceneVkFixture::resolveTextures(gpu, 0);
        EXPECT_EQ(frame(21), 5u);
        EXPECT_LE(triangles->mReads, 2 * vertices);
    }

    TEST_F(MWRenderGpuSceneVk, plays_toggles_on_prepared_pipelines)
    {
        Device& value = shared();

        // Local shadow slots keep the empty-slot variant apart.
        Scene scene(value, shadowDefines(1));
        osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
        ASSERT_NE(program, nullptr);
        TransparencySurface still = makeColdSurface(*program, 56.f, 0.5f);
        ASSERT_NE(addColdChunk(scene, still), nullptr);
        // A captured surface draws as a dynamic range.
        TransparencySurface moving = makeColdSurface(*program, 20.f, 0.25f);
        scene.mScene->capture(*moving.mRoot, GpuProducer::Animation);
        osg::Group* const root = scene.mScene->getNode();
        root->addChild(moving.mRoot);
        osg::ref_ptr<osgUtil::SceneView> view = makeCullView(*root);
        Clockwork::PipelineTable& table = *scene.mScene->pipelines();
        // Upgrades draw HDR targets; all off draws eight bits.
        const DepthTargets hdr = makeTargets(
            value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
        const DepthTargets classic = makeTargets(value, sTransparencyWidth, sTransparencyHeight, VK_FORMAT_D32_SFLOAT);
        unsigned int frame = 0;
        // Discovery rounds draw with Hi-Z until nothing misses.
        const auto discover = [&](const DepthTargets& targets) {
            Clockwork::PassProfile profile;
            profile.mColourFormat = targets.mColour.mFormat;
            profile.mDepthFormat = targets.mDepth.mFormat;
            profile.mPrepass = true;
            scene.mScene->setPassProfile(profile);
            scene.mPipelines = Clockwork::PipelineMode::Defer;
            scene.mScene->postTwins(true);
            bool settled = false;
            for (int round = 0; round < 32 && !settled; ++round)
            {
                drawGameFrame(value, scene, *root, *view, frame++, targets, true);
                scene.mScene->prepareProfile();
                const std::size_t missed = scene.mScene->takeMisses() + scene.mScene->takeTwinWaits();
                waitBuilt(table);
                settled = missed == 0 && table.progress().pending() == 0 && !scene.mScene->twinsPending();
            }
            scene.mScene->postTwins(false);
            scene.mPipelines = Clockwork::PipelineMode::Async;
            return settled;
        };
        // Game frames switch Hi-Z off and on without compiling.
        const auto play = [&](const DepthTargets& targets, const char* step) {
            SCOPED_TRACE(step);
            const auto misses = Clockwork::CompileScope::misses();
            const std::size_t queued = table.progress().mQueued;
            {
                const Clockwork::CompileScope gameplay(Clockwork::Compiles::Reported);
                for (const bool hiZ : { true, false, true, false })
                    EXPECT_EQ(drawGameFrame(value, scene, *root, *view, frame++, targets, hiZ), hiZ ? 4u : 2u)
                        << "Hi-Z " << hiZ;
            }
            EXPECT_EQ(Clockwork::CompileScope::misses(), misses);
            EXPECT_EQ(table.progress().mQueued, queued);
        };
        const auto flipLighting = [&] {
            Shader::ShaderManager::DefineMap globals = scene.mShaders.getGlobalDefines();
            globals["forcePPL"] = globals["forcePPL"] == "1" ? "0" : "1";
            scene.mShaders.setGlobalDefines(globals);
        };

        ASSERT_TRUE(discover(hdr));
        play(hdr, "upgrades on");
        flipLighting();
        ASSERT_TRUE(discover(hdr));
        play(hdr, "lighting off");
        flipLighting();
        ASSERT_TRUE(discover(classic));
        play(classic, "all off");
        dropTargets(value, hdr);
        dropTargets(value, classic);
    }
}
