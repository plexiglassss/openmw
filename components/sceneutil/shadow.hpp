#ifndef COMPONENTS_SCENEUTIL_SHADOW_H
#define COMPONENTS_SCENEUTIL_SHADOW_H

#include <components/shader/shadermanager.hpp>

#include <osg/Array>
#include <osg/ref_ptr>

#include <vector>

namespace osg
{
    class Group;
    class Program;
    class StateSet;
}

namespace osgShadow
{
    class ShadowSettings;
    class ShadowedScene;
}

namespace Settings
{
    struct ShadowsCategory;
}

namespace SceneUtil
{
    struct CasterPrograms;
    class MWShadowTechnique;
    class LightManager;
    class LocalShadowManager;
    class WorldShadowManager;
    class FarShadowMap;

    class ShadowManager
    {
    public:
        static Shader::ShaderManager::DefineMap getShadowsDisabledDefines();

        static const ShadowManager& instance();

        explicit ShadowManager(const osg::ref_ptr<LightManager>& sceneRoot, const osg::ref_ptr<osg::Group>& rootNode,
            unsigned int outdoorShadowCastingMask, unsigned int indoorShadowCastingMask, unsigned int worldMask,
            const Settings::ShadowsCategory& settings, Shader::ShaderManager& shaderManager);
        ~ShadowManager();

        void setupShadowSettings(const Settings::ShadowsCategory& settings, Shader::ShaderManager& shaderManager);
        void setOutdoorShadowCastingMask(unsigned int mask);
        void setIndoorShadowCastingMask(unsigned int mask);

        void setupShaders(Shader::ShaderManager& shaderManager) const;

        CasterPrograms getCasterPrograms() const;

        void disableShadowsForStateSet(osg::StateSet& stateset) const;

        Shader::ShaderManager::DefineMap getShadowDefines(const Settings::ShadowsCategory& settings) const;

        void enableIndoorMode(const Settings::ShadowsCategory& settings);

        void enableOutdoorMode();

        /// Null on the OpenGL entry.
        LocalShadowManager* getLocalShadows();

        WorldShadowManager* getWorldShadows();
        FarShadowMap* getFarShadows();
        /// Null without the voxel sun bounce.
        FarShadowMap* getGiSun();

        /// The debug HUD's view frustum, world space.
        const osg::Vec3Array* getDebugFrustum(unsigned int traversalNumber) const;

    protected:
        static ShadowManager* sInstance;

        bool mEnableShadows;

        osg::ref_ptr<osgShadow::ShadowedScene> mShadowedScene;
        osg::ref_ptr<osgShadow::ShadowSettings> mShadowSettings;
        osg::ref_ptr<MWShadowTechnique> mShadowTechnique;

        unsigned int mOutdoorShadowCastingMask;
        unsigned int mIndoorShadowCastingMask;
    };
}

#endif // COMPONENTS_SCENEUTIL_SHADOW_H
