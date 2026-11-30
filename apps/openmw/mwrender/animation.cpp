#include "animation.hpp"
#include "locationrenderingprofiles.hpp"
#include "negativelighttracker.hpp"

#ifdef OPENMW_USE_VULKAN
#include "clockwork/scene/surfaceweather.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <limits>
#include <typeinfo>
#include <unordered_set>

#include <osg/BlendEquation>
#include <osg/BlendFunc>
#include <osg/Matrix>
#include <osg/MatrixTransform>
#include <osg/PositionAttitudeTransform>
#include <osg/Switch>

#include <osg/Vec4f>
#include <osgParticle/ParticleProcessor>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>

#include <osgAnimation/Bone>
#include <osgAnimation/UpdateBone>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/identity.hpp>

#include <components/resource/animblendrulesmanager.hpp>
#include <components/resource/keyframemanager.hpp>
#include <components/resource/scenemanager.hpp>

#include <components/esm3/loadcont.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadmgef.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm4/loadligh.hpp>

#include <components/misc/constants.hpp>
#include <components/misc/pathhelpers.hpp>
#include <components/misc/resourcehelpers.hpp>

#include <components/nifosg/controller.hpp>
#include <components/nifosg/matrixtransform.hpp>

#include <components/vfs/manager.hpp>
#include <components/vfs/pathutil.hpp>
#include <components/vfs/recursivedirectoryiterator.hpp>

#include <components/sceneutil/keyframe.hpp>
#include <components/sceneutil/lightcommon.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/lightutil.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <components/sceneutil/riggeometry.hpp>
#include <components/sceneutil/skeleton.hpp>
#include <components/sceneutil/statesetupdater.hpp>
#include <components/sceneutil/util.hpp>
#include <components/sceneutil/visitor.hpp>

#include <components/settings/shading.hpp>
#include <components/settings/values.hpp>

#include "../mwbase/environment.hpp"
#include "../mwbase/luamanager.hpp"
#include "../mwbase/world.hpp"
#include "../mwworld/cellstore.hpp"
#include "../mwworld/class.hpp"
#include "../mwworld/containerstore.hpp"
#include "../mwworld/esmstore.hpp"

#include "../mwmechanics/character.hpp" // FIXME: for MWMechanics::Priority
#include "../mwmechanics/weapontype.hpp"

#include "actorutil.hpp"
#include "gpuscene.hpp"
#include "rotatecontroller.hpp"
#include "util.hpp"
#include "vismask.hpp"

namespace
{
    enum class CullBranch
    {
        Empty,
        Proxy,
        Visible,
    };

    CullBranch getCullBranch(const osg::Node& node)
    {
        if (node.getNodeMask() == MWRender::Mask_UpdateVisitor)
        {
            const osg::Callback* callback = node.getUpdateCallback();
            while (callback != nullptr)
            {
                if (dynamic_cast<const NifOsg::VisController*>(callback) != nullptr)
                    return CullBranch::Visible;
                callback = callback->getNestedCallback();
            }
            return CullBranch::Empty;
        }
        if (node.getNodeMask() == 0)
            return CullBranch::Empty;
        if (node.getNodeMask() == MWRender::Mask_GpuProxy)
            return CullBranch::Proxy;
        if (node.getNodeMask() != ~0u || node.getCullCallback() != nullptr
            || (dynamic_cast<const NifOsg::MatrixTransform*>(&node) == nullptr && typeid(node) != typeid(osg::Group)
                && typeid(node) != typeid(osg::PositionAttitudeTransform)))
            return CullBranch::Visible;
        const osg::Group& group = *node.asGroup();
        bool proxy = false;
        for (unsigned int i = 0; i < group.getNumChildren(); ++i)
        {
            const CullBranch child = getCullBranch(*group.getChild(i));
            if (child == CullBranch::Visible)
                return CullBranch::Visible;
            proxy = proxy || child == CullBranch::Proxy;
        }
        return proxy ? CullBranch::Proxy : CullBranch::Empty;
    }

    void collectCullBones(
        osg::Group& group, std::vector<osg::ref_ptr<osg::Node>>& bare, std::vector<osg::ref_ptr<osg::Node>>& proxies)
    {
        for (unsigned int i = 0; i < group.getNumChildren(); ++i)
        {
            osg::Node& child = *group.getChild(i);
            if (child.getNodeMask() == 0 || child.getNodeMask() == MWRender::Mask_UpdateVisitor
                || child.getNodeMask() == MWRender::Mask_GpuProxy)
                continue;
            const CullBranch branch = getCullBranch(child);
            if (branch == CullBranch::Empty)
                bare.emplace_back(&child);
            else if (branch == CullBranch::Proxy)
                proxies.emplace_back(&child);
            else if (osg::Group* childGroup = child.asGroup())
                collectCullBones(*childGroup, bare, proxies);
        }
    }

    /// Removes all particle systems and related nodes in a subgraph.
    class RemoveParticlesVisitor : public osg::NodeVisitor
    {
    public:
        RemoveParticlesVisitor()
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
        }

        void apply(osg::Node& node) override
        {
            if (dynamic_cast<osgParticle::ParticleProcessor*>(&node))
                mToRemove.emplace_back(&node);

            traverse(node);
        }

        void apply(osg::Drawable& drw) override
        {
            if (osgParticle::ParticleSystem* partsys = dynamic_cast<osgParticle::ParticleSystem*>(&drw))
                mToRemove.emplace_back(partsys);
        }

        void remove()
        {
            for (osg::Node* node : mToRemove)
            {
                // FIXME: a Drawable might have more than one parent
                if (node->getNumParents())
                    node->getParent(0)->removeChild(node);
            }
            mToRemove.clear();
        }

    private:
        std::vector<osg::ref_ptr<osg::Node>> mToRemove;
    };

    class DayNightCallback : public SceneUtil::NodeCallback<DayNightCallback, osg::Switch*>
    {
    public:
        DayNightCallback(MWRender::ObjectAnimation& animation)
            : mAnimation(animation)
        {
        }

        void operator()(osg::Switch* node, osg::NodeVisitor* nv)
        {
            unsigned int state = MWBase::Environment::get().getWorld()->getNightDayMode();
            const unsigned int newState = node->getNumChildren() > state ? state : 0;

            const osg::Switch::ValueList& values = node->getValueList();
            const bool changed
                = newState >= values.size() || !values[newState] || std::count(values.begin(), values.end(), true) != 1;
            if (changed)
                node->setSingleChildOn(newState);

            traverse(node, nv);
            if (changed)
                mAnimation.scheduleGpuRefresh();
        }

    private:
        MWRender::ObjectAnimation& mAnimation;
    };

    class AddSwitchCallbacksVisitor : public osg::NodeVisitor
    {
    public:
        AddSwitchCallbacksVisitor(MWRender::ObjectAnimation& animation)
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            , mAnimation(animation)
        {
        }

        void apply(osg::Switch& switchNode) override
        {
            if (switchNode.getName() == Constants::NightDayLabel)
                switchNode.addUpdateCallback(new DayNightCallback(mAnimation));

            traverse(switchNode);
        }

    private:
        MWRender::ObjectAnimation& mAnimation;
    };

    class HarvestVisitor : public osg::NodeVisitor
    {
    public:
        HarvestVisitor()
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
        }

        void apply(osg::Switch& node) override
        {
            if (node.getName() == Constants::HerbalismLabel)
            {
                node.setSingleChildOn(1);
            }

            traverse(node);
        }
    };

    bool equalsParts(std::string_view value, std::string_view s1, std::string_view s2, std::string_view s3 = {})
    {
        if (value.starts_with(s1))
        {
            value = value.substr(s1.size());
            if (value.starts_with(s2))
                return value.substr(s2.size()) == s3;
        }
        return false;
    }

    float calcAnimVelocity(const SceneUtil::TextKeyMap& keys, SceneUtil::KeyframeController* nonaccumctrl,
        const osg::Vec3f& accum, std::string_view groupname)
    {
        float starttime = std::numeric_limits<float>::max();
        float stoptime = 0.0f;

        // Pick the last Loop Stop key and the last Loop Start key.
        // This is required because of broken text keys in AshVampire.nif.
        // It has *two* WalkForward: Loop Stop keys at different times, the first one is used for stopping playback
        // but the animation velocity calculation uses the second one.
        // As result the animation velocity calculation is not correct, and this incorrect velocity must be replicated,
        // because otherwise the Creature's Speed (dagoth uthol) would not be sufficient to move fast enough.
        auto keyiter = keys.rbegin();
        while (keyiter != keys.rend())
        {
            if (equalsParts(keyiter->second, groupname, ": start")
                || equalsParts(keyiter->second, groupname, ": loop start"))
            {
                starttime = keyiter->first;
                break;
            }
            ++keyiter;
        }
        keyiter = keys.rbegin();
        while (keyiter != keys.rend())
        {
            if (equalsParts(keyiter->second, groupname, ": stop"))
                stoptime = keyiter->first;
            else if (equalsParts(keyiter->second, groupname, ": loop stop"))
            {
                stoptime = keyiter->first;
                break;
            }
            ++keyiter;
        }

        if (stoptime > starttime)
        {
            osg::Vec3f startpos = osg::componentMultiply(nonaccumctrl->getTranslation(starttime), accum);
            osg::Vec3f endpos = osg::componentMultiply(nonaccumctrl->getTranslation(stoptime), accum);

            return (startpos - endpos).length() / (stoptime - starttime);
        }

        return 0.0f;
    }

    class GetExtendedBonesVisitor : public osg::NodeVisitor
    {
    public:
        GetExtendedBonesVisitor()
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
        }

        void apply(osg::Node& node) override
        {
            if (SceneUtil::hasUserDescription(&node, "CustomBone"))
            {
                mFoundBones.emplace_back(&node, node.getParent(0));
                return;
            }

            traverse(node);
        }

        std::vector<std::pair<osg::Node*, osg::Group*>> mFoundBones;
    };

    class RemoveFinishedCallbackVisitor : public SceneUtil::RemoveVisitor
    {
    public:
        bool mHasMagicEffects;

        RemoveFinishedCallbackVisitor()
            : RemoveVisitor()
            , mHasMagicEffects(false)
        {
        }

        void apply(osg::Node& node) override { traverse(node); }

        void apply(osg::MatrixTransform& node) override
        {
            traverse(node);

            osg::Callback* callback = node.getUpdateCallback();
            if (callback)
            {
                // We should remove empty transformation nodes and finished callbacks here
                MWRender::UpdateVfxCallback* vfxCallback = dynamic_cast<MWRender::UpdateVfxCallback*>(callback);
                if (vfxCallback)
                {
                    if (vfxCallback->mFinished)
                        mToRemove.emplace_back(node.asNode(), node.getParent(0));
                    else
                        mHasMagicEffects = true;
                }
            }
        }

        void apply(osg::Geometry&) override {}
    };

    class RemoveCallbackVisitor : public SceneUtil::RemoveVisitor
    {
    public:
        bool mHasMagicEffects;

        RemoveCallbackVisitor()
            : RemoveVisitor()
            , mHasMagicEffects(false)
        {
        }

        RemoveCallbackVisitor(std::string_view effectId)
            : RemoveVisitor()
            , mHasMagicEffects(false)
            , mEffectId(effectId)
        {
        }

        void apply(osg::Node& node) override { traverse(node); }

        void apply(osg::MatrixTransform& node) override
        {
            traverse(node);

            osg::Callback* callback = node.getUpdateCallback();
            if (callback)
            {
                MWRender::UpdateVfxCallback* vfxCallback = dynamic_cast<MWRender::UpdateVfxCallback*>(callback);
                if (vfxCallback)
                {
                    bool toRemove = mEffectId == "" || vfxCallback->mParams.mEffectId == mEffectId;
                    if (toRemove && (mEffectId.empty() || !vfxCallback->retire(node)))
                        mToRemove.emplace_back(node.asNode(), node.getParent(0));
                    else
                        mHasMagicEffects = true;
                }
            }
        }

        void apply(osg::Geometry&) override {}

    private:
        std::string_view mEffectId;
    };

    class FindVfxCallbacksVisitor : public osg::NodeVisitor
    {
    public:
        std::vector<MWRender::UpdateVfxCallback*> mCallbacks;

        FindVfxCallbacksVisitor()
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
        {
        }

        FindVfxCallbacksVisitor(std::string_view effectId)
            : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            , mEffectId(effectId)
        {
        }

        void apply(osg::Node& node) override { traverse(node); }

        void apply(osg::MatrixTransform& node) override
        {
            osg::Callback* callback = node.getUpdateCallback();
            if (callback)
            {
                MWRender::UpdateVfxCallback* vfxCallback = dynamic_cast<MWRender::UpdateVfxCallback*>(callback);
                if (vfxCallback)
                {
                    if (mEffectId == "" || vfxCallback->mParams.mEffectId == mEffectId)
                    {
                        mCallbacks.push_back(vfxCallback);
                    }
                }
            }
            traverse(node);
        }

        void apply(osg::Geometry&) override {}

    private:
        std::string_view mEffectId;
    };

    void assignBoneBlendCallbackRecursive(MWRender::BoneAnimBlendController* controller, osg::Node* parent, bool isRoot)
    {
        // Attempt to cast node to an osgAnimation::Bone
        if (!isRoot && dynamic_cast<osgAnimation::Bone*>(parent))
        {
            // Wrapping in a custom callback object allows for nested callback chaining, otherwise it has link to self
            // issues we need to share the base BoneAnimBlendController as that contains blending information and is
            // guaranteed to update before
            osgAnimation::Bone* bone = static_cast<osgAnimation::Bone*>(parent);
            osg::ref_ptr<osg::Callback> cb = new MWRender::BoneAnimBlendControllerWrapper(controller, bone);

            // Ensure there is no other AnimBlendController - this can happen when using
            // multiple animations with different roots, such as NPC animation
            osg::Callback* updateCb = bone->getUpdateCallback();
            while (updateCb)
            {
                if (dynamic_cast<MWRender::BoneAnimBlendController*>(updateCb))
                {
                    osg::ref_ptr<osg::Callback> nextCb = updateCb->getNestedCallback();
                    bone->removeUpdateCallback(updateCb);
                    updateCb = nextCb;
                }
                else
                {
                    updateCb = updateCb->getNestedCallback();
                }
            }

            // Find UpdateBone callback and bind to just after that (order is important)
            // NOTE: if it doesn't have an UpdateBone callback, we shouldn't be doing blending!
            updateCb = bone->getUpdateCallback();
            while (updateCb)
            {
                if (dynamic_cast<osgAnimation::UpdateBone*>(updateCb))
                {
                    // Override the immediate callback after the UpdateBone
                    osg::ref_ptr<osg::Callback> lastCb = updateCb->getNestedCallback();
                    updateCb->setNestedCallback(cb);
                    if (lastCb)
                        cb->setNestedCallback(lastCb);
                    break;
                }

                updateCb = updateCb->getNestedCallback();
            }
        }

        // Traverse child bones if this is a group
        osg::Group* group = parent->asGroup();
        if (group)
            for (unsigned int i = 0; i < group->getNumChildren(); ++i)
                assignBoneBlendCallbackRecursive(controller, group->getChild(i), false);
    }
}

