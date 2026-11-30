#ifndef OPENMW_COMPONENTS_SCENEUTIL_CLUSTEREDLIGHTING_HPP
#define OPENMW_COMPONENTS_SCENEUTIL_CLUSTEREDLIGHTING_HPP

#include <cstdint>
#include <span>

#include <osg/Vec3f>
#include <osg/Vec4f>

namespace SceneUtil
{
    struct Cluster
    {
        osg::Vec4f mMinPoint;
        osg::Vec4f mMaxPoint;
    };

    struct LightGrid
    {
        std::uint32_t mOffset;
        std::uint32_t mCount;
    };

    struct PointLight
    {
        osg::Vec4f mPosition;
        osg::Vec4f mDiffuse;
        osg::Vec4f mAmbient;
        /// Its fourth word: the radius before any multiplier.
        osg::Vec4f mSpecular;
        float mConstant;
        float mLinear;
        float mQuadratic;
        float mRadius;
    };

    /// core/lighting/bound.comp's record: a box of drawn samples.
    struct ClusterBound
    {
        osg::Vec3f mMin;
        /// Lights at the list's front that reach the box.
        std::uint32_t mCount = 0;
        osg::Vec3f mMax;
        /// One where the depth pass wrote it this frame.
        std::uint32_t mRan = 0;
    };
    static_assert(sizeof(ClusterBound) == 32);

    /// Box margin per unit of depth.
    inline constexpr float sClusterBoundMargin = 1.f / 512.f;

    /// Lists this long or shorter keep no box.
    inline constexpr std::uint32_t sClusterBoundLights = 32;

    /// The padded box around a cluster's drawn samples.
    ClusterBound boundSamples(std::span<const osg::Vec3f> samples);

    /// Moves lights reaching the box first, keeping both orders.
    void partitionLights(ClusterBound& bound, std::span<std::uint32_t> list, std::span<const PointLight> lights);

    /// How many list entries a lookup at this point walks.
    std::uint32_t lightsWalked(const ClusterBound& bound, std::uint32_t count, const osg::Vec3f& point);
}

#endif
