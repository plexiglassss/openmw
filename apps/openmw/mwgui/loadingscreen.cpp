#include "loadingscreen.hpp"

#include <algorithm>
#include <cstdlib>
#include <array>
#include <atomic>
#include <limits>

#include <osgViewer/Viewer>

#include <osg/Texture2D>

#include <MyGUI_Gui.h>
#include <MyGUI_ScrollBar.h>
#include <MyGUI_TextBox.h>
#include <MyGUI_UString.h>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/loading.hpp>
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

#include "backgroundimage.hpp"

namespace MWGui
{

    LoadingScreen::LoadingScreen(Resource::ResourceSystem* resourceSystem, osgViewer::Viewer* viewer)
        : WindowBase("openmw_loading_screen.layout")
        , mResourceSystem(resourceSystem)
        , mViewer(viewer)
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
        mPendingCaptionOrRange = true;
        mImportantLabel = important;

        mLoadingText->setCaptionWithReplacing(label);
        int padding = mLoadingBox->getWidth() - mLoadingText->getWidth();
        MyGUI::IntSize size(mLoadingText->getTextSize().width + padding, mLoadingBox->getHeight());
        size.width = std::max(300, size.width);
        mLoadingBox->setSize(size);

        if (MWBase::Environment::get().getWindowManager()->getMessagesCount() > 0)
            mLoadingBox->setPosition(mMainWidget->getWidth() / 2 - mLoadingBox->getWidth() / 2,
                mMainWidget->getHeight() / 2 - mLoadingBox->getHeight() / 2);
        else
            mLoadingBox->setPosition(mMainWidget->getWidth() / 2 - mLoadingBox->getWidth() / 2,
                mMainWidget->getHeight() - mLoadingBox->getHeight() - 8);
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

        mLoadingOnTime = mTimer.time_m();
        mLastDrawCost = 0.0;
        mLastPollTime = mLoadingOnTime;
        mPendingCaptionOrRange = true;
        mCoalesced = mProgressPolls = 0;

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

        mShowWallpaper = MWBase::Environment::get().getStateManager()->getState() == MWBase::StateManager::State_NoGame;

        if (mShowWallpaper)
        {
            changeWallpaper();
        }

        MWBase::Environment::get().getWindowManager()->pushGuiMode(mShowWallpaper ? GM_LoadingWallpaper : GM_Loading);
    }

    void LoadingScreen::loadingOff()
    {
        if (--mNestedLoadingCount > 0)
            return;

        if (mLastRenderTime < mLoadingOnTime)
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

        if (mCoalesced)
            Log(Debug::Info) << "Adaptive progress: coalesced=" << mCoalesced << " polls=" << mProgressPolls;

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
        mPendingCaptionOrRange = true;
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
        draw(false, true);
    }

    void LoadingScreen::increaseProgress(size_t increase)
    {
        size_t value = mProgress + increase;
        value = std::min(value, mProgressBar->getScrollRange() - 1);
        mProgress = value;
        draw(false, true);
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

        // The window may hold any of the previous frames, so a copy of the frame drawn right before this one is kept
        const unsigned int frame = mViewer->getFrameStamp()->getFrameNumber();
        if (mCopiedFrame != frame - 1)
            mCopyBeforeGui->request(frame);

        mSplashImage->setBackgroundImage({});
        mSplashImage->setVisible(false);

        mSceneImage->setRenderItemTexture(mGuiTexture.get());
        // The widget is Y-down, the RTT image is Y-up, so this UV is inverted
        mSceneImage->getSubWidgetMain()->_setUVSet(MyGUI::FloatRect(0.f, 1.f, 1.f, 0.f));
        mSceneImage->setVisible(true);
    }

    void LoadingScreen::copyNextFrame()
    {
        mCopiedFrame = mViewer->getFrameStamp()->getFrameNumber();
        mCopyAfterGui->request(*mCopiedFrame);
    }

    void LoadingScreen::refresh(bool force)
    {
        if (mNestedLoadingCount > 0)
            draw(force);
    }

    void LoadingScreen::draw(bool force, bool progressOnly)
    {
        if (!force && !needToDrawLoadingScreen())
            return;

        // Preserve the first eligible paint, caption and range changes, completion,
        // wallpaper changes and explicit refreshes. Only pace intermediate progress
        // if the previous draw cost more than a full frame. Do not sleep.
        static const bool adaptive = [] {
            const char* value = std::getenv("OPENMW_ADAPTIVE_PROGRESS");
            return !value || value[0] != '0' || value[1] != '\0';
        }();
        const double start = mTimer.time_m();
        if (adaptive && progressOnly && !force && mNestedLoadingCount > 0
            && !mPendingCaptionOrRange && mLastRenderTime > mLoadingOnTime
            && mProgress > 0 && mProgress + 1 < mProgressBar->getScrollRange()
            && (!mShowWallpaper || start <= mLastWallpaperChangeTime + 5000.0))
        {
            const double interval = 1000.0 / getTargetFrameRate();
            if (mLastDrawCost > interval && start - mLastRenderTime < std::min(50.0, 1.5 * mLastDrawCost))
            {
                ++mCoalesced;
                if (start - mLastPollTime > interval)
                {
                    Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::LoadingInput);
                    mLastPollTime = start;
                    ++mProgressPolls;
                    MWBase::Environment::get().getInputManager()->update(0, true, true);
                    mLastPollTime = mTimer.time_m();
                }
                return;
            }
        }

        Diagnostics::Loading::Timer drawTiming(Diagnostics::Loading::Stage::LoadingDraw);
        mPendingCaptionOrRange = false;
        // The widget gets the latest counter value on the next presented frame.
        mProgressBar->setScrollPosition(0);
        mProgressBar->setTrackSize(static_cast<int>(
            mProgress / static_cast<float>(mProgressBar->getScrollRange()) * mProgressBar->getLineSize()));

        if (mShowWallpaper && mTimer.time_m() > mLastWallpaperChangeTime + 5000 * 1)
        {
            mLastWallpaperChangeTime = mTimer.time_m();
            changeWallpaper();
        }

        if (!mShowWallpaper && mLastRenderTime < mLoadingOnTime)
        {
            showFrameCopy();
        }

        {
            Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::LoadingInput);
            MWBase::Environment::get().getInputManager()->update(0, true, true);
        }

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
        {
            Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::LoadingEvent);
            mViewer->eventTraversal();
        }
        {
            Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::LoadingUpdate);
            mViewer->updateTraversal();
        }
        {
            Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::LoadingRender);
            mViewer->renderingTraversals();
        }
        {
            Diagnostics::Loading::Timer timing(Diagnostics::Loading::Stage::LoadingAdvance);
            mViewer->advance(mViewer->getFrameStamp()->getSimulationTime());
        }

        mLastRenderTime = mTimer.time_m();
        mLastDrawCost = mLastRenderTime - start;
        mLastPollTime = mLastRenderTime;
    }

}
