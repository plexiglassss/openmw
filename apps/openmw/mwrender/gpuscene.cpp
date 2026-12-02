#include "gpusceneinternal.hpp"
#include "gpuscenematerial.hpp"
#include "renderbin.hpp"
#include "skyutil.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <components/nifosg/controller.hpp>
#include <components/nifosg/particle.hpp>
#include <map>
#include <mutex>
#include <osg/AutoTransform>
#include <osg/LOD>
#include <osg/MatrixTransform>
#include <osg/Switch>
#include <osg/UserDataContainer>
#include <osgParticle/Emitter>
#include <osgParticle/ModularProgram>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <typeinfo>
#include <vector>

#include <components/diagnostics/json.hpp>
#include <components/diagnostics/tracerecorder.hpp>
#include <components/sceneutil/mwshadowtechnique.hpp>
#include <components/sceneutil/statesetupdater.hpp>

namespace
{
    /// Emission luma that reads as self-lit, as surface.glsl.
    constexpr float sHeatGlow = 0.8f;
    /// A hot surface's shorter side, in units.
    constexpr double sHeatSpan = 128.;
    /// Its height as a share of that side.
    constexpr double sHeatFlat = 0.25;
    /// Haze height above the surface.
    constexpr double sHeatHeight = 160.;
    /// Fire particles start at least this size; torches stay below.
    constexpr double sFireSize = 35.;
    /// A fire's hot column, in particle sizes.
    constexpr double sFireWidth = 1.;
    constexpr double sFireHeight = 4.;

    void resetParticleSource(osg::Geometry& geometry)
    {
        auto& vertices = *static_cast<osg::Vec3Array*>(geometry.getVertexArray());
        vertices.clear();
        vertices.push_back(osg::Vec3f(-0.5f, -0.5f, 0.f));
        vertices.push_back(osg::Vec3f(0.5f, -0.5f, 0.f));
        vertices.push_back(osg::Vec3f(0.5f, 0.5f, 0.f));
        vertices.push_back(osg::Vec3f(-0.5f, 0.5f, 0.f));
        auto& normals = *static_cast<osg::Vec3Array*>(geometry.getNormalArray());
        normals.assign(1, osg::Vec3f(0.3f, 0.3f, 0.3f));
        auto& colors = *static_cast<osg::Vec4Array*>(geometry.getColorArray());
        colors.assign(4, osg::Vec4f(1.f, 1.f, 1.f, 1.f));
        auto& texCoords = *static_cast<osg::Vec2Array*>(geometry.getTexCoordArray(0));
        texCoords.clear();
        texCoords.push_back(osg::Vec2f(0.f, 0.f));
        texCoords.push_back(osg::Vec2f(1.f, 0.f));
        texCoords.push_back(osg::Vec2f(1.f, 1.f));
        texCoords.push_back(osg::Vec2f(0.f, 1.f));
        auto& draw = *static_cast<osg::DrawArrays*>(geometry.getPrimitiveSet(0));
        draw.setMode(GL_QUADS);
        draw.setFirst(0);
        draw.setCount(4);
        vertices.dirty();
        normals.dirty();
        colors.dirty();
        texCoords.dirty();
        draw.dirty();
        geometry.dirtyBound();
    }

    osg::ref_ptr<MWRender::GpuParticleSource> makeParticleSource()
    {
        osg::ref_ptr<MWRender::GpuParticleSource> geometry = new MWRender::GpuParticleSource;
        osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array;
        osg::ref_ptr<osg::Vec4Array> colors = new osg::Vec4Array;
        osg::ref_ptr<osg::Vec2Array> texCoords = new osg::Vec2Array;
        geometry->setVertexArray(vertices);
        geometry->setNormalArray(normals, osg::Array::BIND_OVERALL);
        geometry->setColorArray(colors, osg::Array::BIND_PER_VERTEX);
        geometry->setTexCoordArray(0, texCoords, osg::Array::BIND_PER_VERTEX);
        geometry->addPrimitiveSet(new osg::DrawArrays(GL_QUADS, 0, 0));
        geometry->setDataVariance(osg::Object::DYNAMIC);
        geometry->setUseDisplayList(false);
        geometry->getOrCreateStateSet()->setAttribute(new SceneUtil::AutoDepth(osg::Depth::LEQUAL, 0.0, 1.0, false),
            osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
        return geometry;
    }

    // An affine move peaks at a box corner.
    float cornerMotion(const osg::BoundingBox& box, const osg::Matrixd& from, const osg::Matrixd& to)
    {
        if (!box.valid())
            return std::numeric_limits<float>::infinity();
        double moved = 0.;
        for (unsigned int corner = 0; corner < 8; ++corner)
        {
            const osg::Vec3d point(box.corner(corner));
            moved = std::max(moved, (point * to - point * from).length());
        }
        return static_cast<float>(moved);
    }

    // The sky's weather name, else the nearest node name.
    std::string nearestName(const osg::Node& node)
    {
        std::string weather;
        if (node.getUserValue("weatherName", weather))
            return weather;
        const osg::Node* current = &node;
        for (int depth = 0; current != nullptr && depth < 8; ++depth)
        {
            if (!current->getName().empty())
                return current->getName();
            current = current->getNumParents() != 0 ? current->getParent(0) : nullptr;
        }
        return "unnamed";
    }

    void logWeatherFallback(const std::string& name, const char* fallback)
    {
        Log(Debug::Warning) << "Weather particles " << name << " run on the CPU: " << fallback;
    }
}

namespace MWRender
{
    osg::ref_ptr<osg::StateSet> particleDepthState(
        const std::vector<const osg::StateSet*>& path, const osg::StateSet* currentState)
    {
        const osg::StateSet::RefAttributePair* pair = resolvePair<osg::StateSet::RefAttributePair>(
            path, [](const osg::StateSet& state) { return state.getAttributePair(osg::StateAttribute::DEPTH); });
        const auto* resolved = pair != nullptr ? dynamic_cast<const osg::Depth*>(pair->first.get()) : nullptr;
        const auto* current = currentState != nullptr
            ? dynamic_cast<const osg::Depth*>(currentState->getAttribute(osg::StateAttribute::DEPTH))
            : nullptr;
        const osg::Depth::Function function = resolved != nullptr ? resolved->getFunction() : osg::Depth::LEQUAL;
        const double near = resolved != nullptr ? resolved->getZNear() : 0.0;
        const double far = resolved != nullptr ? resolved->getZFar() : 1.0;
        const bool sorted = std::none_of(path.begin(), path.end(), [](const osg::StateSet* state) {
            return state->useRenderBinDetails()
                && (state->getBinNumber() != RenderBin_Default || state->getBinName() != "RenderBin");
        });
        if (current != nullptr && current->getFunction() == function && current->getZNear() == near
            && current->getZFar() == far && !current->getWriteMask() && currentState->useRenderBinDetails() == sorted)
            return nullptr;

        osg::ref_ptr<osg::Depth> depth;
        if (resolved != nullptr)
            depth = new SceneUtil::AutoDepth(*resolved);
        else
            depth = new SceneUtil::AutoDepth;
        depth->setWriteMask(false);
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
        state->setAttribute(
            depth, osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
        if (sorted)
            state->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        return state;
    }

    namespace
    {
        /// Attribute types a material recipe keeps.
        bool materialAttribute(osg::StateAttribute::Type type)
        {
            switch (type)
            {
                case osg::StateAttribute::ALPHAFUNC:
                case osg::StateAttribute::BLENDFUNC:
                case osg::StateAttribute::BLENDEQUATION:
                case osg::StateAttribute::COLORMASK:
                case osg::StateAttribute::CULLFACE:
                case osg::StateAttribute::DEPTH:
                case osg::StateAttribute::FRONTFACE:
                case osg::StateAttribute::POLYGONMODE:
                case osg::StateAttribute::POLYGONOFFSET:
                case osg::StateAttribute::STENCIL:
                    return true;
                default:
                    return false;
            }
        }
    }

    osg::ref_ptr<osg::StateSet> copyMaterialState(const osg::StateSet& state)
    {
        osg::ref_ptr<osg::StateSet> result = new osg::StateSet;
        osg::StateSet::ModeList modes = state.getModeList();
        result->setModeList(modes);
        result->setDefineList(state.getDefineList());
        for (const auto& [type, attribute] : state.getAttributeList())
            if (materialAttribute(type.first))
                result->setAttribute(attribute.first.get(), attribute.second);
        result->setRenderingHint(state.getRenderingHint());
        if (state.useRenderBinDetails())
            result->setRenderBinDetails(state.getBinNumber(), state.getBinName(), state.getRenderBinMode());
        result->setNestRenderBins(state.getNestRenderBins());
        return result;
    }

    namespace
    {
        /// Recipe fields of a path, merged as StateSet::merge does.
        struct MaterialMerge
        {
            using Attribute = std::pair<osg::StateAttribute*, osg::StateAttribute::OverrideValue>;

            osg::StateSet::ModeList mModes;
            osg::StateSet::DefineList mDefines;
            std::vector<std::pair<osg::StateAttribute::TypeMemberPair, Attribute>> mAttributes;
            int mHint = osg::StateSet::DEFAULT_BIN;
            osg::StateSet::RenderBinMode mBinMode = osg::StateSet::INHERIT_RENDERBIN_DETAILS;
            int mBinNumber = 0;
            std::string mBinName;
            bool mNest = true;

            const osg::Program* program() const
            {
                const osg::StateAttribute::TypeMemberPair key(osg::StateAttribute::PROGRAM, 0);
                for (const auto& [type, attribute] : mAttributes)
                    if (type == key)
                        return dynamic_cast<const osg::Program*>(attribute.first);
                return nullptr;
            }

            void applyBin(const osg::StateSet& bin)
            {
                mHint = bin.getRenderingHint();
                mBinMode = bin.getRenderBinMode();
                mBinNumber = bin.getBinNumber();
                mBinName = bin.getBinName();
                mNest = bin.getNestRenderBins();
            }

            bool operator<(const MaterialMerge& other) const
            {
                const auto fields = [](const MaterialMerge& merge) {
                    return std::tie(merge.mModes, merge.mDefines, merge.mAttributes, merge.mHint, merge.mBinMode,
                        merge.mBinNumber, merge.mBinName, merge.mNest);
                };
                return fields(*this) < fields(other);
            }
        };

        // An OVERRIDE entry stays unless the incoming one is PROTECTED.
        bool takesIncoming(unsigned int current, unsigned int incoming)
        {
            return !(current & osg::StateAttribute::OVERRIDE) || (incoming & osg::StateAttribute::PROTECTED);
        }

        /// Equals mergeSurfaceState without uniforms or textures.
        MaterialMerge mergeMaterial(std::span<const osg::StateSet* const> path)
        {
            MaterialMerge result;
            for (const osg::StateSet* state : path)
            {
                for (const auto& [mode, value] : state->getModeList())
                {
                    const auto [found, inserted] = result.mModes.try_emplace(mode, value);
                    if (!inserted && takesIncoming(found->second, value))
                        found->second = value;
                }
                for (const auto& [type, attribute] : state->getAttributeList())
                {
                    if (type.first != osg::StateAttribute::PROGRAM && !materialAttribute(type.first))
                        continue;
                    const MaterialMerge::Attribute incoming(attribute.first.get(), attribute.second);
                    const auto found = std::find_if(result.mAttributes.begin(), result.mAttributes.end(),
                        [&](const auto& entry) { return entry.first == type; });
                    if (found == result.mAttributes.end())
                        result.mAttributes.emplace_back(type, incoming);
                    else if (takesIncoming(found->second.second, incoming.second))
                        found->second = incoming;
                }
                for (const auto& [name, define] : state->getDefineList())
                {
                    const auto [found, inserted] = result.mDefines.try_emplace(name, define);
                    if (!inserted && takesIncoming(found->second.second, define.second))
                        found->second = define;
                }
                if (result.mBinMode == osg::StateSet::INHERIT_RENDERBIN_DETAILS)
                {
                    result.mHint = state->getRenderingHint();
                    result.mBinMode = state->getRenderBinMode();
                    result.mBinNumber = state->getBinNumber();
                    result.mBinName = state->getBinName();
                }
            }
            if (const osg::StateSet* bin = surfaceBin(path))
                result.applyBin(*bin);
            std::sort(result.mAttributes.begin(), result.mAttributes.end());
            return result;
        }

        /// Equals copyMaterialState of the merged path.
        osg::ref_ptr<osg::StateSet> recipeState(const MaterialMerge& merged)
        {
            osg::ref_ptr<osg::StateSet> result = new osg::StateSet;
            osg::StateSet::ModeList modes = merged.mModes;
            result->setModeList(modes);
            result->setDefineList(merged.mDefines);
            for (const auto& [type, attribute] : merged.mAttributes)
                if (materialAttribute(type.first))
                    result->setAttribute(attribute.first, attribute.second);
            result->setRenderingHint(merged.mHint);
            if (merged.mBinMode != osg::StateSet::INHERIT_RENDERBIN_DETAILS)
                result->setRenderBinDetails(merged.mBinNumber, merged.mBinName, merged.mBinMode);
            result->setNestRenderBins(merged.mNest);
            return result;
        }

        /// Compares kept attributes by content, skipping the program.
        int compareAttributes(const MaterialMerge& left, const MaterialMerge& right)
        {
            using Iterator
                = std::vector<std::pair<osg::StateAttribute::TypeMemberPair, MaterialMerge::Attribute>>::const_iterator;
            const auto kept = [](Iterator it, Iterator end) {
                while (it != end && !materialAttribute(it->first.first))
                    ++it;
                return it;
            };
            Iterator l = kept(left.mAttributes.begin(), left.mAttributes.end());
            Iterator r = kept(right.mAttributes.begin(), right.mAttributes.end());
            while (l != left.mAttributes.end() && r != right.mAttributes.end())
            {
                if (l->first != r->first)
                    return l->first < r->first ? -1 : 1;
                if (const int content = l->second.first->compare(*r->second.first); content != 0)
                    return content;
                if (l->second.second != r->second.second)
                    return l->second.second < r->second.second ? -1 : 1;
                l = kept(std::next(l), left.mAttributes.end());
                r = kept(std::next(r), right.mAttributes.end());
            }
            if (l != left.mAttributes.end())
                return 1;
            return r != right.mAttributes.end() ? -1 : 0;
        }

        /// Orders merges by the recipe state they build.
        struct ContentLess
        {
            bool operator()(const MaterialMerge& left, const MaterialMerge& right) const
            {
                const auto fields = [](const MaterialMerge& merge) {
                    return std::tie(merge.mModes, merge.mDefines, merge.mHint, merge.mBinMode, merge.mBinNumber,
                        merge.mBinName, merge.mNest);
                };
                if (fields(left) != fields(right))
                    return fields(left) < fields(right);
                return compareAttributes(left, right) < 0;
            }
        };
    } // namespace

    struct RecipeStates::Cache
    {
        std::shared_mutex mMutex;
        // Keys point at attributes their states hold.
        std::map<MaterialMerge, osg::ref_ptr<osg::StateSet>, ContentLess> mStates;
    };

    RecipeStates::RecipeStates()
        : mCache(std::make_unique<Cache>())
    {
    }

    RecipeStates::~RecipeStates() = default;

    namespace
    {
        /// Reuses a state with equal content; builds it once.
        osg::ref_ptr<osg::StateSet> cachedState(RecipeStates::Cache& cache, const MaterialMerge& merged)
        {
            {
                const std::shared_lock lock(cache.mMutex);
                const auto found = cache.mStates.find(merged);
                if (found != cache.mStates.end())
                    return found->second;
            }
            osg::ref_ptr<osg::StateSet> state = recipeState(merged);
            MaterialMerge key = merged;
            std::erase_if(key.mAttributes, [](const auto& entry) { return !materialAttribute(entry.first.first); });
            const std::lock_guard lock(cache.mMutex);
            return cache.mStates.try_emplace(std::move(key), std::move(state)).first->second;
        }

        class MaterialVisitor final : public osg::NodeVisitor
        {
        public:
            MaterialVisitor(Shader::ShaderManager& shaders, Shader::MaterialMode mode, bool actor, bool grass,
                const std::vector<const osg::StateSet*>& inherited, bool factoryDefaults,
                const osg::StateSet* firstPerson = nullptr, RecipeStates* shared = nullptr)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mShaders(shaders)
                , mMode(mode)
                , mActor(actor)
                , mGrass(grass)
                , mStates(inherited)
                , mFactoryDefaults(factoryDefaults)
                , mFirstPerson(firstPerson)
                , mShared(shared)
                , mInherited(inherited.size())
            {
                setNodeMaskOverride(~0u);
            }

            void apply(osg::Node& node) override
            {
                const std::size_t depth = mStates.size();
                const auto defaults = pushStates(node);
                traverse(node);
                mStates.resize(depth);
            }

            void apply(osg::Drawable& drawable) override
            {
                const std::size_t depth = mStates.size();
                const auto defaults = pushStates(drawable);
                const bool particles = dynamic_cast<const osgParticle::ParticleSystem*>(&drawable) != nullptr;
                if (mFirstPerson != nullptr)
                {
                    const auto split = mStates.begin() + static_cast<std::ptrdiff_t>(mInherited);
                    mFirstPersonPath.assign(mStates.begin(), split);
                    mFirstPersonPath.push_back(mFirstPerson);
                    mFirstPersonPath.insert(mFirstPersonPath.end(), split, mStates.end());
                }
                osg::ref_ptr<osg::StateSet> particleState;
                osg::ref_ptr<osg::StateSet> firstPersonParticles;
                if (particles)
                {
                    particleState = particleDepthState(mStates);
                    mStates.push_back(particleState);
                    if (mFirstPerson != nullptr)
                    {
                        firstPersonParticles = particleDepthState(mFirstPersonPath);
                        mFirstPersonPath.push_back(firstPersonParticles);
                    }
                }
                const MaterialMerge merged = mergeMaterial(mStates);
                if (const osg::Program* program = merged.program())
                {
                    const osg::Geometry* geometry = partGeometry(drawable);
                    if (const auto* holder = dynamic_cast<const SceneUtil::RigGeometryHolder*>(&drawable))
                        geometry = holder->getSourceRigGeometry().get();
                    const bool sharedUv = geometry == nullptr || SceneUtil::sharesFirstUv(*geometry);
                    osg::ref_ptr<osg::Program> instanced
                        = mShaders.getInstancedProgram(*program, mMode, false, sharedUv);
                    // The GPU scene never draws programs without an instanced twin.
                    if (instanced != nullptr)
                    {
                        osg::ref_ptr<osg::StateSet> state = sharedState(*instanced, merged);
                        if (mFirstPerson != nullptr)
                            mFirstPersonRecipes.push_back(
                                { firstPersonState(*instanced, merged, state, particles), instanced, mGrass, mActor });
                        mRecipes.push_back({ std::move(state), instanced, mGrass, mActor });
                    }
                }
                mStates.resize(depth);
            }

            std::vector<MaterialRecipe> mRecipes;
            std::vector<MaterialRecipe> mFirstPersonRecipes;

        private:
            Shader::ShaderManager& mShaders;
            Shader::MaterialMode mMode;
            bool mActor;
            bool mGrass;
            std::vector<const osg::StateSet*> mStates;
            bool mFactoryDefaults;
            const osg::StateSet* mFirstPerson;
            RecipeStates* mShared;
            std::size_t mInherited;
            std::vector<const osg::StateSet*> mFirstPersonPath;
            using BuiltState = std::pair<const osg::Program*, osg::ref_ptr<osg::StateSet>>;
            std::map<MaterialMerge, std::vector<BuiltState>> mBuilt;

            // Identical recipes of one model share one state.
            osg::ref_ptr<osg::StateSet> sharedState(const osg::Program& program, const MaterialMerge& merged)
            {
                auto found = mBuilt.find(merged);
                if (found == mBuilt.end())
                    found = mBuilt.emplace(merged, std::vector<BuiltState>()).first;
                for (const BuiltState& built : found->second)
                    if (built.first == &program)
                        return built.second;
                osg::ref_ptr<osg::StateSet> state
                    = mShared != nullptr ? cachedState(*mShared->mCache, merged) : recipeState(merged);
                return found->second.emplace_back(&program, std::move(state)).second;
            }

            // The inserted state only moves bins; particles merge again.
            osg::ref_ptr<osg::StateSet> firstPersonState(const osg::Program& program, const MaterialMerge& merged,
                const osg::ref_ptr<osg::StateSet>& state, bool particles)
            {
                const osg::StateSet* bin = surfaceBin(mFirstPersonPath);
                if (!particles && bin == surfaceBin(mStates))
                    return state;
                if (particles || bin == nullptr)
                    return sharedState(program, mergeMaterial(mFirstPersonPath));
                MaterialMerge moved = merged;
                moved.applyBin(*bin);
                return sharedState(program, moved);
            }

            std::array<osg::ref_ptr<osg::StateSet>, 2> pushStates(osg::Node& node)
            {
                std::array<osg::ref_ptr<osg::StateSet>, 2> defaults;
                const std::array<osg::Callback*, 2> callbacks{ node.getUpdateCallback(),
                    node.asDrawable() == nullptr ? node.getCullCallback() : nullptr };
                for (std::size_t i = 0; mFactoryDefaults && i < callbacks.size(); ++i)
                    for (osg::Callback* callback = callbacks[i]; callback != nullptr;
                         callback = callback->getNestedCallback())
                        if (auto* updater = dynamic_cast<SceneUtil::StateSetUpdater*>(callback))
                        {
                            if (defaults[i] == nullptr)
                                defaults[i] = i == 0 && node.getStateSet() != nullptr
                                    ? new osg::StateSet(*node.getStateSet(), osg::CopyOp::DEEP_COPY_STATEATTRIBUTES)
                                    : new osg::StateSet;
                            updater->setDefaults(defaults[i]);
                        }
                const osg::StateSet* state = defaults[0] != nullptr ? defaults[0].get() : node.getStateSet();
                if (state != nullptr)
                    mStates.push_back(state);
                if (defaults[1] != nullptr)
                    mStates.push_back(defaults[1]);
                return defaults;
            }
        };
    } // namespace

    std::vector<MaterialRecipe> collectMaterials(const osg::Node& root, Shader::ShaderManager& shaders,
        Shader::MaterialMode mode, bool actor, bool grass, const std::vector<const osg::StateSet*>& inherited,
        bool factoryDefaults, RecipeStates* shared)
    {
        MaterialVisitor visitor(shaders, mode, actor, grass, inherited, factoryDefaults, nullptr, shared);
        const_cast<osg::Node&>(root).accept(visitor);
        return std::move(visitor.mRecipes);
    }

    std::vector<MaterialRecipe> collectActorMaterials(const osg::Node& root, Shader::ShaderManager& shaders,
        Shader::MaterialMode mode, const std::vector<const osg::StateSet*>& inherited, const osg::StateSet& firstPerson,
        RecipeStates* shared)
    {
        MaterialVisitor visitor(shaders, mode, true, false, inherited, false, &firstPerson, shared);
        const_cast<osg::Node&>(root).accept(visitor);
        std::vector<MaterialRecipe> result = std::move(visitor.mRecipes);
        result.insert(result.end(), std::make_move_iterator(visitor.mFirstPersonRecipes.begin()),
            std::make_move_iterator(visitor.mFirstPersonRecipes.end()));
        return result;
    }

    osg::Geometry& GpuParticleCallback::source(unsigned int frame) const
    {
        if (mFrame != frame)
        {
            mFrame = frame;
            mNext = 0;
        }
        if (mNext == mSources.size())
            mSources.push_back(makeParticleSource());
        GpuParticleSource& result = *mSources[mNext++];
        if (result.mBuilt)
        {
            resetParticleSource(result);
            result.mBuilt = false;
        }
        return result;
    }

    bool GpuParticleCallback::capturePath(GpuScene::ParticleEntry& entry, const osg::NodePath& path)
    {
        entry.mWorld = osg::computeLocalToWorld(path);
        entry.mStates.clear();
        const bool imperative
            = typeid(*entry.mSystem) == typeid(SceneUtil::ParticleSystem) && entry.mSystem->getEmissionCapacity() != 0;
        NifOsg::FlipController* flip = nullptr;
        const osg::StateSet* flipState = nullptr;
        std::size_t flipIndex = 0;
        bool supported = true;
        const auto anchor = std::find(path.begin(), path.end(), entry.mSchedule->mAnchor.get());
        for (auto node = anchor == path.end() ? path.begin() : std::next(anchor); node != path.end(); ++node)
        {
            const osg::StateSet* state = (*node)->getStateSet();
            const std::size_t index = entry.mStates.size();
            if (state != nullptr)
                entry.mStates.emplace_back(state);
            if (!imperative)
                continue;
            for (osg::Callback* callback = (*node)->getUpdateCallback(); callback != nullptr;
                 callback = callback->getNestedCallback())
            {
                auto* updater = dynamic_cast<SceneUtil::StateSetUpdater*>(callback);
                if (updater == nullptr)
                    continue;
                if (typeid(*updater) != typeid(NifOsg::FlipController) || flip != nullptr || state == nullptr)
                {
                    supported = false;
                    continue;
                }
                flip = static_cast<NifOsg::FlipController*>(updater);
                const auto source = flip->getSource();
                supported = supported && source != nullptr && typeid(*source) == typeid(SceneUtil::FrameTimeSource)
                    && flip->getFunction() == nullptr && !flip->getTextures().empty();
                flipState = state;
                flipIndex = index;
            }
        }
        if (!supported || flip == nullptr)
        {
            entry.mAnimation = nullptr;
            entry.mAnimationSource = nullptr;
            entry.mAnimationFrame = ~0u;
            return supported;
        }
        if (entry.mAnimation == nullptr || entry.mAnimationSource.get() != flip)
        {
            osg::ref_ptr<NifOsg::FlipController> controller
                = new NifOsg::FlipController(*flip, osg::CopyOp::SHALLOW_COPY);
            controller->setNestedCallback(nullptr);
            osg::ref_ptr<osg::Group> holder = new osg::Group;
            holder->setStateSet(new osg::StateSet(*flipState, osg::CopyOp::SHALLOW_COPY));
            holder->setUpdateCallback(controller);
            entry.mAnimation = std::move(holder);
            entry.mAnimationSource = flip;
            entry.mAnimationFrame = ~0u;
        }
        entry.mAnimationState = flipIndex;
        return true;
    }

    bool GpuParticleCallback::cull(osg::NodeVisitor* nv, osg::Drawable* drawable, osg::RenderInfo* renderInfo) const
    {
        if (mPrevious != nullptr)
        {
            const osg::DrawableCullCallback* callback = mPrevious->asDrawableCullCallback();
            if (callback != nullptr && callback->cull(nv, drawable, renderInfo))
                return true;
        }
        auto* particles = dynamic_cast<SceneUtil::ParticleSystem*>(drawable);
        osgUtil::CullVisitor* cv = nv->asCullVisitor();
        GpuScene* const scene = mScene.load(std::memory_order_acquire);
        if (particles == nullptr || cv == nullptr || scene == nullptr || !scene->isEnabled()
            || !particles->supportsGpu())
            return false;
        if (particles->getSimulation() == nullptr && drawable->isCullingActive()
            && cv->isCulled(drawable->getBoundingBox()))
            return true;
        osg::Geometry& geometry = source(cv->getFrameStamp()->getFrameNumber());
        if (!scene->record(*cv, geometry, true, *this, false, nullptr, particles))
            return false;
        if (cv->getComputeNearFarMode() != osg::CullSettings::DO_NOT_COMPUTE_NEAR_FAR
            && particles->getBoundingBox().valid())
            cv->updateCalculatedNearFar(*cv->getModelViewMatrix(), *particles);
        return true;
    }

    GpuScene::GpuScene(Shader::ShaderManager& shaderManager, osg::Stats& stats)
        : mShaderManager(shaderManager)
        , mStats(&stats)
    {
        mTextures = std::make_unique<Textures>();
        mRayState = std::make_shared<RayState>();
        mCaptureLife = std::make_shared<CaptureLife>();
        mCaptureLife->mScene = this;
        mParticleLife = std::make_shared<ParticleLife>();
        mParticleLife->mScene = this;
        mNode = new GpuSceneNode(this);
        mNode->setName("GpuScene");
        // Nested bins avoid the reserved stage bins.
        mOrderedNode = new osg::Group;
        mOrderedNode->setName("GpuSceneOrdered");
        mOrderedNode->setCullingActive(false);
        mOrderedNode->getOrCreateStateSet()->setRenderBinDetails(RenderBin_Default, "RenderBin");
        mNode->addChild(mOrderedNode);
    }

    GpuScene::ParticleSchedule::~ParticleSchedule()
    {
        setEnabled(false);
        for (auto& record : mNodes)
            setWeatherTail(*record.mNode, nullptr, record.mWeatherOperators);
    }

    void GpuScene::ParticleSchedule::begin(unsigned int frame)
    {
        if (mFrame == frame)
            return;
        mFrame = frame;
        mOrder.clear();
    }

    void GpuScene::ParticleSchedule::setEnabled(bool enabled)
    {
        for (const Node& record : mNodes)
        {
            if (enabled && GpuParticleRecorder::supports(*record.mNode))
                record.mNode->setCullCallback(record.mCallback);
            else if (!enabled && record.mCallback != nullptr && record.mNode->getCullCallback() == record.mCallback)
                record.mNode->setCullCallback(record.mCallback->getNestedCallback());
        }
    }

    GpuScene::~GpuScene()
    {
        disconnect();
    }

    std::size_t GpuScene::deviceTextureMib(std::size_t deviceBytes, bool shared)
    {
        const std::size_t mib = (deviceBytes >> 20) * 3 / 4;
        if (!shared || mib == 0)
            return mib;
        return std::min<std::size_t>(mib, 4096);
    }

    void GpuScene::setTextureBudget(int budget)
    {
        if (mTextures == nullptr)
            return;
        std::lock_guard<std::mutex> lock(mMutex);
        mTextures->setBudget(budget);
    }

    void GpuScene::closeParticleReader()
    {
        std::unique_lock<std::mutex> lock(mParticleLife->mMutex);
        mParticleLife->mScene = nullptr;
        mParticleLife->mIdle.wait(lock, [this] { return mParticleLife->mReaders == 0; });
    }

    void GpuScene::disconnect()
    {
        if (mDisconnected)
            return;
        mDisconnected = true;
        closeParticleReader();
        {
            std::lock_guard<std::mutex> lifeLock(mCaptureLife->mMutex);
            mCaptureLife->mScene = nullptr;
        }
        if (mRayState != nullptr)
        {
            std::lock_guard<std::mutex> stateLock(mRayState->mMutex);
            mRayState->mAlive = false;
        }
        std::lock_guard<std::mutex> lock(mMutex);
        for (const osg::observer_ptr<GpuCaptureCallback>& callback : mCaptureCallbacks)
        {
            // The unref thread may destroy callbacks concurrently.
            osg::ref_ptr<GpuCaptureCallback> held;
            if (callback.lock(held))
                held->detach();
        }
        for (const auto& [system, entry] : mParticleSystems)
            entry.mSchedule->setEnabled(false);
        restoreRigsLocked();
        for (GpuChunkNode* node : mChunkNodes)
            node->detach();
        for (Dispatcher& dispatcher : mDispatchers)
            static_cast<DispatchDrawable*>(dispatcher.mDrawable.get())->detach();
        if (mPrepassDrawable != nullptr)
            static_cast<DispatchDrawable*>(mPrepassDrawable.get())->detach();
        if (mNode != nullptr)
        {
            mNode->setScene(nullptr);
            while (mNode->getNumParents() > 0)
                mNode->getParent(0)->removeChild(mNode);
        }
        for (const osg::ref_ptr<GpuSceneNode>& node : mRoots)
        {
            if (node == nullptr)
                continue;
            node->setScene(nullptr);
            while (node->getNumParents() > 0)
                node->getParent(0)->removeChild(node);
        }
    }

    osg::Group* GpuScene::getNode()
    {
        return mNode;
    }

    osg::Group* GpuScene::addRoot(SceneUtil::LightManager* lights)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        // A released slot is taken first.
        std::size_t slot = 0;
        while (slot < mRoots.size() && mRoots[slot] != nullptr)
            ++slot;
        if (slot == mRoots.size())
        {
            mRoots.emplace_back();
            mRootLights.emplace_back();
        }
        const Root root = static_cast<Root>(slot + 1);
        mRoots[slot] = new GpuSceneNode(this, root);
        mRoots[slot]->setName("GpuScene");
        mRootLights[slot] = lights;
        return mRoots[slot];
    }

