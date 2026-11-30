#ifndef OPENMW_MWRENDER_GPUSCENEMATERIAL_H
#define OPENMW_MWRENDER_GPUSCENEMATERIAL_H

#include <memory>
#include <vector>

#include <osg/Program>
#include <osg/StateSet>
#include <osg/ref_ptr>

#include <components/shader/materialmode.hpp>

namespace osg
{
    class Node;
}

namespace Shader
{
    class ShaderManager;
}

namespace MWRender
{
    struct MaterialRecipe
    {
        osg::ref_ptr<osg::StateSet> mState;
        osg::ref_ptr<const osg::Program> mProgram;
        bool mGrass = false;
        bool mActor = false;
        bool mSky = false;
    };

    /// Recipe states shared across threads, keyed by content.
    class RecipeStates
    {
    public:
        RecipeStates();
        ~RecipeStates();

        struct Cache;
        std::unique_ptr<Cache> mCache;
    };

    osg::ref_ptr<osg::StateSet> copyMaterialState(const osg::StateSet& state);

    osg::ref_ptr<osg::StateSet> particleDepthState(
        const std::vector<const osg::StateSet*>& path, const osg::StateSet* currentState = nullptr);

    std::vector<MaterialRecipe> collectMaterials(const osg::Node& root, Shader::ShaderManager& shaders,
        Shader::MaterialMode mode, bool actor = false, bool grass = false,
        const std::vector<const osg::StateSet*>& inherited = {}, bool factoryDefaults = false,
        RecipeStates* shared = nullptr);

    /// Actor recipes, then first-person ones, from one traversal.
    std::vector<MaterialRecipe> collectActorMaterials(const osg::Node& root, Shader::ShaderManager& shaders,
        Shader::MaterialMode mode, const std::vector<const osg::StateSet*>& inherited, const osg::StateSet& firstPerson,
        RecipeStates* shared = nullptr);
} // namespace MWRender

#endif
