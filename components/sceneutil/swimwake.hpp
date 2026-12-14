#ifndef OPENMW_COMPONENTS_SCENEUTIL_SWIMWAKE_HPP
#define OPENMW_COMPONENTS_SCENEUTIL_SWIMWAKE_HPP
#include <cmath>
#include <osg/Vec2f>

namespace SceneUtil
{
    struct SwimWake
    {
        osg::Vec2f mLeft;
        osg::Vec2f mRight;
    };

    class SwimWakeTracker
    {
        osg::Vec2f mLast;
        float mCooldown = 0.f;
        bool mActive = false;

    public:
        bool update(float dt, const osg::Vec2f& position, bool surfaceSwimming, SwimWake& output)
        {
            if (!std::isfinite(position.x()) || !std::isfinite(position.y())
                || !std::isfinite(dt) || dt < 0.f)
            {
                mActive = false;
                mCooldown = 0.f;
                return false;
            }
            if (!surfaceSwimming)
            {
                mLast = position;
                mActive = false;
                mCooldown = 0.f;
                return false;
            }
            if (!mActive)
            {
                mLast = position;
                mActive = true;
                mCooldown = 0.f;
                return false;
            }

            mCooldown -= dt;
            const osg::Vec2f movement = position - mLast;
            const float distance = movement.length();
            if (distance > 300.f)
            {
                mLast = position;
                mCooldown = 0.f;
                return false;
            }
            if (mCooldown > 0.f || distance < 14.f)
                return false;
            const osg::Vec2f direction = movement / distance;
            const osg::Vec2f side(-direction.y(), direction.x());
            const osg::Vec2f behind = position - direction * 19.f;
            output.mLeft = behind + side * 12.f;
            output.mRight = behind - side * 12.f;
            mLast = position;
            mCooldown = 0.14f;
            return true;
        }
    };
}
#endif
