#include "loadingscreen.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <limits>
#include <chrono>
#include <format>
#include <string>

#include <osgViewer/Viewer>

#include <osg/Texture2D>

#include <MyGUI_Gui.h>
#include <MyGUI_ScrollBar.h>
#include <MyGUI_TextBox.h>
#include <MyGUI_UString.h>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/identity.hpp>
#include <components/misc/pathhelpers.hpp>
#include <components/misc/rng.hpp>
#include <components/myguiplatform/myguirendermanager.hpp>
#include <components/myguiplatform/myguitexture.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/sceneutil/gameplaycompile.hpp>
#include <components/settings/values.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/inputmanager.hpp"
#include "../mwbase/statemanager.hpp"
#include "../mwbase/windowmanager.hpp"
#include "../mwbase/world.hpp"

#include "../mwrender/capture.hpp"
#include "../mwrender/renderingmanager.hpp"
#include "../mwrender/vismask.hpp"

#include "backgroundimage.hpp"

#ifdef __GLIBC__
#include <malloc.h>
#endif

namespace MWGui
{
    std::optional<HeapTrim> trimAfterLoad([[maybe_unused]] bool shown)
    {
#ifdef __GLIBC__
        // Loads without a screen happen in play.
        if (!shown)
            return std::nullopt;
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t before = Diagnostics::processMemory().mPrivate;
        malloc_trim(0);
        const std::uint64_t after = Diagnostics::processMemory().mPrivate;
        return HeapTrim{ std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(),
            static_cast<std::int64_t>(before) - static_cast<std::int64_t>(after) };
#else
        return std::nullopt;
#endif
    }

    LoadingScreen::LoadingScreen(Resource::ResourceSystem* resourceSystem, osgViewer::Viewer* viewer,
        std::function<void()> renderFrame, std::function<void(bool)> coverWindows)
        : WindowBase("openmw_loading_screen.layout")
        , mResourceSystem(resourceSystem)
        , mViewer(viewer)
        , mRenderFrame(std::move(renderFrame))
        , mCoverWindows(std::move(coverWindows))
        , mTargetFrameRate(120.0)
        , mLastWallpaperChangeTime(0.0)
        , mLastRenderTime(0.0)
        , mLoadingOnTime(0.0)
        , mImportantLabel(false)
        , mNestedLoadingCount(0)
        , mProgress(0)
        , mShowWallpaper(true)
    {
        getWidget(mLoadingText, "LoadingText");
        getWidget(mProgressBar, "ProgressBar");
        getWidget(mLoadingBox, "LoadingBox");
        getWidget(mSceneImage, "Scene");
        getWidget(mSplashImage, "Splash");

        mProgressBar->setScrollViewPage(1);

        findSplashScreens();
        addFrameCopyCallbacks();
    }

    LoadingScreen::~LoadingScreen() {}

    void LoadingScreen::findSplashScreens()
    {
        auto isSupportedExtension = [](const std::string_view& ext) {
            static const std::array<std::string, 7> supportedExtensions{ { "tga", "dds", "ktx", "png", "bmp", "jpeg",
                "jpg" } };
            return !ext.empty()
                && std::find(supportedExtensions.begin(), supportedExtensions.end(), ext) != supportedExtensions.end();
        };

        constexpr VFS::Path::NormalizedView splash("splash/");
        for (const auto& name : mResourceSystem->getVFS()->getRecursiveDirectoryIterator(splash))
        {
            if (isSupportedExtension(Misc::getFileExtension(name)))
                mSplashScreens.push_back(name);
        }
        if (mSplashScreens.empty())
            Log(Debug::Warning) << "Warning: no splash screens found!";
    }

