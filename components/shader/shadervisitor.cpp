#include "shadervisitor.hpp"

#include <set>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>

#include <osg/AlphaFunc>
#include <osg/BlendFunc>
#include <osg/ColorMaski>
#include <osg/GLExtensions>
#include <osg/Geometry>
#include <osg/Group>
#include <osg/Multisample>
#include <osg/Texture>
#include <osg/ValueObject>

#include <osgParticle/ParticleSystem>

#include <osgUtil/TangentSpaceGenerator>

#include <components/debug/debuglog.hpp>
#include <components/misc/combinedperformance.hpp>
#include <components/misc/osguservalues.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/sceneutil/glextensions.hpp>
#include <components/sceneutil/material.hpp>
#include <components/sceneutil/morphgeometry.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/riggeometryosgaextension.hpp>
#include <components/sceneutil/texturetype.hpp>
#include <components/sceneutil/util.hpp>
#include <components/sceneutil/vertexattributes.hpp>
#include <components/settings/settings.hpp>
#include <components/stereo/stereomanager.hpp>
#include <components/vfs/manager.hpp>

#include "removedalphafunc.hpp"
#include "shadermanager.hpp"

namespace Shader
{
    /**
     * Miniature version of osg::StateSet used to track state added by the shader visitor which should be ignored when
     * it's applied a second time, and removed when shaders are removed.
     * Actual StateAttributes aren't kept as they're recoverable from the StateSet this is attached to - we just want
     * the TypeMemberPair as that uniquely identifies which of those StateAttributes it was we're tracking.
     * Not all StateSet features have been added yet - we implement an equivalently-named method to each of the StateSet
     * methods called in createProgram, and implement new ones as they're needed.
     */
    class AddedState : public osg::Object
    {
    public:
        AddedState() = default;
        AddedState(const AddedState& rhs, const osg::CopyOp& copyOp)
            : osg::Object(rhs, copyOp)
            , mUniforms(rhs.mUniforms)
            , mModes(rhs.mModes)
            , mAttributes(rhs.mAttributes)
            , mTextureAttributes(rhs.mTextureAttributes)
            , mFallbacks(rhs.mFallbacks)
        {
        }

        void addUniform(const std::string& name) { mUniforms.emplace(name); }
        void setMode(osg::StateAttribute::GLMode mode) { mModes.emplace(mode); }
        void setAttribute(osg::StateAttribute::TypeMemberPair typeMemberPair) { mAttributes.emplace(typeMemberPair); }

        void setAttribute(const osg::StateAttribute* attribute) { mAttributes.emplace(attribute->getTypeMemberPair()); }
        template <typename T>
        void setAttribute(osg::ref_ptr<T> attribute)
        {
            setAttribute(attribute.get());
        }

        void setAttributeAndModes(const osg::StateAttribute* attribute)
        {
            setAttribute(attribute);
            InterrogateModesHelper helper(this);
            attribute->getModeUsage(helper);
        }
        template <typename T>
        void setAttributeAndModes(osg::ref_ptr<T> attribute)
        {
            setAttributeAndModes(attribute.get());
        }

        void setTextureAttribute(int unit, osg::StateAttribute::TypeMemberPair typeMemberPair)
        {
            mTextureAttributes[unit].emplace(typeMemberPair);
        }

        void setTextureAttribute(unsigned int unit, const osg::StateAttribute* attribute)
        {
            mTextureAttributes[unit].emplace(attribute->getTypeMemberPair());
        }
        template <typename T>
        void setTextureAttribute(unsigned int unit, osg::ref_ptr<T> attribute)
        {
            setTextureAttribute(unit, attribute.get());
        }

        bool hasUniform(const std::string& name) { return mUniforms.count(name); }
        bool hasMode(osg::StateAttribute::GLMode mode) { return mModes.count(mode); }
        bool hasAttribute(const osg::StateAttribute::TypeMemberPair& typeMemberPair)
        {
            return mAttributes.count(typeMemberPair);
        }
        bool hasAttribute(osg::StateAttribute::Type type, unsigned int member)
        {
            return hasAttribute(osg::StateAttribute::TypeMemberPair(type, member));
        }

        bool hasTextureAttribute(unsigned int unit, osg::StateAttribute::Type type, unsigned int member) const
        {
            const auto found = mTextureAttributes.find(unit);
            return found != mTextureAttributes.end() && found->second.count({ type, member }) != 0;
        }

        const std::set<osg::StateAttribute::TypeMemberPair>& getAttributes() { return mAttributes; }
        const std::unordered_map<unsigned int, std::set<osg::StateAttribute::TypeMemberPair>>& getTextureAttributes() const
        {
            return mTextureAttributes;
        }

        struct LocationProfileFallback
        {
            unsigned int mOriginalUnit;
            unsigned int mBackupUnit;
            std::string mType;
            osg::ref_ptr<osg::Texture> mTexture;
            bool mNormalHeight;
            bool mReconstructNormalZ;
            int mTangentUnit;
        };

        void addFallback(LocationProfileFallback fallback) { mFallbacks.push_back(std::move(fallback)); }
        const std::vector<LocationProfileFallback>& getFallbacks() const { return mFallbacks; }

        bool empty()
        {
            return mUniforms.empty() && mModes.empty() && mAttributes.empty() && mTextureAttributes.empty();
        }

        META_Object(Shader, AddedState)

    private:
        class InterrogateModesHelper : public osg::StateAttribute::ModeUsage
        {
        public:
            InterrogateModesHelper(AddedState* tracker)
                : mTracker(tracker)
            {
            }
            void usesMode(osg::StateAttribute::GLMode mode) override { mTracker->setMode(mode); }
            void usesTextureMode(osg::StateAttribute::GLMode mode) override {}

        private:
            AddedState* mTracker;
        };

        using ModeSet = std::unordered_set<osg::StateAttribute::GLMode>;
        using AttributeSet = std::set<osg::StateAttribute::TypeMemberPair>;

        std::unordered_set<std::string> mUniforms;
        ModeSet mModes;
        AttributeSet mAttributes;
        std::unordered_map<unsigned int, AttributeSet> mTextureAttributes;
        std::vector<LocationProfileFallback> mFallbacks;
    };

