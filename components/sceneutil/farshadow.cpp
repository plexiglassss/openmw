#include "farshadow.hpp"

#include <bit>
#include <cmath>
#include <utility>

#include <osg/BoundingBox>
#include <osg/Vec2d>
#include <osgUtil/CullVisitor>

#include "worldshadows.hpp"

namespace
{
    // Seconds a caster change waits for uploads.
    constexpr double sSettle = 0.5;
    // Frames a culled tile may still be dropped.
    constexpr unsigned int sInFlight = 4;
    constexpr int sTiles = SceneUtil::FarShadowMap::sTiles;
    constexpr unsigned int sAllTiles = (1u << (sTiles * sTiles)) - 1u;

    /// One tile's share of a whole map's box.
    osg::Matrixd tileProjection(const osg::Matrixd& projection, int tile)
    {
        constexpr double step = 2. / sTiles;
        const double x = -1. + step * (tile % sTiles + 0.5);
        const double y = -1. + step * (tile / sTiles + 0.5);
        // The tile's square fills the clip square.
        return projection * osg::Matrixd::translate(-x, -y, 0.) * osg::Matrixd::scale(sTiles, sTiles, 1.);
    }
}

namespace SceneUtil
{
    FarShadowMap::FarShadowMap(const char* tag)
        : mCamera(new osg::Camera)
    {
        mCamera->setName("FarShadowCamera");
        mCamera->setUserValue(tag, true);
        // Paged chunks keep the player's level of detail.
        mCamera->setReferenceFrame(osg::Camera::ABSOLUTE_RF_INHERIT_VIEWPOINT);
        mCamera->setRenderOrder(osg::Camera::PRE_RENDER, 0);
        mCamera->setRenderTargetImplementation(osg::Camera::FRAME_BUFFER_OBJECT);
        mCamera->setImplicitBufferAttachmentMask(0, 0);
        mCamera->setClearMask(0);
        mCamera->setComputeNearFarMode(osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR);
        mCamera->setCullingMode(osg::CullSettings::VIEW_FRUSTUM_CULLING | osg::CullSettings::SMALL_FEATURE_CULLING);
    }

    void FarShadowMap::configure(const Settings& settings)
    {
        mSettings = settings;
        setReach(settings.mReach);
    }

    void FarShadowMap::setCasterScene(osg::Node* node, unsigned int mask)
    {
        mCasterScene = node;
        mCamera->setCullMask(mask);
        mCamera->removeChildren(0, mCamera->getNumChildren());
        if (node != nullptr)
            mCamera->addChild(node);
    }

    void FarShadowMap::aim(const osg::Vec3d& centre, const osg::Vec3d& lightDir, float reach, int size,
        const osg::Vec2d& heights, osg::Matrixd& view, osg::Matrixd& projection)
    {
        const osg::Vec3d up = std::abs(lightDir.z()) > 0.99 ? osg::Vec3d(0, 1, 0) : osg::Vec3d(0, 0, 1);
        // Light space ignores the centre, so texels stay put.
        view = osg::Matrixd::lookAt(osg::Vec3d(), lightDir, up);
        osg::BoundingBoxd box;
        for (int corner = 0; corner < 8; ++corner)
            box.expandBy(
                osg::Vec3d(centre.x() + ((corner & 1) != 0 ? reach : -reach),
                    centre.y() + ((corner & 2) != 0 ? reach : -reach), (corner & 4) != 0 ? heights.y() : heights.x())
                * view);
        const double texelX = (box.xMax() - box.xMin()) / (size - 1);
        const double texelY = (box.yMax() - box.yMin()) / (size - 1);
        const double left = std::floor(box.xMin() / texelX) * texelX;
        const double bottom = std::floor(box.yMin() / texelY) * texelY;
        projection
            = osg::Matrixd::ortho(left, left + texelX * size, bottom, bottom + texelY * size, -box.zMax(), -box.zMin());
    }

    void FarShadowMap::setChangeProbe(ChangeProbe probe)
    {
        mChanges = std::move(probe);
    }

    unsigned int FarShadowMap::refresh()
    {
        mPending = 0;
        mRefresh = true;
        return mCycle + 1;
    }

    bool FarShadowMap::jumped(const osg::Vec3d& eye) const
    {
        const osg::Vec2d moved(eye.x() - mCentre.x(), eye.y() - mCentre.y());
        return mCycle == 0 || moved.length() > mSettings.mJump * mSettings.mReach;
    }

