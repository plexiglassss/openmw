#ifndef OPENMW_COMPONENTS_SCENEUTIL_MODELVERTEXBUFFERS_HPP
#define OPENMW_COMPONENTS_SCENEUTIL_MODELVERTEXBUFFERS_HPP

#include <osg/Geometry>
#include <osg/NodeVisitor>
#include <typeinfo>

namespace SceneUtil
{
    // Optional plain-model VBO conversion adapted from ItsThatNova's FoH
    // (25f53e8382e65cde1bf5fdf69b8b4229ff6a25b9).
    // Apply only to unpublished templates. Leave specialised and explicitly
    // dynamic/callback-owned geometry alone.
    class UseVertexBuffersVisitor : public osg::NodeVisitor
    {
    public:
        UseVertexBuffersVisitor() : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN) {}
        void apply(osg::Geometry& geometry) override
        {
            if (typeid(geometry) != typeid(osg::Geometry) || geometry.getDataVariance() == osg::Object::DYNAMIC
                || geometry.getDrawCallback() || geometry.getUpdateCallback())
                return;
            geometry.setUseDisplayList(false);
            geometry.setUseVertexBufferObjects(true);
        }
    };
}

#endif