    ShaderVisitor::ShaderRequirements::ShaderRequirements()
        : mAlphaTestOverridden(false)
        , mAlphaBlendOverridden(false)
        , mAlphaFunc(GL_ALWAYS)
        , mAlphaRef(1.0)
        , mAlphaBlend(false)
        , mBlendFuncOverridden(false)
        , mAdditiveBlending(false)
        , mDiffuseHeight(false)
        , mNormalHeight(false)
        , mReconstructNormalZ(false)
        , mFallbackNormalHeight(false)
        , mFallbackReconstructNormalZ(false)
        , mTexStageRequiringTangents(-1)
        , mFallbackTexStageRequiringTangents(-1)
        , mSoftParticles(false)
        , mNode(nullptr)
    {
    }

    ShaderVisitor::ShaderVisitor(
        ShaderManager& shaderManager, Resource::ImageManager& imageManager, const std::string& defaultShaderPrefix)
        : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        , mAllowedToModifyStateSets(true)
        , mAutoUseNormalMaps(false)
        , mAutoUseSpecularMaps(false)
        , mConvertAlphaTestToAlphaToCoverage(false)
        , mAdjustCoverageForAlphaTest(false)
        , mSupportsNormalsRT(false)
        , mShaderManager(shaderManager)
        , mImageManager(imageManager)
        , mDefaultShaderPrefix(defaultShaderPrefix)
    {
    }

    void ShaderVisitor::apply(osg::Node& node)
    {
        bool needPop = false;
        if (node.getStateSet() || mRequirements.empty())
        {
            needPop = true;
            pushRequirements(node);
            if (node.getStateSet())
                applyStateSet(node.getStateSet(), node);
        }
        traverse(node);
        if (needPop)
            popRequirements();
    }

    osg::StateSet* getWritableStateSet(osg::Node& node)
    {
        if (!node.getStateSet())
            return node.getOrCreateStateSet();

        osg::ref_ptr<osg::StateSet> newStateSet = new osg::StateSet(*node.getStateSet(), osg::CopyOp::SHALLOW_COPY);
        node.setStateSet(newStateSet);
        return newStateSet.get();
    }

    osg::UserDataContainer* getWritableUserDataContainer(osg::Object& object)
    {
        if (!object.getUserDataContainer())
            return object.getOrCreateUserDataContainer();

        osg::ref_ptr<osg::UserDataContainer> newUserData
            = static_cast<osg::UserDataContainer*>(object.getUserDataContainer()->clone(osg::CopyOp::SHALLOW_COPY));
        object.setUserDataContainer(newUserData);
        return newUserData.get();
    }

    osg::StateSet* getRemovedState(osg::StateSet& stateSet)
    {
        if (!stateSet.getUserDataContainer())
            return nullptr;

        return static_cast<osg::StateSet*>(stateSet.getUserDataContainer()->getUserObject("removedState"));
    }

    void updateRemovedState(osg::UserDataContainer& userData, osg::StateSet* removedState)
    {
        unsigned int index = userData.getUserObjectIndex("removedState");
        if (index < userData.getNumUserObjects())
            userData.setUserObject(index, removedState);
        else
            userData.addUserObject(removedState);
        removedState->setName("removedState");
    }

    AddedState* getAddedState(osg::StateSet& stateSet)
    {
        if (!stateSet.getUserDataContainer())
            return nullptr;

        return static_cast<AddedState*>(stateSet.getUserDataContainer()->getUserObject("addedState"));
    }

    void updateAddedState(osg::UserDataContainer& userData, AddedState* addedState)
    {
        unsigned int index = userData.getUserObjectIndex("addedState");
        if (index < userData.getNumUserObjects())
            userData.setUserObject(index, addedState);
        else
            userData.addUserObject(addedState);
        addedState->setName("addedState");
    }

    // This list is used both for detecting known texture types (including added normal maps etc.) and setting the
    // shader defines. Normal maps and normal height maps both get sent to the shader as a normal map, so the latter
    // must be detected separately.
    const char* defaultTextures[] = { "diffuseMap", "normalMap", "emissiveMap", "darkMap", "detailMap", "envMap",
        "specularMap", "decalMap", "bumpMap", "glossMap" };
    bool isTextureNameRecognized(std::string_view name)
    {
        if (std::find(std::begin(defaultTextures), std::end(defaultTextures), name) != std::end(defaultTextures))
            return true;
        else
            return name == "normalHeightMap" || name == "autoNormalMap" || name == "autoNormalHeightMap"
                || name == "autoSpecularMap";
    }

    bool isLocationProfileFallback(const osg::StateSet& stateSet, unsigned int unit)
    {
        const auto* type = stateSet.getTextureAttribute(unit, SceneUtil::TextureType::AttributeType);
        return type && (type->getName() == "fallbackNormalMap" || type->getName() == "fallbackSpecularMap");
    }

    void removeLocationProfileFallbacks(osg::StateSet& stateSet, const AddedState& addedState)
    {
        for (const auto& [unit, attributes] : addedState.getTextureAttributes())
        {
            if (!isLocationProfileFallback(stateSet, unit))
                continue;
            for (const auto& attribute : attributes)
                stateSet.removeTextureAttribute(unit, attribute.first);
        }
    }