    void LoadingScreen::setLabel(const std::string& label, bool important)
    {
        mImportantLabel = important;

        mLoadingText->setCaptionWithReplacing(label);
        int padding = mLoadingBox->getWidth() - mLoadingText->getWidth();
        MyGUI::IntSize size(mLoadingText->getTextSize().width + padding, mLoadingBox->getHeight());
        size.width = std::max(300, size.width);
        mLoadingBox->setSize(size);

        const bool messages = MWBase::Environment::get().getWindowManager()->getMessagesCount() > 0;
        if (messages && Diagnostics::runtime().mRendererEntry == "opengl")
            mLoadingBox->setPosition(mMainWidget->getWidth() / 2 - mLoadingBox->getWidth() / 2,
                mMainWidget->getHeight() / 2 - mLoadingBox->getHeight() / 2);
        else
        {
            // Vulkan keeps the bar at the bottom, below messages.
            const int margin = messages ? 0 : 8;
            mLoadingBox->setPosition(mMainWidget->getWidth() / 2 - mLoadingBox->getWidth() / 2,
                mMainWidget->getHeight() - mLoadingBox->getHeight() - margin);
        }
    }

    void LoadingScreen::setVisible(bool visible)
    {
        WindowBase::setVisible(visible);
        mSplashImage->setVisible(visible);
        mSceneImage->setVisible(visible);
    }

    double LoadingScreen::getTargetFrameRate() const
    {
        double frameRateLimit = MWBase::Environment::get().getFrameRateLimit();
        if (frameRateLimit > 0)
            return std::min(frameRateLimit, mTargetFrameRate);
        else
            return mTargetFrameRate;
    }

    // The draw thread may still be drawing an older frame when a copy is requested, so the request is a frame number
    class CopyFramebufferToTextureCallback : public osg::Camera::DrawCallback
    {
    public:
        CopyFramebufferToTextureCallback(osg::Texture2D* texture)
            : mTexture(texture)
        {
        }

        void operator()(osg::RenderInfo& renderInfo) const override
        {
            if (renderInfo.getState()->getFrameStamp()->getFrameNumber() != mFrame)
                return;

            const osg::Viewport* viewPort = renderInfo.getCurrentCamera()->getViewport();
            int w = static_cast<int>(viewPort->width());
            int h = static_cast<int>(viewPort->height());
            mTexture->copyTexImage2D(*renderInfo.getState(), 0, 0, w, h);
        }

        void request(unsigned int frame) { mFrame = frame; }

    private:
        std::atomic<unsigned int> mFrame = std::numeric_limits<unsigned int>::max();
        osg::ref_ptr<osg::Texture2D> mTexture;
    };

    void LoadingScreen::addFrameCopyCallbacks()
    {
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D;
        texture->setWrap(osg::Texture::WRAP_S, osg::Texture::CLAMP_TO_EDGE);
        texture->setWrap(osg::Texture::WRAP_T, osg::Texture::CLAMP_TO_EDGE);
        texture->setInternalFormat(GL_RGB);
        texture->setResizeNonPowerOfTwoHint(false);
        mTexture = texture;
        mGuiTexture = std::make_unique<MyGUIPlatform::OSGTexture>(texture);

        osg::Camera* guiCamera = MyGUIPlatform::RenderManager::getInstance().getCamera();
        mCopyBeforeGui = new CopyFramebufferToTextureCallback(texture);
        guiCamera->addPreDrawCallback(mCopyBeforeGui);
        mCopyAfterGui = new CopyFramebufferToTextureCallback(texture);
        guiCamera->addPostDrawCallback(mCopyAfterGui);
    }

    class DontComputeBoundCallback : public osg::Node::ComputeBoundingSphereCallback
    {
    public:
        osg::BoundingSphere computeBound(const osg::Node&) const override { return osg::BoundingSphere(); }
    };

