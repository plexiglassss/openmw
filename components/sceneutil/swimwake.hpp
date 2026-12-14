#ifndef OPENMW_COMPONENTS_SCENEUTIL_SWIMWAKE_HPP
#define OPENMW_COMPONENTS_SCENEUTIL_SWIMWAKE_HPP
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <osg/Vec2f>

namespace SceneUtil
{
    struct SwimWake
    {
        osg::Vec2f mLeft;
        osg::Vec2f mRight;
    };

    // Keep paired wake commands indivisible and lower priority than ordinary
    // actor ripples. An odd number of free slots can never split a pair.
    class SwimWakeQueue
    {
        std::array<SwimWake, 16> mWakes;
        std::size_t mCount = 0;

    public:
        bool push(const SwimWake& wake)
        {
            if (mCount >= mWakes.size())
                return false;
            mWakes[mCount++] = wake;
            return true;
        }

        void clear() { mCount = 0; }

        template <class EmitPair>
        void drain(std::size_t availablePositions, EmitPair emitPair)
        {
            for (std::size_t i = 0; i < mCount && i < availablePositions / 2; ++i)
                emitPair(mWakes[i]);
            clear();
        }
    };

    class SwimWakeTracker
    {
        osg::Vec2f mLast;
        osg::Vec2f mObserved;
        osg::Vec2f mHeading;
        float mCooldown = 0.f;
        float mElapsed = 0.f;
        float mStillTime = 0.f;
        bool mActive = false;
        bool mHeadingValid = false;

        static float dot(const osg::Vec2f& a, const osg::Vec2f& b)
        {
            return a.x()*b.x() + a.y()*b.y();
        }

        void startAt(const osg::Vec2f& position)
        {
            reset();
            mLast = mObserved = position;
            mActive = true;
        }

    public:
        // The renderer can move an emitter between cells without removing it.
        // Never join two unrelated positions with a wake.
        void reset()
        {
            mActive = false;
            mHeadingValid = false;
            mCooldown = mElapsed = mStillTime = 0.f;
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
            if (!mActive || dt > 0.5f)
            {
                startAt(position);
                return false;
            }

            const float step = (position - mObserved).length();
            const osg::Vec2f movement = position - mLast;
            const float distance = movement.length();
            mObserved = position;
            // Check each observed displacement even while emission is cooling down.
            if (!std::isfinite(step) || !std::isfinite(distance) || step > 300.f || distance > 300.f)
            {
                startAt(position);
                return false;
            }

            mCooldown -= dt;
            mElapsed = std::min(mElapsed + dt, 0.25f);
            if (step <= 2.f * dt)
            {
                // No delayed deposit after stopping. Reacquire heading after rest.
                mStillTime += dt;
                if (mStillTime >= 0.18f)
                {
                    mLast = position;
                    mHeadingValid = false;
                    mElapsed = 0.f;
                }
                return false;
            }
            mStillTime = 0.f;
            if (mCooldown > 0.f || distance < 9.f)
                return false;

            const osg::Vec2f travel = movement / distance;
            osg::Vec2f direction = travel;
            // Smooth modest steering changes, but never stamp across a reversal.
            // Previously deposited world-space patches retain their own heading.
            if (mHeadingValid && dot(mHeading, travel) >= 0.f)
            {
                const float blend = 1.f - std::exp(-mElapsed / 0.16f);
                const osg::Vec2f mixed = mHeading * (1.f - blend) + travel * blend;
                const float length = mixed.length();
                if (length > 0.0001f)
                {
                    const osg::Vec2f candidate = mixed / length;
                    if (dot(candidate, travel) >= 0.7071067f)
                        direction = candidate;
                }
            }
            mHeading = direction;
            mHeadingValid = true;
            const osg::Vec2f side(-direction.y(), direction.x());
            // Shorter, more frequent packets; centre behind actual travel, not
            // the smoothed heading. Keep the established pair encoding/width.
            const osg::Vec2f behind = position - travel * 30.f;
            output.mLeft = behind + side * 28.f;
            output.mRight = behind - side * 28.f;
            mLast = position;
            mElapsed = 0.f;
            mCooldown = 0.085f;
            return true;
        }
    };
}
#endif
