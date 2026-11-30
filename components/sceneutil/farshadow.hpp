#ifndef OPENMW_COMPONENTS_SCENEUTIL_FARSHADOW_H
#define OPENMW_COMPONENTS_SCENEUTIL_FARSHADOW_H

#include <algorithm>
#include <functional>
#include <numbers>
#include <vector>

#include <osg/Camera>
#include <osg/Matrixd>
#include <osg/Vec3d>
#include <osg/ref_ptr>

namespace osgUtil
{
    class CullVisitor;
}

namespace SceneUtil
{
    /// The camera user values the far map's view carries.
    inline constexpr const char* sFarShadowTag = "clockworkFarShadow";
    inline constexpr const char* sFarTileTag = "clockworkFarTile";
    inline constexpr const char* sFarCycleTag = "clockworkFarCycle";
    /// The whole map's projection; the camera holds one tile's.
    inline constexpr const char* sFarProjectionTag = "clockworkFarProjection";
    /// The GI sun map's view carries this instead.
    inline constexpr const char* sGiSunTag = "clockworkGiSun";

    /// A coarse sun map of static casters past the cascades.
    class FarShadowMap
    {
    public:
        /// Tiles along each side; one draws per frame.
        static constexpr int sTiles = 3;
        /// The tile number of a whole map drawn at once.
        static constexpr int sWhole = sTiles * sTiles;
        /// Ten cells, where the terrain horizon also ends.
        static constexpr float sMaxReach = 81920.f;
        /// Land and statics stand between these heights.
        static constexpr double sLowest = -8192.;
        static constexpr double sHighest = 32768.;

        struct Settings
        {
            /// Texels across; zero turns the map off.
            int mMapSize = 0;
            /// World units the map covers around its centre.
            float mReach = 0.f;
            /// The cascades' reach; a shorter view needs no map.
            float mShadowDistance = 0.f;
            /// Sun travel that redraws, in radians.
            double mSunStep = 0.02 * std::numbers::pi / 180.;
            /// Share of the reach the player may move.
            double mRecentre = 1. / 16.;
            /// A move past this share redraws every tile at once.
            double mJump = 1. / 4.;
            /// Heights drawn round the centre; zero takes land's.
            float mBelow = 0.f;
            float mAbove = 0.f;
            /// Seconds from a redraw's last tile to the next.
            double mGap = 0.;
        };

        /// The count of static casters ever added.
        using ChangeProbe = std::function<unsigned int()>;

        /// @param tag The camera user value naming its view.
        explicit FarShadowMap(const char* tag = sFarShadowTag);

        void configure(const Settings& settings);
        /// Follows the viewing distance; a change redraws.
        void setReach(float reach) { mSettings.mReach = std::min(reach, sMaxReach); }
        /// @param mask What casts; moving actors never do.
        void setCasterScene(osg::Node* node, unsigned int mask);
        void setChangeProbe(ChangeProbe probe);

        /// Draws a tile when a refresh is due or running.
        /// @param lightDir Where sunlight travels, in world space.
        void cull(osgUtil::CullVisitor& cv, const osg::Vec3d& lightDir, osg::StateSet& casting, osg::StateSet& bin);

        /// The renderer dropped this frame; its tile draws again.
        void discardFrame(unsigned int frame);

        /// Redraws every tile in the next frame.
        unsigned int refresh();
        unsigned int cycle() const { return mCycle; }

        bool getMode() const { return mSettings.mMapSize > 0 && mSettings.mReach > mSettings.mShadowDistance; }

        /// The light view and box covering a region.
        /// @param heights The lowest and highest casters' heights.
        static void aim(const osg::Vec3d& centre, const osg::Vec3d& lightDir, float reach, int size,
            const osg::Vec2d& heights, osg::Matrixd& view, osg::Matrixd& projection);

    private:
        struct Culled
        {
            unsigned int mFrame = 0;
            unsigned int mCycle = 0;
            int mTile = 0;
        };

        bool due(const osg::Vec3d& eye, const osg::Vec3d& lightDir, double time);

        bool jumped(const osg::Vec3d& eye) const;

        osg::ref_ptr<osg::Camera> mCamera;
        osg::ref_ptr<osg::Node> mCasterScene;
        Settings mSettings;
        ChangeProbe mChanges;
        /// The newest refresh, drawn or drawing.
        Settings mDrawn;
        osg::Matrixd mView;
        osg::Matrixd mProjection;
        osg::Vec3d mLight;
        osg::Vec3d mCentre;
        unsigned int mCycle = 0;
        bool mRefresh = false;
        /// The next tile draw covers the whole map.
        bool mWhole = false;
        /// Tiles of the newest refresh still to draw.
        unsigned int mPending = 0;
        unsigned int mRevision = 0;
        /// When the casters first differed from the map.
        double mChangeTime = -1.;
        /// When the newest redraw's last tile was culled.
        double mCycleTime = 0.;
        unsigned int mCullFrame = ~0u;
        std::vector<Culled> mCulled;
    };
}

#endif
