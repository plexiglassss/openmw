#ifndef MWGUI_LOADINGSCREEN_H
#define MWGUI_LOADINGSCREEN_H

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

#include <osg/Timer>
#include <osg/ref_ptr>

#include "windowbase.hpp"

#include <components/loadinglistener/loadinglistener.hpp>

namespace osg
{
    class Texture2D;
}

namespace osgViewer
{
    class Viewer;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWGui
{
    class BackgroundImage;
    class CopyFramebufferToTextureCallback;

    // Freed heap returned to the system after a load.
    struct HeapTrim
    {
        double mSeconds = 0.0;
        /// Private bytes before the trim minus after.
        std::int64_t mReturnedBytes = 0;
    };

    /// Trims after a shown screen; empty without glibc.
    std::optional<HeapTrim> trimAfterLoad(bool shown);

    class LoadingScreen : public WindowBase, public Loading::Listener
    {
    public:
        LoadingScreen(Resource::ResourceSystem* resourceSystem, osgViewer::Viewer* viewer,
            std::function<void()> renderFrame, std::function<void(bool)> coverWindows);
        virtual ~LoadingScreen();

        /// Overridden from Loading::Listener, see the Loading::Listener documentation for usage details
        void setLabel(const std::string& label, bool important) override;
        void loadingOn() override;
        void loadingOff() override;
        void refresh(bool force = false) override;
        void setProgressRange(size_t range) override;
        void setProgress(size_t value) override;
        void increaseProgress(size_t increase = 1) override;
        void drawLabel(const std::string& label, size_t progress, size_t range) override;

        void setVisible(bool visible) override;

        double getTargetFrameRate() const;

        void copyNextFrame();

    private:
        void findSplashScreens();
        bool needToDrawLoadingScreen();

        void addFrameCopyCallbacks();
        void showFrameCopy();

        /// Asks Vulkan for the last frame; false under OpenGL.
        bool freezeScene();

        /// Shows the frozen frame under the progress bar.
        void showScene();

        Resource::ResourceSystem* mResourceSystem;
        osg::ref_ptr<osgViewer::Viewer> mViewer;
        std::function<void()> mRenderFrame;
        /// Hides or restores the windows a loading mode hides.
        std::function<void(bool)> mCoverWindows;

        double mTargetFrameRate;

        double mLastWallpaperChangeTime;
        double mLastRenderTime;
        osg::Timer mTimer;
        double mLoadingOnTime;
        /// Milliseconds without window events while loading.
        double mLongestPause = 0.0;

        bool mImportantLabel;
        /// Vulkan holds the frame for this loading screen.
        bool mFrozen = false;

        int mNestedLoadingCount;

        size_t mProgress;

        bool mShowWallpaper;
        double mOldIcoMin = 0.0;
        unsigned int mOldIcoMax = 0;

        MyGUI::Widget* mLoadingBox;

        MyGUI::TextBox* mLoadingText;
        MyGUI::ScrollBar* mProgressBar;
        BackgroundImage* mSplashImage;
        BackgroundImage* mSceneImage;

        std::vector<std::string> mSplashScreens;

        osg::ref_ptr<osg::Texture2D> mTexture;
        osg::ref_ptr<CopyFramebufferToTextureCallback> mCopyBeforeGui;
        osg::ref_ptr<CopyFramebufferToTextureCallback> mCopyAfterGui;
        std::optional<unsigned int> mCopiedFrame;
        std::optional<unsigned int> mNativeCopiedFrame;
        std::unique_ptr<MyGUI::ITexture> mGuiTexture;

        void changeWallpaper();

        void draw(bool force = false);
    };

}

#endif
