#ifndef OPENMW_COMPONENTS_SCENEUTIL_GLEXTENSIONS_H
#define OPENMW_COMPONENTS_SCENEUTIL_GLEXTENSIONS_H

#include <osg/GLExtensions>
#include <osg/GraphicsThread>

namespace SceneUtil
{
    bool glExtensionsReady();
    osg::GLExtensions& getGLExtensions();
    bool supportsGpuSkinning();

    /// Selects a GL table, or none without a context.
    void setGLExtensions(osg::GLExtensions* extensions);

    /// Closes a context and keeps its id from reuse.
    void closeContext(osg::GraphicsContext& context);

    class GetGLExtensionsOperation : public osg::GraphicsOperation
    {
    public:
        GetGLExtensionsOperation();

        void operator()(osg::GraphicsContext* graphicsContext) override;
    };
}

#endif
