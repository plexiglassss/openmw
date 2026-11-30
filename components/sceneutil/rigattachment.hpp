#ifndef OPENMW_COMPONENTS_SCENEUTIL_RIGATTACHMENT_H
#define OPENMW_COMPONENTS_SCENEUTIL_RIGATTACHMENT_H

#include <osg/Drawable>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/NodeVisitor>
#include <osg/StateSet>

#include <components/misc/strings/algorithm.hpp>

#include <map>
#include <string_view>
#include <vector>

namespace SceneUtil
{
    // A recipe contains source nodes only. Every use still clones them into a fresh
    // actor; no live skeleton, controller, animation time or equipment state is shared.
    struct RigAttachmentPlan
    {
        osg::ref_ptr<const osg::Node> mTemplate;
        std::vector<osg::ref_ptr<const osg::Node>> mNodes;
        // State on ancestors discarded by named-subtree extraction, in root order.
        std::vector<std::vector<osg::ref_ptr<const osg::StateSet>>> mAncestorStates;
    };

    template <class IsRig>
    RigAttachmentPlan planRigAttachment(const osg::Node& source, std::string_view filter, IsRig isRig)
    {
        class Visitor : public osg::NodeVisitor
        {
            std::string_view mFilter;
            IsRig mIsRig;

            bool matches(std::string_view name) const
            {
                return Misc::StringUtils::ciStartsWith(name, mFilter)
                    || (Misc::StringUtils::ciStartsWith(name, "tri ")
                        && Misc::StringUtils::ciStartsWith(name.substr(4), mFilter));
            }

        public:
            std::map<osg::ref_ptr<const osg::Node>, std::vector<osg::ref_ptr<const osg::StateSet>>> mNodes;
            Visitor(std::string_view filter, IsRig predicate)
                : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN), mFilter(filter), mIsRig(predicate)
            {
            }
            void apply(osg::MatrixTransform& node) override { traverse(node); }
            void apply(osg::Node& node) override { traverse(node); }
            void apply(osg::Group& node) override { traverse(node); }
            void apply(osg::Drawable& drawable) override
            {
                if (!matches(drawable.getName()) || !mIsRig(drawable))
                    return;
                const osg::Node* node = &drawable;
                for (auto it = getNodePath().rbegin() + 1; it != getNodePath().rend(); ++it)
                {
                    if (!matches((*it)->getName()))
                        break;
                    node = *it;
                }
                std::vector<osg::ref_ptr<const osg::StateSet>> states;
                for (const osg::Node* ancestor : getNodePath())
                {
                    if (ancestor == node)
                        break;
                    if (ancestor->getStateSet() != nullptr)
                        states.emplace_back(ancestor->getStateSet());
                }
                mNodes.try_emplace(node, std::move(states));
            }
        };

        Visitor visitor(filter, isRig);
        const_cast<osg::Node&>(source).accept(visitor);
        RigAttachmentPlan result;
        result.mTemplate = &source;
        for (auto& [node, states] : visitor.mNodes)
        {
            result.mNodes.push_back(node);
            result.mAncestorStates.push_back(std::move(states));
        }
        return result;
    }
}
#endif