    void LoadingScreen::loadingOn()
    {
        // Early-out if already on
        if (mNestedLoadingCount++ > 0 && mMainWidget->getVisible())
            return;

        MWRender::captureEvent("loading start", {});

        mLoadingOnTime = mTimer.time_m();
        mLongestPause = 0.0;

        // Assign dummy bounding sphere callback to avoid the bounding sphere of the entire scene being recomputed after
        // each frame of loading We are already using node masks to avoid the scene from being updated/rendered, but
        // node masks don't work for computeBound()
        mViewer->getSceneData()->setComputeBoundingSphereCallback(new DontComputeBoundCallback);

        if (osgUtil::IncrementalCompileOperation* ico = mViewer->getIncrementalCompileOperation())
        {
            if (auto* gameplay = dynamic_cast<SceneUtil::GameplayCompileOperation*>(ico))
                gameplay->setLoading(true);
            mOldIcoMin = ico->getMinimumTimeAvailableForGLCompileAndDeletePerFrame();
            mOldIcoMax = ico->getMaximumNumOfObjectsToCompilePerFrame();
        }

        setVisible(true);

        // A load's pipeline builds keep its screen.
        const MWRender::RenderingManager* const rendering
            = MWBase::Environment::get().getWorld()->getRenderingManager();
        const bool continued = rendering != nullptr && rendering->isLoadedSceneHidden();
        if (!continued)
            mShowWallpaper
                = MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame;

        if (mShowWallpaper && !continued)
            changeWallpaper();
        else if (mShowWallpaper)
            mSceneImage->setVisible(false);
        else
        {
            mSplashImage->setVisible(false);
            // Vulkan frames show this window before draw() first runs.
            mFrozen = freezeScene();
            if (mFrozen)
                showScene();
        }

        MWBase::Environment::get().getWindowManager()->pushGuiMode(mShowWallpaper ? GM_LoadingWallpaper : GM_Loading);
    }

    void LoadingScreen::loadingOff()
    {
        if (--mNestedLoadingCount > 0)
            return;

        mFrozen = false;
        MWRender::captureEvent("loading end", {});
        const double now = mTimer.time_m();
        mLongestPause = std::max(mLongestPause, now - std::max(mLastRenderTime, mLoadingOnTime));
        const bool shown = mLastRenderTime >= mLoadingOnTime;

        if (!shown)
        {
            // the loading was so fast that we didn't show loading screen at all
            // we may still want to show the label if the caller requested it
            if (mImportantLabel)
            {
                MWBase::Environment::get().getWindowManager()->messageBox(mLoadingText->getCaption().asUTF8());
                mImportantLabel = false;
            }
        }
        else
            mImportantLabel = false; // label was already shown on loading screen

        mViewer->getSceneData()->setComputeBoundingSphereCallback(nullptr);
        mViewer->getSceneData()->dirtyBound();

        setVisible(false);

        if (osgUtil::IncrementalCompileOperation* ico = mViewer->getIncrementalCompileOperation())
        {
            ico->setMinimumTimeAvailableForGLCompileAndDeletePerFrame(mOldIcoMin);
            ico->setMaximumNumOfObjectsToCompilePerFrame(mOldIcoMax);
            if (auto* gameplay = dynamic_cast<SceneUtil::GameplayCompileOperation*>(ico))
                gameplay->setLoading(false);
        }

        MWBase::Environment::get().getWindowManager()->removeGuiMode(GM_Loading);
        MWBase::Environment::get().getWindowManager()->removeGuiMode(GM_LoadingWallpaper);

        // Runs after the screen hides, before play resumes.
        const std::optional<HeapTrim> trim
            = Diagnostics::runtime().mRendererEntry == "opengl" ? std::nullopt : trimAfterLoad(shown);
        std::string heap;
        if (trim.has_value())
            heap = std::format(", heap trim {:.3f} s returned {} MiB", trim->mSeconds,
                trim->mReturnedBytes / (std::int64_t{ 1 } << 20));
        Log(Debug::Info) << "Loading took " << (now - mLoadingOnTime) / 1000.0 << " s, longest pause "
                         << mLongestPause / 1000.0 << " s" << heap;
    }

    void LoadingScreen::changeWallpaper()
    {
        if (!mSplashScreens.empty())
        {
            std::string const& randomSplash = mSplashScreens.at(Misc::Rng::rollDice(mSplashScreens.size()));

            // TODO: add option (filename pattern?) to use image aspect ratio instead of 4:3
            // we can't do this by default, because the Morrowind splash screens are 1024x1024, but should be displayed
            // as 4:3
            mSplashImage->setVisible(true);
            mSplashImage->setBackgroundImage(randomSplash, true, Settings::gui().mStretchMenuBackground);
        }
        mSceneImage->setBackgroundImage({});
        mSceneImage->setVisible(false);
    }