    void ShaderVisitor::applyStateSet(osg::ref_ptr<osg::StateSet> stateset, osg::Node& node)
    {
        osg::StateSet* writableStateSet = nullptr;
        if (mAllowedToModifyStateSets)
            writableStateSet = node.getStateSet();
        const osg::StateSet::TextureAttributeList& texAttributes = stateset->getTextureAttributeList();

        bool softEffect = false;
        if (node.getUserValue(Misc::OsgUserValues::sXSoftEffect, softEffect) && softEffect)
            mRequirements.back().mSoftParticles = true;

        // Make sure to disregard any state that came from a previous call to createProgram
        osg::ref_ptr<AddedState> addedState = getAddedState(*stateset);
        if (addedState)
        {
            for (const auto& fallback : addedState->getFallbacks())
            {
                if (!isLocationProfileFallback(*stateset, fallback.mBackupUnit))
                    continue;
                const bool restored = mRequirements.back().mFallbackTextures
                                          .try_emplace(fallback.mOriginalUnit,
                                              ShaderRequirements::TextureBinding{ fallback.mType, fallback.mTexture })
                                          .second;
                if (restored && fallback.mType == "normalMap")
                {
                    mRequirements.back().mFallbackNormalHeight = fallback.mNormalHeight;
                    mRequirements.back().mFallbackReconstructNormalZ = fallback.mReconstructNormalZ;
                    mRequirements.back().mFallbackTexStageRequiringTangents = fallback.mTangentUnit;
                }
            }
        }

        if (!texAttributes.empty())
        {
            const osg::Texture* diffuseMap = nullptr;
            const osg::Texture* normalMap = nullptr;
            const osg::Texture* fallbackNormalMap = nullptr;
            const osg::Texture* specularMap = nullptr;
            const osg::Texture* bumpMap = nullptr;
            for (unsigned int unit = 0; unit < texAttributes.size(); ++unit)
            {
                if (addedState && addedState->hasTextureAttribute(unit, osg::StateAttribute::TEXTURE, 0)
                    && isLocationProfileFallback(*stateset, unit))
                    continue;
                osg::StateAttribute* attr = stateset->getTextureAttribute(unit, osg::StateAttribute::TEXTURE);
                if (attr)
                {
                    osg::Texture* texture = attr->asTexture();
                    if (texture)
                    {
                        std::string texName = SceneUtil::getTextureType(*stateset, *texture, unit);
                        if ((texName.empty() || !isTextureNameRecognized(texName)) && unit == 0)
                            texName = "diffuseMap";

                        const bool automaticMap = texName == "autoNormalMap" || texName == "autoNormalHeightMap"
                            || texName == "autoSpecularMap";
                        if (automaticMap)
                        {
                            mRequirements.back().mAutomaticMapUnits.insert(unit);
                            if (texName == "autoSpecularMap")
                                texName = "specularMap";
                            else
                                texName = texName == "autoNormalHeightMap" ? "normalHeightMap" : "normalMap";
                        }
                        else
                            mRequirements.back().mAutomaticMapUnits.erase(unit);

                        if (texName == "normalHeightMap")
                        {
                            mRequirements.back().mNormalHeight = true;
                            if (!automaticMap)
                                mRequirements.back().mFallbackNormalHeight = true;
                            texName = "normalMap";
                        }

                        if (!texName.empty())
                        {
                            mRequirements.back().mTextures[unit] = texName;
                            if (!automaticMap)
                                mRequirements.back().mFallbackTextures[unit] = { texName, texture };
                            if (texName == "normalMap")
                            {
                                mRequirements.back().mTexStageRequiringTangents = unit;
                                normalMap = texture;
                                if (!automaticMap)
                                {
                                    mRequirements.back().mFallbackTexStageRequiringTangents = unit;
                                    fallbackNormalMap = texture;
                                }
                            }
                            else if (texName == "diffuseMap")
                            {
                                int applyMode;
                                // Oblivion parallax
                                if (node.getUserValue("applyMode", applyMode) && applyMode == 4)
                                {
                                    mRequirements.back().mDiffuseHeight = true;
                                    mRequirements.back().mTexStageRequiringTangents = unit;
                                    mRequirements.back().mFallbackTexStageRequiringTangents = unit;
                                }
                                diffuseMap = texture;
                            }
                            else if (texName == "specularMap")
                                specularMap = texture;
                            else if (texName == "bumpMap")
                            {
                                bumpMap = texture;
                            }
                        }
                        else
                            Log(Debug::Error) << "ShaderVisitor encountered unknown texture " << texture;
                    }
                }
            }

            if (mAutoUseNormalMaps && diffuseMap != nullptr && normalMap == nullptr && diffuseMap->getImage(0))
            {
                const auto& diffuseName = diffuseMap->getImage(0)->getFileName();

                osg::ref_ptr<osg::Image> image;
                bool normalHeight = false;
                if (auto path = mImageManager.findCompanion(diffuseName, mNormalHeightMapPattern))
                {
                    image = mImageManager.getImage(*path);
                    normalHeight = true;
                }
                else if (auto path = mImageManager.findCompanion(diffuseName, mNormalMapPattern))
                {
                    image = mImageManager.getImage(*path);
                }
                // Avoid using the auto-detected normal map if it's already being used as a bump map.
                // It's probably not an actual normal map.
                bool hasNamesakeBumpMap = image && bumpMap && bumpMap->getImage(0)
                    && image->getFileName() == bumpMap->getImage(0)->getFileName();

                if (!hasNamesakeBumpMap && image)
                {
                    osg::ref_ptr<osg::Texture2D> normalMapTex(new osg::Texture2D(image));
                    normalMapTex->setTextureSize(image->s(), image->t());
                    normalMapTex->setWrap(osg::Texture::WRAP_S, diffuseMap->getWrap(osg::Texture::WRAP_S));
                    normalMapTex->setWrap(osg::Texture::WRAP_T, diffuseMap->getWrap(osg::Texture::WRAP_T));
                    normalMapTex->setFilter(osg::Texture::MIN_FILTER, diffuseMap->getFilter(osg::Texture::MIN_FILTER));
                    normalMapTex->setFilter(osg::Texture::MAG_FILTER, diffuseMap->getFilter(osg::Texture::MAG_FILTER));
                    normalMapTex->setMaxAnisotropy(diffuseMap->getMaxAnisotropy());
                    normalMap = normalMapTex;

                    int unit = static_cast<int>(texAttributes.size());
                    if (!writableStateSet)
                        writableStateSet = getWritableStateSet(node);
                    writableStateSet->setTextureAttribute(unit, normalMapTex, osg::StateAttribute::ON);
                    writableStateSet->setTextureAttribute(unit,
                        new SceneUtil::TextureType(normalHeight ? "autoNormalHeightMap" : "autoNormalMap"),
                        osg::StateAttribute::ON);
                    mRequirements.back().mTextures[unit] = "normalMap";
                    mRequirements.back().mAutomaticMapUnits.insert(unit);
                    mRequirements.back().mTexStageRequiringTangents = unit;
                    mRequirements.back().mNormalHeight = normalHeight;
                }
            }

            if (normalMap != nullptr && normalMap->getImage(0))
            {
                // Special handling for red-green normal maps (e.g. BC5 or R8G8)
                switch (SceneUtil::computeUnsizedPixelFormat(normalMap->getImage(0)->getPixelFormat()))
                {
                    case GL_RG:
                    case GL_RG_INTEGER:
                    {
                        mRequirements.back().mReconstructNormalZ = true;
                        mRequirements.back().mNormalHeight = false;
                    }
                }
            }

            if (fallbackNormalMap != nullptr && fallbackNormalMap->getImage(0))
            {
                switch (SceneUtil::computeUnsizedPixelFormat(fallbackNormalMap->getImage(0)->getPixelFormat()))
                {
                    case GL_RG:
                    case GL_RG_INTEGER:
                        mRequirements.back().mFallbackReconstructNormalZ = true;
                        mRequirements.back().mFallbackNormalHeight = false;
                        break;
                }
            }

            if (mAutoUseSpecularMaps && diffuseMap != nullptr && specularMap == nullptr && diffuseMap->getImage(0))
            {
                if (auto path = mImageManager.findCompanion(diffuseMap->getImage(0)->getFileName(), mSpecularMapPattern))
                {
                    osg::ref_ptr<osg::Image> image(mImageManager.getImage(*path));
                    osg::ref_ptr<osg::Texture2D> specularMapTex(new osg::Texture2D(image));
                    specularMapTex->setTextureSize(image->s(), image->t());
                    specularMapTex->setWrap(osg::Texture::WRAP_S, diffuseMap->getWrap(osg::Texture::WRAP_S));
                    specularMapTex->setWrap(osg::Texture::WRAP_T, diffuseMap->getWrap(osg::Texture::WRAP_T));
                    specularMapTex->setFilter(
                        osg::Texture::MIN_FILTER, diffuseMap->getFilter(osg::Texture::MIN_FILTER));
                    specularMapTex->setFilter(
                        osg::Texture::MAG_FILTER, diffuseMap->getFilter(osg::Texture::MAG_FILTER));
                    specularMapTex->setMaxAnisotropy(diffuseMap->getMaxAnisotropy());

                    int unit = static_cast<int>(texAttributes.size());
                    if (!writableStateSet)
                        writableStateSet = getWritableStateSet(node);
                    writableStateSet->setTextureAttribute(unit, specularMapTex, osg::StateAttribute::ON);
                    writableStateSet->setTextureAttribute(
                        unit, new SceneUtil::TextureType("autoSpecularMap"), osg::StateAttribute::ON);
                    mRequirements.back().mTextures[unit] = "specularMap";
                    mRequirements.back().mAutomaticMapUnits.insert(unit);
                }
            }
        }

        const osg::StateSet::AttributeList& attributes = stateset->getAttributeList();
        osg::StateSet::AttributeList removedAttributes;
        if (osg::ref_ptr<osg::StateSet> removedState = getRemovedState(*stateset))
            removedAttributes = removedState->getAttributeList();

        for (const auto* attributeMap :
            std::initializer_list<const osg::StateSet::AttributeList*>{ &attributes, &removedAttributes })
        {
            for (osg::StateSet::AttributeList::const_iterator it = attributeMap->begin(); it != attributeMap->end();
                 ++it)
            {
                if (addedState && attributeMap != &removedAttributes && addedState->hasAttribute(it->first))
                    continue;
                if (it->first.first == osg::StateAttribute::MATERIAL)
                {
                    if (!writableStateSet)
                        writableStateSet = getWritableStateSet(node);
                    static_cast<const SceneUtil::Material*>(it->second.first.get())
                        ->setStateSet(writableStateSet, it->second.second);
                }
                else if (it->first.first == osg::StateAttribute::ALPHAFUNC)
                {
                    if (!mRequirements.back().mAlphaTestOverridden
                        || it->second.second & osg::StateAttribute::PROTECTED)
                    {
                        if (it->second.second & osg::StateAttribute::OVERRIDE)
                            mRequirements.back().mAlphaTestOverridden = true;

                        const osg::AlphaFunc* alpha = static_cast<const osg::AlphaFunc*>(it->second.first.get());
                        mRequirements.back().mAlphaFunc = alpha->getFunction();
                        mRequirements.back().mAlphaRef = alpha->getReferenceValue();
                    }
                }
                else if (it->first.first == osg::StateAttribute::BLENDFUNC)
                {
                    if (!mRequirements.back().mBlendFuncOverridden
                        || it->second.second & osg::StateAttribute::PROTECTED)
                    {
                        if (it->second.second & osg::StateAttribute::OVERRIDE)
                            mRequirements.back().mBlendFuncOverridden = true;

                        const osg::BlendFunc* blend = static_cast<const osg::BlendFunc*>(it->second.first.get());
                        mRequirements.back().mAdditiveBlending = blend->getSource() == osg::BlendFunc::SRC_ALPHA
                            && blend->getDestination() == osg::BlendFunc::ONE;
                    }
                }
            }
        }

        unsigned int alphaBlend = stateset->getMode(GL_BLEND);
        if (alphaBlend != osg::StateAttribute::INHERIT
            && (!mRequirements.back().mAlphaBlendOverridden || alphaBlend & osg::StateAttribute::PROTECTED))
        {
            if (alphaBlend & osg::StateAttribute::OVERRIDE)
                mRequirements.back().mAlphaBlendOverridden = true;

            mRequirements.back().mAlphaBlend = alphaBlend & osg::StateAttribute::ON;
        }
    }