    void GpuScene::releaseRoot(const osg::Group& node)
    {
        Root root = 0;
        std::vector<std::shared_ptr<ParticleStorage>> restore;
        std::vector<decltype(mParticleSystems)::node_type> released;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (std::size_t slot = 0; slot < mRoots.size(); ++slot)
                if (mRoots[slot] == &node)
                    root = static_cast<Root>(slot + 1);
            if (root == 0)
                return;
            std::size_t count = 0;
            for (const auto& [system, entry] : mParticleSystems)
            {
                if (entry.mRoot != root)
                    continue;
                ++count;
                if (entry.mStorage != nullptr)
                    restore.push_back(entry.mStorage);
            }
            released.reserve(count);
        }
        for (const auto& storage : restore)
            restoreParticles(storage);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            const std::size_t slot = root - 1;
            if (mRoots[slot] != &node)
                return;
            for (auto current = mParticleSystems.begin(); current != mParticleSystems.end();)
            {
                if (current->second.mRoot == root)
                    released.push_back(mParticleSystems.extract(current++));
                else
                    ++current;
            }
            mRoots[slot]->setScene(nullptr);
            mRoots[slot] = nullptr;
            mRootLights[slot] = nullptr;
        }
    }

    GpuScene::Root GpuScene::rootOf(const osg::Group& node) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (std::size_t slot = 0; slot < mRoots.size(); ++slot)
            if (mRoots[slot] == &node)
                return static_cast<Root>(slot + 1);
        return 0;
    }

    void GpuScene::clearParticleTails()
    {
        std::lock_guard<std::mutex> lock(mMutex);
        ++mParticleEpoch;
    }

    SceneUtil::LightManager* GpuScene::rootLightsLocked(Root root) const
    {
        if (root == 0)
            return mLightManager;
        return root <= mRootLights.size() ? mRootLights[root - 1] : nullptr;
    }

    void GpuScene::setEnabled(bool enabled, bool restore)
    {
        if (!enabled)
        {
            if (restore)
                restoreParticles();
            else
                closeParticleReader();
        }
        else
        {
            std::lock_guard<std::mutex> lock(mParticleLife->mMutex);
            if (!mDisconnected)
                mParticleLife->mScene = this;
        }
        std::vector<RayRequest> failed;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!enabled)
            {
                restoreRigsLocked();
                failed.swap(mPendingRays);
                mRayInvalidate = false;
            }
            mEnabled = enabled;
            for (const auto& [system, entry] : mParticleSystems)
                entry.mSchedule->setEnabled(enabled && !mDisconnected);
            if (enabled)
            {
                for (const auto& [actor, batches] : mActorBatches)
                    for (const auto& batch : batches)
                        for (const ActorPart& part : batch->mParts)
                            part.mDrawable->setNodeMask(Mask_GpuProxy);
                for (const RigEntry& entry : mRigRegistry)
                {
                    if (entry.mRig->getNodeMask() == ~0u)
                        entry.mRig->setNodeMask(Mask_GpuProxy);
                    if (entry.mRig->getNodeMask() == Mask_GpuProxy)
                        entry.mRig->setCpuSkinning(false);
                }
            }
            updateRigCullLocked();
        }
        if (enabled && mPrepassDrawable == nullptr && mNode != nullptr)
        {
            // The prepass exists only for enabled scenes.
            osg::ref_ptr<DispatchDrawable> prepass = new DispatchDrawable(*this, sPrepass);
            osg::ref_ptr<osg::StateSet> prepassState = new osg::StateSet;
            prepassState->setRenderBinDetails(-1000, "RenderBin");
            prepassState->setAttribute(new osg::ColorMask(false, false, false, false),
                osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
            prepassState->setAttribute(new osg::PolygonMode(osg::PolygonMode::FRONT_AND_BACK, osg::PolygonMode::FILL),
                osg::StateAttribute::ON | osg::StateAttribute::OVERRIDE | osg::StateAttribute::PROTECTED);
            prepass->setStateSet(prepassState);
            mPrepassDrawable = prepass;
            mNode->addChild(prepass);
        }
        if (!failed.empty())
        {
            RayBatch batch;
            batch.mRequests = std::move(failed);
            finishRay(mRayState, batch, nullptr, false);
        }
    }

    void GpuScene::setLightManager(SceneUtil::LightManager* lightManager)
    {
        mLightManager = lightManager;
    }

    void GpuScene::setDefaultMaterial(const SceneUtil::Material* material)
    {
        mDefaultMaterial = material;
    }

    void GpuScene::setWaterSurface(const osg::Geometry* surface)
    {
        mWaterSurface.store(surface, std::memory_order_relaxed);
    }

    void GpuScene::setWorkQueue(SceneUtil::WorkQueue* queue)
    {
        if (mTextures == nullptr)
            return;
        std::lock_guard<std::mutex> lock(mMutex);
        mTextures->mWorkQueue = queue;
    }

    void GpuScene::noteWeatherPath(ParticleEntry& entry, const char* fallback)
    {
        const bool same = fallback == nullptr
            ? entry.mFallback == nullptr
            : entry.mFallback != nullptr && std::string_view(fallback) == entry.mFallback;
        if (!entry.mWeather || same)
            return;
        entry.mFallback = fallback;
        if (fallback != nullptr)
            logWeatherFallback(entry.mName, fallback);
    }

    std::vector<GpuState::Weather> GpuScene::weatherParticles() const
    {
        std::vector<GpuState::Weather> result;
        std::vector<osg::ref_ptr<SceneUtil::ParticleSystem>> systems;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            for (const auto& [system, entry] : mParticleSystems)
            {
                if (!entry.mWeather)
                    continue;
                GpuState::Weather& weather = result.emplace_back();
                weather.mName = entry.mName;
                if (entry.mStorage != nullptr)
                    weather.mAlive = entry.mFeedback.mValid ? entry.mFeedback.mAlive : 0;
                else
                    weather.mFallback = entry.mFallback != nullptr ? entry.mFallback : "no storage reserved";
                systems.push_back(entry.mSystem);
            }
            for (const auto& [refused, name] : mWeatherRefused)
            {
                osg::ref_ptr<SceneUtil::ParticleSystem> system;
                if (!refused.lock(system))
                    continue;
                result.push_back({ name, "unsupported particle setup", 0, 0 });
                systems.push_back(std::move(system));
            }
        }
        // Each system's own lock guards its particles.
        for (std::size_t index = 0; index < systems.size(); ++index)
        {
            SceneUtil::ParticleSystem& system = *systems[index];
            GpuState::Weather& weather = result[index];
            osgParticle::ParticleSystem::ScopedReadLock lock(*system.getReadWriteMutex());
            if (const auto& simulation = system.getSimulation(); simulation != nullptr)
            {
                weather.mCapacity = simulation->getCapacity();
                continue;
            }
            weather.mAlive = static_cast<std::uint32_t>(system.numParticles() - system.numDeadParticles());
            const auto* nif = dynamic_cast<const NifOsg::ParticleSystem*>(&system);
            weather.mCapacity
                = nif != nullptr ? static_cast<std::uint32_t>(nif->getQuota()) : system.getEmissionCapacity();
        }
        return result;
    }

    void GpuScene::capture(osg::Node& node, GpuProducer producer, osg::Node::NodeMask mask, Root root)
    {
        capture(node, nullptr, producer, mask, root);
    }

    void GpuScene::captureActor(osg::Node& node, SceneUtil::PositionAttitudeTransform& actor, Root root)
    {
        capture(node, &actor, GpuProducer::Actor, ~0u, root);
    }

    void GpuScene::capture(osg::Node& node, SceneUtil::PositionAttitudeTransform* actor, GpuProducer producer,
        osg::Node::NodeMask mask, Root root)
    {
        if (!isEnabled())
            return;
        if (node.asTransform() != nullptr && node.getComputeBoundingSphereCallback() == nullptr)
        {
            node.setComputeBoundingSphereCallback(new CaptureBounds);
            node.dirtyBound();
        }
        SceneUtil::LightListCallback* lightList = nullptr;
        // The actor's light list carries torch ignores.
        for (osg::Callback* callback = node.getCullCallback(); callback != nullptr;
             callback = callback->getNestedCallback())
            if ((lightList = dynamic_cast<SceneUtil::LightListCallback*>(callback)) != nullptr)
                break;
        // The root's own node is not captured.
        GpuSceneNode* const skip = root == 0 ? mNode.get() : root <= mRoots.size() ? mRoots[root - 1].get() : nullptr;
        if (skip == nullptr)
            return;
        CaptureVisitor visitor(skip, actor != nullptr);
        visitor.setTraversalMask(mask);
        // The sky hides its elements by mask.
        if (producer == GpuProducer::Sky)
            visitor.setNodeMaskOverride(~0u);
        node.accept(visitor);
        ParticleVisitor admission(skip);
        node.accept(admission);
        class WeatherVisitor : public osg::NodeVisitor
        {
        public:
            WeatherVisitor(MWRender::GpuScene::ParticleSchedule& schedule, const osg::NodePath& prefix, osg::Node& root)
                : osg::NodeVisitor(TRAVERSE_ACTIVE_CHILDREN)
                , mSchedule(schedule)
            {
                for (std::size_t index = 0; index < prefix.size(); ++index)
                {
                    auto* node = prefix[index];
                    auto* child = index + 1 < prefix.size() ? prefix[index + 1] : &root;
                    if (dynamic_cast<osg::LOD*>(node) != nullptr || dynamic_cast<osg::AutoTransform*>(node) != nullptr)
                        mSupported = false;
                    if (node->getNodeMask() == 0)
                        mActive = false;
                    if (auto* branch = dynamic_cast<osg::Switch*>(node);
                        branch != nullptr && !branch->getValue(branch->getChildIndex(child)))
                        mActive = false;
                    for (auto* callback = node->getCullCallback(); callback != nullptr;
                         callback = callback->getNestedCallback())
                        if (auto* underwater = dynamic_cast<MWRender::UnderwaterSwitchCallback*>(callback);
                            underwater != nullptr && underwater->isUnderwater())
                            mActive = false;
                    pushOntoNodePath(node);
                }
            }

            void apply(osg::Node& node) override
            {
                if (!mSupported || !mActive)
                    return;
                for (osg::Callback* callback = node.getCullCallback(); callback != nullptr;
                     callback = callback->getNestedCallback())
                {
                    if (typeid(*callback) == typeid(UnderwaterSwitchCallback))
                    {
                        if (static_cast<UnderwaterSwitchCallback*>(callback)->isUnderwater())
                            return;
                    }
                    else if (dynamic_cast<MWRender::GpuParticleRecorder*>(callback) == nullptr)
                    {
                        mSupported = false;
                        return;
                    }
                }
                const auto found = std::find_if(mSchedule.mNodes.begin(), mSchedule.mNodes.end(),
                    [&](const auto& record) { return record.mNode == &node; });
                if (found != mSchedule.mNodes.end())
                {
                    const auto index = static_cast<std::size_t>(found - mSchedule.mNodes.begin());
                    if (std::find(mSchedule.mOrder.begin(), mSchedule.mOrder.end(), index) == mSchedule.mOrder.end())
                    {
                        found->mWorld = osg::computeLocalToWorld(getNodePath());
                        mSchedule.mOrder.push_back(index);
                    }
                }
                traverse(node);
            }

            void apply(osg::Drawable&) override {}
            void apply(osg::LOD&) override { mSupported = false; }
            void apply(osg::Camera&) override { mSupported = false; }
            void apply(osg::AutoTransform&) override { mSupported = false; }

            bool mSupported = true;

        private:
            MWRender::GpuScene::ParticleSchedule& mSchedule;
            bool mActive = true;
        };

        std::vector<ParticleEntry> candidates;
        std::vector<osg::ref_ptr<SceneUtil::ParticleSystem>> rejected;
        std::vector<std::pair<osg::ref_ptr<SceneUtil::ParticleSystem>, std::string>> refusedWeather;
        for (SceneUtil::ParticleSystem* particles : admission.mParticles)
        {
            ParticleEntry entry;
            entry.mSystem = particles;
            entry.mRoot = root;
            bool supported = particles->getDrawCallback() == nullptr && particles->supportsGpu();
            const bool imperative
                = typeid(*particles) == typeid(SceneUtil::ParticleSystem) && particles->getEmissionCapacity() != 0;
            bool emits = imperative;
            unsigned int emitterCount = 0;
            bool rain = false;
            bool weather = false;
            osgParticle::ParticleSystemUpdater* selectedUpdater = nullptr;
            std::vector<ParticleSchedule::Node> nodes;
            for (osgParticle::ParticleProcessor* processor : admission.mProcessors)
            {
                if (processor->getParticleSystem() != particles)
                    continue;
                const bool weatherProcessor = supportsWeather(*processor);
                const auto* program = dynamic_cast<const osgParticle::ModularProgram*>(processor);
                weather = weather || (weatherProcessor && (program == nullptr || program->numOperators() != 0));
                supported = supported && (NifOsg::supportsSimulation(*processor) || weatherProcessor);
                if (dynamic_cast<osgParticle::Emitter*>(processor) != nullptr)
                {
                    supported = supported && !imperative;
                    ++emitterCount;
                    rain = rain || typeid(*processor) == typeid(RainEmitter);
                    emits = true;
                }
                else
                {
                    supported = supported && GpuParticleRecorder::supports(*processor);
                    nodes.push_back({ processor, {}, {}, ~0u, {} });
                }
            }
            if (rain)
                supported = supported && emitterCount == 1 && particles->getEmissionCapacity() != 0;
            for (osgParticle::ParticleSystemUpdater* updater : admission.mUpdaters)
            {
                if (updater->getParticleSystemIndex(particles) == updater->getNumParticleSystems())
                    continue;
                supported = supported && typeid(*updater) == typeid(osgParticle::ParticleSystemUpdater)
                    && updater->getNumParticleSystems() == 1 && selectedUpdater == nullptr
                    && GpuParticleRecorder::supports(*updater);
                selectedUpdater = updater;
                nodes.push_back({ updater, {}, {}, ~0u, {} });
            }
            if (!supported || !emits || selectedUpdater == nullptr)
            {
                rejected.emplace_back(particles);
                if (weather)
                    refusedWeather.emplace_back(particles, nearestName(*particles));
            }
            else if (std::find(visitor.mParticles.begin(), visitor.mParticles.end(), particles)
                != visitor.mParticles.end())
            {
                entry.mSchedule = std::make_shared<ParticleSchedule>();
                auto& schedule = *entry.mSchedule;
                schedule.mNodes = std::move(nodes);
                schedule.mOrder.reserve(schedule.mNodes.size());
                osg::Node* anchor = rootLightsLocked(root);
                schedule.mAnchor = anchor != nullptr ? anchor : skip;
                for (std::size_t i = 0; i < schedule.mNodes.size(); ++i)
                    schedule.mNodes[i].mCallback = new GpuParticleRecorder(entry.mSchedule, i);
                const auto paths = particles->getParentalNodePaths();
                const auto path = std::find_if(paths.begin(), paths.end(), [&](const osg::NodePath& value) {
                    return std::find(value.begin(), value.end(), schedule.mAnchor.get()) != value.end();
                });
                bool pathSupported = true;
                if (path != paths.end())
                    pathSupported = GpuParticleCallback::capturePath(entry, *path);
                else if (!paths.empty())
                    pathSupported = GpuParticleCallback::capturePath(entry, paths.front());
                if (pathSupported && weather)
                {
                    const osg::NodePath* captured = path != paths.end() ? &*path
                        : paths.empty()                                 ? nullptr
                                                                        : &paths.front();
                    osg::NodePath prefix;
                    osg::Node* weatherRoot = &node;
                    if (captured != nullptr)
                    {
                        const auto start = std::find(captured->begin(), captured->end(), &node);
                        auto common = captured->end();
                        for (const auto& record : schedule.mNodes)
                        {
                            auto shared = captured->begin();
                            for (const auto& branch : record.mNode->getParentalNodePaths())
                                shared = std::max(shared,
                                    std::mismatch(captured->begin(), common, branch.begin(), branch.end()).first);
                            common = shared;
                        }
                        pathSupported = start != captured->end() && common > start;
                        if (pathSupported)
                        {
                            const auto owner = std::prev(common);
                            prefix.assign(captured->begin(), owner);
                            weatherRoot = *owner;
                            pathSupported = std::none_of(start, owner, [](const osg::Node* ancestor) {
                                return dynamic_cast<const osg::Camera*>(ancestor) != nullptr;
                            });
                        }
                    }
                    if (pathSupported)
                    {
                        WeatherVisitor seed(schedule, prefix, *weatherRoot);
                        weatherRoot->accept(seed);
                        pathSupported = seed.mSupported;
                    }
                }
                entry.mWeather = weather;
                if (weather)
                    entry.mName = nearestName(*particles);
                if (pathSupported)
                    candidates.push_back(std::move(entry));
                else
                {
                    rejected.emplace_back(particles);
                    if (weather)
                        refusedWeather.emplace_back(particles, entry.mName);
                }
            }
        }
        std::vector<std::shared_ptr<ParticleStorage>> restore;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (const auto& particles : rejected)
            {
                const auto found = mParticleSystems.find(particles.get());
                if (found != mParticleSystems.end() && found->second.mStorage != nullptr)
                    restore.push_back(found->second.mStorage);
            }
        }
        if (!restore.empty())
        {
            struct ReaderRestore
            {
                GpuScene& mScene;
                bool mReopen = false;
                ~ReaderRestore()
                {
                    if (!mReopen)
                        return;
                    std::lock_guard<std::mutex> lock(mScene.mParticleLife->mMutex);
                    if (!mScene.mDisconnected && mScene.isEnabled())
                        mScene.mParticleLife->mScene = &mScene;
                }
            } reader{ *this };
            {
                std::lock_guard<std::mutex> lock(mParticleLife->mMutex);
                reader.mReopen = mParticleLife->mScene == this;
            }
            closeParticleReader();
            for (const auto& storage : restore)
                restoreParticles(storage);
        }
        std::vector<ParticleEntry> released;
        released.reserve(rejected.size());
        std::lock_guard<std::mutex> lock(mMutex);
        for (const auto& particles : rejected)
        {
            const auto found = mParticleSystems.find(particles.get());
            if (found == mParticleSystems.end())
                continue;
            released.push_back(std::move(found->second));
            mParticleSystems.erase(found);
        }
        // Refused weather stays listed until admitted or gone.
        std::erase_if(mWeatherRefused, [&](const auto& refused) {
            const SceneUtil::ParticleSystem* system = refused.first.get();
            return system == nullptr || std::any_of(candidates.begin(), candidates.end(), [&](const auto& candidate) {
                return candidate.mSystem == system;
            });
        });
        for (auto& [system, name] : refusedWeather)
            if (std::none_of(mWeatherRefused.begin(), mWeatherRefused.end(),
                    [&](const auto& refused) { return refused.first.get() == system.get(); }))
            {
                logWeatherFallback(name, "unsupported particle setup");
                mWeatherRefused.emplace_back(system.get(), std::move(name));
            }
        for (ParticleEntry& candidate : candidates)
        {
            const auto found = mParticleSystems.find(candidate.mSystem.get());
            if (found == mParticleSystems.end())
            {
                const auto inserted = mParticleSystems.emplace(candidate.mSystem.get(), std::move(candidate)).first;
                inserted->second.mEpoch = mParticleEpoch;
                inserted->second.mSchedule->setEnabled(isEnabled());
            }
            else
            {
                auto& schedule = *candidate.mSchedule;
                auto& previous = *found->second.mSchedule;
                schedule.mFrame = previous.mFrame;
                schedule.mAttached = previous.mAttached;
                for (auto& old : previous.mNodes)
                {
                    const auto matched = std::find_if(schedule.mNodes.begin(), schedule.mNodes.end(),
                        [&](const ParticleSchedule::Node& record) { return record.mNode == old.mNode; });
                    if (matched != schedule.mNodes.end())
                        matched->mWeatherOperators.swap(old.mWeatherOperators);
                }
                if (previous.mFrame)
                    schedule.mOrder.clear();
                for (const std::size_t index : previous.mOrder)
                {
                    if (!previous.mFrame)
                        break;
                    auto& old = previous.mNodes[index];
                    const auto matched = std::find_if(schedule.mNodes.begin(), schedule.mNodes.end(),
                        [&](const ParticleSchedule::Node& entry) { return entry.mNode == old.mNode; });
                    if (matched == schedule.mNodes.end())
                        continue;
                    matched->mWorld = old.mWorld;
                    matched->mFrame = old.mFrame;
                    schedule.mOrder.push_back(static_cast<std::size_t>(matched - schedule.mNodes.begin()));
                }
                found->second.mOutputDenied = false;
                found->second.mEpoch = mParticleEpoch;
                found->second.mWeather = candidate.mWeather;
                found->second.mName = std::move(candidate.mName);
                found->second.mSchedule.swap(candidate.mSchedule);
                found->second.mStates.swap(candidate.mStates);
                found->second.mWorld = candidate.mWorld;
                found->second.mTail.swap(candidate.mTail);
                found->second.mAnimation.swap(candidate.mAnimation);
                std::swap(found->second.mAnimationSource, candidate.mAnimationSource);
                std::swap(found->second.mAnimationState, candidate.mAnimationState);
                std::swap(found->second.mAnimationFrame, candidate.mAnimationFrame);
                found->second.mSchedule->setEnabled(isEnabled());
            }
        }
        if (mCaptureCallbacks.size() >= mCaptureWatermark)
        {
            std::erase_if(mCaptureCallbacks,
                [](const osg::observer_ptr<GpuCaptureCallback>& callback) { return !callback.valid(); });
            mCaptureWatermark = std::max<std::size_t>(mCaptureCallbacks.size() * 2, 1024);
        }
        std::vector<Id> retired;
        if (actor != nullptr)
            removeActorLocked(*actor, &retired);
        for (SceneUtil::ParticleSystem* particles : visitor.mParticles)
        {
            if (particles->getDrawCallback() != nullptr)
                continue;
            osg::Callback* previous = particles->getCullCallback();
            if (auto* existing = dynamic_cast<GpuParticleCallback*>(previous))
            {
                if (existing->belongsTo(*this))
                {
                    existing->resetPath();
                    continue;
                }
            }
            if (auto* existing = dynamic_cast<GpuCaptureCallback*>(previous))
                previous = existing->getPrevious();
            osg::ref_ptr<GpuCaptureCallback> callback = new GpuParticleCallback(*this, previous, producer, root);
            particles->setCullCallback(callback);
            mCaptureCallbacks.push_back(callback);
        }
        for (osg::Geometry* geometry : visitor.mGeometries)
        {
            if (geometry->getDrawCallback() != nullptr)
                continue;
            osg::Callback* previous = geometry->getCullCallback();
            if (auto* existing = dynamic_cast<GpuCaptureCallback*>(previous))
            {
                if (existing->belongsTo(*this))
                {
                    // Instances share plain geometry across roots.
                    existing->addRoot(root);
                    existing->resetPath();
                    continue;
                }
                // Another scene's callback yields its wrapped one.
                previous = existing->getPrevious();
            }
            osg::ref_ptr<GpuCaptureCallback> callback
                = new GpuCaptureCallback(*this, previous, isMutableGeometry(*geometry), producer, root);
            geometry->setCullCallback(callback);
            mCaptureCallbacks.push_back(callback);
        }
        for (const CaptureVisitor::CapturedRig& captured : visitor.mRigs)
        {
            SceneUtil::RigGeometry* rig = captured.mRig;
            const bool ordered = orderDependentPath(captured.mStates);
            osg::Geometry* geometry = rig->getGpuGeometry();
            const osg::ref_ptr<osg::Geometry> source = rig->getSourceGeometry();
            if (geometry == nullptr || source == nullptr)
                continue;
            const Id mesh = getMeshLocked(*geometry, source.get());
            // A rig the full pool refused retries through its callback.
            if (mesh != sInvalid && !registerSkinLocked(mesh, *rig))
                continue;
            rig->setGpuSceneSkinning(true);
            if (mesh != sInvalid && actor != nullptr && !ordered && mSkinSupported.load(std::memory_order_relaxed)
                && !captured.mUpdater && rig->getNodeMask() == ~0u)
            {
                const Surface surface
                    = getSurfaceLocked(captured.mStates, 0, MaterialUpdate::None, SceneUtil::sharesFirstUv(*source));
                if (surface.mBucket != sInvalid)
                {
                    ++mMeshes[mesh].mUsers;
                    addMaterialLocked(surface.mMaterial);
                    requestMaterialLocked(surface.mMaterial);
                    mRigRegistry.push_back(RigEntry{ rig, actor, mesh, surface, lightList, &node, root });
                    if (isEnabled())
                    {
                        rig->setNodeMask(Mask_GpuProxy);
                        rig->setCpuSkinning(false);
                    }
                    continue;
                }
            }
            osg::Callback* previous = rig->getOuterCull();
            if (auto* existing = dynamic_cast<GpuCaptureCallback*>(previous))
            {
                if (existing->belongsTo(*this))
                {
                    existing->resetPath();
                    continue;
                }
                previous = existing->getPrevious();
            }
            osg::ref_ptr<GpuCaptureCallback> callback = new GpuCaptureCallback(*this, previous, false, producer, root);
            // An unrecorded rig must still release its mesh.
            callback->holdMeshLocked(*geometry, mesh);
            rig->setOuterCull(callback);
            mCaptureCallbacks.push_back(callback);
        }
        for (SceneUtil::MorphGeometry* morph : visitor.mMorphs)
        {
            if (auto* existing = dynamic_cast<GpuCaptureCallback*>(morph->getInnerCull()))
            {
                if (existing->belongsTo(*this))
                {
                    existing->resetPath();
                    continue;
                }
            }
            osg::ref_ptr<GpuCaptureCallback> callback
                = new GpuCaptureCallback(*this, nullptr, isMutableGeometry(*morph), producer, root);
            morph->setInnerCull(callback);
            mCaptureCallbacks.push_back(callback);
        }
        if (actor != nullptr && mSkinSupported.load(std::memory_order_relaxed)
            && std::any_of(
                mRigRegistry.begin(), mRigRegistry.end(), [&](const RigEntry& entry) { return entry.mActor == actor; }))
        {
            std::vector<Surface> surfaces;
            bool full = false;
            for (const CaptureVisitor::Part& captured : visitor.mParts)
            {
                const osg::Geometry* part = partGeometry(*captured.mDrawable);
                const Surface surface = orderDependentPath(captured.mStates)
                    ? Surface{}
                    : getSurfaceLocked(
                        captured.mStates, 0, MaterialUpdate::None, part == nullptr || SceneUtil::sharesFirstUv(*part));
                surfaces.push_back(surface);
                if (surface.mBucket != sInvalid && !isMutableGeometry(*captured.mDrawable))
                    for (std::size_t i = 1; i < Shader::sObjectMapCount; ++i)
                        full = full || mMaterials[surface.mMaterial].mTextures[i] != nullptr;
            }
            std::erase_if(mActorTemplates, [](const auto& entry) { return entry.expired(); });
            std::map<Id, std::pair<SceneUtil::GeometryBatch, std::shared_ptr<ActorBatch>>> batches;
            for (std::size_t i = 0; i < visitor.mParts.size(); ++i)
            {
                const CaptureVisitor::Part& captured = visitor.mParts[i];
                const Surface surface = surfaces[i];
                if (surface.mBucket == sInvalid || isMutableGeometry(*captured.mDrawable))
                    continue;
                ActorPart part;
                part.mDrawable = captured.mDrawable;
                part.mRig = dynamic_cast<SceneUtil::RigGeometry*>(captured.mDrawable);
                if (part.mRig != nullptr)
                {
                    const auto found = std::find_if(mRigRegistry.begin(), mRigRegistry.end(),
                        [&](const RigEntry& entry) { return entry.mActor == actor && entry.mRig == part.mRig; });
                    if (found == mRigRegistry.end())
                        continue;
                    part.mGeometry = part.mRig->getSourceGeometry();
                    part.mMesh = found->mMesh;
                }
                else
                {
                    part.mGeometry = captured.mDrawable->asGeometry();
                    if (part.mGeometry == nullptr)
                        continue;
                }
                const Id bucket = getActorBucket(surface.mBucket, full);
                if (bucket == sInvalid)
                    continue;
                const auto* winding = dynamic_cast<const osg::FrontFace*>(
                    mBuckets[surface.mBucket].mStateSet->getAttribute(osg::StateAttribute::FRONTFACE));
                auto& [geometry, batch] = batches[bucket];
                if (batch == nullptr)
                {
                    batch = std::make_shared<ActorBatch>();
                    batch->mBucket = bucket;
                }
                part.mVertex = geometry.mGeometry->getVertexArray()->getNumElements();
                part.mClockwise = winding != nullptr && winding->getMode() == osg::FrontFace::CLOCKWISE;
                if (!geometry.add(*part.mGeometry, surface.mMaterial, part.mClockwise))
                    continue;
                part.mMaterial = surface.mMaterial;
                if (part.mRig != nullptr)
                {
                    part.mPalette = batch->mMatrixCount;
                    part.mMatrixCount = mSkinMeshes.at(part.mMesh).mBoneCount + 1;
                    batch->mMatrixCount += part.mMatrixCount;
                }
                if (part.mRig == nullptr)
                    for (const auto& attachment : captured.mTransforms)
                    {
                        const auto found = std::find_if(batch->mTransforms.begin(), batch->mTransforms.end(),
                            [&](const ActorBatch::Transform& transform) {
                                return transform.mNode == attachment && transform.mParent == part.mTransform;
                            });
                        if (found == batch->mTransforms.end())
                        {
                            batch->mTransforms.push_back({ attachment, part.mTransform });
                            part.mTransform = static_cast<Id>(batch->mTransforms.size() - 1);
                        }
                        else
                            part.mTransform = static_cast<Id>(found - batch->mTransforms.begin());
                    }
                if (part.mRig == nullptr && part.mDrawable->getNumParents() > 1)
                {
                    osg::ref_ptr<osg::Geometry> local = new osg::Geometry(*part.mGeometry, osg::CopyOp::SHALLOW_COPY);
                    captured.mParent->replaceChild(part.mDrawable, local);
                    part.mDrawable = local;
                }
                batch->mParts.push_back(std::move(part));
            }
            for (auto& batchEntry : batches)
            {
                auto& assembled = batchEntry.second;
                auto& [geometry, batch] = assembled;
                if (batch->mParts.empty())
                    continue;
                const std::uint32_t rigid = batch->mMatrixCount;
                batch->mMatrixCount += static_cast<std::uint32_t>(batch->mTransforms.size() + 1);
                if (batch->mMatrixCount > 0x1000000u)
                    continue;
                for (ActorPart& part : batch->mParts)
                {
                    if (part.mRig == nullptr)
                        part.mPalette = rigid
                            + (part.mTransform != sInvalid ? part.mTransform
                                                           : static_cast<Id>(batch->mTransforms.size()));
                    unsigned int flags = part.mGeometry->getNormalArray() != nullptr ? 1u : 0u;
                    if (dynamic_cast<const osg::Vec4Array*>(part.mGeometry->getTexCoordArray(7)) != nullptr)
                        flags |= 2u;
                    part.mPalette |= flags << 24;
                }
                for (auto& templateEntry : mActorTemplates)
                {
                    const auto source = templateEntry.lock();
                    if (source == nullptr || source->mBucket != batch->mBucket
                        || source->mMatrixCount != batch->mMatrixCount || source->mParts.size() != batch->mParts.size()
                        || findMeshLocked(*source->mGeometry, false, mBuckets[batch->mBucket].mWide) != source->mMesh)
                        continue;
                    const bool same = std::equal(batch->mParts.begin(), batch->mParts.end(), source->mParts.begin(),
                        [](const ActorPart& a, const ActorPart& b) {
                            return a.mGeometry == b.mGeometry && a.mMaterial == b.mMaterial && a.mPalette == b.mPalette
                                && a.mClockwise == b.mClockwise && a.mMatrixCount == b.mMatrixCount
                                && a.mTransform == b.mTransform && (a.mRig != nullptr) == (b.mRig != nullptr)
                                && (a.mRig == nullptr || &a.mRig->getSkinGroups() == &b.mRig->getSkinGroups());
                        });
                    if (same)
                    {
                        batch->mGeometry = source->mGeometry;
                        batch->mMesh = source->mMesh;
                        batch->mTopology = source->mTopology;
                        templateEntry = batch;
                        break;
                    }
                }
                if (batch->mGeometry == nullptr)
                {
                    auto topology = std::make_shared<ActorTopology>();
                    std::vector<std::uint32_t>& skinData = topology->mWords;
                    auto& skin = *static_cast<osg::Vec2uiArray*>(geometry.mGeometry->getVertexAttribArray(8));
                    for (ActorPart& part : batch->mParts)
                    {
                        std::uint32_t groupFirst = 0;
                        if (part.mRig != nullptr)
                        {
                            std::vector<SceneUtil::RigGeometry::SkinRange> ranges;
                            std::vector<SceneUtil::RigGeometry::SkinWeight> weights;
                            part.mRig->getSkinData(ranges, weights);
                            groupFirst = static_cast<std::uint32_t>(skinData.size());
                            const auto weightFirst = groupFirst + static_cast<std::uint32_t>(ranges.size() * 2);
                            for (const auto& range : ranges)
                            {
                                skinData.push_back(weightFirst + range.mFirst * 2);
                                skinData.push_back(range.mCount);
                            }
                            for (const auto& weight : weights)
                            {
                                skinData.push_back(weight.mBone);
                                std::uint32_t bits;
                                std::memcpy(&bits, &weight.mWeight, sizeof(bits));
                                skinData.push_back(bits);
                            }
                        }
                        const auto count = part.mGeometry->getVertexArray()->getNumElements();
                        for (unsigned int vertex = 0; vertex < count; ++vertex)
                        {
                            Id group = sInvalid;
                            if (part.mRig != nullptr)
                            {
                                group = part.mRig->getSkinGroups()[vertex];
                                if (group != sInvalid)
                                    group = groupFirst + group * 2;
                                else
                                    group = sInvalid - 1;
                            }
                            skin[part.mVertex + vertex] = { part.mPalette, group };
                        }
                    }
                    // A template without a topology draws nothing.
                    topology->mFirst = mTopologyWords.allocate(std::max<std::uint32_t>(
                        static_cast<std::uint32_t>(std::min<std::size_t>(skinData.size(), sInvalid)), 1));
                    if (topology->mFirst == sInvalid)
                        continue;
                    mPendingTopologies.push_back(PendingTopology{ topology });
                    batch->mTopology = std::move(topology);
                    batch->mGeometry = geometry.mGeometry;
                    // A full twin may read the sets the parts share.
                    batch->mMesh = getMeshLocked(*batch->mGeometry, nullptr, mBuckets[batch->mBucket].mWide);
                    if (batch->mMesh != sInvalid)
                        mActorTemplates.push_back(batch);
                }
                if (batch->mMesh == sInvalid)
                    continue;
                ++mMeshes[batch->mMesh].mUsers;
                for (const ActorPart& part : batch->mParts)
                {
                    if (part.mMesh != sInvalid)
                        ++mMeshes[part.mMesh].mUsers;
                    addMaterialLocked(part.mMaterial);
                    requestMaterialLocked(part.mMaterial);
                    part.mDrawable->setNodeMask(Mask_GpuProxy);
                    if (part.mRig != nullptr)
                        for (RigEntry& rigEntry : mRigRegistry)
                            if (rigEntry.mRig == part.mRig && rigEntry.mActor == actor)
                                rigEntry.mBatched = true;
                }
                mActorBatches[actor].push_back(std::move(batch));
            }
        }
        for (const Id mesh : retired)
            releaseMeshLocked(mesh);
        updateRigCullLocked();
    }

    std::size_t GpuScene::PathHash::operator()(const SurfacePath& path) const
    {
        std::size_t value = path.size();
        for (const osg::ref_ptr<const osg::StateSet>& stateSet : path)
            value ^= std::hash<const osg::StateSet*>{}(stateSet.get()) + 0x9e3779b9 + (value << 6) + (value >> 2);
        return value;
    }

    std::size_t GpuScene::PathHash::operator()(const std::vector<const osg::StateSet*>& path) const
    {
        std::size_t value = path.size();
        for (const osg::StateSet* stateSet : path)
            value ^= std::hash<const osg::StateSet*>{}(stateSet) + 0x9e3779b9 + (value << 6) + (value >> 2);
        return value;
    }

    bool GpuScene::PathEqual::operator()(const SurfacePath& left, const SurfacePath& right) const
    {
        return left == right;
    }

    bool GpuScene::PathEqual::operator()(const SurfacePath& left, const std::vector<const osg::StateSet*>& right) const
    {
        return left.size() == right.size()
            && std::equal(left.begin(), left.end(), right.begin(),
                [](const osg::ref_ptr<const osg::StateSet>& l, const osg::StateSet* r) { return l.get() == r; });
    }

    bool GpuScene::PathEqual::operator()(const std::vector<const osg::StateSet*>& left, const SurfacePath& right) const
    {
        return operator()(right, left);
    }

    GpuScene::Surface GpuScene::getSurface(
        const std::vector<const osg::StateSet*>& statePath, int order, MaterialUpdate updates, bool sharedUv)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return getSurfaceLocked(statePath, order, updates, sharedUv);
    }

    GpuScene::Surface GpuScene::getSurfaceLocked(const std::vector<const osg::StateSet*>& incoming, int order,
        MaterialUpdate updates, bool sharedUv, const std::shared_ptr<Terrain::CompositeMap>& composite)
    {
        if (!mSupported)
            return {};
        // The marker separates geometry that keeps its own UV sets.
        std::vector<const osg::StateSet*> marked;
        if (!sharedUv)
        {
            marked.reserve(incoming.size() + 1);
            marked.assign(incoming.begin(), incoming.end());
            marked.push_back(mOwnUvState.get());
        }
        const std::vector<const osg::StateSet*>& statePath = sharedUv ? incoming : marked;
        const auto found = mSurfaces.find(statePath);
        if (found != mSurfaces.end())
        {
            if (order <= 1)
                mBuckets[found->second.mBucket].mTerrainExtraOnly = false;
            return found->second;
        }
        Surface surface;
        const auto failed = mFailedSurfaces.find(statePath);
        if (failed != mFailedSurfaces.end())
        {
            failed->second = mLifetimeFrame;
            return surface;
        }
        SurfacePath key(statePath.begin(), statePath.end());
        // The drawable stays out of Vulkan frames.
        const auto fail = [&](const osg::Program* program, std::string_view reason) {
            if (mReportedPrograms.insert(program).second)
                Log(Debug::Warning) << "The GPU scene cannot draw program \""
                                    << (program != nullptr ? program->getName() : std::string()) << "\": " << reason;
            mFailedSurfaces.emplace(std::move(key), mLifetimeFrame);
        };

        osg::ref_ptr<osg::StateSet> merged = mergeSurfaceState(statePath);
        const osg::Program* program
            = dynamic_cast<const osg::Program*>(merged->getAttribute(osg::StateAttribute::PROGRAM));
        if (program == nullptr)
        {
            fail(nullptr, "no program");
            return surface;
        }

        // Taken off the free list only once the material exists.
        const Id materialId = mFreeMaterials.empty() ? static_cast<Id>(mMaterials.size()) : mFreeMaterials.back();
        std::unique_ptr<MaterialSource> source = makeSource(statePath, *program, sharedUv);
        source->mComposite = composite;
        PendingMaterial material = makeMaterial(*source, materialId);
        osg::ref_ptr<osg::StateSet> pipeline = new osg::StateSet(*merged, osg::CopyOp::SHALLOW_COPY);
        mTextures->makeBindless(material);
        osg::ref_ptr<osg::Program> instanced
            = mShaderManager.getInstancedProgram(*program, sMaterialMode, false, sharedUv);
        if (instanced == nullptr)
        {
            mTextures->release(material);
            fail(program, "no instanced twin");
            return surface;
        }

        std::vector<unsigned int> materialUnits;
        for (unsigned int i = 0; i < sSlotCount; ++i)
        {
            const int unit = source->mUnits[i];
            if (unit < 0)
                continue;
            materialUnits.push_back(static_cast<unsigned int>(unit));
            pipeline->removeUniform(slotName(i));
        }
        std::sort(materialUnits.begin(), materialUnits.end());
        materialUnits.erase(std::unique(materialUnits.begin(), materialUnits.end()), materialUnits.end());
        for (const unsigned int unit : materialUnits)
        {
            pipeline->removeTextureAttribute(unit, osg::StateAttribute::TEXTURE);
            pipeline->removeTextureMode(unit, GL_TEXTURE_2D);
        }
        pipeline->removeAttribute(osg::StateAttribute::MATERIAL);
        for (const char* name : sMaterialUniforms)
            pipeline->removeUniform(name);
        surface.mMaterial = material.mIndex;
        if (materialId == mMaterials.size())
        {
            const std::size_t size = mMaterials.size() + 1;
            mMaterials.resize(size);
            mMaterialSources.resize(size);
            mMaterialFrames.resize(size);
            mMaterialRequested.resize(size);
            mMaterialUsers.resize(size);
            mMaterialLast.resize(size);
            mMaterialStates.resize(size);
            mMaterialPaths.resize(size);
            mMaterialGenerations.resize(size);
            mMaterialGlow.resize(size);
        }
        else
            mFreeMaterials.pop_back();
        surface.mGeneration = mMaterialGenerations[materialId];
        mMaterials[materialId] = material;
        mMaterialSources[materialId] = std::move(source);
        mMaterialFrames[materialId] = std::numeric_limits<unsigned int>::max();
        mMaterialRequested[materialId] = false;
        mMaterialUsers[materialId] = 0;
        mMaterialLast[materialId] = mLifetimeFrame;
        mMaterialStates[materialId] = MaterialState::Active;
        mMaterialPaths[materialId] = key;
        noteGlowLocked(materialId);
        mActiveMaterials.push_back(materialId);
        pipeline->setAttributeAndModes(instanced, osg::StateAttribute::ON);
        // Layer bins stay below the resolve's special bins.
        if (order != 0)
            pipeline->setRenderBinDetails(std::min(order - 1, RenderBin_OpaqueResolve - 1), "RenderBin");

        // Drop empty lists so states compare equal.
        osg::ref_ptr<osg::StateSet> canonical = new osg::StateSet;
        for (const auto& [mode, value] : pipeline->getModeList())
            canonical->setMode(mode, value);
        for (const auto& [typeMember, attrPair] : pipeline->getAttributeList())
            canonical->setAttribute(const_cast<osg::StateAttribute*>(attrPair.first.get()), attrPair.second);
        for (const auto& [name, uniformPair] : pipeline->getUniformList())
            canonical->addUniform(const_cast<osg::Uniform*>(uniformPair.first->asUniform()), uniformPair.second);
        for (unsigned int unit = 0; unit < pipeline->getTextureModeList().size(); ++unit)
            for (const auto& [mode, value] : pipeline->getTextureModeList()[unit])
                canonical->setTextureMode(unit, mode, value);
        for (unsigned int unit = 0; unit < pipeline->getNumTextureAttributeLists(); ++unit)
            for (const auto& [typeMember, attrPair] : pipeline->getTextureAttributeList()[unit])
                canonical->setTextureAttribute(
                    unit, const_cast<osg::StateAttribute*>(attrPair.first.get()), attrPair.second);
        if (pipeline->useRenderBinDetails())
            canonical->setRenderBinDetails(
                pipeline->getBinNumber(), pipeline->getBinName(), pipeline->getRenderBinMode());
        else
            canonical->setRenderingHint(pipeline->getRenderingHint());
        canonical->setNestRenderBins(pipeline->getNestRenderBins());
        pipeline = canonical;

        surface.mBucket = getBucketLocked(*pipeline, *instanced, order, updates == MaterialUpdate::State);
        ++mBuckets[surface.mBucket].mUsers;
        mSurfaces.emplace(std::move(key), surface);
        return surface;
    }

    GpuScene::Id GpuScene::getBucketLocked(
        osg::StateSet& pipeline, const osg::Program& program, int order, bool liveUniforms, FadePhase fade)
    {
        liveUniforms = liveUniforms && !pipeline.getUniformList().empty();
        const int layer = order > 1 ? order : 0;
        Id bucketId = sInvalid;
        for (Id id = 0; id < mBuckets.size(); ++id)
        {
            // A queued edit still changes this state.
            if (mBuckets[id].mFree || mBuckets[id].mFade != fade)
                continue;
            // Compare counts defines without reading them.
            if (((!liveUniforms && !mBuckets[id].mLiveUniforms)
                    || mBuckets[id].mStateSet->getUniformList() == pipeline.getUniformList())
                && mBuckets[id].mStateSet->compare(pipeline, true) == 0
                && mBuckets[id].mStateSet->getNestRenderBins() == pipeline.getNestRenderBins()
                && mBuckets[id].mLayer == layer && dithers(*mBuckets[id].mStateSet) == dithers(pipeline)
                && fades(*mBuckets[id].mStateSet) == fades(pipeline))
            {
                bucketId = id;
                mBuckets[id].mLiveUniforms = mBuckets[id].mLiveUniforms || liveUniforms;
                mBuckets[id].mTerrainExtraOnly = mBuckets[id].mTerrainExtraOnly && order > 1;
                break;
            }
        }
        if (bucketId == sInvalid)
        {
            BinKey binKey;
            binKey.mHint = pipeline.getRenderingHint();
            binKey.mNumber = pipeline.getBinNumber();
            binKey.mMode = pipeline.getRenderBinMode();
            binKey.mName = pipeline.getBinName();
            binKey.mNested = pipeline.getNestRenderBins();
            auto dispatcher = std::find_if(mDispatchers.begin(), mDispatchers.end(),
                [&](const Dispatcher& candidate) { return candidate.mKey == binKey; });
            BinOrder binOrder = BinOrder::State;
            if (pipeline.useRenderBinDetails() && (binKey.mNested || binKey.mNumber != 0))
            {
                const auto owner = std::find_if(mDispatchers.begin(), mDispatchers.end(), [&](const Dispatcher& item) {
                    return item.mKey.mMode != osg::StateSet::INHERIT_RENDERBIN_DETAILS
                        && item.mKey.mNumber == binKey.mNumber && item.mKey.mNested == binKey.mNested;
                });
                if (owner != mDispatchers.end())
                    binOrder = owner->mOrder;
                // Alternating sky states make bucket order differ from cull order.
                else if (binKey.mName == "TraversalOrderBin"
                    || (mVk != nullptr && (binKey.mNumber == RenderBin_Sky || binKey.mNumber == RenderBin_SunGlare)
                        && binKey.mName == "RenderBin"))
                    binOrder = BinOrder::Traversal;
                else if (binKey.mName == "DepthSortedBin" || binKey.mName == "SORT_BACK_TO_FRONT")
                    binOrder = BinOrder::Depth;
            }
            Bucket bucket;
            bucket.mStateSet = &pipeline;
            bucket.mProgram = &program;
            bucket.mOrder = binOrder;
            bucket.mBin = binKey.mNumber;
            bucket.mNested = binKey.mNested;
            bucket.mTerrainExtraOnly = order > 1;
            bucket.mLayer = layer;
            bucket.mLiveUniforms = liveUniforms;
            bucket.mFade = fade;
            bucket.mWide = readsUvSets(program);
            const auto* depth = dynamic_cast<const osg::Depth*>(pipeline.getAttribute(osg::StateAttribute::DEPTH));
            bucket.mCaptureOrder = binOrder == BinOrder::State
                && (pipeline.getMode(GL_BLEND) & osg::StateAttribute::ON) != 0 && depth != nullptr
                && !depth->getWriteMask();
            // Only depth writers outside equal tests cut fade holes.
            bucket.mSplitsFades = binOrder == BinOrder::State
                && (depth == nullptr || (depth->getWriteMask() && depth->getFunction() != osg::Depth::EQUAL));
            bucket.mDelta = pipeline.getUniformList().empty()
                && std::all_of(pipeline.getTextureModeList().begin(), pipeline.getTextureModeList().end(),
                    [](const osg::StateSet::ModeList& modes) { return modes.empty(); })
                && std::all_of(pipeline.getTextureAttributeList().begin(), pipeline.getTextureAttributeList().end(),
                    [](const osg::StateSet::AttributeList& attributes) { return attributes.empty(); });
            // Every bucket state feeds the reset lists.
            for (const auto& [glMode, value] : pipeline.getModeList())
                if (std::find(mDeltaModes.begin(), mDeltaModes.end(), glMode) == mDeltaModes.end())
                    mDeltaModes.push_back(glMode);
            for (const auto& [typeMember, attribute] : pipeline.getAttributeList())
                if (typeMember.first != osg::StateAttribute::PROGRAM
                    && std::find(mDeltaAttributes.begin(), mDeltaAttributes.end(), typeMember)
                        == mDeltaAttributes.end())
                    mDeltaAttributes.push_back(typeMember);
            if (!mFreeBuckets.empty())
            {
                bucketId = mFreeBuckets.back();
                mFreeBuckets.pop_back();
                mBuckets[bucketId] = std::move(bucket);
                if (mVk != nullptr)
                    mRecycledBuckets.push_back(bucketId);
            }
            else
            {
                bucketId = static_cast<Id>(mBuckets.size());
                mBuckets.push_back(std::move(bucket));
            }
            if (mVk != nullptr)
            {
                mFreshBuckets.push_back(bucketId);
                mMaterialRevision.fetch_add(1, std::memory_order_release);
            }

            if (dispatcher == mDispatchers.end())
            {
                const Id id = static_cast<Id>(mDispatchers.size());
                Dispatcher created;
                created.mKey = binKey;
                created.mStateSet = new osg::StateSet;
                if (pipeline.useRenderBinDetails())
                    created.mStateSet->setRenderBinDetails(
                        pipeline.getBinNumber(), pipeline.getBinName(), pipeline.getRenderBinMode());
                else
                    created.mStateSet->setRenderingHint(pipeline.getRenderingHint());
                created.mStateSet->setNestRenderBins(pipeline.getNestRenderBins());
                created.mDrawable = new DispatchDrawable(*this, id);
                created.mDrawable->setStateSet(created.mStateSet);
                created.mOrder = binOrder;
                created.mSeparate = order != 0 || binOrder != BinOrder::State
                    || (pipeline.getMode(GL_BLEND) & osg::StateAttribute::ON) != 0;
                mPendingDrawables.emplace_back(created.mDrawable, created.mSeparate);
                mDispatchers.push_back(std::move(created));
                dispatcher = std::prev(mDispatchers.end());
                if (!dispatcher->mSeparate && mShadowDispatcher.load(std::memory_order_relaxed) == sInvalid)
                    mShadowDispatcher.store(id, std::memory_order_relaxed);
            }
            dispatcher->mBuckets.push_back(bucketId);
        }
        return bucketId;
    }

    GpuScene::Id GpuScene::getActorBucket(Id bucket, bool full)
    {
        const auto found = mActorBuckets.find({ bucket, full });
        if (found != mActorBuckets.end())
            return found->second;
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet(*mBuckets[bucket].mStateSet, osg::CopyOp::SHALLOW_COPY);
        state->removeAttribute(osg::StateAttribute::FRONTFACE);
        for (unsigned int unit = 0; unit < state->getNumTextureAttributeLists(); ++unit)
            state->removeTextureAttribute(unit, SceneUtil::TextureType::AttributeType);
        auto& attributes = state->getTextureAttributeList();
        while (!attributes.empty() && attributes.back().empty())
            attributes.pop_back();
        osg::ref_ptr<const osg::Program> program = mBuckets[bucket].mProgram;
        if (full)
        {
            // An own-UV twin keeps its UV sets.
            program = mShaderManager.getInstancedProgram(*program, sMaterialMode, true, false);
            if (program == nullptr)
                return sInvalid;
            state->setAttributeAndModes(const_cast<osg::Program*>(program.get()), osg::StateAttribute::ON);
        }
        const Id result = getBucketLocked(*state, *program, 0, mBuckets[bucket].mLiveUniforms);
        if (result != bucket)
            ++mBuckets[result].mUsers;
        mActorBuckets.emplace(std::make_pair(bucket, full), result);
        return result;
    }

    GpuScene::Id GpuScene::getDitherBucketLocked(Id bucket)
    {
        const auto found = mDitherBuckets.find(bucket);
        if (found != mDitherBuckets.end())
            return found->second;
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet(*mBuckets[bucket].mStateSet, osg::CopyOp::SHALLOW_COPY);
        state->setDefine("ditherFade");
        const Id result = getBucketLocked(*state, *mBuckets[bucket].mProgram, 0, mBuckets[bucket].mLiveUniforms);
        if (result != bucket)
            ++mBuckets[result].mUsers;
        mDitherBuckets.emplace(bucket, result);
        return result;
    }

    bool GpuScene::dithers(const osg::StateSet& state)
    {
        return state.getDefinePair("ditherFade") != nullptr;
    }

    GpuScene::Id GpuScene::getFadeBucketLocked(Id bucket)
    {
        const auto found = mFadeBuckets.find(bucket);
        if (found != mFadeBuckets.end())
            return found->second;
        const osg::StateSet& source = *mBuckets[bucket].mStateSet;
        const bool blended = (source.getMode(GL_BLEND) & osg::StateAttribute::ON) != 0;
        osg::ref_ptr<osg::StateSet> state = new osg::StateSet(source, osg::CopyOp::SHALLOW_COPY);
        // Sorted among blended objects, as classic fades them.
        state->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
        if (!blended)
            state->setAttributeAndModes(new osg::BlendFunc, osg::StateAttribute::ON);
        state->setDefine("fadeBlend");
        const Id result = getBucketLocked(*state, *mBuckets[bucket].mProgram, 0, mBuckets[bucket].mLiveUniforms,
            blended ? FadePhase::Blended : FadePhase::Layer);
        if (result != bucket)
            ++mBuckets[result].mUsers;
        mFadeBuckets.emplace(bucket, result);
        return result;
    }

    bool GpuScene::reordersLocked(Id bucket, GpuProducer producer) const
    {
        // Terrain layers blend over their base layer's mesh.
        if (producer == GpuProducer::Terrain || mBuckets[bucket].mOrder != BinOrder::State)
            return false;
        const osg::StateSet& state = *mBuckets[bucket].mStateSet;
        const auto explicitlyOn = [&](osg::StateAttribute::GLMode mode, bool fallback) {
            const osg::StateAttribute::GLModeValue value = state.getMode(mode);
            return value == osg::StateAttribute::INHERIT ? fallback : (value & osg::StateAttribute::ON) != 0;
        };
        const auto* depth = dynamic_cast<const osg::Depth*>(state.getAttribute(osg::StateAttribute::DEPTH));
        // Depth decides each pixel, so triangle order cannot.
        return prepassRestBucket(state) && explicitlyOn(GL_DEPTH_TEST, true) && !explicitlyOn(GL_STENCIL_TEST, false)
            && (depth == nullptr
                || (depth->getWriteMask() && depth->getFunction() != osg::Depth::ALWAYS
                    && depth->getFunction() != osg::Depth::NOTEQUAL));
    }

    void GpuScene::dropBucketLocked(Id bucket)
    {
        if (bucket >= mBuckets.size() || mBuckets[bucket].mUsers == 0)
            return;
        if (--mBuckets[bucket].mUsers == 0)
            mPendingBucketReleases.push_back({ bucket, mLifetimeFrame });
    }

    void GpuScene::drainBucketReleasesLocked(unsigned int frame)
    {
        if (mPendingBucketReleases.empty())
            return;
        std::vector<Id> ready;
        std::erase_if(mPendingBucketReleases, [&](const PendingBucketRelease& pending) {
            const Bucket& bucket = mBuckets[pending.mBucket];
            // A surface matched it while it waited.
            if (bucket.mFree || bucket.mUsers != 0)
                return true;
            // The last culled frames may still draw it.
            if (frame < pending.mFrame + 2
                || std::any_of(bucket.mBatches.begin(), bucket.mBatches.end(),
                    [&](Id batch) { return mBatches[batch].mResident != 0; }))
                return false;
            ready.push_back(pending.mBucket);
            return true;
        });
        if (ready.empty())
            return;
        for (const Id bucket : ready)
            releaseBucketLocked(bucket);
        for (Dispatcher& dispatcher : mDispatchers)
            std::erase_if(dispatcher.mBuckets, [&](Id bucket) { return mBuckets[bucket].mFree; });
        mBatchesDirty = true;
    }

    void GpuScene::releaseBucketLocked(Id id)
    {
        Bucket& bucket = mBuckets[id];
        if (bucket.mFree)
            return;
        for (const Id batch : bucket.mBatches)
        {
            mBatchIds.erase({ id, mBatches[batch].mMesh });
            mBatches[batch] = Batch{ sInvalid, sInvalid, 0, sInvalid };
            mFreeBatches.push_back(batch);
        }
        // Twins go with the bucket that made them.
        const auto dropTwin = [&](auto& twins, const auto& key) {
            const auto found = twins.find(key);
            if (found == twins.end())
                return;
            const Id twin = found->second;
            twins.erase(found);
            if (twin != id)
                dropBucketLocked(twin);
        };
        dropTwin(mDitherBuckets, id);
        dropTwin(mFadeBuckets, id);
        dropTwin(mActorBuckets, std::make_pair(id, false));
        dropTwin(mActorBuckets, std::make_pair(id, true));
        std::erase(mFreshBuckets, id);
        bucket = Bucket{};
        bucket.mStateSet = mFreeState;
        bucket.mFree = true;
        mFreeBuckets.push_back(id);
    }

    bool GpuScene::fades(const osg::StateSet& state)
    {
        return state.getDefinePair("fadeBlend") != nullptr;
    }

    /// Transfers the cache slot's mesh reference.
    void GpuCaptureCallback::adoptMeshLocked(Cache& cache, GpuScene::Id mesh) const
    {
        GpuScene& scene = *mScene.load(std::memory_order_relaxed);
        if (cache.mMesh == mesh)
            return;
        if (cache.mMesh != GpuScene::sInvalid)
            scene.releaseMeshLocked(cache.mMesh);
        if (mesh != GpuScene::sInvalid)
            ++scene.mMeshes[mesh].mUsers;
        cache.mMesh = mesh;
    }

    void GpuCaptureCallback::adoptSurfaceLocked(Cache& cache, GpuScene::Surface surface) const
    {
        GpuScene& scene = *mScene.load(std::memory_order_relaxed);
        if (cache.mSurface.mMaterial == surface.mMaterial && cache.mSurface.mGeneration == surface.mGeneration)
        {
            cache.mSurface = surface;
            return;
        }
        if (scene.liveMaterialLocked(cache.mSurface.mMaterial, cache.mSurface.mGeneration))
            scene.dropMaterialLocked(cache.mSurface.mMaterial);
        scene.addMaterialLocked(surface.mMaterial);
        cache.mSurface = surface;
    }

    std::pair<GpuScene::Id, GpuScene::Surface> GpuCaptureCallback::resolveLocked(osg::Geometry& geometry,
        const std::vector<const osg::StateSet*>& path, unsigned int frame, bool liveMaterial,
        const SceneUtil::RigGeometry* rig) const
    {
        GpuScene& scene = *mScene.load(std::memory_order_relaxed);
        GpuScene::Id mesh = GpuScene::sInvalid;
        Cache* match = nullptr;
        for (Cache& cache : mCache)
        {
            if (cache.mGeometry != &geometry)
                continue;
            if (cache.mMesh < scene.mMeshes.size() && scene.mMeshes[cache.mMesh].mGeometry.get() == &geometry)
                mesh = cache.mMesh;
            if (cache.mPath.size() == path.size()
                && std::equal(cache.mPath.begin(), cache.mPath.end(), path.begin(),
                    [](const osg::ref_ptr<const osg::StateSet>& left, const osg::StateSet* right) {
                        return left.get() == right;
                    }))
                match = &cache;
        }
        if (mesh == GpuScene::sInvalid && rig != nullptr)
        {
            mesh = scene.getMeshLocked(geometry, rig->getSourceGeometry().get());
            if (mesh != GpuScene::sInvalid && !scene.registerSkinLocked(mesh, *rig))
                return { GpuScene::sInvalid, {} };
        }
        else if (mesh != GpuScene::sInvalid)
        {
            // Keep the eviction grace window fresh.
            scene.mMeshes[mesh].mLast = scene.mLifetimeFrame;
        }
        // The surface's bucket picks the mesh width.
        const auto widen = [&](const GpuScene::Surface& surface) {
            const bool wide = surface.mBucket != GpuScene::sInvalid && scene.mBuckets[surface.mBucket].mWide;
            if (rig == nullptr && (mesh == GpuScene::sInvalid || (wide && !scene.mMeshes[mesh].mWide)))
                mesh = scene.getMeshLocked(geometry, nullptr, wide);
        };
        if (match != nullptr && !scene.liveMaterialLocked(match->mSurface.mMaterial, match->mSurface.mGeneration))
            match = nullptr;
        if (match != nullptr)
        {
            widen(match->mSurface);
            adoptMeshLocked(*match, mesh);
            if (liveMaterial)
                scene.refreshMaterialLocked(match->mSurface.mMaterial, frame);
            return { mesh, match->mSurface };
        }

        const GpuScene::Surface surface = scene.getSurfaceLocked(path, 0,
            liveMaterial ? GpuScene::MaterialUpdate::State : GpuScene::MaterialUpdate::None,
            SceneUtil::sharesFirstUv(geometry));
        if (liveMaterial)
            scene.refreshMaterialLocked(surface.mMaterial, frame);
        widen(surface);
        Cache& cache = mCache[mNextCache++ % mCache.size()];
        adoptMeshLocked(cache, mesh);
        adoptSurfaceLocked(cache, surface);
        cache.mGeometry = &geometry;
        cache.mPath.assign(path.begin(), path.end());
        return { mesh, surface };
    }

    bool GpuCaptureCallback::hasLiveMaterial(const osg::NodePath& path) const
    {
        GpuScene& scene = *mScene.load(std::memory_order_relaxed);
        int live = mLiveMaterial.load(std::memory_order_relaxed);
        if (live >= 0)
            return live != 0;
        live = 0;
        for (auto it = path.rbegin(); it != path.rend(); ++it)
        {
            const osg::Node* node = *it;
            // Scene root updaters only set uniforms.
            if (node == scene.mLightManager)
                break;
            if (hasUpdater(node->getUpdateCallback()) || hasUpdater(node->getCullCallback()))
            {
                live = 1;
                break;
            }
        }
        mLiveMaterial.store(live, std::memory_order_relaxed);
        return live != 0;
    }

    osg::ref_ptr<osg::Node> GpuScene::createTerrainChunk(
        Terrain::TerrainDrawable& drawable, const osg::Vec3d& worldOffset, bool lit)
    {
        if (!isEnabled() || drawable.getPasses().empty())
            return nullptr;
        // The chunk manager caches this, so refusals return a retry.
        if (getMesh(drawable) == sInvalid)
            return new GpuTerrainRetry(mCaptureLife, drawable, worldOffset, lit);
        return buildTerrainChunk(drawable, worldOffset, lit);
    }

    bool GpuScene::takeTerrainRetry(unsigned int frame)
    {
        constexpr unsigned int perFrame = 2;
        std::lock_guard<std::mutex> lock(mMutex);
        if (mTerrainRetryFrame != frame)
        {
            mTerrainRetryFrame = frame;
            mTerrainRetries = 0;
        }
        return mTerrainRetries++ < perFrame;
    }

    osg::ref_ptr<osg::Node> GpuScene::buildTerrainChunk(
        Terrain::TerrainDrawable& drawable, const osg::Vec3d& worldOffset, bool lit)
    {
        if (getMesh(drawable) == sInvalid)
            return nullptr;
        std::vector<Instance> instances;
        const Terrain::TerrainDrawable::PassVector& passes = drawable.getPasses();
        for (std::size_t passIndex = 0; passIndex < passes.size(); ++passIndex)
        {
            const osg::ref_ptr<osg::StateSet>& pass = passes[passIndex];
            std::vector<const osg::StateSet*> path;
            if (drawable.getStateSet() != nullptr)
                path.push_back(drawable.getStateSet());
            path.push_back(pass);
            Surface surface;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                surface = getSurfaceLocked(path, static_cast<int>(passIndex) + 1, MaterialUpdate::None,
                    SceneUtil::sharesFirstUv(drawable), drawable.getCompositeMap());
            }
            if (surface.mBucket == sInvalid)
                return nullptr;
            Instance instance;
            instance.mWorld = osg::Matrixd::translate(worldOffset);
            const osg::BoundingBox& box = drawable.getBoundingBox();
            instance.mBounds = osg::BoundingSphered(osg::Vec3d(box.center()) + worldOffset, box.radius());
            instance.mBox = box;
            instance.mSmallFeatureCulling = true;
            instance.mTerrainExtra = passIndex != 0;
            instance.mGeometry = &drawable;
            instance.mBucket = surface.mBucket;
            instance.mMaterial = surface.mMaterial;
            instance.mMaterialGeneration = surface.mGeneration;
            instances.push_back(instance);
        }
        if (instances.size() >= 2)
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            Bucket& first = mBuckets[instances[0].mBucket];
            Bucket& second = mBuckets[instances[1].mBucket];
            const PendingMaterial& firstMaterial = mMaterials[instances[0].mMaterial];
            const PendingMaterial& secondMaterial = mMaterials[instances[1].mMaterial];
            const auto plain = [](const PendingMaterial& material) {
                for (std::size_t slot = 0; slot < sSlotCount; ++slot)
                    if (slot != static_cast<std::size_t>(Shader::MaterialMap::Diffuse)
                        && slot != static_cast<std::size_t>(Shader::MaterialMap::Blend)
                        && material.mTextures[slot] != nullptr)
                        return false;
                return material.mComposite == nullptr;
            };
            const auto coefficients = [](const GpuMaterial& a, const GpuMaterial& b) {
                return std::memcmp(
                           a.mDiffuse, b.mDiffuse, offsetof(GpuMaterial, mTexMatRows) - offsetof(GpuMaterial, mDiffuse))
                    == 0
                    && std::memcmp(a.mSunAmbient, b.mSunAmbient, sizeof(a.mSunAmbient)) == 0;
            };
            const auto& firstUniforms = first.mStateSet->getUniformList();
            const auto& secondUniforms = second.mStateSet->getUniformList();
            const bool sameUniforms = std::equal(firstUniforms.begin(), firstUniforms.end(), secondUniforms.begin(),
                secondUniforms.end(), [](const auto& a, const auto& b) {
                    return a.first == b.first && a.second.second == b.second.second
                        && a.second.first->compare(*b.second.first) == 0;
                });
            if (!first.mLiveUniforms && !second.mLiveUniforms && first.mProgram == second.mProgram && sameUniforms
                && plain(firstMaterial) && plain(secondMaterial)
                && coefficients(firstMaterial.mRecord, secondMaterial.mRecord))
            {
                instances[0].mTerrainPair = 1;
                instances[1].mTerrainPair = 0;
                first.mTerrainPair = second.mTerrainPair = true;
            }
        }
        lit = lit || (mLightManager != nullptr && mLightManager->getDistantLightsEnabled());
        osg::ref_ptr<osg::Node> chunk
            = createChunk(std::move(instances), drawable.getBound(), lit, GpuProducer::Terrain, Mask_Terrain);
        if (chunk && lit)
            chunk->addCullCallback(new SceneUtil::LightListCallback);
        return chunk;
    }

    void GpuScene::setCasterPrograms(const SceneUtil::CasterPrograms& programs)
    {
        instanceCasting(programs.mCasting, mCastingProgramList);
        instanceCasting(programs.mBlocker, mBlockerProgramList);
        instanceCasting(programs.mGrass, mGrassProgramList);
        instanceCasting(programs.mColour, mColourProgramList);
        instanceCasting(programs.mGrassColour, mGrassColourProgramList);
    }

    void GpuScene::instanceCasting(
        const std::vector<osg::ref_ptr<osg::Program>>& programs, std::vector<osg::ref_ptr<osg::Program>>& list)
    {
        list.assign(programs.size(), nullptr);
        for (std::size_t function = 0; function < programs.size(); ++function)
        {
            if (programs[function] == nullptr)
                continue;
            osg::ref_ptr<osg::Program> instanced
                = mShaderManager.getInstancedProgram(*programs[function], sMaterialMode);
            if (instanced == nullptr)
                continue;
            list[function] = instanced;
        }
    }

    const osg::Program* GpuScene::castingProgram(int function, bool blocker, bool grass, bool colour) const
    {
        const bool tinted = colour && !mColourProgramList.empty();
        const std::vector<osg::ref_ptr<osg::Program>>& plain = tinted ? mColourProgramList : mCastingProgramList;
        const std::vector<osg::ref_ptr<osg::Program>>& bent = tinted ? mGrassColourProgramList : mGrassProgramList;
        // Without grass programs grass casts unbent.
        const std::vector<osg::ref_ptr<osg::Program>>& list = blocker ? mBlockerProgramList
            : grass && !bent.empty()                                  ? bent
                                                                      : plain;
        const std::size_t index = static_cast<std::size_t>(function - GL_NEVER);
        if (index >= list.size())
            return nullptr;
        return list[index].get();
    }

    unsigned int GpuScene::getPendingWork() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        std::size_t result = mPendingMeshes.size() + mPendingInstances.size() + mPendingSkins.size()
            + mPendingRigs.size() + mPendingTopologies.size() + mPendingMaterials.size() + mPendingRetired.size();
        for (const FrameUpdates& batch : mFrameUpdates)
            result += batch.mInstances.size() + batch.mMaterials.size() + batch.mRetired.size();
        return static_cast<unsigned int>(result);
    }

    GpuScene::ViewBytes GpuScene::viewBytesLocked() const
    {
        ViewBytes bytes;
        bytes.mTotal = mCaptureBatches.capacity() * sizeof(std::shared_ptr<CaptureBatch>);
        bytes.mCaptureBatches = mCaptureBatches.size();
        bytes.mCaptureCapacity = mCaptureBatches.capacity();
        for (const std::shared_ptr<CaptureBatch>& batch : mCaptureBatches)
        {
            bytes.mTotal += sizeof(CaptureBatch) + batch->mEntries.capacity() * sizeof(CaptureBatch::Entry)
                + batch->mChunks.capacity() * sizeof(CaptureBatch::ChunkRef);
            bytes.mCaptureEntries += batch->mEntries.capacity();
        }
        unsigned int lastFrame = std::numeric_limits<unsigned int>::max();
        const SealedFrame* lastSealed = nullptr;
        for (const auto& [key, view] : mViews)
        {
            bytes.mTotal += sizeof(ViewRecord) + view.mPlanes.capacity() * sizeof(osg::Vec4f)
                + view.mChunks.capacity() * sizeof(ViewRecord::ChunkRef)
                + view.mOrdered.capacity() * sizeof(OrderedStatic) + view.mDynamic.capacity() * sizeof(DynamicInstance)
                + view.mSkins.capacity() * sizeof(SkinUpdate)
                + view.mReceivers.capacity() * sizeof(osg::ref_ptr<const osg::Node>);
            if (view.mParticles != nullptr)
                bytes.mTotal
                    += sizeof(std::vector<ParticleCapture>) + view.mParticles->capacity() * sizeof(ParticleCapture);
            if (view.mFrame == nullptr || (key.first == lastFrame && view.mFrame.get() == lastSealed))
                continue;
            lastFrame = key.first;
            lastSealed = view.mFrame.get();
            bytes.mSealed += sizeof(SealedFrame) + lastSealed->mVertices.capacity()
                + lastSealed->mParticles.capacity() * sizeof(SceneUtil::ParticleQuad)
                + lastSealed->mIndices.capacity() * sizeof(std::uint32_t)
                + lastSealed->mRanges.capacity() * sizeof(SnapshotRange)
                + lastSealed->mPoses.mMatrices.capacity() * sizeof(GpuSkinMatrix)
                + lastSealed->mPoses.mTasks.capacity() * sizeof(GpuPoseTask);
        }
        bytes.mMaterial = mFrameUpdates.size() * sizeof(FrameUpdates);
        for (const FrameUpdates& batch : mFrameUpdates)
        {
            bytes.mMaterial += batch.mMaterials.capacity() * sizeof(PendingMaterial)
                + batch.mRetired.capacity() * sizeof(PendingRetire);
            bytes.mSealed += batch.mInstances.capacity() * sizeof(PendingInstances);
            for (const PendingInstances& pending : batch.mInstances)
                bytes.mSealed += pending.mRecords.capacity() * sizeof(GpuInstance)
                    + pending.mOcclusion.capacity() * sizeof(GpuOcclusion);
        }
        bytes.mSealed += bytes.mMaterial;
        bytes.mTotal += bytes.mSealed;
        return bytes;
    }

    void GpuScene::reportStats(unsigned int frame, osg::Stats& stats) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        const std::size_t bytes = mTextures->mProxyBytes + mTextures->mPendingBytes;
        const std::size_t budget = mTextures->budget();
        const std::size_t overage = budget != 0 && bytes > budget ? bytes - budget : 0;
        stats.setAttribute(frame, "GPU texture bytes", static_cast<double>(bytes));
        stats.setAttribute(frame, "GPU texture budget", static_cast<double>(mTextures->mBudgetBytes));
        stats.setAttribute(frame, "GPU texture available", static_cast<double>(budget));
        stats.setAttribute(frame, "GPU mesh bytes", static_cast<double>(mVertices.mUsed * sizeof(GpuVertex)));
        stats.setAttribute(frame, "GPU mesh extent", static_cast<double>(mVertices.mExtent * sizeof(GpuVertex)));
        stats.setAttribute(frame, "GPU mesh budget", static_cast<double>(mMeshBudgetBytes));
        stats.setAttribute(frame, "GPU mesh evictions", static_cast<double>(mMeshEvictions));
        stats.setAttribute(frame, "GPU material buckets", static_cast<double>(mBuckets.size() - mFreeBuckets.size()));
        std::size_t commands = 0;
        for (const Bucket& bucket : mBuckets)
            commands += bucket.mCommandCount;
        stats.setAttribute(frame, "GPU draw commands", static_cast<double>(commands));
        stats.setAttribute(frame, "GPU dynamic instances", static_cast<double>(mDynamicCount.load()));
        stats.setAttribute(frame, "GPU dynamic commands", static_cast<double>(mDynamicCommands.load()));
        const ViewBytes viewBytes = viewBytesLocked();
        stats.setAttribute(frame, "GPU view CPU bytes", static_cast<double>(viewBytes.mTotal));
        stats.setAttribute(frame, "GPU texture handles", static_cast<double>(mTextureHandles.load()));
        stats.setAttribute(frame, "GPU mip changes", static_cast<double>(mTextures->mMipChanges));
        stats.setAttribute(frame, "GPU texture overage", static_cast<double>(overage));
    }

    unsigned int GpuScene::switchModes(unsigned int childCount, unsigned int child)
    {
        // Missing modes use child zero.
        unsigned int modes = 0;
        for (unsigned int mode = 0; mode < sModeCount; ++mode)
            if ((childCount > mode ? mode : 0) == child)
                modes |= 1u << mode;
        return modes;
    }

    osgUtil::CullVisitor* GpuScene::makeCullVisitor()
    {
        return new GpuCullVisitor;
    }

    void GpuScene::setDebugSink(osgUtil::CullVisitor& visitor, DebugSink* sink, const osg::Camera* camera)
    {
        if (auto* gpu = dynamic_cast<GpuCullVisitor*>(&visitor))
            gpu->setDebugSink(sink, camera);
    }

    std::unique_ptr<const GpuTemplate> GpuScene::extract(const osg::Node& node, unsigned int mask, bool bakeBillboards)
    {
        auto result = std::make_unique<GpuTemplate>();
        // Bindless instances have spare flag bits.
        const bool nightDay = Settings::game().mDayNightSwitches;
        GpuExtractor extractor(*this, mask, bakeBillboards, nightDay, *result);
        extractor.visit(&node, osg::Matrixd::identity(), nullptr, 0, osg::Vec3d(), 1.f, true);
        if (result->mGeometries.empty())
            return nullptr;
        return result;
    }

    namespace
    {
        /// Accepts chains of UV and alpha controllers only.
        bool collectLiveUpdaters(osg::Callback& callback, std::vector<std::uintptr_t>& key,
            std::vector<osg::ref_ptr<osg::Callback>>& updaters)
        {
            const auto accept = [&](const SceneUtil::StateSetUpdater* controller) {
                // An alpha controller only sets the alpha uniform.
                if (controller != nullptr && typeid(*controller) == typeid(NifOsg::AlphaController))
                {
                    key.push_back(1);
                    key.push_back(reinterpret_cast<std::uintptr_t>(controller));
                    return true;
                }
                const auto* uv = dynamic_cast<const NifOsg::UVController*>(controller);
                if (uv == nullptr)
                    return false;
                for (const void* part : uv->getAnimationKey())
                    key.push_back(reinterpret_cast<std::uintptr_t>(part));
                for (const unsigned int unit : uv->getTextureUnits())
                    key.push_back(unit);
                key.push_back(0);
                return true;
            };
            for (osg::Callback* cb = &callback; cb != nullptr; cb = cb->getNestedCallback())
            {
                if (auto* composite = dynamic_cast<SceneUtil::CompositeStateSetUpdater*>(cb))
                {
                    for (std::size_t i = 0; i < composite->getNumControllers(); ++i)
                        if (!accept(composite->getController(i)))
                            return false;
                }
                else if (!accept(dynamic_cast<const SceneUtil::StateSetUpdater*>(cb)))
                    return false;
                updaters.emplace_back(cb);
            }
            return !updaters.empty();
        }
    }

    osg::ref_ptr<const osg::StateSet> GpuScene::liveStateSet(const osg::Callback& callback)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        std::vector<std::uintptr_t> key;
        std::vector<osg::ref_ptr<osg::Callback>> updaters;
        // Updaters mutate their interpolator caches.
        if (!collectLiveUpdaters(const_cast<osg::Callback&>(callback), key, updaters))
            return nullptr;
        LiveMaterials& entry = mLiveMaterials[key];
        if (entry.mStateSet == nullptr)
        {
            entry.mStateSet = new osg::StateSet;
            entry.mUpdaters = std::move(updaters);
            for (const osg::ref_ptr<osg::Callback>& updater : entry.mUpdaters)
                dynamic_cast<SceneUtil::StateSetUpdater&>(*updater).setDefaults(entry.mStateSet);
        }
        return entry.mStateSet;
    }

    void GpuScene::bindLiveMaterial(const osg::StateSet& stateSet, Id material)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (auto& [key, entry] : mLiveMaterials)
        {
            if (entry.mStateSet != &stateSet)
                continue;
            if (std::find(entry.mMaterials.begin(), entry.mMaterials.end(), material) == entry.mMaterials.end())
                entry.mMaterials.push_back(material);
            return;
        }
    }

    void GpuScene::refreshLiveMaterials(osg::NodeVisitor& nv)
    {
        const unsigned int frame = nv.getFrameStamp()->getFrameNumber();
        std::lock_guard<std::mutex> lock(mMutex);
        if (mLiveFrame == frame)
            return;
        mLiveFrame = frame;
        for (auto it = mLiveMaterials.begin(); it != mLiveMaterials.end();)
        {
            LiveMaterials& entry = it->second;
            std::erase_if(entry.mMaterials, [&](Id material) {
                return material >= mMaterialStates.size() || mMaterialStates[material] == MaterialState::Published;
            });
            if (entry.mMaterials.empty())
            {
                if (entry.mStateSet->referenceCount() == 1)
                    it = mLiveMaterials.erase(it);
                else
                    ++it;
                continue;
            }
            const bool visible = std::any_of(entry.mMaterials.begin(), entry.mMaterials.end(),
                [&](Id material) { return mMaterialUsers[material] != 0 || frame <= mMaterialLast[material] + 3; });
            if (visible)
            {
                for (const osg::ref_ptr<osg::Callback>& updater : entry.mUpdaters)
                    dynamic_cast<SceneUtil::StateSetUpdater&>(*updater).apply(entry.mStateSet, &nv);
                for (const Id material : entry.mMaterials)
                    refreshMaterialLocked(material, frame);
            }
            ++it;
        }
    }

    bool GpuScene::isTemplateLive(const GpuTemplate& tmpl) const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        for (const GpuGeometry& geometry : tmpl.mGeometries)
            if (!liveMaterialLocked(geometry.mSurface.mMaterial, geometry.mSurface.mGeneration))
                return false;
        return true;
    }

    void GpuScene::appendInstances(const GpuTemplate& tmpl, const osg::Matrixd& refMatrix, float refScale,
        const osg::LOD::MinMaxPair& refDistances, bool smallFeatureCulling, std::vector<Instance>& out) const
    {
        for (const GpuGeometry& geometry : tmpl.mGeometries)
        {
            Instance instance;
            if (geometry.mLod != nullptr)
            {
                const osg::LOD::RangeList& ranges = geometry.mLod->getRangeList();
                if (empty(intersection(ranges[geometry.mLodChild], refDistances)))
                    continue;
                unsigned int survivors = 0;
                for (const LODRange& range : ranges)
                    if (!empty(intersection(range, refDistances)))
                        ++survivors;
                if (survivors > 1)
                {
                    const float lodScale = geometry.mLodScale * refScale;
                    instance.mLod = true;
                    instance.mLodCenter = geometry.mLodCenter * refMatrix;
                    instance.mLodMin = ranges[geometry.mLodChild].first * lodScale;
                    instance.mLodMax = ranges[geometry.mLodChild].second * lodScale;
                }
            }
            instance.mWorld = geometry.mMatrix * refMatrix;
            const float scale = uniformScale(geometry.mMatrix) * refScale;
            instance.mBounds = osg::BoundingSphered(
                osg::Vec3d(geometry.mBounds.center()) * instance.mWorld, geometry.mBounds.radius() * scale);
            instance.mBox = geometry.mBounds;
            // Copy rules leave small features to the chunk node cull.
            instance.mSmallFeatureCulling = smallFeatureCulling && !geometry.mCopyRules;
            instance.mCopyRules = geometry.mCopyRules;
            instance.mModes = geometry.mModes;
            instance.mGeometry = geometry.mGeometry;
            instance.mBucket = geometry.mSurface.mBucket;
            instance.mMaterial = geometry.mSurface.mMaterial;
            instance.mMaterialGeneration = geometry.mSurface.mGeneration;
            out.push_back(std::move(instance));
        }
    }

    bool GpuScene::selfLitLocked(Id material) const
    {
        if (material >= mMaterials.size())
            return false;
        const GpuMaterial& record = mMaterials[material].mRecord;
        const float luma
            = (0.2126f * record.mEmission[0] + 0.7152f * record.mEmission[1] + 0.0722f * record.mEmission[2])
            * record.mParams[1];
        return luma >= sHeatGlow;
    }

    void GpuScene::noteGlowLocked(Id material)
    {
        if (material < mMaterialGlow.size())
            mMaterialGlow[material] = selfLitLocked(material) ? 1 : 0;
    }

    void GpuScene::addHeatLocked(ViewRecord& view, const DynamicInstance& instance, const osg::Geometry& geometry,
        const osg::Matrixd& world, const SceneUtil::ParticleSystem* particles) const
    {
        if (particles == nullptr)
        {
            // Lanterns and signs fail the span cheaply.
            const osg::BoundingBox& local = geometry.getBoundingBox();
            double stretch = 0.;
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 3; ++col)
                    stretch += world(row, col) * world(row, col);
            const double radius = local.radius();
            if (!(4. * radius * radius * stretch >= sHeatSpan * sHeatSpan))
                return;
            if (const auto box = heatBoxLocked(instance.mMaterial, local, world))
                view.mHeat.push_back(*box);
            return;
        }
        // Spell effects of every school glow alike.
        if (instance.mEffect || instance.mProducer == GpuProducer::Effect)
            return;
        osg::Matrixd anchor = world;
        const osg::UserDataContainer* data = particles->getUserDataContainer();
        if (data != nullptr
            && std::ranges::find(data->getDescriptions(), "worldspace") != data->getDescriptions().end())
        {
            // Worldspace particles sit under an inverse world transform.
            const auto* parent = particles->getNumParents() == 1
                ? dynamic_cast<const osg::MatrixTransform*>(particles->getParent(0))
                : nullptr;
            const osg::Callback* callback = parent != nullptr ? parent->getUpdateCallback() : nullptr;
            if (callback == nullptr || typeid(*callback) != typeid(NifOsg::InverseWorldMatrix))
                return;
            anchor = osg::Matrixd::inverse(parent->getMatrix()) * world;
        }
        const double size = particles->getDefaultParticleTemplate().getSizeRange().maximum * anchor.getScale().x();
        if (!(size >= sFireSize))
            return;
        const osg::Vec3d base = anchor.getTrans();
        const double half = size * sFireWidth;
        view.mHeat.emplace_back(base.x() - half, base.y() - half, base.z(), base.x() + half, base.y() + half,
            base.z() + size * sFireHeight);
    }

    std::optional<osg::BoundingBoxd> GpuScene::heatBoxLocked(
        Id material, const osg::BoundingBox& local, const osg::Matrixd& world) const
    {
        if (!local.valid() || !selfLitLocked(material))
            return std::nullopt;
        osg::BoundingBoxd box;
        for (unsigned int corner = 0; corner < 8; ++corner)
            box.expandBy(osg::Vec3d(local.corner(corner)) * world);
        const double span = std::min(box.xMax() - box.xMin(), box.yMax() - box.yMin());
        // Lava lies flat and wide; lanterns and banners do not.
        if (span < sHeatSpan || box.zMax() - box.zMin() > span * sHeatFlat)
            return std::nullopt;
        box.zMax() += sHeatHeight;
        return box;
    }

    void GpuScene::setChunkHeatLocked(Id slot, const std::vector<Instance>& instances)
    {
        if (slot >= mChunkHeat.size())
            mChunkHeat.resize(slot + 1);
        std::vector<osg::BoundingBoxd>& heat = mChunkHeat[slot];
        mHotChunks -= heat.empty() ? 0 : 1;
        heat = mVk != nullptr ? heatBoxesLocked(instances) : std::vector<osg::BoundingBoxd>();
        mHotChunks += heat.empty() ? 0 : 1;
    }

    std::vector<osg::BoundingBoxd> GpuScene::heatBoxesLocked(const std::vector<Instance>& instances) const
    {
        std::vector<osg::BoundingBoxd> result;
        for (const Instance& instance : instances)
            if (const auto box = heatBoxLocked(instance.mMaterial, instance.mBox, instance.mWorld))
                result.push_back(*box);
        return result;
    }

    const std::vector<SceneUtil::GlowPatch>* GpuScene::glowPatchesLocked(const Instance& instance)
    {
        const Id material = instance.mMaterial;
        if (instance.mGeometry == nullptr || material >= mMaterials.size())
            return nullptr;
        const PendingMaterial& entry = mMaterials[material];
        const GpuMaterial& record = entry.mRecord;
        const auto imageOf = [](const osg::ref_ptr<osg::Texture>& texture) -> const osg::Image* {
            return texture != nullptr && texture->getNumImages() > 0 ? texture->getImage(0) : nullptr;
        };
        // Units sit four bits a map in the low word.
        const auto unitOf = [&](Shader::MaterialMap map) {
            return (static_cast<std::uint32_t>(record.mModes[1]) >> (static_cast<std::uint32_t>(map) * 4)) & 15u;
        };
        constexpr std::size_t glowSlot = static_cast<std::size_t>(Shader::MaterialMap::Emissive);
        SceneUtil::GlowSurface surface;
        surface.mEmission
            = osg::Vec3f(record.mEmission[0], record.mEmission[1], record.mEmission[2]) * record.mParams[1];
        surface.mGlow = imageOf(entry.mTextures[glowSlot]);
        const osg::StateSet& state = *mBuckets[instance.mBucket].mStateSet;
        const auto* depth = dynamic_cast<const osg::Depth*>(state.getAttribute(osg::StateAttribute::DEPTH));
        surface.mBlended = (state.getMode(GL_BLEND) & osg::StateAttribute::ON) != 0;
        surface.mDepthWrite = depth == nullptr || depth->getWriteMask();
        if (!SceneUtil::mayGlow(surface))
            return nullptr;
        const std::uint32_t generation = material < mMaterialGenerations.size() ? mMaterialGenerations[material] : 0;
        const auto key = std::make_pair(instance.mGeometry.get(), material);
        auto found = mGlowMeshes.find(key);
        if (found != mGlowMeshes.end() && found->second.mGeneration == generation)
            return &found->second.mPatches;
        surface.mDiffuse = imageOf(entry.mTextures[0]);
        surface.mDiffuseUnit = unitOf(Shader::MaterialMap::Diffuse);
        surface.mGlowUnit = unitOf(Shader::MaterialMap::Emissive);
        GlowMesh& mesh = mGlowMeshes[key];
        mesh.mGeometry = instance.mGeometry;
        mesh.mGeneration = generation;
        mesh.mPatches = SceneUtil::findGlowPatches(*instance.mGeometry, surface);
        return &mesh.mPatches;
    }

    osg::Vec4f GpuScene::particleGlowLocked(ParticleEntry& entry)
    {
        const Id material = entry.mDraw.mMaterial;
        const Id bucket = entry.mDraw.mBucket;
        if (!entry.mLit.has_value() || material >= mMaterials.size() || bucket >= mBuckets.size())
            return osg::Vec4f();
        const std::uint32_t generation = material < mMaterialGenerations.size() ? mMaterialGenerations[material] : 0;
        const auto key = std::make_tuple(material, bucket, generation);
        if (entry.mGlowKey == key)
            return entry.mGlow;
        const PendingMaterial& pending = mMaterials[material];
        const GpuMaterial& record = pending.mRecord;
        const osg::StateSet& state = *mBuckets[bucket].mStateSet;
        const auto* blend = dynamic_cast<const osg::BlendFunc*>(state.getAttribute(osg::StateAttribute::BLENDFUNC));
        const bool blended = (state.getMode(GL_BLEND) & osg::StateAttribute::ON) != 0;
        SceneUtil::ParticleSurface surface;
        surface.mEmission
            = osg::Vec3f(record.mEmission[0], record.mEmission[1], record.mEmission[2]) * record.mParams[1];
        const osg::ref_ptr<osg::Texture>& diffuse = pending.mTextures[0];
        surface.mDiffuse = diffuse != nullptr && diffuse->getNumImages() > 0 ? diffuse->getImage(0) : nullptr;
        surface.mGlowMap = pending.mTextures[static_cast<std::size_t>(Shader::MaterialMap::Emissive)] != nullptr;
        // Without a function, blending takes source alpha over.
        surface.mBlended = blended;
        surface.mAdditive = blended && blend != nullptr && blend->getDestinationRGB() == GL_ONE;
        surface.mAlphaWeighted = blended && (blend == nullptr || blend->getSourceRGB() == GL_SRC_ALPHA);
        surface.mLit = *entry.mLit;
        entry.mGlow = SceneUtil::particleGlow(surface);
        entry.mGlowKey = key;
        return entry.mGlow;
    }

    void GpuScene::setChunkGlowLocked(Id slot, const std::vector<Instance>& instances, GpuProducer producer,
        bool fixture, const std::vector<std::pair<std::uint32_t, std::uint32_t>>& hidden)
    {
        if (slot >= mChunkGlow.size())
            mChunkGlow.resize(slot + 1);
        std::vector<WorldGlow>& glow = mChunkGlow[slot];
        mGlowChunks -= glow.empty() ? 0 : 1;
        glow.clear();
        // Lights already light; sky, water and terrain never glow.
        const bool objects = producer == GpuProducer::Paged || producer == GpuProducer::Animation;
        if (mVk == nullptr || fixture || !objects)
            return;
        for (std::size_t index = 0; index < instances.size(); ++index)
        {
            const Instance& instance = instances[index];
            // Only the nearest detail level glows.
            if ((instance.mLod && instance.mLodMin > 0.f) || std::ranges::any_of(hidden, [&](const auto& range) {
                    return index >= range.first && index - range.first < range.second;
                }))
                continue;
            const std::vector<SceneUtil::GlowPatch>* patches = glowPatchesLocked(instance);
            if (patches == nullptr || patches->empty())
                continue;
            const float scale = uniformScale(instance.mWorld);
            if (!(scale > 0.f))
                continue;
            for (const SceneUtil::GlowPatch& patch : *patches)
            {
                WorldGlow world;
                world.mCentre = osg::Vec3d(patch.mCentre) * instance.mWorld;
                world.mNormal = osg::Matrixd::transform3x3(patch.mNormal, instance.mWorld);
                world.mNormal.normalize();
                world.mAcross = osg::Matrixd::transform3x3(patch.mAcross, instance.mWorld);
                world.mAlong = osg::Matrixd::transform3x3(patch.mAlong, instance.mWorld);
                world.mFlux = patch.mFlux * (scale * scale);
                world.mModes = instance.mModes;
                world.mInstance = static_cast<std::uint32_t>(index);
                glow.push_back(world);
            }
        }
        mGlowChunks += glow.empty() ? 0 : 1;
    }

    osg::ref_ptr<osg::Node> GpuScene::createChunk(std::vector<Instance>&& instances, const osg::BoundingSphere& bound,
        bool lit, GpuProducer producer, unsigned int mask, bool fixture)
    {
        if (instances.empty())
            return nullptr;

        // Geometry packing runs outside the scene lock.
        std::vector<std::tuple<const osg::Geometry*, bool, bool>> missing;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (const Instance& instance : instances)
            {
                const std::tuple<const osg::Geometry*, bool, bool> key(instance.mGeometry.get(),
                    reordersLocked(instance.mBucket, producer), mBuckets[instance.mBucket].mWide);
                if (findMeshLocked(*std::get<0>(key), std::get<1>(key), std::get<2>(key)) == sInvalid
                    && std::find(missing.begin(), missing.end(), key) == missing.end())
                    missing.push_back(key);
            }
        }
        std::vector<std::tuple<const osg::Geometry*, bool, PendingMesh>> packed;
        packed.reserve(missing.size());
        for (const auto& [geometry, reordered, wide] : missing)
        {
            PendingMesh pending;
            if (!packMesh(*geometry, pending, wide))
                continue;
            if (reordered)
                SceneUtil::optimizeVertexReuse(pending.mVertices, pending.mIndices, pending.mWide);
            packed.emplace_back(geometry, reordered, std::move(pending));
        }

        std::lock_guard<std::mutex> lock(mMutex);
        for (auto& [geometry, reordered, pending] : packed)
            adoptPackedMeshLocked(*geometry, std::move(pending), reordered);
        std::vector<Id> meshes;
        meshes.reserve(instances.size());
        for (const Instance& instance : instances)
        {
            meshes.push_back(chunkMeshLocked(
                *instance.mGeometry, reordersLocked(instance.mBucket, producer), mBuckets[instance.mBucket].mWide));
            if (meshes.back() == sInvalid || !liveMaterialLocked(instance.mMaterial, instance.mMaterialGeneration))
                return nullptr;
        }
        Chunk chunk;
        for (const Instance& instance : instances)
            chunk.mBounds.expandBy(instance.mBounds);
        chunk.mAnchor = chunk.mBounds.center();
        chunk.mGeneration = mNextGeneration++;
        if (mNextGeneration == 0)
            mNextGeneration = 1;
        chunk.mInstanceCount = static_cast<std::uint32_t>(instances.size());
        // Indices share their word with the cull's fade byte.
        chunk.mFirstInstance = mInstances.allocate(chunk.mInstanceCount, 1u << sInstanceIndexBits);
        if (chunk.mFirstInstance == sInvalid)
            return nullptr;
        chunk.mProducer = producer;
        chunk.mMask = mask;
        chunk.mFixture = fixture;
        if ((mask & Mask_Static) != 0)
            mStaticRevision.fetch_add(1, std::memory_order_relaxed);
        chunk.mOrdered.reserve(std::count_if(instances.begin(), instances.end(),
            [&](const Instance& instance) { return mBuckets[instance.mBucket].mOrder != BinOrder::State; }));
        for (std::size_t i = 0; i < instances.size(); ++i)
        {
            const Instance& instance = instances[i];
            if (mBuckets[instance.mBucket].mOrder == BinOrder::State)
                continue;
            chunk.mOrdered.push_back(OrderedStatic{ osg::Vec3f(instance.mBounds.center() - chunk.mAnchor),
                chunk.mFirstInstance + static_cast<Id>(i), instance.mBucket,
                static_cast<float>(instance.mBounds.radius()), mMeshes[meshes[i]].mVertexCount,
                mMeshes[meshes[i]].mIndexCount });
        }
        listDepthBuckets(chunk);
        Id slot;
        if (!mFreeChunks.empty())
        {
            slot = mFreeChunks.back();
            mFreeChunks.pop_back();
        }
        else
        {
            slot = static_cast<Id>(mChunks.size());
            mChunks.emplace_back();
        }

        std::map<Id, std::uint32_t> batchCounts;
        PendingInstances pending;
        pending.mChunk = slot;
        pending.mGeneration = chunk.mGeneration;
        pending.mFirst = chunk.mFirstInstance;
        pending.mRecords.reserve(instances.size());
        pending.mOcclusion.reserve(instances.size());
        for (std::size_t i = 0; i < instances.size(); ++i)
        {
            const Instance& instance = instances[i];
            const Id meshId = meshes[i];
            const auto key = std::make_pair(instance.mBucket, meshId);
            auto batchIt = mBatchIds.find(key);
            if (batchIt == mBatchIds.end())
            {
                Id batchId = static_cast<Id>(mBatches.size());
                if (mFreeBatches.empty())
                    mBatches.push_back(Batch{ instance.mBucket, meshId, 0 });
                else
                {
                    batchId = mFreeBatches.back();
                    mFreeBatches.pop_back();
                    mBatches[batchId] = Batch{ instance.mBucket, meshId, 0 };
                }
                mBuckets[instance.mBucket].mBatches.push_back(batchId);
                batchIt = mBatchIds.emplace(key, batchId).first;
            }
            if (chunk.mProducer == GpuProducer::Groundcover)
                mBuckets[instance.mBucket].mGrass = true;
            const Id batch = batchIt->second;
            ++mBatches[batch].mResident;
            ++batchCounts[batch];
            chunk.mMeshes.push_back(meshId);
            chunk.mMaterials.push_back(instance.mMaterial);
            pending.mRecords.push_back(
                makeRecord(instance, chunk.mAnchor, batch, slot, chunk.mGeneration, chunk.mProducer));
            if (chunk.mProducer == GpuProducer::Terrain && instance.mTerrainPair < instances.size()
                && pending.mRecords.back().mMaterial[1] == sTerrainMorph)
                pending.mRecords.back().mMaterial[3] = chunk.mFirstInstance + instance.mTerrainPair + 1;
            pending.mOcclusion.push_back(makeOcclusion(instance));
        }
        chunk.mBatchCounts.assign(batchCounts.begin(), batchCounts.end());
        std::sort(chunk.mMeshes.begin(), chunk.mMeshes.end());
        chunk.mMeshes.erase(std::unique(chunk.mMeshes.begin(), chunk.mMeshes.end()), chunk.mMeshes.end());
        for (const Id meshId : chunk.mMeshes)
            ++mMeshes[meshId].mUsers;
        std::sort(chunk.mMaterials.begin(), chunk.mMaterials.end());
        chunk.mMaterials.erase(std::unique(chunk.mMaterials.begin(), chunk.mMaterials.end()), chunk.mMaterials.end());
        for (const Id material : chunk.mMaterials)
            addMaterialLocked(material);
        // Only the Vulkan distortion pass draws the haze.
        setChunkHeatLocked(slot, instances);
        setChunkGlowLocked(slot, instances, chunk.mProducer, chunk.mFixture);
        mResidentBound.expandBy(chunk.mBounds);
        mBoundDirty = true;
        mBatchesDirty = true;
        mPendingInstances.push_back(std::move(pending));
        mChunks[slot] = std::move(chunk);
        osg::ref_ptr<GpuChunkNode> node = new GpuChunkNode(*this, slot, mChunks[slot].mGeneration, lit, bound);
        mChunkNodes.insert(node.get());
        return node;
    }

    GpuScene::GpuInstance GpuScene::makeRecord(
        const Instance& instance, const osg::Vec3d& origin, Id batch, Id slot, Id generation, GpuProducer producer)
    {
        GpuInstance record{};
        const osg::Matrixd m = relativeMatrix(instance.mWorld, origin);
        const osg::Vec3d center = instance.mBounds.center() - origin;
        const osg::Vec3d lod = instance.mLodCenter - origin;
        for (int row = 0; row < 3; ++row)
            for (int col = 0; col < 4; ++col)
                record.mRows[row][col] = static_cast<float>(m(col, row));
        record.mBounds[0] = static_cast<float>(center.x());
        record.mBounds[1] = static_cast<float>(center.y());
        record.mBounds[2] = static_cast<float>(center.z());
        record.mBounds[3] = static_cast<float>(instance.mBounds.radius());
        record.mLod[0] = static_cast<float>(lod.x());
        record.mLod[1] = static_cast<float>(lod.y());
        record.mLod[2] = static_cast<float>(lod.z());
        record.mLod[3] = instance.mLodMin;
        unsigned int flags = 0;
        if (instance.mSmallFeatureCulling)
            flags |= sFlagSmallFeature;
        if (instance.mLod)
            flags |= sFlagLod;
        if (instance.mTerrainExtra)
            flags |= sFlagTerrainExtra;
        // Neither kind stays inside its box; copy rules skip occlusion.
        if (producer == GpuProducer::Sky || producer == GpuProducer::Groundcover || instance.mCopyRules)
            flags |= sFlagNoOcclusion;
        flags |= instance.mModes << sFlagModeShift;
        record.mMeta[0] = batch | (flags << 24);
        record.mMeta[1] = slot;
        record.mMeta[2] = generation;
        std::memcpy(&record.mMeta[3], &instance.mLodMax, sizeof(float));
        record.mMaterial[0] = instance.mMaterial;
        // Placed statics dissolve instead of popping, except copy rules.
        const bool copyRules = instance.mCopyRules;
        if (!copyRules && (producer == GpuProducer::Paged || producer == GpuProducer::Animation))
            record.mMaterial[1] = sStaticFades;
        // Copy rules skip paging reach and birth fades.
        if (!copyRules && instance.mPagingReach > 0.f)
        {
            record.mMaterial[1] |= sStaticReach;
            record.mMaterial[3] = std::bit_cast<std::uint32_t>(instance.mPagingReach);
        }
        else if (!copyRules && instance.mBorn >= 0.f)
        {
            record.mMaterial[1] |= sStaticFades | sStaticBorn;
            record.mMaterial[3] = std::bit_cast<std::uint32_t>(instance.mBorn);
        }
        if (producer == GpuProducer::Terrain)
            record.mMaterial[1] |= sTerrainMorph;
        return record;
    }

    GpuScene::GpuOcclusion GpuScene::makeOcclusion(const Instance& instance)
    {
        GpuOcclusion record{};
        for (int i = 0; i < 3; ++i)
        {
            record.mMin[i] = instance.mBox._min[i];
            record.mMax[i] = instance.mBox._max[i];
        }
        return record;
    }

    bool GpuScene::updateChunk(
        osg::Node& node, const std::vector<Instance>& instances, const osg::BoundingSphere& bound)
    {
        auto* chunkNode = dynamic_cast<GpuChunkNode*>(&node);
        if (chunkNode == nullptr || !chunkNode->isOwnedBy(*this))
            return false;
        std::lock_guard<std::mutex> lock(mMutex);
        const Id slot = chunkNode->getSlot();
        Chunk& chunk = mChunks[slot];
        if (chunk.mInstanceCount != instances.size())
            return false;
        std::map<Id, std::uint32_t> counts;
        std::vector<Id> meshes;
        meshes.reserve(instances.size());
        for (const Instance& instance : instances)
        {
            meshes.push_back(findMeshLocked(*instance.mGeometry, reordersLocked(instance.mBucket, chunk.mProducer)));
            if (meshes.back() == sInvalid
                || std::find(chunk.mMaterials.begin(), chunk.mMaterials.end(), instance.mMaterial)
                    == chunk.mMaterials.end())
                return false;
            const auto batch = mBatchIds.find({ instance.mBucket, meshes.back() });
            if (batch == mBatchIds.end())
                return false;
            ++counts[batch->second];
        }
        // Changed batches need new slot ranges.
        if (!std::equal(counts.begin(), counts.end(), chunk.mBatchCounts.begin(), chunk.mBatchCounts.end(),
                [](const auto& left, const auto& right) {
                    return left.first == right.first && left.second == right.second;
                }))
            return false;
        chunkNode->setBound(bound);
        // One change spans both volumes.
        osg::BoundingSphered swept = chunk.mBounds;
        // The first move has no poses to measure from.
        float motion = chunk.mPoses.size() == instances.size() ? 0.f : std::numeric_limits<float>::infinity();
        chunk.mPoses.resize(instances.size());
        PendingInstances pending;
        pending.mChunk = slot;
        pending.mGeneration = chunk.mGeneration;
        pending.mFirst = chunk.mFirstInstance;
        pending.mRecords.reserve(instances.size());
        pending.mOcclusion.reserve(instances.size());
        chunk.mBounds = osg::BoundingSphered();
        for (const Instance& instance : instances)
            chunk.mBounds.expandBy(instance.mBounds);
        chunk.mAnchor = chunk.mBounds.center();
        chunk.mOrdered.clear();
        chunk.mOrdered.reserve(std::count_if(instances.begin(), instances.end(),
            [&](const Instance& instance) { return mBuckets[instance.mBucket].mOrder != BinOrder::State; }));
        for (std::size_t i = 0; i < instances.size(); ++i)
        {
            const Instance& instance = instances[i];
            motion = std::max(motion, cornerMotion(instance.mBox, chunk.mPoses[i], instance.mWorld));
            chunk.mPoses[i] = instance.mWorld;
            const Id meshId = meshes[i];
            const Id batch = mBatchIds.at(std::make_pair(instance.mBucket, meshId));
            pending.mRecords.push_back(
                makeRecord(instance, chunk.mAnchor, batch, slot, chunk.mGeneration, chunk.mProducer));
            pending.mOcclusion.push_back(makeOcclusion(instance));
            if (mBuckets[instance.mBucket].mOrder != BinOrder::State)
                chunk.mOrdered.push_back(OrderedStatic{ osg::Vec3f(instance.mBounds.center() - chunk.mAnchor),
                    chunk.mFirstInstance + static_cast<Id>(i), instance.mBucket,
                    static_cast<float>(instance.mBounds.radius()), mMeshes[meshId].mVertexCount,
                    mMeshes[meshId].mIndexCount });
        }
        listDepthBuckets(chunk);
        for (const auto& [first, count] : chunk.mHidden)
            std::fill_n(pending.mRecords.begin() + first, count, GpuInstance{});
        setChunkHeatLocked(slot, instances);
        setChunkGlowLocked(slot, instances, chunk.mProducer, chunk.mFixture, chunk.mHidden);
        mResidentBound.expandBy(chunk.mBounds);
        mBoundDirty = true;
        swept.expandBy(chunk.mBounds);
        noteCasterChange(chunk, swept, motion);
        const auto queued
            = std::find_if(mPendingInstances.begin(), mPendingInstances.end(), [&](const PendingInstances& item) {
                  return item.mChunk == pending.mChunk && item.mGeneration == pending.mGeneration && !item.mPatch;
              });
        if (queued == mPendingInstances.end())
            mPendingInstances.push_back(std::move(pending));
        else
            *queued = std::move(pending);
        return true;
    }

    void GpuScene::listDepthBuckets(Chunk& chunk) const
    {
        chunk.mDepthBuckets.clear();
        chunk.mTraversal = false;
        for (const OrderedStatic& item : chunk.mOrdered)
        {
            if (mBuckets[item.mBucket].mOrder == BinOrder::Depth)
                chunk.mDepthBuckets.push_back(item.mBucket);
            else
                chunk.mTraversal = true;
        }
        std::sort(chunk.mDepthBuckets.begin(), chunk.mDepthBuckets.end());
        chunk.mDepthBuckets.erase(
            std::unique(chunk.mDepthBuckets.begin(), chunk.mDepthBuckets.end()), chunk.mDepthBuckets.end());
        thread_local std::vector<std::pair<std::array<std::int64_t, 4>, osg::Vec3f>> cells;
        cells.clear();
        for (const OrderedStatic& item : chunk.mOrdered)
        {
            if (mBuckets[item.mBucket].mOrder != BinOrder::Depth)
                continue;
            const osg::Vec3f cell = item.mCenter / sDepthCell;
            cells.emplace_back(
                std::array<std::int64_t, 4>{ item.mBucket, static_cast<std::int64_t>(std::floor(cell.x())),
                    static_cast<std::int64_t>(std::floor(cell.y())), static_cast<std::int64_t>(std::floor(cell.z())) },
                item.mCenter);
        }
        chunk.mDepthItems = static_cast<std::uint32_t>(cells.size());
        std::sort(
            cells.begin(), cells.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
        chunk.mDepthCenters.clear();
        for (std::size_t first = 0; first < cells.size();)
        {
            std::size_t last = first;
            osg::Vec3f sum;
            for (; last < cells.size() && cells[last].first == cells[first].first; ++last)
                sum += cells[last].second;
            const auto count = static_cast<float>(last - first);
            chunk.mDepthCenters.push_back({ sum / count, static_cast<Id>(cells[first].first[0]), count });
            first = last;
        }
    }

    bool GpuScene::hideInstances(osg::Node& node, std::uint32_t first, std::uint32_t count)
    {
        auto* chunkNode = dynamic_cast<GpuChunkNode*>(&node);
        if (chunkNode == nullptr || !chunkNode->isOwnedBy(*this) || count == 0)
            return false;
        std::lock_guard<std::mutex> lock(mMutex);
        const Id slot = chunkNode->getSlot();
        if (slot >= mChunks.size())
            return false;
        Chunk& chunk = mChunks[slot];
        if (chunk.mGeneration != chunkNode->getGeneration() || first > chunk.mInstanceCount
            || count > chunk.mInstanceCount - first)
            return false;
        chunk.mHidden.emplace_back(first, count);
        if (slot < mChunkGlow.size() && !mChunkGlow[slot].empty())
        {
            std::erase_if(mChunkGlow[slot],
                [&](const WorldGlow& glow) { return glow.mInstance >= first && glow.mInstance - first < count; });
            mGlowChunks -= mChunkGlow[slot].empty() ? 1 : 0;
        }
        PendingInstances pending;
        pending.mChunk = slot;
        pending.mGeneration = chunk.mGeneration;
        pending.mFirst = chunk.mFirstInstance + first;
        // The cull drops records of generation zero.
        pending.mRecords.assign(count, GpuInstance{});
        pending.mPatch = true;
        mPendingInstances.push_back(std::move(pending));
        if ((chunk.mMask & Mask_Static) != 0)
            mStaticRevision.fetch_add(1, std::memory_order_relaxed);
        noteCasterChange(chunk, chunk.mBounds);
        return true;
    }

    void GpuScene::releaseChunk(GpuChunkNode& node, Id slot)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        removeResidentLocked(node);
        mChunkNodes.erase(&node);
        // The draw thread may still draw the last culled frame.
        mPendingChunkReleases.push_back({ slot, mLifetimeFrame });
        mResidentBoundStale = true;
    }

    void GpuScene::drainChunkReleasesLocked(unsigned int frame)
    {
        std::erase_if(mPendingChunkReleases, [&](const PendingChunkRelease& pending) {
            if (frame < pending.mFrame + 2 || mChunks[pending.mSlot].mCaptures != 0
                || mChunkFades.retains({ pending.mSlot, mChunks[pending.mSlot].mGeneration }))
                return false;
            releaseChunkLocked(pending.mSlot);
            return true;
        });
    }

    void GpuScene::releaseChunkLocked(Id slot)
    {
        std::erase_if(mPendingInstances, [&](const PendingInstances& pending) { return pending.mChunk == slot; });
        Chunk& chunk = mChunks[slot];
        mChunkFades.forget({ slot, chunk.mGeneration });
        // A trace names instances that die before its tables.
        {
            const std::lock_guard lock(mTraceMutex);
            if (Diagnostics::TraceRecorder* const recorder = mTrace.load(std::memory_order_relaxed))
            {
                Diagnostics::Json json;
                json.beginObject();
                json.key("frame").value(static_cast<double>(mLifetimeFrame));
                json.key("chunk").value(static_cast<double>(slot));
                json.key("generation").value(static_cast<double>(chunk.mGeneration));
                json.pair("producer", sProducerNames[static_cast<std::size_t>(chunk.mProducer)]);
                json.key("first_instance").value(static_cast<double>(chunk.mFirstInstance));
                json.key("instance_count").value(static_cast<double>(chunk.mInstanceCount));
                json.key("centre").beginArray();
                for (int axis = 0; axis < 3; ++axis)
                    json.value(chunk.mBounds.center()[axis]);
                json.endArray();
                json.key("radius").value(chunk.mBounds.radius());
                json.key("meshes").beginArray();
                for (const Id meshId : chunk.mMeshes)
                {
                    osg::ref_ptr<const osg::Geometry> geometry;
                    json.value(mMeshes[meshId].mGeometry.lock(geometry) ? std::string_view(geometry->getName())
                                                                        : std::string_view());
                }
                json.endArray();
                json.endObject();
                recorder->post(Diagnostics::Priority::P1, [line = json.text()](Diagnostics::TraceFiles& files) {
                    std::string& lines = files["trace/released.jsonl"];
                    lines += line;
                    lines += '\n';
                });
            }
        }
        dropResidentsLocked(chunk.mBatchCounts);
        for (const Id meshId : chunk.mMeshes)
            releaseMeshLocked(meshId);
        for (const Id material : chunk.mMaterials)
            dropMaterialLocked(material);
        mInstances.free(chunk.mFirstInstance, chunk.mInstanceCount);
        setChunkHeatLocked(slot, {});
        setChunkGlowLocked(slot, {}, chunk.mProducer, chunk.mFixture);
        chunk = Chunk();
        mFreeChunks.push_back(slot);
        mResidentBoundStale = true;
        mBatchesDirty = true;
    }

    void GpuScene::update(unsigned int frame)
    {
        // Releases drain on the next enable.
        if (!isEnabled())
            return;
        std::vector<std::pair<osg::ref_ptr<osg::Drawable>, bool>> drawables;
        bool boundDirty = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            // Visits within one frame share a poll.
            const bool polls = frame > mLifetimeFrame;
            mLifetimeFrame = std::max(mLifetimeFrame, frame);
            if (polls)
                pollDynamicCastersLocked();
            drainMeshReleasesLocked();
            drainChunkReleasesLocked(frame);
            drainBatchReleasesLocked(frame);
            retireMaterialsLocked(frame);
            drainBucketReleasesLocked(frame);
            mTextures->prepareTiers();
            mTextures->manage(*this, frame);
            // Twin growth may hold four buffers.
            mMeshBudgetBytes = mTextures->mBudgetBytes / 8;
            const std::size_t used
                = (mVertices.mUsed - mWideRecords.load(std::memory_order_relaxed)) * SceneUtil::sBudgetVertexBytes;
            if (mMeshBudgetBytes != 0 && used > mMeshBudgetBytes)
                evictMeshesLocked(frame, used - mMeshBudgetBytes);
            // A changed budget or reservation lifts the cap; meshes retry.
            if (mMeshCapBytes.load(std::memory_order_relaxed) != 0
                && mMeshCapInputs
                    != std::make_pair(
                        mTextures->mBudgetBytes, mTextures->mReservedBytes.load(std::memory_order_relaxed)))
            {
                mMeshCapBytes.store(0, std::memory_order_relaxed);
                mPendingMeshes.insert(mPendingMeshes.end(), std::make_move_iterator(mFailedMeshes.begin()),
                    std::make_move_iterator(mFailedMeshes.end()));
                mFailedMeshes.clear();
            }
            if ((!mSupported.load(std::memory_order_relaxed) || !mSkinSupported.load(std::memory_order_relaxed))
                && !mRigRegistry.empty())
            {
                restoreRigsLocked();
                while (!mRigRegistry.empty())
                    removeActorLocked(*mRigRegistry.front().mActor);
                updateRigCullLocked();
            }
            mActorSnapshots.clear();
            std::size_t first = 0;
            while (first < mRigRegistry.size())
            {
                SceneUtil::PositionAttitudeTransform& actor = *mRigRegistry[first].mActor;
                std::size_t last = first + 1;
                while (last < mRigRegistry.size() && mRigRegistry[last].mActor == &actor)
                    ++last;
                osg::Matrix matrix;
                actor.computeLocalToWorldMatrix(matrix, nullptr);
                mActorSnapshots.emplace(&actor, ActorSnapshot{ actor.getNodeMask(), matrix });
                first = last;
            }
            if (mResidentBoundStale)
            {
                mResidentBoundStale = false;
                mResidentBound = osg::BoundingSphered();
                for (const Chunk& chunk : mChunks)
                    if (chunk.mGeneration != 0)
                        mResidentBound.expandBy(chunk.mBounds);
                mBoundDirty = true;
            }
            drawables.swap(mPendingDrawables);
            boundDirty = mBoundDirty;
            mBoundDirty = false;
        }
        for (const auto& [drawable, ordered] : drawables)
            (ordered ? mOrderedNode.get() : static_cast<osg::Group*>(mNode.get()))->addChild(drawable);
        if (boundDirty)
            mNode->dirtyBound();
    }

    osg::BoundingSphere GpuScene::getResidentBound() const
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mResidentBound.valid())
            return osg::BoundingSphere();
        const osg::Vec3f center(mResidentBound.center());
        const double radius = mResidentBound.radius() + (mResidentBound.center() - osg::Vec3d(center)).length();
        return osg::BoundingSphere(
            center, std::nextafter(static_cast<float>(radius), std::numeric_limits<float>::infinity()));
    }
}