    void LoadingScreen::setProgressRange(size_t range)
    {
        mProgressBar->setScrollRange(range + 1);
        mProgress = 0;
    }

    void LoadingScreen::setProgress(size_t value)
    {
        // skip expensive update if there isn't enough visible progress
        if (mProgressBar->getWidth() <= 0
            || value - mProgress < mProgressBar->getScrollRange() / mProgressBar->getWidth())
            return;
        value = std::min(value, mProgressBar->getScrollRange() - 1);
        mProgress = value;
        draw();
    }

    void LoadingScreen::increaseProgress(size_t increase)
    {
        size_t value = mProgress + increase;
        value = std::min(value, mProgressBar->getScrollRange() - 1);
        mProgress = value;
        draw();
    }

    void LoadingScreen::drawLabel(const std::string& label, size_t progress, size_t range)
    {
        // A loading sequence draws its own frames.
        if (mNestedLoadingCount > 0)
            return;
        osg::Camera& camera = *mViewer->getCamera();
        osg::NodeVisitor& update = *mViewer->getUpdateVisitor();
        struct RestoreLabelState
        {
            LoadingScreen& mScreen;
            osg::Camera& mCamera;
            osg::NodeVisitor& mUpdate;
            const std::function<void(bool)>& mCoverWindows;
            const osg::Node::NodeMask mCull;
            const osg::Node::NodeMask mTraversal;
            const bool mVisible;
            bool mCovered = false;

            ~RestoreLabelState()
            {
                mCamera.setCullMask(mCull);
                mUpdate.setTraversalMask(mTraversal);
                if (mCovered)
                    mCoverWindows(false);
                mScreen.setVisible(mVisible);
            }
        } restore{ *this, camera, update, mCoverWindows, camera.getCullMask(), update.getTraversalMask(),
            mMainWidget->getVisible() };

        // A failed native frame must not leave the fallback renderer's windows
        // covered or its traversal restricted to the loading screen.
        setVisible(true);
        if (mShowWallpaper)
            mSceneImage->setVisible(false);
        else
        {
            mSplashImage->setVisible(false);
            // OpenGL copies its frame only inside a sequence.
            if (!freezeScene())
                return;
            showScene();
        }
        // Hide what a loading mode hides, without the mode.
        constexpr osg::Node::NodeMask gui = MWRender::Mask_GUI | MWRender::Mask_PreCompile;
        camera.setCullMask(gui);
        update.setTraversalMask(gui);
        restore.mCovered = true;
        mCoverWindows(true);
        setLabel(label, false);
        setProgressRange(range);
        setProgress(progress);
    }

    bool LoadingScreen::needToDrawLoadingScreen()
    {
        if (mTimer.time_m() <= mLastRenderTime + (1.0 / getTargetFrameRate()) * 1000.0)
            return false;

        // the minimal delay before a loading screen shows
        constexpr float initialDelay = 0.05f;

        bool alreadyShown = (mLastRenderTime > mLoadingOnTime);
        double diff = (mTimer.time_m() - mLoadingOnTime);

        if (!alreadyShown)
        {
            // bump the delay by the current progress - i.e. if during the initial delay the loading
            // has almost finished, no point showing the loading screen now
            diff -= mProgress / static_cast<float>(mProgressBar->getScrollRange()) * 100.f;
        }

        if (!mShowWallpaper && diff < initialDelay * 1000)
            return false;
        return true;
    }

    void LoadingScreen::showFrameCopy()
    {
        // Copy the current framebuffer onto a texture and display that texture as the background image
        // Note, we could also set the camera to disable clearing and have the background image transparent,
        // but then we get shaking effects on buffer swaps.

        if (!freezeScene())
        {
            // The window can contain an older frame while its draw thread catches up.
            const unsigned int frame = mViewer->getFrameStamp()->getFrameNumber();
            if (mCopiedFrame != frame - 1)
                mCopyBeforeGui->request(frame);
        }
        showScene();
    }