namespace MWRender
{
    class TransparencyUpdater : public SceneUtil::StateSetUpdater
    {
    public:
        TransparencyUpdater(float actorFade, float alpha)
            : mActorFade(actorFade)
            , mAlpha(alpha)
        {
        }

        void setAlpha(float actorFade, float alpha)
        {
            mActorFade = actorFade;
            mAlpha = alpha;
        }

    protected:
        void setDefaults(osg::StateSet* stateset) override
        {
            osg::BlendFunc* blendfunc(new osg::BlendFunc);
            stateset->setAttributeAndModes(blendfunc, osg::StateAttribute::ON);

            stateset->setRenderingHint(osg::StateSet::TRANSPARENT_BIN);
            stateset->setRenderBinMode(osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);

            stateset->addUniform(new osg::Uniform("alpha", mAlpha));
            stateset->addUniform(new osg::Uniform("actorFade", mActorFade));
        }

        void apply(osg::StateSet* stateset, osg::NodeVisitor* /*nv*/) override
        {
            stateset->getUniform("actorFade")->set(mActorFade);
            stateset->getUniform("alpha")->set(mAlpha);
        }

    private:
        float mActorFade;
        float mAlpha;
    };

    struct Animation::AnimSource
    {
        std::shared_ptr<const SceneUtil::KeyframeHolder> mKeyframes;

        typedef std::map<std::string, osg::ref_ptr<SceneUtil::KeyframeController>> ControllerMap;

        ControllerMap mControllerMap[sNumBlendMasks];

        const SceneUtil::TextKeyMap& getTextKeys() const;

        std::shared_ptr<const SceneUtil::AnimBlendRules> mAnimBlendRules;
    };

    class RetireEffectVisitor : public SceneUtil::RemoveVisitor
    {
    public:
        bool mHasMesh = false;

        void apply(osg::Node& node) override
        {
            if (dynamic_cast<osgParticle::ParticleProcessor*>(&node)
                || dynamic_cast<osgParticle::ParticleSystemUpdater*>(&node))
                mToRemove.emplace_back(&node, getNodePath()[getNodePath().size() - 2]->asGroup());
            else
                traverse(node);
        }

        void apply(osg::Drawable& drawable) override
        {
            mToRemove.emplace_back(&drawable, getNodePath()[getNodePath().size() - 2]->asGroup());
        }

        void apply(osg::Geometry& geometry) override
        {
            osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
            for (const osg::Node* node : getNodePath())
                if (node->getStateSet())
                    state->merge(*node->getStateSet());
            const auto* blend = static_cast<const osg::BlendFunc*>(state->getAttribute(osg::StateAttribute::BLENDFUNC));
            const auto* equation
                = static_cast<const osg::BlendEquation*>(state->getAttribute(osg::StateAttribute::BLENDEQUATION));
            if ((state->getMode(GL_BLEND) & osg::StateAttribute::ON) && blend && blend->getSourceRGB() == GL_SRC_ALPHA
                && (blend->getDestinationRGB() == GL_ONE || blend->getDestinationRGB() == GL_ONE_MINUS_SRC_ALPHA)
                && (!equation || equation->getEquationRGB() == osg::BlendEquation::FUNC_ADD))
                mHasMesh = true;
            else
                apply(static_cast<osg::Drawable&>(geometry));
        }
    };

    bool UpdateVfxCallback::retire(osg::Node& node)
    {
        if (mFinished || !mParams.mLoop)
            return false;
        if (isRetiring())
            return true;
        RetireEffectVisitor visitor;
        node.accept(visitor);
        visitor.remove();
        if (!visitor.mHasMesh)
            return false;
        for (auto& state : mRetireStates)
        {
            state = node.getStateSet() ? new osg::StateSet(*node.getStateSet(), osg::CopyOp::SHALLOW_COPY)
                                       : new osg::StateSet;
            state->addUniform(new osg::Uniform("effectFade", 0.f));
        }
        node.setStateSet(mRetireStates[0]);
        return true;
    }

    void UpdateVfxCallback::operator()(osg::Node* node, osg::NodeVisitor* nv)
    {
        traverse(node, nv);

        if (mFinished)
            return;

        double newTime = nv->getFrameStamp()->getSimulationTime();
        if (mStartingTime == 0)
        {
            mStartingTime = newTime;
            return;
        }

        double duration = newTime - mStartingTime;
        mStartingTime = newTime;

        mParams.mAnimTime->addTime(static_cast<float>(duration));
        if (isRetiring())
        {
            mRetireTime += static_cast<float>(duration);
            const float fade = std::max(1.f - mRetireTime / 0.2f, 0.f);
            osg::StateSet* state = mRetireStates[nv->getTraversalNumber() % 2];
            state->getUniform("effectFade")->set(1.f - fade);
            node->setStateSet(state);
            if (fade == 0.f)
            {
                osg::Group& group = *node->asGroup();
                group.removeChildren(0, group.getNumChildren());
                mFinished = true;
                return;
            }
        }
        if (mParams.mAnimTime->getTime() >= mParams.mMaxControllerLength)
        {
            if (mParams.mLoop)
            {
                // Start from the beginning again; carry over the remainder
                // Not sure if this is actually needed, the controller function might already handle loops
                float remainder = mParams.mAnimTime->getTime() - mParams.mMaxControllerLength;
                mParams.mAnimTime->resetTime(remainder);
            }
            else
            {
                osg::Group& group = *node->asGroup();
                group.removeChildren(0, group.getNumChildren());
                mFinished = true;
            }
        }
    }

    class ResetAccumRootCallback : public SceneUtil::NodeCallback<ResetAccumRootCallback, osg::MatrixTransform*>
    {
    public:
        void operator()(osg::MatrixTransform* transform, osg::NodeVisitor* nv)
        {
            osg::Matrix mat = transform->getMatrix();
            osg::Vec3f position = mat.getTrans();
            position = osg::componentMultiply(mResetAxes, position);
            mat.setTrans(position);
            transform->setMatrix(mat);

            traverse(transform, nv);
        }

        void setAccumulate(const osg::Vec3f& accumulate)
        {
            // anything that accumulates (1.f) should be reset in the callback to (0.f)
            mResetAxes.x() = accumulate.x() != 0.f ? 0.f : 1.f;
            mResetAxes.y() = accumulate.y() != 0.f ? 0.f : 1.f;
            mResetAxes.z() = accumulate.z() != 0.f ? 0.f : 1.f;
        }

    private:
        osg::Vec3f mResetAxes;
    };

    Animation::Animation(
        const MWWorld::Ptr& ptr, osg::ref_ptr<osg::Group> parentNode, Resource::ResourceSystem* resourceSystem)
        : mInsert(std::move(parentNode))
        , mSkeleton(nullptr)
        , mNodeMapCreated(false)
        , mPtr(ptr)
        , mResourceSystem(resourceSystem)
        , mAccumulate(1.f, 1.f, 0.f)
        , mTextKeyListener(nullptr)
        , mHeadYawRadians(0.f)
        , mHeadPitchRadians(0.f)
        , mUpperBodyYawRadians(0.f)
        , mLegsYawRadians(0.f)
        , mBodyPitchRadians(0.f)
        , mHasMagicEffects(false)
        , mAlpha(1.f)
        , mActorFade(1.f)
        , mPlayScriptedOnly(false)
        , mRequiresBoneMap(false)
    {
        for (size_t i = 0; i < sNumBlendMasks; i++)
            mAnimationTimePtr[i] = std::make_shared<AnimationTime>();

        mLightListCallback = new SceneUtil::LightListCallback;
    }

    Animation::~Animation()
    {
        removeFromSceneImpl();
    }

    void Animation::setActive(int active)
    {
        if (mSkeleton)
            mSkeleton->setActive(static_cast<SceneUtil::Skeleton::ActiveType>(active));
    }

    void Animation::updatePtr(const MWWorld::Ptr& ptr)
    {
        mPtr = ptr;
        updateNegativeLightMembership();
    }

    void Animation::setNegativeLightTracker(std::shared_ptr<NegativeLightTracker> tracker)
    {
        if (mNegativeLightTracker == tracker)
            return;
        if (mNegativeLightTracker)
            mNegativeLightTracker->erase(this);
        mNegativeLightTracker = std::move(tracker);
        updateNegativeLightMembership();
    }

    void Animation::updateNegativeLightMembership()
    {
        if (mNegativeLightTracker)
            mNegativeLightTracker->set(
                this, mPtr.isInCell() ? mPtr.getCell()->getCell() : nullptr, mNegativeLightSources.size());
    }

    void Animation::trackNegativeLight(const SceneUtil::LightSource* source, const SceneUtil::LightCommon& light)
    {
        if (source && isQualifyingNegativeLight(light))
            mNegativeLightSources.insert(source);
        updateNegativeLightMembership();
    }

    void Animation::untrackNegativeLight(const SceneUtil::LightSource* source)
    {
        mNegativeLightSources.erase(source);
        updateNegativeLightMembership();
    }

    void Animation::setAccumulation(const osg::Vec3f& accum)
    {
        mAccumulate = accum;

        if (mResetAccumRootCallback)
            mResetAccumRootCallback->setAccumulate(mAccumulate);
    }

    // controllerName is used for Collada animated deforming models
    size_t Animation::detectBlendMask(const osg::Node* node, const std::string& controllerName) const
    {
        while (node != mObjectRoot)
        {
            const std::string& name = node->getName();
            for (size_t i = 1; i < sNumBlendMasks; i++)
            {
                if (name == sBlendMaskRoots[i] || controllerName == sBlendMaskRoots[i])
                    return i;
            }

            assert(node->getNumParents() > 0);

            node = node->getParent(0);
        }

        return 0;
    }

    const SceneUtil::TextKeyMap& Animation::AnimSource::getTextKeys() const
    {
        return mKeyframes->mTextKeys;
    }

    void Animation::loadAdditionalAnimations(
        VFS::Path::NormalizedView model, const std::string& baseModel, VFS::Path::NormalizedView directory)
    {
        const auto path = Misc::ResourceHelpers::additionalAnimationPath(model);
        if (!path)
            return;

        constexpr std::string_view animations = "animations/";
        std::string animationPath(path->value());
        if (!animationPath.starts_with(animations))
            return;
        animationPath.replace(0, animations.size(), directory.value());

        constexpr VFS::Path::ExtensionView kf("kf");
        for (const VFS::Path::Normalized& name :
            mResourceSystem->getVFS()->getRecursiveDirectoryIterator(animationPath))
            if (name.extension() == kf)
                addSingleAnimSource(name, baseModel);
    }

    void Animation::addAnimSource(std::string_view model, const std::string& baseModel)
    {
        constexpr VFS::Path::ExtensionView kf("kf");
        constexpr VFS::Path::ExtensionView nif("nif");

        VFS::Path::Normalized kfname(model);

        if (kfname.extension() == nif)
            kfname.changeExtension(kf);

        addSingleAnimSource(kfname, baseModel);

        if (Settings::game().mUseAdditionalAnimSources)
            loadAdditionalAnimations(kfname, baseModel);
    }

