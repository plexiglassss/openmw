#ifndef OPENMW_MWRENDER_DAYNIGHTCALLBACK_H
#define OPENMW_MWRENDER_DAYNIGHTCALLBACK_H

#include <osg/StateSet>
#include <osg/Switch>

#include <components/misc/constants.hpp>
#include <components/sceneutil/nodecallback.hpp>

namespace MWRender
{
    class DayNightCallback final : public SceneUtil::NodeCallback<DayNightCallback, osg::Switch*>
    {
    public:
        void operator()(osg::Switch* node, osg::NodeVisitor* nv);
    };

    // The NIF plane extractor stops at NiSwitchNode. Day/night updates may select children there without
    // changing coverage from static siblings. Check other update paths, including those under the switch.
    inline bool hasOnlyDayNightOcclusionUpdates(const osg::Node& source, unsigned int nodeBudget = 128)
    {
        bool foundSwitch = false;
        const auto inspect = [&](const auto& visit, const osg::Node& node) -> bool {
            if (!nodeBudget)
                return false;
            --nodeBudget;

            if (const auto* state = node.getStateSet(); state && state->requiresUpdateTraversal())
                return false;
            if (const auto* callback = node.getUpdateCallback())
            {
                if (!dynamic_cast<const DayNightCallback*>(callback) || callback->getNestedCallback()
                    || !dynamic_cast<const osg::Switch*>(&node) || node.getName() != Constants::NightDayLabel
                    || node.getCullCallback() || node.getEventCallback())
                    return false;
                foundSwitch = true;
            }

            if (!node.getNumChildrenRequiringUpdateTraversal())
                return true;
            const auto* group = node.asGroup();
            if (!group)
                return false;
            bool foundUpdateChild = false;
            for (unsigned int i = 0; i < group->getNumChildren(); ++i)
            {
                const osg::Node& child = *group->getChild(i);
                const auto* state = child.getStateSet();
                if (child.getUpdateCallback() || child.getNumChildrenRequiringUpdateTraversal()
                    || (state && state->requiresUpdateTraversal()))
                {
                    foundUpdateChild = true;
                    if (!visit(visit, child))
                        return false;
                }
                else
                {
                    if (!nodeBudget)
                        return false;
                    --nodeBudget;
                }
            }
            return foundUpdateChild;
        };
        return inspect(inspect, source) && foundSwitch;
    }
}

#endif