    void ShaderVisitor::pushRequirements(osg::Node& node)
    {
        if (mRequirements.empty())
            mRequirements.emplace_back();
        else
            mRequirements.push_back(mRequirements.back());
        mRequirements.back().mNode = &node;
        mRequirements.back().mProgramApplied = false;
    }

    void ShaderVisitor::popRequirements()
    {
        mRequirements.pop_back();
    }

    namespace
    {
        // A state inherited by a rig must retain the palette and the two weight inputs.
        // Only specialise a plain geometry or the state of its immediate, sole-child owner.
        bool rigidObjectState(const osg::Node& owner, const osg::StateSet& state, const osg::Geometry& geometry)
        {
            if (state.getNumParents() != 1 || typeid(geometry) != typeid(osg::Geometry))
                return false;
            if (&owner == &geometry)
                return true;
            const auto* group = owner.asGroup();
            return group && group->getNumChildren() == 1 && group->getChild(0) == &geometry;
        }
    }

    void ShaderVisitor::createProgram(ShaderRequirements& reqs, const osg::Geometry* geometry)
    {
        // Several drawables without their own state can inherit this exact owner.
        // Geometry still needs its own UVs/tangents; the owner's shader state is applied once.
        const osg::StateSet* currentState = reqs.mNode->getStateSet();
        if (reqs.mProgramApplied && currentState && currentState->getNumParents() == 1)
            return;
        /**
         * The shader visitor is supposed to be idempotent and undoable.
         * That means we need to back up state we've removed (so it can be restored and/or considered by further
         * applications of the visitor) and track which state we added (so it can be removed and/or ignored by further
         * applications of the visitor).
         * Before editing writableStateSet in a way that explicitly removes state or might overwrite existing state, it
         * should be copied to removedState, another StateSet, unless it's there already or was added by a previous
         * application of the visitor (is in previousAddedState).
         * If it's a new class of state that's not already handled by ReinstateRemovedStateVisitor::apply, make sure to
         * add handling there.
         * Similarly, any time new state is added to writableStateSet, the equivalent method should be called on
         * addedState.
         * If that method doesn't exist yet, implement it - we don't use a full StateSet as we only need to check
         * existence, not equality, and don't need to actually get the value as we can get it from writableStateSet
         * instead.
         */
        osg::Node& node = *reqs.mNode;
        osg::StateSet* writableStateSet = nullptr;
        if (mAllowedToModifyStateSets)
            writableStateSet = node.getOrCreateStateSet();
        else
            writableStateSet = getWritableStateSet(node);
        osg::ref_ptr<AddedState> addedState = new AddedState;
        osg::ref_ptr<AddedState> previousAddedState = getAddedState(*writableStateSet);
        if (!previousAddedState)
            previousAddedState = new AddedState;
        removeLocationProfileFallbacks(*writableStateSet, *previousAddedState);

        static const ShaderManager::DefineMap defaults = [] {
            ShaderManager::DefineMap values{ { "autoNormalMap", "0" }, { "autoSpecularMap", "0" } };
            for (const auto& name : defaultTextures)
            {
                values.emplace(name, "0");
                values.emplace(std::string(name) + "UV", "0");
            }
            return values;
        }();
        ShaderManager::DefineMap defineMap = defaults;
        for (std::map<int, std::string>::const_iterator texIt = reqs.mTextures.begin(); texIt != reqs.mTextures.end();
             ++texIt)
        {
            defineMap[texIt->second] = "1";
            defineMap[texIt->second + std::string("UV")] = std::to_string(texIt->first);
            if (texIt->second == "normalMap")
                defineMap["autoNormalMap"] = reqs.mAutomaticMapUnits.count(texIt->first) ? "1" : "0";
            else if (texIt->second == "specularMap")
                defineMap["autoSpecularMap"] = reqs.mAutomaticMapUnits.count(texIt->first) ? "1" : "0";
        }

        ShaderManager::SamplerBindingMap fallbackSamplers;
        std::set<int> occupiedUnits;
        for (const auto& [unit, type] : reqs.mTextures)
            occupiedUnits.insert(unit);
        bool profileFallbackAvailable = true;
        for (const auto* type : { "normalMap", "specularMap" })
        {
            const auto binding = std::find_if(reqs.mFallbackTextures.rbegin(), reqs.mFallbackTextures.rend(),
                [type](const auto& item) { return item.second.mType == type; });
            const std::string sampler
                = std::string("fallback") + (type == std::string_view("normalMap") ? "NormalMap" : "SpecularMap");
            defineMap[sampler] = binding == reqs.mFallbackTextures.rend() ? "0" : "1";
            defineMap[sampler + "UV"] = "0";
            defineMap[sampler + "Unit"] = "0";
            if (binding == reqs.mFallbackTextures.rend())
                continue;

            const int originalUnit = binding->first;
            int samplerUnit = originalUnit;
            const auto ordinary = reqs.mTextures.find(originalUnit);
            if (ordinary == reqs.mTextures.end() || ordinary->second != type
                || reqs.mAutomaticMapUnits.count(originalUnit))
            {
                int spareUnit = 0;
                while (occupiedUnits.count(spareUnit))
                    ++spareUnit;
                if (spareUnit < mShaderManager.getAvailableTextureUnits())
                {
                    samplerUnit = spareUnit;
                    occupiedUnits.insert(spareUnit);
                    auto textureType = new SceneUtil::TextureType(sampler);
                    writableStateSet->setTextureAttribute(samplerUnit, binding->second.mTexture, osg::StateAttribute::ON);
                    writableStateSet->setTextureAttribute(samplerUnit, textureType, osg::StateAttribute::ON);
                    addedState->setTextureAttribute(samplerUnit, binding->second.mTexture);
                    addedState->setTextureAttribute(samplerUnit, textureType);
                    addedState->addFallback({ static_cast<unsigned int>(originalUnit),
                        static_cast<unsigned int>(samplerUnit), type, binding->second.mTexture,
                        reqs.mFallbackNormalHeight, reqs.mFallbackReconstructNormalZ,
                        reqs.mFallbackTexStageRequiringTangents });
                }
                else
                    profileFallbackAvailable = false;
            }
            fallbackSamplers[sampler] = samplerUnit;
            defineMap[sampler + "UV"] = std::to_string(originalUnit);
            defineMap[sampler + "Unit"] = std::to_string(samplerUnit);
        }
        if (!profileFallbackAvailable)
        {
            Log(Debug::Warning) << "Insufficient texture units for location rendering material fallback; preserving "
                                   "ordinary lighting for "
                                << node.getName();
        }
        defineMap["locationProfileAvailable"] = profileFallbackAvailable ? "1" : "0";

        if (defineMap["diffuseMap"] == "0")
        {
            writableStateSet->addUniform(new osg::Uniform("useDiffuseMapForShadowAlpha", false));
            addedState->addUniform("useDiffuseMapForShadowAlpha");
        }

        defineMap["diffuseParallax"] = reqs.mDiffuseHeight ? "1" : "0";
        defineMap["parallax"] = reqs.mNormalHeight ? "1" : "0";
        defineMap["reconstructNormalZ"] = reqs.mReconstructNormalZ ? "1" : "0";
        defineMap["fallbackParallax"] = reqs.mFallbackNormalHeight ? "1" : "0";
        defineMap["fallbackReconstructNormalZ"] = reqs.mFallbackReconstructNormalZ ? "1" : "0";
        defineMap["fallbackTangent"] = reqs.mFallbackTexStageRequiringTangents >= 0
                && reqs.mFallbackTexStageRequiringTangents != reqs.mTexStageRequiringTangents
            ? "1"
            : "0";
        defineMap["alphaFunc"] = std::to_string(reqs.mAlphaFunc);
        defineMap["additiveBlending"] = reqs.mAdditiveBlending ? "1" : "0";

        osg::ref_ptr<osg::StateSet> removedState;
        if ((removedState = getRemovedState(*writableStateSet)) && !mAllowedToModifyStateSets)
            removedState = new osg::StateSet(*removedState, osg::CopyOp::SHALLOW_COPY);
        if (!removedState)
            removedState = new osg::StateSet();

        defineMap["alphaToCoverage"] = "0";
        defineMap["adjustCoverage"] = "0";
        if (reqs.mAlphaFunc != osg::AlphaFunc::ALWAYS)
        {
            writableStateSet->addUniform(new osg::Uniform("alphaRef", reqs.mAlphaRef));
            addedState->addUniform("alphaRef");

            if (!removedState->getAttributePair(osg::StateAttribute::ALPHAFUNC))
            {
                const auto* alphaFunc = writableStateSet->getAttributePair(osg::StateAttribute::ALPHAFUNC);
                if (alphaFunc && !previousAddedState->hasAttribute(osg::StateAttribute::ALPHAFUNC, 0))
                    removedState->setAttribute(alphaFunc->first, alphaFunc->second);
            }
            // This prevents redundant glAlphaFunc calls while letting the shadows bin still see the test
            writableStateSet->setAttribute(RemovedAlphaFunc::getInstance(reqs.mAlphaFunc),
                osg::StateAttribute::ON | osg::StateAttribute::PROTECTED);
            addedState->setAttribute(RemovedAlphaFunc::getInstance(reqs.mAlphaFunc));

            // Blending won't work with A2C as we use the alpha channel for coverage. gl_SampleCoverage from
            // ARB_sample_shading would save the day, but requires GLSL 130
            if (mConvertAlphaTestToAlphaToCoverage && !reqs.mAlphaBlend)
            {
                writableStateSet->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB, osg::StateAttribute::ON);
                addedState->setMode(GL_SAMPLE_ALPHA_TO_COVERAGE_ARB);
                defineMap["alphaToCoverage"] = "1";
            }

            // Adjusting coverage isn't safe with blending on as blending requires the alpha to be intact.
            // Maybe we could also somehow (e.g. userdata) detect when the diffuse map has coverage-preserving mip maps
            // in the future
            if (mAdjustCoverageForAlphaTest && !reqs.mAlphaBlend)
                defineMap["adjustCoverage"] = "1";

            // Preventing alpha tested stuff shrinking as lower mip levels are used requires knowing the texture size
            if (SceneUtil::getGLExtensions().isGpuShader4Supported)
                defineMap["useGPUShader4"] = "1";
            // We could fall back to a texture size uniform if EXT_gpu_shader4 is missing
        }