    std::shared_ptr<Animation::AnimSource> Animation::addSingleAnimSource(
        VFS::Path::NormalizedView kfname, const std::string& baseModel)
    {
        if (!mResourceSystem->getVFS()->exists(kfname))
            return nullptr;

        std::shared_ptr<const SceneUtil::KeyframeHolder> keyframes = mResourceSystem->getKeyframeManager()->get(kfname);

        if (keyframes == nullptr || keyframes->mTextKeys.empty() || keyframes->mKeyframeControllers.empty())
            return nullptr;

        std::shared_ptr<AnimSource> animsrc = std::make_shared<AnimSource>();

        animsrc->mKeyframes = std::move(keyframes);

        const NodeMap& nodeMap = getNodeMap();
        const auto& controllerMap = animsrc->mKeyframes->mKeyframeControllers;
        for (SceneUtil::KeyframeHolder::KeyframeControllerMap::const_iterator it = controllerMap.begin();
             it != controllerMap.end(); ++it)
        {
            std::string bonename = Misc::StringUtils::lowerCase(it->first);
            NodeMap::const_iterator found = nodeMap.find(bonename);
            if (found == nodeMap.end())
            {
                Log(Debug::Warning) << "Warning: addAnimSource: can't find bone '" + bonename << "' in " << baseModel
                                    << " (referenced by " << kfname << ")";
                continue;
            }

            osg::Node* node = found->second;

            size_t blendMask = detectBlendMask(node, it->second->getName());

            // clone the controller, because each Animation needs its own ControllerSource
            osg::ref_ptr<SceneUtil::KeyframeController> cloned
                = osg::clone(it->second.get(), osg::CopyOp::SHALLOW_COPY);
            cloned->setSource(mAnimationTimePtr[blendMask]);

            animsrc->mControllerMap[blendMask].insert(std::make_pair(bonename, cloned));
        }

        mAnimSources.push_back(animsrc);

        mSupportedDirections.clear();
        for (const std::string& group : mAnimSources.back()->getTextKeys().getGroups())
            mSupportedAnimations.insert(group);

        SceneUtil::AssignControllerSourcesVisitor assignVisitor(mAnimationTimePtr[0]);
        mObjectRoot->accept(assignVisitor);

        // Determine the movement accumulation bone if necessary
        if (!mAccumRoot)
        {
            // Priority matters! bip01 is preferred.
            static const std::initializer_list<std::string_view> accumRootNames = { "bip01", "root bone" };
            NodeMap::const_iterator found = nodeMap.end();
            for (const std::string_view& name : accumRootNames)
            {
                found = nodeMap.find(name);
                if (found == nodeMap.end())
                    continue;
                for (SceneUtil::KeyframeHolder::KeyframeControllerMap::const_iterator it = controllerMap.begin();
                     it != controllerMap.end(); ++it)
                {
                    if (Misc::StringUtils::ciEqual(it->first, name))
                    {
                        mAccumRoot = found->second;
                        break;
                    }
                }
                if (mAccumRoot)
                    break;
            }
        }

        // Get the blending rules
        if (Settings::game().mSmoothAnimTransitions)
        {
            constexpr VFS::Path::ExtensionView yaml("yaml");

            // Note, even if the actual config is .json - we should send a .yaml path to AnimBlendRulesManager, the
            // manager will check for .json if it will not find a specified .yaml file.
            VFS::Path::Normalized blendConfigPath(kfname);
            blendConfigPath.changeExtension(yaml);

            // globalBlendConfigPath is only used with actors! Objects have no default blending.
            constexpr VFS::Path::NormalizedView globalBlendConfigPath("animations/animation-config.yaml");

            std::shared_ptr<const SceneUtil::AnimBlendRules> blendRules;
            if (mPtr.getClass().isActor())
            {
                blendRules
                    = mResourceSystem->getAnimBlendRulesManager()->getRules(globalBlendConfigPath, blendConfigPath);
                if (blendRules == nullptr)
                    Log(Debug::Warning) << "Unable to find animation blending rules: '" << blendConfigPath << "' or '"
                                        << globalBlendConfigPath << "'";
            }
            else
            {
                blendRules = mResourceSystem->getAnimBlendRulesManager()->getRules(blendConfigPath, blendConfigPath);
            }

            // At this point blendRules will either be nullptr or an AnimBlendRules instance with > 0 rules inside.
            animsrc->mAnimBlendRules = std::move(blendRules);
        }

        return animsrc;
    }

    void Animation::clearAnimSources()
    {
        mStates.clear();

        for (size_t i = 0; i < sNumBlendMasks; i++)
            mAnimationTimePtr[i]->setTimePtr(std::shared_ptr<float>());

        mAccumCtrl = nullptr;

        mSupportedAnimations.clear();
        mSupportedDirections.clear();
        mAnimSources.clear();

        mAnimVelocities.clear();
    }

    bool Animation::hasAnimation(std::string_view anim) const
    {
        return mSupportedAnimations.find(anim) != mSupportedAnimations.end();
    }

    bool Animation::isLoopingAnimation(std::string_view group) const
    {
        // In Morrowind, a some animation groups are always considered looping, regardless
        // of loop start/stop keys.
        // To be match vanilla behavior we probably only need to check this list, but we don't
        // want to prevent modded animations with custom group names from looping either.
        static const std::unordered_set<std::string_view> loopingAnimations = { "walkforward", "walkback", "walkleft",
            "walkright", "swimwalkforward", "swimwalkback", "swimwalkleft", "swimwalkright", "runforward", "runback",
            "runleft", "runright", "swimrunforward", "swimrunback", "swimrunleft", "swimrunright", "sneakforward",
            "sneakback", "sneakleft", "sneakright", "turnleft", "turnright", "swimturnleft", "swimturnright",
            "spellturnleft", "spellturnright", "torch", "idle", "idle2", "idle3", "idle4", "idle5", "idle6", "idle7",
            "idle8", "idle9", "idlesneak", "idlestorm", "idleswim", "jump", "inventoryhandtohand",
            "inventoryweapononehand", "inventoryweapontwohand", "inventoryweapontwowide" };
        static const std::vector<std::string_view> shortGroups = MWMechanics::getAllWeaponTypeShortGroups();

        if (getTextKeyTime(std::string(group) + ": loop start") >= 0)
            return true;

        // Most looping animations have variants for each weapon type shortgroup.
        // Just remove the shortgroup instead of enumerating all of the possible animation groupnames.
        // Make sure we pick the longest shortgroup so e.g. "bow" doesn't get picked over "crossbow"
        // when the shortgroup is crossbow.
        std::size_t suffixLength = 0;
        for (std::string_view suffix : shortGroups)
        {
            if (suffix.length() > suffixLength && group.ends_with(suffix))
            {
                suffixLength = suffix.length();
            }
        }
        group.remove_suffix(suffixLength);

        return loopingAnimations.count(group) > 0;
    }

    float Animation::getStartTime(const std::string& groupname) const
    {
        for (AnimSourceList::const_reverse_iterator iter(mAnimSources.rbegin()); iter != mAnimSources.rend(); ++iter)
        {
            const SceneUtil::TextKeyMap& keys = (*iter)->getTextKeys();

            const auto found = keys.findGroupStart(groupname);
            if (found != keys.end())
                return found->first;
        }
        return -1.f;
    }

    float Animation::getTextKeyTime(std::string_view textKey) const
    {
        for (AnimSourceList::const_reverse_iterator iter(mAnimSources.rbegin()); iter != mAnimSources.rend(); ++iter)
        {
            const SceneUtil::TextKeyMap& keys = (*iter)->getTextKeys();

            for (auto iterKey = keys.begin(); iterKey != keys.end(); ++iterKey)
            {
                if (iterKey->second.starts_with(textKey))
                    return iterKey->first;
            }
        }

        return -1.f;
    }

    void Animation::getTextKeyMaps(std::vector<const SceneUtil::TextKeyMap*>& out) const
    {
        for (const auto& source : mAnimSources)
            out.push_back(&source->getTextKeys());
    }

    void Animation::handleTextKey(AnimState& state, std::string_view groupname,
        SceneUtil::TextKeyMap::ConstIterator key, const SceneUtil::TextKeyMap& map)
    {
        std::string_view evt = key->second;

        if (evt.starts_with(groupname) && evt.substr(groupname.size()).starts_with(": "))
        {
            size_t off = groupname.size() + 2;
            if (evt.substr(off) == "loop start")
                state.mLoopStartTime = key->first;
            else if (evt.substr(off) == "loop stop")
                state.mLoopStopTime = key->first;
        }

        try
        {
            if (mTextKeyListener != nullptr)
                mTextKeyListener->handleTextKey(groupname, key, map);
        }
        catch (std::exception& e)
        {
            Log(Debug::Error) << "Error handling text key " << evt << ": " << e.what();
        }
    }

    void Animation::play(std::string_view groupname, const AnimPriority& priority, int blendMask, bool autodisable,
        float speedmult, std::string_view start, std::string_view stop, float startpoint, uint32_t loops,
        bool loopfallback)
    {
        if (!mObjectRoot || mAnimSources.empty())
            return;

        if (groupname.empty())
        {
            resetActiveGroups();
            return;
        }

        AnimStateMap::iterator foundstateiter = mStates.find(groupname);
        if (foundstateiter != mStates.end())
        {
            foundstateiter->second.mPriority = priority;
        }

        AnimStateMap::iterator stateiter = mStates.begin();
        while (stateiter != mStates.end())
        {
            if (stateiter->second.mPriority == priority && stateiter->first != groupname)
            {
                animationEnded(stateiter->second);
                stateiter = mStates.erase(stateiter);
            }
            else
                ++stateiter;
        }

        if (foundstateiter != mStates.end())
        {
            resetActiveGroups();
            return;
        }

        /* Look in reverse; last-inserted source has priority. */
        AnimState state;
        AnimSourceList::reverse_iterator iter(mAnimSources.rbegin());
        for (; iter != mAnimSources.rend(); ++iter)
        {
            const SceneUtil::TextKeyMap& textkeys = (*iter)->getTextKeys();
            if (reset(state, textkeys, groupname, start, stop, startpoint, loopfallback))
            {
                state.mSource = *iter;
                state.mSpeedMult = speedmult;
                state.mLoopCount = loops;
                state.mPlaying = (state.getTime() < state.mStopTime);
                state.mPriority = priority;
                state.mBlendMask = blendMask;
                state.mAutoDisable = autodisable;
                state.mGroupname = groupname;
                state.mStartKey = start;
                state.mStopKey = stop;
                mStates[std::string{ groupname }] = state;

                if (state.mPlaying)
                {
                    auto textkey = textkeys.lowerBound(state.getTime());
                    while (textkey != textkeys.end() && textkey->first <= state.getTime())
                    {
                        handleTextKey(state, groupname, textkey, textkeys);
                        ++textkey;
                    }
                }

                if (state.getTime() >= state.mLoopStopTime && state.mLoopCount > 0)
                {
                    state.mLoopCount--;
                    state.setTime(state.mLoopStartTime);
                    state.mPlaying = true;
                    if (state.getTime() >= state.mLoopStopTime)
                        break;

                    auto textkey = textkeys.lowerBound(state.getTime());
                    while (textkey != textkeys.end() && textkey->first <= state.getTime())
                    {
                        handleTextKey(state, groupname, textkey, textkeys);
                        ++textkey;
                    }
                }

                break;
            }
        }

        resetActiveGroups();
    }

    bool Animation::reset(AnimState& state, const SceneUtil::TextKeyMap& keys, std::string_view groupname,
        std::string_view start, std::string_view stop, float startpoint, bool loopfallback)
    {
        // Look for text keys in reverse. This normally wouldn't matter, but for some reason undeadwolf_2.nif has two
        // separate walkforward keys, and the last one is supposed to be used.
        auto groupend = keys.rbegin();
        for (; groupend != keys.rend(); ++groupend)
        {
            if (groupend->second.starts_with(groupname) && groupend->second.compare(groupname.size(), 2, ": ") == 0)
                break;
        }

        auto startkey = groupend;
        while (startkey != keys.rend() && !equalsParts(startkey->second, groupname, ": ", start))
            ++startkey;
        if (startkey == keys.rend() && start == "loop start")
        {
            startkey = groupend;
            while (startkey != keys.rend() && !equalsParts(startkey->second, groupname, ": start"))
                ++startkey;
        }
        if (startkey == keys.rend())
            return false;

        auto stopkey = groupend;
        std::size_t checkLength = groupname.size() + 2 + stop.size();
        while (stopkey != keys.rend()
            // We have to ignore extra garbage at the end.
            // The Scrib's idle3 animation has "Idle3: Stop." instead of "Idle3: Stop".
            // Why, just why? :(
            && !equalsParts(std::string_view{ stopkey->second }.substr(0, checkLength), groupname, ": ", stop))
            ++stopkey;
        if (stopkey == keys.rend())
            return false;

        if (startkey->first > stopkey->first)
            return false;

        state.mStartTime = startkey->first;
        if (loopfallback)
        {
            state.mLoopStartTime = startkey->first;
            state.mLoopStopTime = stopkey->first;
        }
        else
        {
            state.mLoopStartTime = startkey->first;
            state.mLoopStopTime = std::numeric_limits<float>::max();
        }
        state.mStopTime = stopkey->first;

        state.setTime(state.mStartTime + ((state.mStopTime - state.mStartTime) * startpoint));

        // mLoopStartTime and mLoopStopTime normally get assigned when encountering these keys while playing the
        // animation (see handleTextKey). But if startpoint is already past these keys, or start time is == stop time,
        // we need to assign them now.

        auto key = groupend;
        for (; key != startkey && key != keys.rend(); ++key)
        {
            if (key->first > state.getTime())
                continue;

            if (equalsParts(key->second, groupname, ": loop start"))
                state.mLoopStartTime = key->first;
            else if (equalsParts(key->second, groupname, ": loop stop"))
                state.mLoopStopTime = key->first;
        }

        return true;
    }