    void LoadingScreen::showScene()
    {
        mSplashImage->setBackgroundImage({});
        mSplashImage->setVisible(false);

        mSceneImage->setRenderItemTexture(mGuiTexture.get());
        // The widget is Y-down, the RTT image is Y-up, so this UV is inverted.
        mSceneImage->getSubWidgetMain()->_setUVSet(MyGUI::FloatRect(0.f, 1.f, 1.f, 0.f));
        mSceneImage->setVisible(true);
    }

    bool LoadingScreen::freezeScene()
    {
        MWBase::World* const world = MWBase::Environment::get().getWorld();
        auto* const rendering = world != nullptr ? world->getRenderingManager() : nullptr;
#ifdef OPENMW_USE_VULKAN
        const unsigned int frame = mViewer->getFrameStamp()->getFrameNumber();
        if (rendering != nullptr && rendering->getClockwork() != nullptr
            && (mNativeCopiedFrame == frame || mNativeCopiedFrame == frame - 1))
            return true;
#endif
        return rendering != nullptr && rendering->freezeView(*mTexture);
    }

    void LoadingScreen::copyNextFrame()
    {
        mCopiedFrame = mViewer->getFrameStamp()->getFrameNumber();
        MWBase::World* const world = MWBase::Environment::get().getWorld();
        auto* rendering = world != nullptr ? world->getRenderingManager() : nullptr;
        if (rendering != nullptr && rendering->copyFrameToTexture(*mTexture, *mCopiedFrame, true))
            mNativeCopiedFrame = mCopiedFrame;
        else
        {
            mNativeCopiedFrame.reset();
            mCopyAfterGui->request(*mCopiedFrame);
        }
    }

    void LoadingScreen::refresh(bool force)
    {
        if (mNestedLoadingCount > 0)
            draw(force);
    }

    void LoadingScreen::draw(bool force)
    {
        if (!force && !needToDrawLoadingScreen())
            return;

        // Object insertion can report thousands of increments between two draws.
        // Keep the counter current, but change the widgets only for a frame that
        // will actually be presented. Graphics compilation and draw admission are
        // unchanged, including forced progress before blocking save/load work.
        mProgressBar->setScrollPosition(0);
        mProgressBar->setTrackSize(static_cast<int>(
            mProgress / static_cast<float>(mProgressBar->getScrollRange()) * mProgressBar->getLineSize()));

        if (mShowWallpaper && mTimer.time_m() > mLastWallpaperChangeTime + 5000 * 1)
        {
            mLastWallpaperChangeTime = mTimer.time_m();
            changeWallpaper();
        }

        if (!mShowWallpaper && !mFrozen && mLastRenderTime < mLoadingOnTime)
        {
            showFrameCopy();
        }

        mLongestPause = std::max(mLongestPause, mTimer.time_m() - std::max(mLastRenderTime, mLoadingOnTime));
        MWBase::Environment::get().getInputManager()->update(0, true, true);

        osg::Stats* const stats = mViewer->getViewerStats();
        const unsigned frameNumber = mViewer->getFrameStamp()->getFrameNumber();

        stats->setAttribute(frameNumber, "Loading", 1);

        mResourceSystem->reportStats(frameNumber, stats);
        if (osgUtil::IncrementalCompileOperation* ico = mViewer->getIncrementalCompileOperation())
        {
            ico->setMinimumTimeAvailableForGLCompileAndDeletePerFrame(1.f / getTargetFrameRate());
            ico->setMaximumNumOfObjectsToCompilePerFrame(1000);
        }

        // at the time this function is called we are in the middle of a frame,
        // so out of order calls are necessary to get a correct frameNumber for the next frame.
        // refer to the advance() and frame() order in Engine::go()
        mViewer->eventTraversal();
        // A viewer without a context stops at its events.
        if (Diagnostics::runtime().mRendererEntry != "opengl")
            mViewer->setDone(false);
        mViewer->updateTraversal();
        mRenderFrame();
        mViewer->advance(mViewer->getFrameStamp()->getSimulationTime());

        mLastRenderTime = mTimer.time_m();
    }

}
