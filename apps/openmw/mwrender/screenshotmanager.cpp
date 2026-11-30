#include "screenshotmanager.hpp"

#include <condition_variable>
#include <mutex>

#include <components/myguiplatform/myguirendermanager.hpp>
#include <components/stereo/multiview.hpp>
#include <components/stereo/stereomanager.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/world.hpp"

#include "postprocessor.hpp"

namespace MWRender
{

    class NotifyDrawCompletedCallback : public osg::Camera::DrawCallback
    {
    public:
        NotifyDrawCompletedCallback()
            : mDone(false)
            , mFrame(0)
        {
        }

        void operator()(osg::RenderInfo& renderInfo) const override
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (renderInfo.getState()->getFrameStamp()->getFrameNumber() >= mFrame && !mDone)
            {
                mDone = true;
                mCondition.notify_one();
            }
        }

        void waitTillDone()
        {
            std::unique_lock<std::mutex> lock(mMutex);
            if (mDone)
                return;
            mCondition.wait(lock);
        }

        void reset(unsigned int frame)
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mDone = false;
            mFrame = frame;
        }

        mutable std::condition_variable mCondition;
        mutable std::mutex mMutex;
        mutable bool mDone;
        unsigned int mFrame;
    };

    class ReadImageFromFramebufferCallback : public osg::Drawable::DrawCallback
    {
    public:
        ReadImageFromFramebufferCallback(osg::Image* image, int width, int height)
            : mWidth(width)
            , mHeight(height)
            , mImage(image)
        {
        }
        void drawImplementation(osg::RenderInfo& renderInfo, const osg::Drawable* /*drawable*/) const override
        {
            int screenW = static_cast<int>(renderInfo.getCurrentCamera()->getViewport()->width());
            int screenH = static_cast<int>(renderInfo.getCurrentCamera()->getViewport()->height());
            if (Stereo::getStereo())
            {
                auto eyeRes = Stereo::Manager::instance().eyeResolution();
                screenW = eyeRes.x();
                screenH = eyeRes.y();
            }
            double imageaspect = double(mWidth) / double(mHeight);
            int leftPadding = std::max(0, static_cast<int>(screenW - screenH * imageaspect) / 2);
            int topPadding = std::max(0, static_cast<int>(screenH - screenW / imageaspect) / 2);
            int width = screenW - leftPadding * 2;
            int height = screenH - topPadding * 2;

            mImage->readPixels(leftPadding, topPadding, width, height, GL_RGB, GL_UNSIGNED_BYTE);
            mImage->scaleImage(mWidth, mHeight, 1);
        }

    private:
        int mWidth;
        int mHeight;
        osg::ref_ptr<osg::Image> mImage;
    };

    ScreenshotManager::ScreenshotManager(osgViewer::Viewer* viewer)
        : mViewer(viewer)
        , mDrawCompleteCallback(new NotifyDrawCompletedCallback)
    {
    }

    ScreenshotManager::~ScreenshotManager() {}

    void ScreenshotManager::screenshot(osg::Image* image, int w, int h, osg::Image* withGui)
    {
        osg::Camera* camera = MWBase::Environment::get().getWorld()->getPostProcessor()->getHUDCamera();
        osg::ref_ptr<osg::Drawable> tempDrw = new osg::Drawable;
        tempDrw->setDrawCallback(new ReadImageFromFramebufferCallback(image, w, h));
        tempDrw->setCullingActive(false);
        tempDrw->getOrCreateStateSet()->setRenderBinDetails(100, "RenderBin",
            osg::StateSet::USE_RENDERBIN_DETAILS); // so its after all scene bins but before POST_RENDER gui camera
        camera->addChild(tempDrw);

        // The same frame, read again after the GUI camera.
        MyGUIPlatform::RenderManager* const gui = MyGUIPlatform::RenderManager::getInstancePtr();
        osg::Camera* guiCamera = withGui != nullptr && gui != nullptr ? gui->getGuiCamera() : nullptr;
        // The stats displays draw later, as their own cameras.
        if (guiCamera != nullptr)
            for (osg::Camera* const shown : mViewer->getCamera()->getGraphicsContext()->getCameras())
                if (shown->getRenderOrder() == osg::Camera::POST_RENDER && shown->getNodeMask() != 0
                    && shown->getRenderOrderNum() > guiCamera->getRenderOrderNum())
                    guiCamera = shown;
        osg::ref_ptr<osg::Drawable> guiDrw;
        if (guiCamera != nullptr)
        {
            guiDrw = new osg::Drawable;
            guiDrw->setDrawCallback(new ReadImageFromFramebufferCallback(withGui, w, h));
            guiDrw->setCullingActive(false);
            guiDrw->getOrCreateStateSet()->setRenderBinDetails(100, "RenderBin", osg::StateSet::USE_RENDERBIN_DETAILS);
            guiCamera->addChild(guiDrw);
        }

        // Ref https://gitlab.com/OpenMW/openmw/-/issues/6013
        // Stats cameras draw after the main one; wait for them.
        const bool stats = guiCamera != nullptr && guiCamera != gui->getGuiCamera();
        mDrawCompleteCallback->reset(mViewer->getFrameStamp()->getFrameNumber());
        mViewer->getCamera()->setFinalDrawCallback(stats ? nullptr : mDrawCompleteCallback.get());
        if (stats)
            guiCamera->setFinalDrawCallback(mDrawCompleteCallback);
        mViewer->eventTraversal();
        mViewer->updateTraversal();
        mViewer->renderingTraversals();
        mDrawCompleteCallback->waitTillDone();
        if (stats)
            guiCamera->setFinalDrawCallback(nullptr);

        // now that we've "used up" the current frame, get a fresh frame number for the next frame() following after the
        // screenshot is completed
        mViewer->advance(mViewer->getFrameStamp()->getSimulationTime());
        camera->removeChild(tempDrw);
        if (guiCamera != nullptr)
            guiCamera->removeChild(guiDrw);
    }
}
