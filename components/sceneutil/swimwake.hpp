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
        // The renderer can move an emitter between cells without removing it.
        // Never join two unrelated positions with a wake.
        void reset()
        {
            mActive = false;
            mCooldown = 0.f;
        }

        static bool matchesWaterLevel(float actorLevel, float activeLevel)
        {
            // Match the existing surface-ripple height tolerance.
            return std::isfinite(actorLevel) && std::isfinite(activeLevel)
                && std::abs(actorLevel - activeLevel) < 20.f;
        }

        bool update(float dt, const osg::Vec2f& position, bool surfaceSwimming, SwimWake& output)
        {
            if (!std::isfinite(position.x()) || !std::isfinite(position.y())
                || !std::isfinite(dt) || dt <= 0.f)
            {
                reset();
                return false;
            }
            if (!surfaceSwimming)
            {
                reset();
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
            // Separate the two wake cores from the continuous 12-unit actor ripple.
            // The old 19/12 offsets made the three disturbances overlap.
            const osg::Vec2f behind = position - direction * 48.f;
            output.mLeft = behind + side * 28.f;
            output.mRight = behind - side * 28.f;
            mLast = position;
            mCooldown = 0.14f;
            return true;
        }
    };
}
#endif
