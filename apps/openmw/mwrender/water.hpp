#ifndef OPENMW_MWRENDER_WATER_H
#define OPENMW_MWRENDER_WATER_H

#include <memory>
#include <vector>

#include <osg/Vec2f>
#include <osg/Vec3d>
#include <osg/Vec3f>
#include <osg/ref_ptr>

#include <components/esm/refid.hpp>
#include <components/sceneutil/waterwind.hpp>
#include <components/settings/settings.hpp>
#include <components/vfs/pathutil.hpp>

namespace osg
{
    class Group;
    class PositionAttitudeTransform;
    class Drawable;
    class Geometry;
    class Node;
    class Callback;
    class Texture2D;
}

namespace osgUtil
{
    class IncrementalCompileOperation;
}

namespace Resource
{
    class ResourceSystem;
}

namespace MWWorld
{
    class CellStore;
    class Ptr;
}

namespace Fallback
{
    class Map;
}

namespace MWRender
{

    class Reflection;
    class RippleSimulation;
    class RainSettingsUpdater;
    class Ripples;
    class TerrainStorage;

    /// Water rendering
    class Water
    {
        osg::ref_ptr<RainSettingsUpdater> mRainSettingsUpdater;

        osg::ref_ptr<osg::Group> mParent;
        osg::ref_ptr<osg::Group> mSceneRoot;
        osg::ref_ptr<osg::PositionAttitudeTransform> mWaterNode;
        osg::ref_ptr<osg::Geometry> mWaterGeom;
        osg::ref_ptr<osg::Geometry> mFlatWaterGeom;
        int mWaveMeshQuality = 0;
        SceneUtil::WaterWindState mWindState;
        osg::ref_ptr<osg::Texture2D> mShoreDepthMap;
        osg::Vec2f mShoreOrigin;
        int mShoreCellX = 0;
        int mShoreCellY = 0;
        float mShoreWaterLevel = 0.f;
        Resource::ResourceSystem* mResourceSystem;
        osg::ref_ptr<osgUtil::IncrementalCompileOperation> mIncrementalCompileOperation;

        std::unique_ptr<RippleSimulation> mSimulation;

        osg::ref_ptr<Reflection> mReflection;
        osg::ref_ptr<Ripples> mRipples;

        bool mEnabled;
        bool mToggled;
        float mTop;
        bool mInterior;
        bool mShowWorld;

        osg::ref_ptr<osg::Callback> mCullCallback;
        osg::ref_ptr<osg::Callback> mShaderWaterStateSetUpdater;

        osg::Vec3f getSceneNodeCoordinates(int gridX, int gridY);
        void updateVisible();

        void createSimpleWaterStateSet(osg::Node* node, float alpha);

        void createShaderWaterStateSet(osg::Node* node);

        void updateWaterMaterial();

    public:
        Water(osg::Group* parent, osg::Group* sceneRoot, Resource::ResourceSystem* resourceSystem,
            osgUtil::IncrementalCompileOperation* ico);
        ~Water();

        void setCullCallback(osg::Callback* callback);

        void listAssetsToPreload(std::vector<VFS::Path::Normalized>& textures);

        void setEnabled(bool enabled);

        bool toggle();

        bool isVisible() const { return mEnabled && mToggled; }

        bool isUnderwater(const osg::Vec3f& pos) const;

        /// adds an emitter, position will be tracked automatically using its scene node
        void addEmitter(const MWWorld::Ptr& ptr, float scale = 1.f, float force = 1.f);
        void removeEmitter(const MWWorld::Ptr& ptr);
        void updateEmitterPtr(const MWWorld::Ptr& old, const MWWorld::Ptr& ptr);
        void emitRipple(const osg::Vec3f& pos);

        void removeCell(const MWWorld::CellStore* store); ///< remove all emitters in this cell

        void clearRipples();

        void changeCell(const MWWorld::CellStore* store);
        void setHeight(const float height);
        void setRainIntensity(const float rainIntensity);
        void updateWind(float baseWind, float dt, bool paused) { mWindState.update(baseWind, dt, paused); }
        bool isWindEnabled() const;
        float getWindStrength() const { return mWindState.getStrength(); }
        float getWindTime() const { return mWindState.getTime(); }

        void updateShoreTerrain(TerrainStorage& storage, const osg::Vec3d& camera, ESM::RefId worldspace);
        osg::Texture2D* getShoreDepthMap() const { return mShoreDepthMap.get(); }
        const osg::Vec2f& getShoreOrigin() const { return mShoreOrigin; }

        void update(float dt, bool paused);

        osg::Vec3d getPosition() const;

        float getHeight() const { return mTop; }
        float getWaveHeight() const;
        float getWaveFadeDistance() const;

        osg::Drawable* getDrawable() const;

        void processChangedSettings(const Settings::CategorySettingVector& settings);

        void showWorld(bool show);
    };

}

#endif
