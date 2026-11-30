#include "clusteredlighting.hpp"

#include <algorithm>
#include <cmath>

namespace SceneUtil
{
    ClusterBound boundSamples(std::span<const osg::Vec3f> samples)
    {
        ClusterBound bound;
        // Without samples no point is inside.
        bound.mMin = osg::Vec3f(3e38f, 3e38f, 3e38f);
        bound.mMax = -bound.mMin;
        if (samples.empty())
            return bound;
        bound.mMin = bound.mMax = samples.front();
        for (const osg::Vec3f& sample : samples)
            for (int axis = 0; axis < 3; ++axis)
            {
                bound.mMin[axis] = std::min(bound.mMin[axis], sample[axis]);
                bound.mMax[axis] = std::max(bound.mMax[axis], sample[axis]);
            }
        const float margin = std::max(std::abs(bound.mMin.z()), std::abs(bound.mMax.z())) * sClusterBoundMargin;
        bound.mMin -= osg::Vec3f(margin, margin, margin);
        bound.mMax += osg::Vec3f(margin, margin, margin);
        return bound;
    }

    void partitionLights(ClusterBound& bound, std::span<std::uint32_t> list, std::span<const PointLight> lights)
    {
        bound.mCount = 0;
        bound.mRan = 1;
        if (list.size() <= sClusterBoundLights)
            return;
        // An empty box keeps the list as it is.
        for (int axis = 0; axis < 3; ++axis)
            if (!(bound.mMin[axis] <= bound.mMax[axis]))
                return;
        const auto reaches = [&](std::uint32_t entry) {
            const PointLight& light = lights[entry];
            float distance = 0.f;
            for (int axis = 0; axis < 3; ++axis)
            {
                const float centre = light.mPosition[axis];
                const float away = std::clamp(centre, bound.mMin[axis], bound.mMax[axis]) - centre;
                distance += away * away;
            }
            return distance <= light.mRadius * light.mRadius;
        };
        const auto last = std::stable_partition(list.begin(), list.end(), reaches);
        bound.mCount = static_cast<std::uint32_t>(last - list.begin());
    }

    std::uint32_t lightsWalked(const ClusterBound& bound, std::uint32_t count, const osg::Vec3f& point)
    {
        if (bound.mRan != 1 || count <= sClusterBoundLights)
            return count;
        for (int axis = 0; axis < 3; ++axis)
            if (!(point[axis] >= bound.mMin[axis] && point[axis] <= bound.mMax[axis]))
                return count;
        return bound.mCount;
    }
}
