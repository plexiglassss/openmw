#ifndef OPENMW_COMPONENTS_SCENEUTIL_PARTICLEVIEW_H
#define OPENMW_COMPONENTS_SCENEUTIL_PARTICLEVIEW_H

#include <cstdint>

#include <osg/Matrixf>
#include <osg/Vec4f>

namespace SceneUtil
{
    struct ParticleView
    {
        osg::Matrixf mModelView;
        osg::Vec4f mXAxis;
        osg::Vec4f mYAxis;
        osg::Vec4f mNormal;
        osg::Vec4f mOptions;
        std::uint32_t mDetail = 1;
        std::uint32_t mAlignment = 0;
        std::uint32_t mSort = 0;
        std::uint32_t mNearFirst = 0;
    };
    static_assert(sizeof(ParticleView) == 144);
}

#endif
