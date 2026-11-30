#include "visitor.hpp"

#include <osg/Drawable>
#include <osg/MatrixTransform>

#include <osgParticle/ParticleProcessor>
#include <osgParticle/ParticleSystem>
#include <osgParticle/ParticleSystemUpdater>

#include <osgAnimation/Bone>

#include <components/debug/debuglog.hpp>
#include <components/misc/strings/algorithm.hpp>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <vector>

namespace SceneUtil
{
    bool FindByNameVisitor::checkGroup(osg::Group& group)
    {
        if (Misc::StringUtils::ciEqual(group.getName(), mNameToFind))
        {
            mFoundNode = &group;
            return true;
        }

        return false;
    }

    void FindByClassVisitor::apply(osg::Node& node)
    {
        if (Misc::StringUtils::ciEqual(node.className(), mNameToFind))
            mFoundNodes.push_back(&node);

        traverse(node);
    }

    void FindByNameVisitor::apply(osg::Group& group)
    {
        if (!mFoundNode && !checkGroup(group))
            traverse(group);
    }

    void FindByNameVisitor::apply(osg::MatrixTransform& node)
    {
        if (!mFoundNode && !checkGroup(node))
            traverse(node);
    }

    void FindByNameVisitor::apply(osg::Geometry&) {}

    void NodeMapVisitorBoneOnly::apply(osg::MatrixTransform& trans)
    {
        // Choose first found bone in file
        if (dynamic_cast<osgAnimation::Bone*>(&trans) != nullptr)
            mMap.emplace(trans.getName(), &trans);

        traverse(trans);
    }

    void NodeMapVisitor::apply(osg::MatrixTransform& trans)
    {
        // Choose first found node in file
        mMap.emplace(trans.getName(), &trans);
        traverse(trans);
    }

    void RemoveVisitor::remove()
    {
        for (RemoveVec::iterator it = mToRemove.begin(); it != mToRemove.end(); ++it)
        {
            if (!it->second->removeChild(it->first))
                Log(Debug::Error) << "error removing " << it->first->getName();
        }
    }

    void CleanObjectRootVisitor::apply(osg::Drawable& drw)
    {
        applyDrawable(drw);
    }

    void CleanObjectRootVisitor::apply(osg::Group& node)
    {
        applyNode(node);
    }

    void CleanObjectRootVisitor::apply(osg::MatrixTransform& node)
    {
        applyNode(node);
    }

    void CleanObjectRootVisitor::apply(osg::Node& node)
    {
        applyNode(node);
    }

    void CleanObjectRootVisitor::applyNode(osg::Node& node)
    {
        if (node.getStateSet())
            node.setStateSet(nullptr);

        if (node.getNodeMask() == 0x1 && node.getNumParents() == 1)
            mToRemove.emplace_back(&node, node.getParent(0));
        else
            traverse(node);
    }

    void CleanObjectRootVisitor::applyDrawable(osg::Node& node)
    {
        osg::NodePath::iterator parent = getNodePath().end() - 2;
        // We know that the parent is a Group because only Groups can have children.
        osg::Group* parentGroup = static_cast<osg::Group*>(*parent);

        // Try to prune nodes that would be empty after the removal
        if (parent != getNodePath().begin())
        {
            // This could be extended to remove the parent's parent, and so on if they are empty as well.
            // But for NIF files, there won't be a benefit since only TriShapes can be set to STATIC dataVariance.
            osg::Group* parentParent = static_cast<osg::Group*>(*(parent - 1));
            if (parentGroup->getNumChildren() == 1 && parentGroup->getDataVariance() == osg::Object::STATIC)
            {
                mToRemove.emplace_back(parentGroup, parentParent);
                return;
            }
        }

        mToRemove.emplace_back(&node, parentGroup);
    }

    void RemoveTriBipVisitor::apply(osg::Drawable& drw)
    {
        applyImpl(drw);
    }

    void RemoveTriBipVisitor::apply(osg::Group& node)
    {
        traverse(node);
    }

    void RemoveTriBipVisitor::apply(osg::MatrixTransform& node)
    {
        traverse(node);
    }

    void RemoveTriBipVisitor::applyImpl(osg::Node& node)
    {
        if (Misc::StringUtils::ciStartsWith(node.getName(), "tri bip"))
        {
            osg::Group* parent = static_cast<osg::Group*>(*(getNodePath().end() - 2));
            // Not safe to remove in apply(), since the visitor is still iterating the child list
            mToRemove.emplace_back(&node, parent);
        }
    }

    namespace
    {
        // Parents in order, as osg::Node::ascend visits them.
        bool ascendTo(osg::Node& node, const osg::Node* top, osg::NodePath& path)
        {
            path.push_back(&node);
            if (&node == top || (top == nullptr && node.getNumParents() == 0))
                return true;
            for (unsigned int i = 0; i < node.getNumParents(); ++i)
                if (ascendTo(*node.getParent(i), top, path))
                    return true;
            path.pop_back();
            return false;
        }

        enum class Content
        {
            Empty,
            Particles,
            Other,
        };

        bool isParticleNode(const osg::Node& node)
        {
            return dynamic_cast<const osgParticle::ParticleSystem*>(&node) != nullptr
                || dynamic_cast<const osgParticle::ParticleProcessor*>(&node) != nullptr
                || dynamic_cast<const osgParticle::ParticleSystemUpdater*>(&node) != nullptr;
        }

        // A mixed group masks its particle-only children.
        Content maskBranch(osg::Node& node, osg::Node::NodeMask mask, bool root)
        {
            if (isParticleNode(node))
                return Content::Particles;
            osg::Group* const group = node.asGroup();
            if (group == nullptr || (!root && node.getNodeMask() != ~0u))
                return Content::Other;
            std::vector<osg::Node*> particles;
            bool other = root;
            for (unsigned int i = 0; i < group->getNumChildren(); ++i)
            {
                osg::Node& child = *group->getChild(i);
                const Content content = maskBranch(child, mask, false);
                if (content == Content::Particles)
                    particles.push_back(&child);
                other = other || content == Content::Other;
            }
            if (!other)
                return particles.empty() ? Content::Empty : Content::Particles;
            for (osg::Node* child : particles)
                if (child->getNodeMask() == ~0u)
                    child->setNodeMask(mask);
            return Content::Other;
        }
    }

    bool findParentalPath(osg::Node& node, const osg::Node* top, osg::NodePath& path)
    {
        path.clear();
        if (!ascendTo(node, top, path))
            return false;
        std::reverse(path.begin(), path.end());
        return true;
    }

    void maskParticleBranches(osg::Group& root, osg::Node::NodeMask mask)
    {
        maskBranch(root, mask, true);
    }

    void markAttachedPart(osg::Node& part, const osg::Node& top, osg::Node::NodeMask mask)
    {
        // Effects carry their own masks.
        if (part.getNodeMask() != ~0u || maskBranch(part, mask, false) != Content::Other)
            return;
        unmaskParticlePath(part, top, mask);
    }

    void unmaskParticlePath(osg::Node& node, const osg::Node& top, osg::Node::NodeMask mask)
    {
        for (osg::Node* parent = &node; parent != &top && parent->getNumParents() != 0;)
        {
            parent = parent->getParent(0);
            if (parent->getNodeMask() == mask)
                parent->setNodeMask(~0u);
        }
    }
}