        bool isParticle = dynamic_cast<osgParticle::ParticleSystem*>(&node);
        defineMap["particle"] = isParticle ? "1" : "0";

        bool simpleLighting = false;
        node.getUserValue("simpleLighting", simpleLighting);

        if (simpleLighting)
            defineMap["simpleLighting"] = "1";

        if (simpleLighting || isParticle)
            defineMap["forcePPL"] = "0";

        bool particleOcclusion = false;
        node.getUserValue("particleOcclusion", particleOcclusion);
        defineMap["particleOcclusion"] = particleOcclusion && mWeatherParticleOcclusion ? "1" : "0";

        if (reqs.mAlphaBlend && mSupportsNormalsRT)
        {
            if (reqs.mSoftParticles)
                defineMap["disableNormals"] = "1";
            auto colorMask = new osg::ColorMaski(1, false, false, false, false);
            writableStateSet->setAttribute(colorMask);
            addedState->setAttribute(colorMask);
        }

        if (reqs.mSoftParticles)
        {
            const int unitSoftEffect
                = mShaderManager.reserveGlobalTextureUnits(Shader::ShaderManager::Slot::OpaqueDepthTexture);
            writableStateSet->addUniform(new osg::Uniform("opaqueDepthTex", unitSoftEffect));
            addedState->addUniform("opaqueDepthTex");
        }