    bool FarShadowMap::due(const osg::Vec3d& eye, const osg::Vec3d& lightDir, double time)
    {
        if (mCycle == 0 || mDrawn.mMapSize != mSettings.mMapSize || mDrawn.mReach != mSettings.mReach)
            return true;
        // A small angle equals its sine.
        if ((lightDir ^ mLight).length() > mSettings.mSunStep || lightDir * mLight < 0.)
            return true;
        const osg::Vec2d moved(eye.x() - mCentre.x(), eye.y() - mCentre.y());
        if (moved.length() > mSettings.mRecentre * mSettings.mReach)
            return true;
        if (!mChanges || mChanges() == mRevision)
            return false;
        if (mChangeTime < 0.)
            mChangeTime = time;
        return time - mChangeTime >= sSettle;
    }

    void FarShadowMap::cull(
        osgUtil::CullVisitor& cv, const osg::Vec3d& lightDir, osg::StateSet& casting, osg::StateSet& bin)
    {
        const unsigned int frame = cv.getTraversalNumber();
        if (!getMode() || mCasterScene == nullptr || frame == mCullFrame)
            return;
        mCullFrame = frame;
        std::erase_if(mCulled, [&](const Culled& culled) { return culled.mFrame + sInFlight < frame; });
        const osg::Vec3d eye = cv.getEyeLocal();
        const double time = cv.getFrameStamp() != nullptr ? cv.getFrameStamp()->getReferenceTime() : 0.;
        // A jump leaves the map nothing to show.
        const bool jump = jumped(eye);
        const bool spaced = time - mCycleTime >= mSettings.mGap;
        if (mRefresh || jump || (mPending == 0 && spaced && due(eye, lightDir, time)))
        {
            mWhole = mRefresh || jump;
            mDrawn = mSettings;
            const bool around = mDrawn.mBelow > 0.f || mDrawn.mAbove > 0.f;
            const osg::Vec2d heights
                = around ? osg::Vec2d(eye.z() - mDrawn.mBelow, eye.z() + mDrawn.mAbove) : osg::Vec2d(sLowest, sHighest);
            aim(eye, lightDir, mDrawn.mReach, mDrawn.mMapSize, heights, mView, mProjection);
            mLight = lightDir;
            mCentre = eye;
            mRevision = mChanges ? mChanges() : 0;
            mChangeTime = -1.;
            mPending = sAllTiles;
            ++mCycle;
            mRefresh = false;
        }
        if (mPending == 0)
            return;
        const int tile = mWhole ? sWhole : std::countr_zero(mPending);
        mPending = mWhole ? 0 : mPending & ~(1u << tile);
        mWhole = false;
        // The gap runs from a redraw's last tile.
        if (mPending == 0)
            mCycleTime = time;
        mCulled.push_back({ frame, mCycle, tile });
        mCamera->setViewMatrix(mView);
        mCamera->setProjectionMatrix(tile == sWhole ? mProjection : tileProjection(mProjection, tile));
        // Tiles and the whole map drop the same small casters.
        const float smallest = cv.getSmallFeatureCullingPixelSize();
        mCamera->setSmallFeatureCullingPixelSize(tile == sWhole ? smallest / sTiles : smallest);
        mCamera->setViewport(0, 0, mDrawn.mMapSize, mDrawn.mMapSize);
        mCamera->setUserValue(sFarTileTag, tile);
        mCamera->setUserValue(sFarCycleTag, mCycle);
        mCamera->setUserValue(sFarProjectionTag, mProjection);
        if (mCamera->getCullCallback() == nullptr)
            mCamera->setCullCallback(new ShadowBinCallback(&bin));
        cv.pushStateSet(&casting);
        mCamera->accept(cv);
        cv.popStateSet();
    }

    void FarShadowMap::discardFrame(unsigned int frame)
    {
        // Older refreshes are drawn over anyway.
        for (const Culled& culled : mCulled)
            if (culled.mFrame == frame && culled.mCycle == mCycle)
            {
                mWhole = mWhole || culled.mTile == sWhole;
                mPending |= culled.mTile == sWhole ? sAllTiles : 1u << culled.mTile;
            }
        std::erase_if(mCulled, [&](const Culled& culled) { return culled.mFrame == frame; });
    }
}
