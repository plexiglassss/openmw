#ifndef OPENMW_MWRENDER_DEBUGSINK_H
#define OPENMW_MWRENDER_DEBUGSINK_H

namespace osg
{
    class Node;
}

namespace osgUtil
{
    class CullVisitor;
}

namespace MWRender
{
    /// Takes the debug subtrees the main view culls.
    class DebugSink
    {
    public:
        virtual ~DebugSink() = default;

        /// @note The main thread calls this inside the cull.
        virtual void take(osg::Node& node, osgUtil::CullVisitor& cv) = 0;
    };
}

#endif