        if (writableStateSet->getMode(GL_ALPHA_TEST) != osg::StateAttribute::INHERIT
            && !previousAddedState->hasMode(GL_ALPHA_TEST))
            removedState->setMode(GL_ALPHA_TEST, writableStateSet->getMode(GL_ALPHA_TEST));
        // This disables the deprecated fixed-function alpha test
        writableStateSet->setMode(GL_ALPHA_TEST, osg::StateAttribute::OFF | osg::StateAttribute::PROTECTED);
        addedState->setMode(GL_ALPHA_TEST);

        if (!removedState->getModeList().empty() || !removedState->getAttributeList().empty())
        {
            // user data is normally shallow copied so shared with the original stateset
            osg::ref_ptr<osg::UserDataContainer> writableUserData;
            if (mAllowedToModifyStateSets)
                writableUserData = writableStateSet->getOrCreateUserDataContainer();
            else
                writableUserData = getWritableUserDataContainer(*writableStateSet);

            updateRemovedState(*writableUserData, removedState);
        }

        defineMap["softParticles"] = reqs.mSoftParticles ? "1" : "0";

        Stereo::shaderStereoDefines(defineMap);

        std::string shaderPrefix;
        if (!node.getUserValue("shaderPrefix", shaderPrefix))
            shaderPrefix = mDefaultShaderPrefix;