    void Animation::findFeet()
    {
        struct FeetVisitor : osg::NodeVisitor
        {
            std::vector<FootShape>& mFeet;
            bool mCreature;
            bool mGeometric = false;

            FeetVisitor(std::vector<FootShape>& feet, bool creature)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mFeet(feet)
                , mCreature(creature)
            {
                setNodeMaskOverride(~0u);
            }

            void apply(osg::Transform& node) override
            {
                if (mGeometric)
                {
                    mFeet.push_back({ getNodePath(), {}, false });
                    traverse(node);
                    return;
                }
                const std::string name = Misc::StringUtils::lowerCase(node.getName());
                const bool left = name.find("left") != std::string::npos || name.find(" l ") != std::string::npos;
                const bool right = name.find("right") != std::string::npos || name.find(" r ") != std::string::npos;
                const bool foot = name.find("foot") != std::string::npos || name.find("paw") != std::string::npos
                    || name.find("hoof") != std::string::npos || (mCreature && name.find("hand") != std::string::npos);
                const bool nested = std::any_of(mFeet.begin(), mFeet.end(), [&](const FootShape& shape) {
                    return std::find(getNodePath().begin(), getNodePath().end(), shape.mPath.back())
                        != getNodePath().end();
                });
                if (foot && (left || right) && !nested)
                    mFeet.push_back({ getNodePath(), {}, left });
                traverse(node);
            }
        } feet(mFootShapes, !mPtr.getClass().isNpc());
        mInsert->accept(feet);
        struct BoundsVisitor : osg::NodeVisitor
        {
            std::vector<FootShape>& mFeet;

            explicit BoundsVisitor(std::vector<FootShape>& feet)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
                , mFeet(feet)
            {
                setNodeMaskOverride(~0u);
            }

            void apply(osg::Drawable& drawable) override
            {
                if (auto* rig = dynamic_cast<SceneUtil::RigGeometry*>(&drawable))
                {
                    const osg::Geometry* geometry = rig->getSourceGeometry();
                    const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry->getVertexArray());
                    if (vertices == nullptr || rig->getSkinGroups().size() != vertices->size())
                        return;
                    const auto& bones = rig->getBoneInfo();
                    std::vector<SceneUtil::RigGeometry::SkinRange> ranges;
                    std::vector<SceneUtil::RigGeometry::SkinWeight> weights;
                    rig->getSkinData(ranges, weights);
                    std::vector<FootShape*> parts(bones.size());
                    for (std::size_t bone = 0; bone < bones.size(); ++bone)
                    {
                        auto found = std::find_if(mFeet.begin(), mFeet.end(), [&](const FootShape& foot) {
                            return Misc::StringUtils::ciEqual(bones[bone].mName, foot.mPath.back()->getName());
                        });
                        if (found != mFeet.end())
                            parts[bone] = &*found;
                    }
                    for (std::size_t vertex = 0; vertex < vertices->size(); ++vertex)
                    {
                        const std::uint32_t group = rig->getSkinGroups()[vertex];
                        if (group >= ranges.size())
                            continue;
                        const auto& range = ranges[group];
                        for (std::size_t i = range.mFirst; i < range.mFirst + range.mCount; ++i)
                        {
                            const auto& weight = weights[i];
                            if (weight.mWeight >= 0.5f && parts[weight.mBone] != nullptr)
                                parts[weight.mBone]->mBounds.expandBy(
                                    (*vertices)[vertex] * bones[weight.mBone].mInvBindMatrix);
                        }
                    }
                    return;
                }
                const osg::Geometry* geometry = drawable.asGeometry();
                if (geometry == nullptr)
                    return;
                const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry->getVertexArray());
                if (vertices == nullptr)
                    return;
                for (FootShape& foot : mFeet)
                {
                    auto found = std::find(getNodePath().begin(), getNodePath().end(), foot.mPath.back());
                    if (found == getNodePath().end())
                        continue;
                    const osg::NodePath tail(found + 1, getNodePath().end());
                    const osg::Matrix matrix = osg::computeLocalToWorld(tail);
                    for (const osg::Vec3f& vertex : *vertices)
                        foot.mBounds.expandBy(vertex * matrix);
                }
            }
        } bounds(mFootShapes);
        mInsert->accept(bounds);
        std::erase_if(mFootShapes, [](const FootShape& foot) { return !foot.mBounds.valid(); });
        if (mFootShapes.empty())
        {
            feet.mGeometric = true;
            mInsert->accept(feet);
            mInsert->accept(bounds);
            std::erase_if(mFootShapes, [](const FootShape& foot) { return !foot.mBounds.valid(); });
            const osg::Vec3f ground = mPtr.getRefData().getPosition().asVec3();
            const osg::Vec3f half = MWBase::Environment::get().getWorld()->getHalfExtents(mPtr);
            const float angle = mPtr.getRefData().getPosition().rot[2];
            const osg::Vec3f across(std::cos(angle), -std::sin(angle), 0.f);
            std::erase_if(mFootShapes, [&](FootShape& foot) {
                const osg::Matrix matrix = osg::computeLocalToWorld(foot.mPath);
                osg::BoundingBox bound;
                for (unsigned int i = 0; i < 8; ++i)
                    bound.expandBy(foot.mBounds.corner(i) * matrix);
                const float side = (bound.center() - ground) * across;
                foot.mLeft = side < 0.f;
                return bound.zMin() - ground.z() > half.z() * 0.35f || bound.zMax() - bound.zMin() > half.z() * 0.35f
                    || std::abs(side) < half.x() * 0.15f;
            });
            std::vector<FootShape> soles;
            for (const FootShape& foot : mFootShapes)
            {
                const bool parent = std::any_of(mFootShapes.begin(), mFootShapes.end(), [&](const FootShape& other) {
                    return other.mPath.size() > foot.mPath.size()
                        && std::find(other.mPath.begin(), other.mPath.end(), foot.mPath.back()) != other.mPath.end();
                });
                if (!parent)
                    soles.push_back(foot);
            }
            mFootShapes = std::move(soles);
        }
        mFeetReady = true;
    }

    void Animation::footprints(Clockwork::SurfaceWeather& surface, bool left, float time, const osg::Vec4f& plane)
    {
#ifdef OPENMW_USE_VULKAN
        if (!mFeetReady)
            findFeet();
        const osg::Vec3f ground = mPtr.getRefData().getPosition().asVec3();
        for (const FootShape& foot : mFootShapes)
        {
            if (foot.mLeft != left)
                continue;
            const osg::Matrix matrix = osg::computeLocalToWorld(foot.mPath);
            std::array<osg::Vec3f, 8> points;
            osg::Vec3f centre;
            float low = std::numeric_limits<float>::max();
            for (std::size_t i = 0; i < points.size(); ++i)
            {
                points[i] = foot.mBounds.corner(static_cast<unsigned int>(i)) * matrix;
                centre += points[i] / 8.f;
                low = std::min(low, points[i].z());
            }
            const float height = -(plane.x() * centre.x() + plane.y() * centre.y() + plane.w()) / plane.z();
            if (std::abs(low - height) > 24.f)
                continue;
            float xx = 0.f;
            float xy = 0.f;
            float yy = 0.f;
            for (const osg::Vec3f& point : points)
            {
                const osg::Vec3f delta = point - centre;
                xx += delta.x() * delta.x();
                xy += delta.x() * delta.y();
                yy += delta.y() * delta.y();
            }
            const float angle = 0.5f * std::atan2(2.f * xy, xx - yy);
            const osg::Vec2f along(std::cos(angle), std::sin(angle));
            const osg::Vec2f across(-along.y(), along.x());
            float length = 0.f;
            float width = 0.f;
            for (const osg::Vec3f& point : points)
            {
                const osg::Vec2f delta(point.x() - centre.x(), point.y() - centre.y());
                length = std::max(length, std::abs(delta * along));
                width = std::max(width, std::abs(delta * across));
            }
            if (width < 0.5f || length < 0.5f)
                continue;
            // Giant soles remain bounded by the spatial bucket width.
            length = std::min(length, Clockwork::sFootprintCell * 0.5f);
            width = std::min(width, Clockwork::sFootprintCell * 0.5f);
            surface.imprint({ osg::Vec4f(centre.x(), centre.y(), height, time + Clockwork::sFootprintLife),
                osg::Vec4f(across.x() / width, across.y() / width, along.x() / length, along.y() / length), plane });
        }
        if (mFootShapes.empty() && mPtr.getClass().isNpc() && (mObjectRoot->getNodeMask() & Mask_FirstPerson) != 0)
        {
            const osg::Vec3f half = MWBase::Environment::get().getWorld()->getHalfExtents(mPtr);
            const float angle = mPtr.getRefData().getPosition().rot[2];
            const osg::Vec2f across(std::cos(angle), -std::sin(angle));
            const osg::Vec2f along(-across.y(), across.x());
            const osg::Vec2f shift = across * (half.x() * (left ? -0.4f : 0.4f));
            const float width = std::clamp(half.x() * 0.25f, 1.f, Clockwork::sFootprintCell * 0.5f);
            const float length = std::clamp(half.y() * 0.5f, 2.f, Clockwork::sFootprintCell * 0.5f);
            const float height
                = -(plane.x() * (ground.x() + shift.x()) + plane.y() * (ground.y() + shift.y()) + plane.w())
                / plane.z();
            surface.imprint({ osg::Vec4f(ground.x() + shift.x(), ground.y() + shift.y(), height,
                                  time + Clockwork::sFootprintLife),
                osg::Vec4f(across.x() / width, across.y() / width, along.x() / length, along.y() / length), plane });
        }
#else
        (void)surface;
        (void)left;
        (void)time;
        (void)plane;
#endif
    }

    void Animation::setTextKeyListener(TextKeyListener* listener)
    {
        mTextKeyListener = listener;
    }

    const Animation::NodeMap& Animation::getNodeMap() const
    {
        if (!mNodeMapCreated && mObjectRoot)
        {
            // If the base of this animation is an osgAnimation, we should map the bones not matrix transforms
            if (mRequiresBoneMap)
            {
                SceneUtil::NodeMapVisitorBoneOnly visitor(mNodeMap);
                mObjectRoot->accept(visitor);
            }
            else
            {
                SceneUtil::NodeMapVisitor visitor(mNodeMap);
                mObjectRoot->accept(visitor);
            }
            mNodeMapCreated = true;
        }
        return mNodeMap;
    }

    template <typename ControllerType>
    inline osg::Callback* Animation::handleBlendTransform(const osg::ref_ptr<osg::Node>& node,
        osg::ref_ptr<SceneUtil::KeyframeController> keyframeController,
        std::map<osg::ref_ptr<osg::Node>, osg::ref_ptr<ControllerType>>& blendControllers,
        const AnimBlendStateData& stateData, const std::shared_ptr<const SceneUtil::AnimBlendRules>& blendRules,
        const AnimState& active)
    {
        osg::ref_ptr<ControllerType> animController;
        if (blendControllers.contains(node))
        {
            animController = blendControllers.at(node);
            animController->setKeyframeTrack(keyframeController, stateData, blendRules);
        }
        else
        {
            animController = new ControllerType(keyframeController, stateData, blendRules);
            blendControllers.emplace(node, animController);

            if constexpr (std::is_same_v<ControllerType, BoneAnimBlendController>)
                assignBoneBlendCallbackRecursive(animController, node, true);
        }

        keyframeController->mTime = active.mTime;

        osg::Callback* asCallback = animController->getAsCallback();
        if constexpr (std::is_same_v<ControllerType, BoneAnimBlendController>)
        {
            // IMPORTANT: we must gather all transforms at point of change before next update
            // instead of at the root update callback because the root bone may require blending.
            if (animController->getBlendTrigger())
                animController->gatherRecursiveBoneTransforms(static_cast<osgAnimation::Bone*>(node.get()));

            // Register blend callback after the initial animation callback
            node->addUpdateCallback(asCallback);
            mActiveControllers.emplace_back(node, asCallback);

            return keyframeController->getAsCallback();
        }
        else
            return asCallback;
    }

    void Animation::resetActiveGroups()
    {
        // remove all previous external controllers from the scene graph
        for (auto it = mActiveControllers.begin(); it != mActiveControllers.end(); ++it)
        {
            osg::Node* node = it->first;
            node->removeUpdateCallback(it->second);

            // Should be no longer needed with OSG 3.4
            it->second->setNestedCallback(nullptr);
        }

        mActiveControllers.clear();

        mAccumCtrl = nullptr;

        for (size_t blendMask = 0; blendMask < sNumBlendMasks; blendMask++)
        {
            AnimStateMap::const_iterator active = mStates.end();

            AnimStateMap::const_iterator state = mStates.begin();
            for (; state != mStates.end(); ++state)
            {
                if (!state->second.blendMaskContains(blendMask))
                    continue;

                if (active == mStates.end()
                    || active->second.mPriority[(BoneGroup)blendMask] < state->second.mPriority[(BoneGroup)blendMask])
                    active = state;
            }

            mAnimationTimePtr[blendMask]->setTimePtr(
                active == mStates.end() ? std::shared_ptr<float>() : active->second.mTime);

            // add external controllers for the AnimSource active in this blend mask
            if (active != mStates.end())
            {
                std::shared_ptr<AnimSource> animsrc = active->second.mSource;
                const AnimBlendStateData stateData
                    = { .mGroupname = active->second.mGroupname, .mStartKey = active->second.mStartKey };

                for (AnimSource::ControllerMap::iterator it = animsrc->mControllerMap[blendMask].begin();
                     it != animsrc->mControllerMap[blendMask].end(); ++it)
                {
                    osg::ref_ptr<osg::Node> node = getNodeMap().at(
                        it->first); // this should not throw, we already checked for the node existing in addAnimSource

                    const bool useSmoothAnims = Settings::game().mSmoothAnimTransitions;

                    osg::Callback* callback = it->second->getAsCallback();
                    if (useSmoothAnims)
                    {
                        if (dynamic_cast<NifOsg::MatrixTransform*>(node.get()))
                        {
                            callback = handleBlendTransform<NifAnimBlendController>(node, it->second,
                                mAnimBlendControllers, stateData, animsrc->mAnimBlendRules, active->second);
                        }
                        else if (dynamic_cast<osgAnimation::Bone*>(node.get()))
                        {
                            callback = handleBlendTransform<BoneAnimBlendController>(node, it->second,
                                mBoneAnimBlendControllers, stateData, animsrc->mAnimBlendRules, active->second);
                        }
                    }

                    node->addUpdateCallback(callback);
                    mActiveControllers.emplace_back(node, callback);

                    if (blendMask == 0 && node == mAccumRoot)
                    {
                        mAccumCtrl = it->second;

                        // make sure reset is last in the chain of callbacks
                        if (!mResetAccumRootCallback)
                        {
                            mResetAccumRootCallback = new ResetAccumRootCallback;
                            mResetAccumRootCallback->setAccumulate(mAccumulate);
                        }
                        mAccumRoot->addUpdateCallback(mResetAccumRootCallback);
                        mActiveControllers.emplace_back(mAccumRoot, mResetAccumRootCallback);
                    }
                }
            }
        }

        addControllers();
    }

    void Animation::adjustSpeedMult(const std::string& groupname, float speedmult)
    {
        AnimStateMap::iterator state(mStates.find(groupname));
        if (state != mStates.end())
            state->second.mSpeedMult = speedmult;
    }

    bool Animation::isPlaying(std::string_view groupname) const
    {
        AnimStateMap::const_iterator state(mStates.find(groupname));
        if (state != mStates.end())
            return state->second.mPlaying;
        return false;
    }

    bool Animation::getInfo(std::string_view groupname, float* complete, float* speedmult, uint32_t* loopcount) const
    {
        AnimStateMap::const_iterator iter = mStates.find(groupname);
        if (iter == mStates.end())
        {
            if (complete)
                *complete = 0.0f;
            if (speedmult)
                *speedmult = 0.0f;
            if (loopcount)
                *loopcount = 0;
            return false;
        }

        if (complete)
        {
            *complete = iter->second.getCompletion();
        }
        if (speedmult)
            *speedmult = iter->second.mSpeedMult;

        if (loopcount)
            *loopcount = iter->second.mLoopCount;
        return true;
    }

    std::string_view Animation::getActiveGroup(BoneGroup boneGroup) const
    {
        if (auto timePtr = mAnimationTimePtr[boneGroup]->getTimePtr())
            for (auto& state : mStates)
                if (state.second.mTime == timePtr)
                    return state.first;
        return "";
    }

    float Animation::getCurrentTime(std::string_view groupname) const
    {
        AnimStateMap::const_iterator iter = mStates.find(groupname);
        if (iter == mStates.end())
            return -1.f;

        return iter->second.getTime();
    }

    void Animation::disable(std::string_view groupname)
    {
        AnimStateMap::iterator iter = mStates.find(groupname);
        if (iter != mStates.end())
        {
            animationEnded(iter->second);
            mStates.erase(iter);
        }
        resetActiveGroups();
    }

    float Animation::getVelocity(std::string_view groupname) const
    {
        if (!mAccumRoot)
            return 0.0f;

        std::map<std::string, float>::const_iterator found = mAnimVelocities.find(groupname);
        if (found != mAnimVelocities.end())
            return found->second;

        // Look in reverse; last-inserted source has priority.
        AnimSourceList::const_reverse_iterator animsrc(mAnimSources.rbegin());
        for (; animsrc != mAnimSources.rend(); ++animsrc)
        {
            const SceneUtil::TextKeyMap& keys = (*animsrc)->getTextKeys();
            if (keys.hasGroupStart(groupname))
                break;
        }
        if (animsrc == mAnimSources.rend())
            return 0.0f;

        float velocity = 0.0f;
        const SceneUtil::TextKeyMap& keys = (*animsrc)->getTextKeys();

        const AnimSource::ControllerMap& ctrls = (*animsrc)->mControllerMap[0];
        for (AnimSource::ControllerMap::const_iterator it = ctrls.begin(); it != ctrls.end(); ++it)
        {
            if (Misc::StringUtils::ciEqual(it->first, mAccumRoot->getName()))
            {
                velocity = calcAnimVelocity(keys, it->second, mAccumulate, groupname);
                break;
            }
        }

        // If there's no velocity, keep looking
        if (!(velocity > 1.0f))
        {
            AnimSourceList::const_reverse_iterator animiter = mAnimSources.rbegin();
            while (*animiter != *animsrc)
                ++animiter;

            while (!(velocity > 1.0f) && ++animiter != mAnimSources.rend())
            {
                const SceneUtil::TextKeyMap& keys2 = (*animiter)->getTextKeys();

                const AnimSource::ControllerMap& ctrls2 = (*animiter)->mControllerMap[0];
                for (AnimSource::ControllerMap::const_iterator it = ctrls2.begin(); it != ctrls2.end(); ++it)
                {
                    if (Misc::StringUtils::ciEqual(it->first, mAccumRoot->getName()))
                    {
                        velocity = calcAnimVelocity(keys2, it->second, mAccumulate, groupname);
                        break;
                    }
                }
            }
        }

        mAnimVelocities.emplace(groupname, velocity);

        return velocity;
    }

    void Animation::updatePosition(float oldtime, float newtime, osg::Vec3f& position)
    {
        // Get the difference from the last update, and move the position
        osg::Vec3f off = osg::componentMultiply(mAccumCtrl->getTranslation(newtime), mAccumulate);
        position += off - osg::componentMultiply(mAccumCtrl->getTranslation(oldtime), mAccumulate);
    }

    osg::Vec3f Animation::runAnimation(float duration)
    {
        osg::Vec3f movement(0.f, 0.f, 0.f);
        AnimStateMap::iterator stateiter = mStates.begin();
        while (stateiter != mStates.end())
        {
            AnimState& state = stateiter->second;
            if (mPlayScriptedOnly && !state.mPriority.contains(MWMechanics::Priority_Scripted))
            {
                ++stateiter;
                continue;
            }

            const SceneUtil::TextKeyMap& textkeys = state.mSource->getTextKeys();
            auto textkey = textkeys.upperBound(state.getTime());

            float timepassed = duration * state.mSpeedMult;
            while (state.mPlaying)
            {
                if (!state.shouldLoop())
                {
                    float targetTime = state.getTime() + timepassed;
                    if (textkey == textkeys.end() || textkey->first > targetTime)
                    {
                        if (mAccumCtrl && state.mTime == mAnimationTimePtr[0]->getTimePtr())
                            updatePosition(state.getTime(), targetTime, movement);
                        state.setTime(std::min(targetTime, state.mStopTime));
                    }
                    else
                    {
                        if (mAccumCtrl && state.mTime == mAnimationTimePtr[0]->getTimePtr())
                            updatePosition(state.getTime(), textkey->first, movement);
                        state.setTime(textkey->first);
                    }

                    state.mPlaying = (state.getTime() < state.mStopTime);
                    timepassed = targetTime - state.getTime();

                    while (textkey != textkeys.end() && textkey->first <= state.getTime())
                    {
                        handleTextKey(state, stateiter->first, textkey, textkeys);
                        ++textkey;
                    }
                }
                if (state.shouldLoop())
                {
                    state.mLoopCount--;
                    state.setTime(state.mLoopStartTime);
                    state.mPlaying = true;

                    textkey = textkeys.lowerBound(state.getTime());
                    while (textkey != textkeys.end() && textkey->first <= state.getTime())
                    {
                        handleTextKey(state, stateiter->first, textkey, textkeys);
                        ++textkey;
                    }

                    if (state.getTime() >= state.mLoopStopTime)
                        break;
                }

                if (timepassed <= 0.0f)
                    break;
            }

            if (!state.mPlaying && state.mAutoDisable)
            {
                animationEnded(stateiter->second);
                stateiter = mStates.erase(stateiter);

                resetActiveGroups();
            }
            else
                ++stateiter;
        }

        updateEffects();

        const float epsilon = 0.001f;
        float yawOffset = 0;
        if (mRootController)
        {
            bool enable = std::abs(mLegsYawRadians) > epsilon || std::abs(mBodyPitchRadians) > epsilon;
            mRootController->setEnabled(enable);
            if (enable)
            {
                osg::Quat legYaw = osg::Quat(mLegsYawRadians, osg::Vec3f(0, 0, 1));
                mRootController->setRotate(legYaw * osg::Quat(mBodyPitchRadians, osg::Vec3f(1, 0, 0)));
                yawOffset = mLegsYawRadians;
                // When yawing the root, also update the accumulated movement.
                movement = legYaw * movement;
            }
        }
        if (mSpineController)
        {
            float yaw = mUpperBodyYawRadians - yawOffset;
            bool enable = std::abs(yaw) > epsilon;
            mSpineController->setEnabled(enable);
            if (enable)
            {
                mSpineController->setRotate(osg::Quat(yaw, osg::Vec3f(0, 0, 1)));
                yawOffset = mUpperBodyYawRadians;
            }
        }
        if (mHeadController)
        {
            float yaw = mHeadYawRadians - yawOffset;
            bool enable = (std::abs(mHeadPitchRadians) > epsilon || std::abs(yaw) > epsilon);
            mHeadController->setEnabled(enable);
            if (enable)
                mHeadController->setRotate(
                    osg::Quat(mHeadPitchRadians, osg::Vec3f(1, 0, 0)) * osg::Quat(yaw, osg::Vec3f(0, 0, 1)));
        }

        return movement;
    }

    void Animation::setGpuScene(GpuScene* scene, unsigned int root)
    {
        // Detach capture while replacing parts; the new scene captures them below.
        mCaptureScene = nullptr;
        refreshAttachmentPolicy();
        mCaptureScene = scene;
        mCaptureRoot = root;
        refreshGpuInstances();
        if (mCaptureScene == nullptr)
            return;
        // Bone-less effects sit beside the object root.
        for (unsigned int i = 0; i < mInsert->getNumChildren(); ++i)
        {
            osg::Node& child = *mInsert->getChild(i);
            if (dynamic_cast<UpdateVfxCallback*>(child.getUpdateCallback()) != nullptr)
                mCaptureScene->capture(child, GpuProducer::Effect, ~0u, mCaptureRoot);
        }
    }

    void Animation::refreshGpuInstances()
    {
        if (mCaptureScene != nullptr && mObjectRoot != nullptr)
            mCaptureScene->capture(*mObjectRoot, GpuProducer::Animation, ~0u, mCaptureRoot);
        pruneBareBones();
    }

    void Animation::pruneBareBones()
    {
        for (const osg::ref_ptr<osg::Node>& bone : mBareBones)
            bone->setNodeMask(~0u);
        for (const osg::ref_ptr<osg::Node>& bone : mGpuBones)
            bone->setNodeMask(~0u);
        mBareBones.clear();
        mGpuBones.clear();
        // Bare bones only hide for GPU scenes.
        if (mCaptureScene == nullptr || !mCaptureScene->isEnabled() || mObjectRoot == nullptr)
            return;
        maskBareBones();
    }

    void Animation::maskBareBones()
    {
        collectCullBones(*mObjectRoot, mBareBones, mGpuBones);
        for (const osg::ref_ptr<osg::Node>& bone : mBareBones)
            bone->setNodeMask(Mask_UpdateVisitor);
        for (const osg::ref_ptr<osg::Node>& bone : mGpuBones)
            bone->setNodeMask(Mask_GpuProxy);
    }

    void Animation::setLoopingEnabled(std::string_view groupname, bool enabled)
    {
        AnimStateMap::iterator state(mStates.find(groupname));
        if (state != mStates.end())
            state->second.mLoopingEnabled = enabled;
    }

    void loadBonesFromFile(
        osg::ref_ptr<osg::Node>& baseNode, VFS::Path::NormalizedView model, Resource::ResourceSystem* resourceSystem)
    {
        const osg::Node* node = resourceSystem->getSceneManager()->getTemplate(model).get();
        osg::ref_ptr<osg::Node> sheathSkeleton(
            const_cast<osg::Node*>(node)); // const-trickery required because there is no const version of NodeVisitor

        GetExtendedBonesVisitor getBonesVisitor;
        sheathSkeleton->accept(getBonesVisitor);
        for (auto& nodePair : getBonesVisitor.mFoundBones)
        {
            SceneUtil::FindByNameVisitor findVisitor(nodePair.second->getName());
            baseNode->accept(findVisitor);

            osg::Group* sheathParent = findVisitor.mFoundNode;
            if (sheathParent)
            {
                osg::Node* copy = static_cast<osg::Node*>(nodePair.first->clone(osg::CopyOp::DEEP_COPY_NODES));
                sheathParent->addChild(copy);
                SceneUtil::markAttachedPart(*copy, *baseNode, Mask_ParticleSystem);
            }
        }
    }

    void injectCustomBones(
        osg::ref_ptr<osg::Node>& node, const std::string& model, Resource::ResourceSystem* resourceSystem)
    {
        if (model.empty())
            return;

        std::string animationPath = model;
        if (animationPath.find("meshes") == 0)
        {
            animationPath.replace(0, 6, "animations");
        }
        animationPath.replace(animationPath.size() - 4, 4, "/");

        for (const VFS::Path::Normalized& name : resourceSystem->getVFS()->getRecursiveDirectoryIterator(animationPath))
        {
            if (Misc::getFileExtension(name) == "nif")
                loadBonesFromFile(node, name, resourceSystem);
        }
    }

    osg::ref_ptr<osg::Node> getModelInstance(Resource::ResourceSystem* resourceSystem, const std::string& model,
        bool baseonly, bool inject, const std::string& defaultSkeleton)
    {
        Resource::SceneManager* sceneMgr = resourceSystem->getSceneManager();
        if (baseonly)
        {
            const auto prepared = sceneMgr->getActorTemplate(VFS::Path::toNormalized(model).value(),
                VFS::Path::toNormalized(defaultSkeleton).value(), inject, [&] {
                    osg::ref_ptr<osg::Node> created = sceneMgr->getInstance(VFS::Path::toNormalized(model));
                    if (inject)
                    {
                        injectCustomBones(created, defaultSkeleton, resourceSystem);
                        injectCustomBones(created, model, resourceSystem);
                    }
                    SceneUtil::CleanObjectRootVisitor removeDrawableVisitor;
                    created->accept(removeDrawableVisitor);
                    removeDrawableVisitor.remove();
                    return created;
                });
            return sceneMgr->getInstance(prepared);
        }
        else
        {
            osg::ref_ptr<osg::Node> created = sceneMgr->getInstance(VFS::Path::toNormalized(model));

            if (inject)
            {
                injectCustomBones(created, defaultSkeleton, resourceSystem);
                injectCustomBones(created, model, resourceSystem);
            }

            return created;
        }
    }

    void Animation::setObjectRoot(const std::string& model, bool forceskeleton, bool baseonly, bool isCreature)
    {
        removeExtraLight();
        if (mCaptureScene != nullptr)
        {
            if (auto* actor = dynamic_cast<SceneUtil::PositionAttitudeTransform*>(mInsert.get()))
                mCaptureScene->removeActor(*actor);
        }
        osg::ref_ptr<osg::StateSet> previousStateset;
        if (mObjectRoot)
        {
            if (mLightListCallback)
                mObjectRoot->removeCullCallback(mLightListCallback);
            if (mTransparencyUpdater)
                mObjectRoot->removeCullCallback(mTransparencyUpdater);
            previousStateset = mObjectRoot->getStateSet();
            mObjectRoot->getParent(0)->removeChild(mObjectRoot);
        }
        mObjectRoot = nullptr;
        mSkeleton = nullptr;

        mNodeMap.clear();
        mFootShapes.clear();
        mFeetReady = false;
        mNodeMapCreated = false;
        mActiveControllers.clear();
        mAccumRoot = nullptr;
        mAccumCtrl = nullptr;

        std::string defaultSkeleton;
        bool inject = false;

        if (Settings::game().mUseAdditionalAnimSources && mPtr.getClass().isActor())
        {
            if (isCreature)
            {
                MWWorld::LiveCellRef<ESM::Creature>* ref = mPtr.get<ESM::Creature>();
                if (ref->mBase->mFlags & ESM::Creature::Bipedal)
                {
                    defaultSkeleton = Settings::models().mXbaseanim.get().value();
                    inject = true;
                }
            }
            else
            {
                inject = true;
                MWWorld::LiveCellRef<ESM::NPC>* ref = mPtr.get<ESM::NPC>();
                if (!ref->mBase->mModel.empty())
                {
                    // If NPC has a custom animation model attached, we should inject bones from default skeleton for
                    // given race and gender as well Since it is a quite rare case, there should not be a noticable
                    // performance loss Note: consider that player and werewolves have no custom animation files
                    // attached for now
                    const MWWorld::ESMStore& store = *MWBase::Environment::get().getESMStore();
                    const ESM::Race* race = store.get<ESM::Race>().find(ref->mBase->mRace);

                    const bool firstPerson = false;
                    const bool isBeast = (race->mData.mFlags & ESM::Race::Beast) != 0;
                    const bool isFemale = !ref->mBase->isMale();
                    const bool werewolf = false;

                    defaultSkeleton = Misc::ResourceHelpers::correctActorModelPath(
                        VFS::Path::toNormalized(getActorSkeleton(firstPerson, isFemale, isBeast, werewolf)),
                        mResourceSystem->getVFS());
                }
            }
        }

        if (!forceskeleton)
        {
            osg::ref_ptr<osg::Node> created
                = getModelInstance(mResourceSystem, model, baseonly, inject, defaultSkeleton);
            mInsert->addChild(created);
            mObjectRoot = created->asGroup();
            if (!mObjectRoot)
            {
                mInsert->removeChild(created);
                mObjectRoot = new osg::Group;
                mObjectRoot->addChild(created);
                mInsert->addChild(mObjectRoot);
            }
            osg::ref_ptr<SceneUtil::Skeleton> skel = dynamic_cast<SceneUtil::Skeleton*>(mObjectRoot.get());
            if (skel)
                mSkeleton = skel.get();
        }
        else
        {
            osg::ref_ptr<osg::Node> created
                = getModelInstance(mResourceSystem, model, baseonly, inject, defaultSkeleton);
            osg::ref_ptr<SceneUtil::Skeleton> skel = dynamic_cast<SceneUtil::Skeleton*>(created.get());
            if (!skel)
            {
                skel = new SceneUtil::Skeleton;
                skel->addChild(created);
            }
            mSkeleton = skel.get();
            mObjectRoot = skel;
            mInsert->addChild(mObjectRoot);
        }

        // osgAnimation formats with skeletons should have their nodemap be bone instances
        // FIXME: better way to detect osgAnimation here instead of relying on extension?
        mRequiresBoneMap = mSkeleton != nullptr && !Misc::StringUtils::ciEndsWith(model, ".nif");

        if (previousStateset)
            mObjectRoot->setStateSet(previousStateset);

        if (isCreature)
        {
            SceneUtil::RemoveTriBipVisitor removeTriBipVisitor;
            mObjectRoot->accept(removeTriBipVisitor);
            removeTriBipVisitor.remove();
        }

        if (!mLightListCallback)
            mLightListCallback = new SceneUtil::LightListCallback;
        mObjectRoot->addCullCallback(mLightListCallback);
        if (mTransparencyUpdater)
            mObjectRoot->addCullCallback(mTransparencyUpdater);
        pruneBareBones();
    }

    osg::Group* Animation::getObjectRoot()
    {
        return mObjectRoot.get();
    }

    osg::Group* Animation::getOrCreateObjectRoot()
    {
        if (mObjectRoot)
            return mObjectRoot.get();

        mObjectRoot = new osg::Group;
        mInsert->addChild(mObjectRoot);
        return mObjectRoot.get();
    }

    void Animation::addSpellCastGlow(const osg::Vec4f& color, float glowDuration)
    {
        if (!mGlowUpdater || (mGlowUpdater->isDone() || (mGlowUpdater->isPermanentGlowUpdater() == true)))
        {
            if (mGlowUpdater && mGlowUpdater->isDone())
                mObjectRoot->removeUpdateCallback(mGlowUpdater);

            if (mGlowUpdater && mGlowUpdater->isPermanentGlowUpdater())
            {
                mGlowUpdater->setColor(color);
                mGlowUpdater->setDuration(glowDuration);
            }
            else if (mObjectRoot)
                mGlowUpdater = SceneUtil::addEnchantedGlow(mObjectRoot, mResourceSystem, color, glowDuration);
        }
        refreshGpuInstances();
    }

    void Animation::addExtraLight(osg::ref_ptr<osg::Group> parent, const SceneUtil::LightCommon& esmLight)
    {
        bool exterior = mPtr.isInCell() && mPtr.getCell()->getCell()->isExterior();

        // Keep a direct source replacement transactional. Equipment paths that
        // detach an old part first also settle their membership before drawing.
        mNegativeLightSources.erase(mExtraLightSource.get());
        mExtraLightSource = SceneUtil::addLight(parent, esmLight, Mask_Lighting, exterior);
        // A light keeps its holders unmarked, as in objects.
        if (mObjectRoot != nullptr)
            SceneUtil::unmaskParticlePath(*mExtraLightSource, *mObjectRoot, Mask_ParticleSystem);
        mExtraLightSource->setActorFade(mActorFade);
        mExtraLightSource->setCarried(mPtr.getClass().isActor());
        if (exterior && mPtr.getType() == ESM::REC_LIGH)
            mExtraLightSource->setPagedId(SceneUtil::pagedLightId(mPtr.getCellRef().getRefNum()));
        trackNegativeLight(mExtraLightSource.get(), esmLight);
    }

    void Animation::removeExtraLight()
    {
        untrackNegativeLight(mExtraLightSource.get());
        mExtraLightSource = nullptr;
    }

    void Animation::addEffect(std::string_view model, std::string_view effectId, bool loop, std::string_view bonename,
        std::string_view texture, bool useAmbientLight, bool autoTransform, const std::optional<osg::Matrix>& transform)
    {
        if (!mObjectRoot.get())
            return;

        // Early out if we already have this effect
        FindVfxCallbacksVisitor visitor(effectId);
        mInsert->accept(visitor);

        for (std::vector<UpdateVfxCallback*>::iterator it = visitor.mCallbacks.begin(); it != visitor.mCallbacks.end();
             ++it)
        {
            UpdateVfxCallback* callback = *it;

            if (loop && !callback->mFinished && !callback->isRetiring() && callback->mParams.mLoop
                && callback->mParams.mBoneName == bonename)
                return;
        }

        EffectParams params;
        params.mModelName = model;
        osg::ref_ptr<osg::Group> parentNode;
        if (bonename.empty())
            parentNode = mInsert;
        else
        {
            NodeMap::const_iterator found = getNodeMap().find(bonename);
            if (found == getNodeMap().end())
                throw std::runtime_error("Can't find bone " + std::string{ bonename });

            parentNode = found->second;
        }

        osg::ref_ptr<osg::MatrixTransform> trans = new osg::MatrixTransform;

        osg::Matrix finalTransform;

        if (!mPtr.getClass().isNpc() && autoTransform)
        {
            osg::Vec3f bounds(MWBase::Environment::get().getWorld()->getHalfExtents(mPtr) * 2.f);
            float scale = std::max({ bounds.x(), bounds.y(), bounds.z() / 2.f }) / 64.f;
            if (scale > 1.f)
                finalTransform = osg::Matrix::scale(scale, scale, scale);
            float offset = 0.f;
            if (bounds.z() < 128.f)
                offset = bounds.z() - 128.f;
            else if (bounds.z() < bounds.x() + bounds.y())
                offset = 128.f - bounds.z();
            if (MWBase::Environment::get().getWorld()->isFlying(mPtr))
                offset /= 20.f;

            finalTransform.setTrans(osg::Vec3f(0.f, 0.f, offset * scale));
        }

        if (transform)
        {
            finalTransform *= (*transform);
        }

        trans->setMatrix(finalTransform);

        parentNode->addChild(trans);

        osg::ref_ptr<osg::Node> node
            = mResourceSystem->getSceneManager()->getInstance(VFS::Path::toNormalized(model), trans);

        if (useAmbientLight)
        {
            // Morrowind has a white ambient light attached to the root VFX node of the scenegraph
            SceneUtil::configureSunAmbientOverride(osg::Vec4f(1, 1, 1, 1), node->getOrCreateStateSet());
            node->getOrCreateStateSet()->addUniform(new osg::Uniform("alpha", 1.f), osg::StateAttribute::ON);
        }

        mResourceSystem->getSceneManager()->setUpNormalsRTForStateSet(node->getOrCreateStateSet(), false);

        SceneUtil::FindMaxControllerLengthVisitor findMaxLengthVisitor;
        node->accept(findMaxLengthVisitor);

        node->setNodeMask(Mask_Effect);

        params.mMaxControllerLength = findMaxLengthVisitor.getMaxLength();
        params.mLoop = loop;
        params.mEffectId = effectId;
        params.mBoneName = bonename;
        params.mAnimTime = std::make_shared<EffectAnimationTime>();
        trans->addUpdateCallback(new UpdateVfxCallback(params));

        SceneUtil::AssignControllerSourcesVisitor assignVisitor(
            std::shared_ptr<SceneUtil::ControllerSource>(params.mAnimTime));
        node->accept(assignVisitor);

        // Notify that this animation has attached magic effects
        mHasMagicEffects = true;

        overrideFirstRootTexture(VFS::Path::toNormalized(texture), mResourceSystem, *node);
        refreshGpuInstances();
        // The object root capture misses the insert node.
        if (mCaptureScene != nullptr && parentNode == mInsert)
            mCaptureScene->capture(*trans, GpuProducer::Effect, ~0u, mCaptureRoot);
    }

    void Animation::removeEffect(std::string_view effectId)
    {
        RemoveCallbackVisitor visitor(effectId);
        mInsert->accept(visitor);
        visitor.remove();
        mHasMagicEffects = visitor.mHasMagicEffects;
    }

    void Animation::removeEffects()
    {
        removeEffect("");
    }

    std::vector<std::string_view> Animation::getLoopingEffects() const
    {
        if (!mHasMagicEffects)
            return {};

        FindVfxCallbacksVisitor visitor;
        mInsert->accept(visitor);

        std::vector<std::string_view> out;

        for (std::vector<UpdateVfxCallback*>::iterator it = visitor.mCallbacks.begin(); it != visitor.mCallbacks.end();
             ++it)
        {
            UpdateVfxCallback* callback = *it;

            if (callback->mParams.mLoop && !callback->mFinished && !callback->isRetiring())
                out.push_back(callback->mParams.mEffectId);
        }
        return out;
    }

    void Animation::updateEffects()
    {
        // We do not need to visit scene every frame.
        // We can use a bool flag to check in spellcasting effect found.
        if (!mHasMagicEffects)
            return;

        // TODO: objects without animation still will have
        // transformation nodes with finished callbacks
        RemoveFinishedCallbackVisitor visitor;
        mInsert->accept(visitor);
        visitor.remove();
        mHasMagicEffects = visitor.mHasMagicEffects;
    }

    bool Animation::upperBodyReady() const
    {
        for (AnimStateMap::const_iterator stateiter = mStates.begin(); stateiter != mStates.end(); ++stateiter)
        {
            if (stateiter->second.mPriority.contains(int(MWMechanics::Priority_Hit))
                || stateiter->second.mPriority.contains(int(MWMechanics::Priority_Weapon))
                || stateiter->second.mPriority.contains(int(MWMechanics::Priority_Knockdown))
                || stateiter->second.mPriority.contains(int(MWMechanics::Priority_Death)))
                return false;
        }
        return true;
    }

    const osg::Node* Animation::getNode(std::string_view name) const
    {
        NodeMap::const_iterator found = getNodeMap().find(name);
        if (found == getNodeMap().end())
            return nullptr;
        else
            return found->second;
    }

    std::optional<osg::Matrixf> Animation::getNodeWorldTransform(std::string_view name) const
    {
        const osg::Node* node = getNode(name);
        if (node == nullptr)
            return std::nullopt;
        // Never empty: a node without parents still yields the path to itself
        return osg::computeLocalToWorld(node->getParentalNodePaths()[0]);
    }

    std::optional<osg::Matrixf> Animation::getHeadWorldTransform() const
    {
        if (std::optional<osg::Matrixf> transform = getNodeWorldTransform("Head"))
            return transform;
        return getNodeWorldTransform("Bip01 Head");
    }

    void Animation::setAlpha(float actorFade, float alpha, float chameleon)
    {
        if (!mAlphaInitialized)
        {
            mChameleon = chameleon;
            mAlphaInitialized = true;
        }
        else if (chameleon != mChameleonTarget)
            mChameleonTime = 0.2f;
        mChameleonTarget = chameleon;
        mSpellAlpha = alpha;
        applyAlpha(actorFade, alpha * mChameleon);
    }

    void Animation::updateAlpha(float duration)
    {
        if (mChameleonTime > 0.f)
        {
            const float elapsed = std::min(duration, mChameleonTime);
            mChameleon += (mChameleonTarget - mChameleon) * (elapsed / mChameleonTime);
            mChameleonTime -= elapsed;
            if (mChameleonTime == 0.f)
                mChameleon = mChameleonTarget;
            applyAlpha(mActorFade, mSpellAlpha * mChameleon);
        }
    }

    void Animation::applyAlpha(float actorFade, float alpha)
    {
        if ((alpha == mAlpha && actorFade == mActorFade) || !mObjectRoot)
            return;
        mAlpha = alpha;
        mActorFade = actorFade;

        auto* actor = dynamic_cast<SceneUtil::PositionAttitudeTransform*>(mInsert.get());
        // The GPU scene fades one layer; spells blend as classic.
        const bool layer = alpha == 1.f && actor != nullptr && mCaptureScene != nullptr && mCaptureScene->isEnabled();
        bool gpuPathChanged = false;
        if (alpha != 1.f || (actorFade != 1.f && !layer))
        {
            if (mTransparencyUpdater == nullptr)
            {
                mTransparencyUpdater = new TransparencyUpdater(actorFade, alpha);
                mObjectRoot->addCullCallback(mTransparencyUpdater);
                gpuPathChanged = true;
            }
            else
                mTransparencyUpdater->setAlpha(actorFade, alpha);
        }
        else if (mTransparencyUpdater != nullptr)
        {
            mObjectRoot->removeCullCallback(mTransparencyUpdater);
            mTransparencyUpdater = nullptr;
            gpuPathChanged = true;
        }
        if (actor != nullptr && mCaptureScene != nullptr)
            mCaptureScene->setActorFade(*actor, layer ? actorFade : 1.f);
        if (mExtraLightSource)
            mExtraLightSource->setActorFade(actorFade);
        if (gpuPathChanged)
            refreshGpuInstances();
    }

    void Animation::setLightEffect(float effect)
    {
        if (effect == 0)
        {
            if (mGlowLight)
            {
                mInsert->removeChild(mGlowLight);
                mGlowLight = nullptr;
            }
        }
        else
        {
            // 1 pt of Light magnitude corresponds to 1 foot of radius
            float radius = effect * std::ceil(Constants::UnitsPerFoot);
            // Arbitrary multiplier used to make the obvious cut-off less obvious
            float cutoffMult = 3;

            if (!mGlowLight || (radius * cutoffMult) != mGlowLight->getRadius())
            {
                if (mGlowLight)
                {
                    mInsert->removeChild(mGlowLight);
                    mGlowLight = nullptr;
                }

                SceneUtil::Light light;
                light.setDiffuse(osg::Vec4f(0, 0, 0, 0));
                light.setSpecular(osg::Vec4f(0, 0, 0, 0));
                light.setAmbient(osg::Vec4f(1.5f, 1.5f, 1.5f, 1.f));

                bool isExterior = mPtr.isInCell() && mPtr.getCell()->getCell()->isExterior();
                SceneUtil::configureLight(light, radius, isExterior);

                mGlowLight = new SceneUtil::LightSource;
                mGlowLight->setNodeMask(Mask_Lighting);
                mInsert->addChild(mGlowLight);
                mGlowLight->setLight(light);
            }

            mGlowLight->setRadius(radius * cutoffMult);
        }
    }

    void Animation::addControllers()
    {
        mHeadController = addRotateController("bip01 head");
        mSpineController = addRotateController("bip01 spine1");
        mRootController = addRotateController("bip01");
    }

    osg::ref_ptr<RotateController> Animation::addRotateController(std::string_view bone)
    {
        auto iter = getNodeMap().find(bone);
        if (iter == getNodeMap().end())
            return nullptr;
        osg::MatrixTransform* node = iter->second;

        bool foundKeyframeCtrl = false;
        osg::Callback* cb = node->getUpdateCallback();
        while (cb)
        {
            if (dynamic_cast<NifAnimBlendController*>(cb) || dynamic_cast<BoneAnimBlendController*>(cb)
                || dynamic_cast<SceneUtil::KeyframeController*>(cb))
            {
                foundKeyframeCtrl = true;
                break;
            }
            cb = cb->getNestedCallback();
        }
        // Note: AnimBlendController also does the reset so if one is present - we should add the rotation node
        // Without KeyframeController the orientation will not be reseted each frame, so
        // RotateController shouldn't be used for such nodes.
        if (!foundKeyframeCtrl)
            return nullptr;

        osg::ref_ptr<RotateController> controller(new RotateController(mObjectRoot.get()));
        node->addUpdateCallback(controller);
        mActiveControllers.emplace_back(node, controller);
        return controller;
    }

    void Animation::setHeadPitch(float pitchRadians)
    {
        mHeadPitchRadians = pitchRadians;
    }

    void Animation::setHeadYaw(float yawRadians)
    {
        mHeadYawRadians = yawRadians;
    }

    float Animation::getHeadPitch() const
    {
        return mHeadPitchRadians;
    }

    float Animation::getHeadYaw() const
    {
        return mHeadYawRadians;
    }

    void Animation::removeFromScene()
    {
        removeFromSceneImpl();
    }

    void Animation::removeFromSceneImpl()
    {
        // Scene removal occurs before deferred destruction on the unref queue.
        // Detach here so no callback can escape from an asynchronous destructor.
        setNegativeLightTracker(nullptr);
        if (mGlowLight != nullptr)
            mInsert->removeChild(mGlowLight);

        if (mObjectRoot != nullptr)
            mInsert->removeChild(mObjectRoot);
    }

    void Animation::animationEnded(AnimState& state) const
    {
        MWBase::Environment::get().getLuaManager()->animationEnded(
            mPtr, state.mGroupname, state.getTime(), state.getCompletion(), state.mStartKey, state.mStopKey);
    }

    MWWorld::MovementDirectionFlags Animation::getSupportedMovementDirections(
        std::span<const std::string_view> prefixes) const
    {
        MWWorld::MovementDirectionFlags result = 0;
        for (const std::string_view prefix : prefixes)
        {
            auto it = std::find_if(mSupportedDirections.begin(), mSupportedDirections.end(),
                [prefix](const auto& direction) { return direction.first == prefix; });
            if (it == mSupportedDirections.end())
            {
                mSupportedDirections.emplace_back(prefix, 0);
                it = mSupportedDirections.end() - 1;
                for (const std::string_view animation : mSupportedAnimations)
                {
                    if (!animation.starts_with(prefix))
                        continue;
                    if (animation.ends_with("forward"))
                        it->second |= MWWorld::MovementDirectionFlag_Forward;
                    else if (animation.ends_with("back"))
                        it->second |= MWWorld::MovementDirectionFlag_Back;
                    else if (animation.ends_with("left"))
                        it->second |= MWWorld::MovementDirectionFlag_Left;
                    else if (animation.ends_with("right"))
                        it->second |= MWWorld::MovementDirectionFlag_Right;
                }
            }
            result |= it->second;
        }
        return result;
    }

    // ------------------------------------------------------

    float Animation::AnimationTime::getValue(osg::NodeVisitor*)
    {
        if (mTimePtr)
            return *mTimePtr;
        return 0.f;
    }

    float EffectAnimationTime::getValue(osg::NodeVisitor*)
    {
        return mTime;
    }

    void EffectAnimationTime::addTime(float duration)
    {
        mTime += duration;
    }

    void EffectAnimationTime::resetTime(float time)
    {
        mTime = time;
    }

    float EffectAnimationTime::getTime() const
    {
        return mTime;
    }

    // --------------------------------------------------------------------------------

    ObjectAnimation::ObjectAnimation(const MWWorld::Ptr& ptr, const std::string& model,
        Resource::ResourceSystem* resourceSystem, bool animated, bool allowLight, bool& refreshPending)
        : Animation(ptr, osg::ref_ptr<osg::Group>(ptr.getRefData().getBaseNode()), resourceSystem)
        , mObjectRefreshPending(refreshPending)
    {
        if (!model.empty())
        {
            setObjectRoot(model, false, false, false);
            if (animated)
                addAnimSource(model, model);

            if (!ptr.getClass().getEnchantment(ptr).empty())
                mGlowUpdater = SceneUtil::addEnchantedGlow(
                    mObjectRoot, mResourceSystem, ptr.getClass().getEnchantmentColor(ptr));
        }
        if (ptr.getType() == ESM::Light::sRecordId && allowLight)
            addExtraLight(getOrCreateObjectRoot(), SceneUtil::LightCommon(*ptr.get<ESM::Light>()->mBase));
        if (ptr.getType() == ESM4::Light::sRecordId && allowLight)
            addExtraLight(getOrCreateObjectRoot(), SceneUtil::LightCommon(*ptr.get<ESM4::Light>()->mBase));
        updateLightFixture();

        if (!allowLight && mObjectRoot)
        {
            RemoveParticlesVisitor visitor;
            mObjectRoot->accept(visitor);
            visitor.remove();
        }

        // Only views that draw particles walk particle-only branches.
        if (mObjectRoot)
            SceneUtil::maskParticleBranches(*mObjectRoot, Mask_ParticleSystem);

        if (Settings::game().mDayNightSwitches && SceneUtil::hasUserDescription(mObjectRoot, Constants::NightDayLabel))
        {
            AddSwitchCallbacksVisitor visitor(*this);
            mObjectRoot->accept(visitor);
        }

        if (Settings::game().mGraphicHerbalism && ptr.getRefData().getCustomData() != nullptr
            && ObjectAnimation::canBeHarvested())
        {
            harvest(ptr);
        }
    }

    void ObjectAnimation::updateLightFixture()
    {
        if (mExtraLightSource == nullptr || Diagnostics::runtime().mRendererEntry == "opengl")
            return;
        const bool resident = mGpuChunk != nullptr;
        dropGpuInstances();
        mFixture = {};
        mReach.clear();
        if (Settings::effectiveShading().mLightFixtureShadows)
        {
            mFixture = SceneUtil::findFixtureCone(*mObjectRoot, *mExtraLightSource);
            mReach = SceneUtil::findFixtureReach(*mObjectRoot, *mExtraLightSource);
        }
        mExtraLightSource->setFixture(osg::Vec4f(mFixture.mAxis, mFixture.mCosine), {});
        placeFixture();
        if (resident)
            refreshGpuInstances();
    }

    void ObjectAnimation::harvest(const MWWorld::Ptr& ptr)
    {
        const MWWorld::ContainerStore& store = ptr.getClass().getContainerStore(ptr);
        if (!store.hasVisibleItems())
        {
            HarvestVisitor visitor;
            mObjectRoot->accept(visitor);
            refreshGpuInstances();
        }
    }

    namespace
    {
        bool collectHideable(
            osg::Node& node, const std::unordered_set<const osg::Drawable*>& claimed, std::vector<osg::Node*>& toHide)
        {
            if (dynamic_cast<osgParticle::ParticleProcessor*>(&node) != nullptr
                || dynamic_cast<osgParticle::ParticleSystemUpdater*>(&node) != nullptr)
                return false;
            // Lights register during the update traversal.
            if (dynamic_cast<SceneUtil::LightSource*>(&node) != nullptr)
                return true;
            if (osg::Drawable* drawable = node.asDrawable())
                return claimed.contains(drawable);
            osg::Group* group = node.asGroup();
            if (group == nullptr)
                return false;
            const osg::Switch* sw = node.asSwitch();
            std::vector<osg::Node*> hideable;
            bool all = true;
            for (unsigned int i = 0; i < group->getNumChildren(); ++i)
            {
                if (sw != nullptr && !sw->getValue(i))
                    continue;
                if (collectHideable(*group->getChild(i), claimed, toHide))
                    hideable.push_back(group->getChild(i));
                else
                    all = false;
            }
            if (all)
                return true;
            toHide.insert(toHide.end(), hideable.begin(), hideable.end());
            return false;
        }

        class CollectDrawables : public osg::NodeVisitor
        {
        public:
            CollectDrawables()
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
            {
            }
            void apply(osg::Drawable& drawable) override { mDrawables.insert(&drawable); }
            std::unordered_set<const osg::Drawable*> mDrawables;
        };

        bool isTrackedSwitch(const osg::Node& node)
        {
            return node.asSwitch() != nullptr && node.getName() == Constants::NightDayLabel;
        }

    }

    namespace
    {
        // Bounds visitors still reach the hidden parts.
        constexpr osg::Node::NodeMask sParticlePark = Mask_ParticleSystem | Mask_GpuProxy;

        // True when every part below is hidden or particles.
        bool onlyMaskedParts(const osg::Node& node, bool& particles)
        {
            const osg::Node::NodeMask mask = node.getNodeMask();
            if (mask == Mask_ParticleSystem)
            {
                particles = true;
                return true;
            }
            if (mask == 0 || mask == Mask_GpuProxy || mask == Mask_UpdateVisitor)
                return true;
            const osg::Group* group = node.asGroup();
            if (mask != ~0u || group == nullptr)
                return false;
            for (unsigned int i = 0; i < group->getNumChildren(); ++i)
                if (!onlyMaskedParts(*group->getChild(i), particles))
                    return false;
            return true;
        }
    }

    // Light and day/night updaters leave geometry alone.
    bool hasGeometryUpdaters(const osg::Node& node)
    {
        if (dynamic_cast<const SceneUtil::LightSource*>(&node) != nullptr)
            return false;
        // Particle-only branches stay in the scene graph.
        if (node.getNodeMask() == Mask_ParticleSystem)
            return false;
        if (node.getUpdateCallback() != nullptr && !isTrackedSwitch(node))
            return true;
        if (node.getStateSet() != nullptr && node.getStateSet()->requiresUpdateTraversal())
            return true;
        const osg::Group* group = node.asGroup();
        // Rig geometry forces the update traversal.
        if (group == nullptr)
            return node.getNumChildrenRequiringUpdateTraversal() != 0;
        if (node.getNumChildrenRequiringUpdateTraversal() == 0)
            return false;
        for (unsigned int i = 0; i < group->getNumChildren(); ++i)
            if (hasGeometryUpdaters(*group->getChild(i)))
                return true;
        return false;
    }

    ObjectAnimation::~ObjectAnimation()
    {
        dropGpuInstances();
        if (mCasterScene != nullptr)
            mCasterScene->setDynamicCaster(*mInsert, false);
    }

    void ObjectAnimation::removeFromScene()
    {
        // The root must still be parented.
        dropGpuInstances();
        Animation::removeFromScene();
        updateWorldCaster();
    }

    void ObjectAnimation::buildGpuInstances()
    {
        if (mGpuChunk != nullptr || mCaptureScene == nullptr || !mCaptureScene->isEnabled() || mObjectRoot == nullptr
            || !mGpuRetry || !mStates.empty())
            return;
        mGpuRetry = false;
        if (mGlowUpdater != nullptr)
            return;
        for (unsigned int i = 0; i < mObjectRoot->getNumChildren(); ++i)
            if (hasGeometryUpdaters(*mObjectRoot->getChild(i)))
                return;
        const auto* transform = dynamic_cast<const SceneUtil::PositionAttitudeTransform*>(mInsert.get());
        if (transform == nullptr)
            return;
        const osg::Vec3f scale = transform->getScale();
        if (std::abs(scale.x() - scale.y()) > 1e-4f || std::abs(scale.x() - scale.z()) > 1e-4f)
            return;
        const std::unique_ptr<const GpuTemplate> tmpl
            = mCaptureScene->extract(*mObjectRoot, ~Mask_UpdateVisitor, false);
        if (tmpl == nullptr)
        {
            parkParticles();
            return;
        }
        std::vector<osg::Node*> toHide;
        if (collectHideable(*mObjectRoot, tmpl->mClaimed, toHide))
            toHide.assign(1, mObjectRoot.get());
        CollectDrawables collector;
        for (osg::Node* node : toHide)
            node->accept(collector);
        auto hidden = std::make_unique<GpuTemplate>();
        auto reach = std::make_unique<GpuTemplate>();
        for (const GpuGeometry& geometry : tmpl->mGeometries)
            if (collector.mDrawables.contains(geometry.mDrawable))
            {
                const bool reaches = std::find(mReach.begin(), mReach.end(), geometry.mDrawable) != mReach.end();
                (reaches ? reach : hidden)->mGeometries.push_back(geometry);
            }
        // A light's housing never shades it.
        const bool fixture = mExtraLightSource != nullptr && !hidden->mGeometries.empty();
        if (hidden->mGeometries.empty())
            std::swap(hidden, reach);
        if (hidden->mGeometries.empty())
            return;
        osg::Matrix base;
        transform->computeLocalToWorldMatrix(base, nullptr);
        osg::BoundingSphere bound = mObjectRoot->getBound();
        bound.set(bound.center() * base, bound.radius() * scale.x());
        const auto makeChunk = [&](const GpuTemplate& parts, bool housing) -> osg::ref_ptr<osg::Node> {
            if (parts.mGeometries.empty())
                return nullptr;
            std::vector<GpuScene::Instance> instances;
            mCaptureScene->appendInstances(
                parts, base, scale.x(), osg::LOD::MinMaxPair(0.f, std::numeric_limits<float>::max()), true, instances);
            for (GpuScene::Instance& instance : instances)
                instance.mBorn = mGpuBorn;
            return mCaptureScene->createChunk(
                std::move(instances), bound, true, GpuProducer::Animation, mInsert->getNodeMask(), housing);
        };
        mGpuChunk = makeChunk(*hidden, fixture);
        if (mGpuChunk == nullptr)
            return;
        mGpuReach = makeChunk(*reach, false);
        if (mGpuReach == nullptr && !reach->mGeometries.empty())
        {
            mGpuChunk = nullptr;
            return;
        }
        mGpuHidden = std::move(hidden);
        mGpuReachHidden = std::move(reach);
        mCaptureScene->addResident(*mGpuChunk);
        if (mGpuReach != nullptr)
            mCaptureScene->addResident(*mGpuReach);
        if (toHide.size() == 1 && toHide.front() == mObjectRoot.get() && mInsert->getNumChildren() == 1)
            toHide.push_back(mInsert);
        for (osg::Node* node : toHide)
        {
            mHiddenNodes.emplace_back(node, node->getNodeMask());
            node->setNodeMask(Mask_GpuProxy);
        }
        if (toHide.back() == mInsert.get())
            parkInsert(Mask_GpuProxy);
        else
            parkParticles();
        mGpuRetry = true;
    }

    void ObjectAnimation::registerGpuInstances()
    {
        if (mCaptureScene != nullptr && mObjectRoot != nullptr)
            mCaptureScene->capture(*mObjectRoot, GpuProducer::Animation, ~Mask_GpuProxy, mCaptureRoot);
        updateWorldCaster();
    }

    // Animated world objects lack a resident chunk.
    void ObjectAnimation::updateWorldCaster()
    {
        // A light's housing never shades it.
        const bool caster = mCaptureScene != nullptr && mCaptureRoot == 0 && mGpuChunk == nullptr
            && mObjectRoot != nullptr && mObjectRoot->getNumParents() != 0 && mExtraLightSource == nullptr
            && (mInsert->getNodeMask() & (Mask_Static | Mask_Object)) != 0;
        GpuScene* const scene = caster ? mCaptureScene : nullptr;
        if (scene == mCasterScene)
            return;
        if (mCasterScene != nullptr)
            mCasterScene->setDynamicCaster(*mInsert, false);
        mCasterScene = scene;
        if (mCasterScene != nullptr)
            mCasterScene->setDynamicCaster(*mInsert, true);
    }

    // Proxy group is the first cell child, particles second.
    void ObjectAnimation::parkInsert(osg::Node::NodeMask mask)
    {
        if (mInsert->getNumParents() != 1)
            return;
        osg::Group* parent = mInsert->getParent(0);
        osg::Group* proxy = parent->getChild(0)->asGroup();
        if (proxy == nullptr || proxy->getNodeMask() != Mask_GpuProxy)
            return;
        if (mask == sParticlePark)
        {
            osg::Node* second = parent->getNumChildren() > 1 ? parent->getChild(1) : nullptr;
            proxy = second != nullptr && second->getNodeMask() == mask ? second->asGroup() : nullptr;
            if (proxy == nullptr)
            {
                proxy = new osg::Group;
                proxy->setNodeMask(mask);
                parent->insertChild(1, proxy);
            }
        }
        proxy->addChild(mInsert);
        parent->removeChild(mInsert);
        mParked = proxy;
    }

    // Views that skip particles skip the whole object.
    void ObjectAnimation::parkParticles()
    {
        bool particles = false;
        if (mInsert->getNumChildren() != 1 || mInsert->getChild(0) != mObjectRoot.get()
            || !onlyMaskedParts(*mObjectRoot, particles) || !particles)
            return;
        // Particle views draw registered objects without traversal.
        parkInsert(Mask_GpuProxy);
        if (mParked != nullptr && mCaptureScene->addParkedParticles(*mInsert))
        {
            mParkedScene = mCaptureScene;
            return;
        }
        unparkInsert();
        parkInsert(sParticlePark);
    }

    // Skipped while the root is detached.
    void ObjectAnimation::unparkInsert()
    {
        // A scene switch clears the capture scene first.
        if (mParkedScene != nullptr)
            mParkedScene->removeParkedParticles(*mInsert);
        mParkedScene = nullptr;
        if (mParked == nullptr)
            return;
        if (mObjectRoot->getNumParents() != 0 && mInsert->getNumParents() == 1 && mInsert->getParent(0) == mParked
            && mParked->getNumParents() == 1)
        {
            mParked->getParent(0)->addChild(mInsert);
            mParked->removeChild(mInsert);
        }
        mParked = nullptr;
    }

    void ObjectAnimation::dropGpuInstances()
    {
        if (mGpuChunk == nullptr)
        {
            unparkInsert();
            return;
        }
        mCaptureScene->removeResident(*mGpuChunk);
        if (mGpuReach != nullptr)
            mCaptureScene->removeResident(*mGpuReach);
        mGpuChunk = nullptr;
        mGpuHidden = nullptr;
        mGpuReach = nullptr;
        mGpuReachHidden = nullptr;
        for (const auto& [node, mask] : mHiddenNodes)
            node->setNodeMask(mask);
        mHiddenNodes.clear();
        unparkInsert();
    }

    osg::Vec3f ObjectAnimation::runAnimation(float duration)
    {
        const osg::Vec3f movement = Animation::runAnimation(duration);
        if (!mStates.empty())
        {
            const bool resident = mGpuChunk != nullptr;
            dropGpuInstances();
            if (resident)
                registerGpuInstances();
        }
        else
        {
            buildGpuInstances();
            updateWorldCaster();
        }
        return movement;
    }

    /// Turns and scales the object's cone.
    void ObjectAnimation::placeFixture()
    {
        if (mFixture.mCosine > 1.f)
            return;
        const auto* transform = static_cast<const SceneUtil::PositionAttitudeTransform*>(mInsert.get());
        mExtraLightSource->setFixture(osg::Vec4f(transform->getAttitude() * mFixture.mAxis, mFixture.mCosine),
            osg::Vec2f(mFixture.mInner, mFixture.mRange) * transform->getScale().x());
    }

    void ObjectAnimation::updateGpuTransform()
    {
        placeFixture();
        // Registered paths hold matrices from registration.
        if (mParkedScene != nullptr)
        {
            unparkInsert();
            parkParticles();
        }
        if (mGpuChunk == nullptr)
            return;
        const auto* transform = static_cast<const SceneUtil::PositionAttitudeTransform*>(mInsert.get());
        const osg::Vec3f scale = transform->getScale();
        if (std::abs(scale.x() - scale.y()) <= 1e-4f && std::abs(scale.x() - scale.z()) <= 1e-4f)
        {
            osg::Matrix base;
            transform->computeLocalToWorldMatrix(base, nullptr);
            osg::BoundingSphere bound = mObjectRoot->getBound();
            bound.set(bound.center() * base, bound.radius() * scale.x());
            const auto update = [&](osg::Node* chunk, const GpuTemplate* parts) {
                if (chunk == nullptr)
                    return true;
                std::vector<GpuScene::Instance> instances;
                mCaptureScene->appendInstances(*parts, base, scale.x(),
                    osg::LOD::MinMaxPair(0.f, std::numeric_limits<float>::max()), true, instances);
                for (GpuScene::Instance& instance : instances)
                    instance.mBorn = mGpuBorn;
                return mCaptureScene->updateChunk(*chunk, instances, bound);
            };
            if (update(mGpuChunk, mGpuHidden.get()) && update(mGpuReach, mGpuReachHidden.get()))
                return;
        }
        dropGpuInstances();
        mGpuRetry = true;
        registerGpuInstances();
    }

    bool ObjectAnimation::setGpuBirth(float clock)
    {
        mGpuBorn = clock;
        if (mGpuChunk == nullptr)
            return false;
        updateGpuTransform();
        return mGpuChunk != nullptr;
    }

    // Update callbacks must not reparent nodes.
    void ObjectAnimation::flushGpuRefresh()
    {
        if (!mGpuRefreshPending)
            return;
        mGpuRefreshPending = false;
        refreshGpuInstances();
    }

    void ObjectAnimation::refreshGpuInstances()
    {
        dropGpuInstances();
        mGpuRetry = true;
        buildGpuInstances();
        registerGpuInstances();
    }

    bool ObjectAnimation::canBeHarvested() const
    {
        if (mPtr.getType() != ESM::Container::sRecordId)
            return false;

        const MWWorld::LiveCellRef<ESM::Container>* ref = mPtr.get<ESM::Container>();
        if (!(ref->mBase->mFlags & ESM::Container::Organic))
            return false;

        return SceneUtil::hasUserDescription(mObjectRoot, Constants::HerbalismLabel);
    }

    // ------------------------------

    PartHolder::PartHolder(osg::ref_ptr<osg::Node> node, VFS::Path::NormalizedView model)
        : mNode(std::move(node))
        , mModel(model)
    {
    }

    PartHolder::~PartHolder()
    {
        if (mNode.get() && !mNode->getNumParents())
            Log(Debug::Verbose) << "Part \"" << mNode->getName() << "\" has no parents";

        if (mNode.get() && mNode->getNumParents())
        {
            if (mNode->getNumParents() > 1)
                Log(Debug::Verbose) << "Part \"" << mNode->getName() << "\" has multiple (" << mNode->getNumParents()
                                    << ") parents";
            mNode->getParent(0)->removeChild(mNode);
        }
    }

    float Animation::AnimState::getCompletion() const
    {
        if (mStopTime > mStartTime)
            return (getTime() - mStartTime) / (mStopTime - mStartTime);
        else
            return mPlaying ? 0.0f : 1.0f;
    }
}