        ShaderManager::SamplerBindingMap samplers = std::move(fallbackSamplers);
        for (const auto& [unit, name] : reqs.mTextures)
            samplers[name] = unit;

        // Local defines are part of the shader cache key. Never edit the global setting,
        // or use the rigid variant when rebuilding a live graph or an override pass.
        static const bool specialiseRigid = Misc::useCombinedPerformance()
            && Misc::enabledUnlessZero("OPENMW_RIGID_OBJECT_SHADER")
            && Misc::enabledUnlessZero("OPENMW_GPU_SKINNING");
        if (geometry && specialiseRigid && mAllowedToModifyStateSets && !mProgramTemplate
            && shaderPrefix == "objects" && SceneUtil::supportsGpuSkinning()
            && rigidObjectState(node, *writableStateSet, *geometry))
            defineMap["gpuSkinning"] = "0";

        auto program = mShaderManager.getProgram(shaderPrefix, defineMap, mProgramTemplate, samplers);
        // Static/morph/CPU-skinned siblings must reset this after any GPU rig, including override depth passes.
        writableStateSet->addUniform(new osg::Uniform("openmwRigEnabled", false));
        addedState->addUniform("openmwRigEnabled");
        writableStateSet->setAttributeAndModes(program, osg::StateAttribute::ON);
        addedState->setAttributeAndModes(std::move(program));

        if (!addedState->empty())
        {
            // user data is normally shallow copied so shared with the original stateset
            osg::ref_ptr<osg::UserDataContainer> writableUserData;
            if (mAllowedToModifyStateSets)
                writableUserData = writableStateSet->getOrCreateUserDataContainer();
            else
                writableUserData = getWritableUserDataContainer(*writableStateSet);

            updateAddedState(*writableUserData, addedState);
        }
        reqs.mProgramApplied = writableStateSet->getNumParents() == 1;
    }

    bool ShaderVisitor::adjustGeometry(osg::Geometry& sourceGeometry, const ShaderRequirements& reqs)
    {
        bool changed = false;

        if (mAllowedToModifyStateSets)
        {
            // make sure that all UV sets are there
            // it's not safe to assume there's one for slot zero, so try and use one from another slot if possible
            // if there are none at all, bail.
            // the TangentSpaceGenerator would bail, but getTangentArray would give an empty array, which is enough to
            // bypass null checks, but feeds the driver a bad pointer
            if (sourceGeometry.getTexCoordArray(0) == nullptr)
            {
                for (const auto& array : sourceGeometry.getTexCoordArrayList())
                {
                    if (array)
                    {
                        sourceGeometry.setTexCoordArray(0, array);
                        break;
                    }
                }
                if (sourceGeometry.getTexCoordArray(0) == nullptr)
                    return changed;
            }

            for (const auto& [unit, name] : reqs.mTextures)
            {
                if (sourceGeometry.getTexCoordArray(unit) == nullptr)
                {
                    sourceGeometry.setTexCoordArray(unit, sourceGeometry.getTexCoordArray(0));
                    changed = true;
                }
            }
            for (const auto& [unit, binding] : reqs.mFallbackTextures)
            {
                if (sourceGeometry.getTexCoordArray(unit) == nullptr)
                {
                    sourceGeometry.setTexCoordArray(unit, sourceGeometry.getTexCoordArray(0));
                    changed = true;
                }
            }

            bool generateTangents = reqs.mTexStageRequiringTangents != -1;

            if (generateTangents)
            {
                osg::ref_ptr<osgUtil::TangentSpaceGenerator> generator(new osgUtil::TangentSpaceGenerator);
                generator->generate(&sourceGeometry, reqs.mTexStageRequiringTangents);

                sourceGeometry.setTexCoordArray(7, generator->getTangentArray(), osg::Array::BIND_PER_VERTEX);
                changed = true;
            }
            std::string shaderPrefix;
            if (!reqs.mNode->getUserValue("shaderPrefix", shaderPrefix))
                shaderPrefix = mDefaultShaderPrefix;
            const bool profileCapableObjectShader = shaderPrefix == "objects" || shaderPrefix == "bs/default";
            if (profileCapableObjectShader && reqs.mFallbackTexStageRequiringTangents >= 0
                && reqs.mFallbackTexStageRequiringTangents != reqs.mTexStageRequiringTangents)
            {
                osg::ref_ptr<osgUtil::TangentSpaceGenerator> generator = new osgUtil::TangentSpaceGenerator;
                generator->generate(&sourceGeometry, reqs.mFallbackTexStageRequiringTangents);
                generator->getTangentArray()->setUserValue(SceneUtil::FallbackTangentUserValue, true);
                sourceGeometry.setVertexAttribArray(
                    SceneUtil::FallbackTangentAttribute, generator->getTangentArray(), osg::Array::BIND_PER_VERTEX);
                changed = true;
            }
            else if (profileCapableObjectShader)
            {
                bool fallbackTangent = false;
                const auto* tangents = sourceGeometry.getVertexAttribArray(SceneUtil::FallbackTangentAttribute);
                if (tangents && tangents->getUserValue(SceneUtil::FallbackTangentUserValue, fallbackTangent)
                    && fallbackTangent)
                {
                    sourceGeometry.setVertexAttribArray(SceneUtil::FallbackTangentAttribute, nullptr);
                    changed = true;
                }
            }
        }
        return changed;
    }

    void ShaderVisitor::apply(osg::Geometry& geometry)
    {
        bool needPop = geometry.getStateSet() || mRequirements.empty();
        if (needPop)
            pushRequirements(geometry);

        if (geometry.getStateSet()) // TODO: check if stateset affects shader permutation before pushing it
            applyStateSet(geometry.getStateSet(), geometry);

        if (!mRequirements.empty())
        {
            ShaderRequirements& reqs = mRequirements.back();

            adjustGeometry(geometry, reqs);

            createProgram(reqs, &geometry);
        }

        if (needPop)
            popRequirements();
    }

    void ShaderVisitor::apply(osg::Drawable& drawable)
    {
        bool needPop = drawable.getStateSet() || mRequirements.empty();

        // We need to push and pop a requirements object because particle systems can have
        // different shader requirements to other drawables, so might need a different shader variant.
        if (!needPop && dynamic_cast<osgParticle::ParticleSystem*>(&drawable))
            needPop = true;

        if (needPop)
        {
            pushRequirements(drawable);

            if (drawable.getStateSet())
                applyStateSet(drawable.getStateSet(), drawable);
        }

        ShaderRequirements& reqs = mRequirements.back();
        createProgram(reqs);

        if (auto rig = dynamic_cast<SceneUtil::RigGeometry*>(&drawable))
        {
            osg::ref_ptr<osg::Geometry> sourceGeometry = rig->getSourceGeometry();
            if (sourceGeometry && adjustGeometry(*sourceGeometry, reqs))
                rig->setSourceGeometry(std::move(sourceGeometry));
            const auto defines = mShaderManager.getGlobalDefines();
            const auto enabled = defines.find("gpuSkinning");
            std::string prefix;
            if (!reqs.mNode->getUserValue("shaderPrefix", prefix))
                prefix = mDefaultShaderPrefix;
            rig->setGpuSkinning(
                enabled != defines.end() && enabled->second == "1" && prefix == "objects" && !mProgramTemplate);
        }
        else if (auto morph = dynamic_cast<SceneUtil::MorphGeometry*>(&drawable))
        {
            osg::ref_ptr<osg::Geometry> sourceGeometry = morph->getSourceGeometry();
            if (sourceGeometry && adjustGeometry(*sourceGeometry, reqs))
                morph->setSourceGeometry(std::move(sourceGeometry));
        }
        else if (auto osgaRig = dynamic_cast<SceneUtil::RigGeometryHolder*>(&drawable))
        {
            osg::ref_ptr<SceneUtil::OsgaRigGeometry> sourceOsgaRigGeometry = osgaRig->getSourceRigGeometry();
            osg::ref_ptr<osg::Geometry> sourceGeometry = sourceOsgaRigGeometry->getSourceGeometry();
            if (sourceGeometry && adjustGeometry(*sourceGeometry, reqs))
            {
                sourceOsgaRigGeometry->setSourceGeometry(std::move(sourceGeometry));
                osgaRig->setSourceRigGeometry(std::move(sourceOsgaRigGeometry));
            }
        }

        if (needPop)
            popRequirements();
    }

    void ShaderVisitor::setAllowedToModifyStateSets(bool allowed)
    {
        mAllowedToModifyStateSets = allowed;
    }

    void ShaderVisitor::setAutoUseNormalMaps(bool use)
    {
        mAutoUseNormalMaps = use;
    }

    void ShaderVisitor::setNormalMapPattern(const std::string& pattern)
    {
        mNormalMapPattern = pattern;
    }

    void ShaderVisitor::setNormalHeightMapPattern(const std::string& pattern)
    {
        mNormalHeightMapPattern = pattern;
    }

    void ShaderVisitor::setAutoUseSpecularMaps(bool use)
    {
        mAutoUseSpecularMaps = use;
    }

    void ShaderVisitor::setSpecularMapPattern(const std::string& pattern)
    {
        mSpecularMapPattern = pattern;
    }

    void ShaderVisitor::setConvertAlphaTestToAlphaToCoverage(bool convert)
    {
        mConvertAlphaTestToAlphaToCoverage = convert;
    }

    void ShaderVisitor::setAdjustCoverageForAlphaTest(bool adjustCoverage)
    {
        mAdjustCoverageForAlphaTest = adjustCoverage;
    }

    ReinstateRemovedStateVisitor::ReinstateRemovedStateVisitor(bool allowedToModifyStateSets)
        : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        , mAllowedToModifyStateSets(allowedToModifyStateSets)
    {
    }

    void ReinstateRemovedStateVisitor::apply(osg::Node& node)
    {
        if (auto* rig = dynamic_cast<SceneUtil::RigGeometry*>(&node))
            rig->setGpuSkinning(false);
        // TODO: this may eventually need to remove added state.
        // If so, we can migrate from explicitly copying removed state to just calling osg::StateSet::merge.
        // Not everything is transferred from removedState yet - implement more when createProgram starts marking more
        // as removed.
        if (node.getStateSet())
        {
            if (const osg::ref_ptr<AddedState> addedState = getAddedState(*node.getStateSet()))
            {
                osg::StateSet* writableStateSet
                    = mAllowedToModifyStateSets ? node.getStateSet() : getWritableStateSet(node);
                removeLocationProfileFallbacks(*writableStateSet, *addedState);
            }
            osg::ref_ptr<osg::StateSet> removedState = getRemovedState(*node.getStateSet());
            if (removedState)
            {
                osg::ref_ptr<osg::StateSet> writableStateSet;
                if (mAllowedToModifyStateSets)
                    writableStateSet = node.getStateSet();
                else
                    writableStateSet = getWritableStateSet(node);

                // user data is normally shallow copied so shared with the original stateset
                osg::ref_ptr<osg::UserDataContainer> writableUserData;
                if (mAllowedToModifyStateSets)
                    writableUserData = writableStateSet->getUserDataContainer();
                else
                    writableUserData = getWritableUserDataContainer(*writableStateSet);
                unsigned int index = writableUserData->getUserObjectIndex("removedState");
                writableUserData->removeUserObject(index);

                for (const auto& [mode, value] : removedState->getModeList())
                    writableStateSet->setMode(mode, value);

                for (const auto& attribute : removedState->getAttributeList())
                    writableStateSet->setAttribute(attribute.second.first, attribute.second.second);
            }
        }

        traverse(node);
    }

}
