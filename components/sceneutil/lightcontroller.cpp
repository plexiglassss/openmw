#include "lightcontroller.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <random>

#include <osg/NodeVisitor>

#include <components/sceneutil/lightmanager.hpp>

#include <components/misc/rng.hpp>

namespace
{
    constexpr float sFlickerLow = 0.5f;
    constexpr float sFlickerRange = 0.25f;
    constexpr float sFlickerMinTime = 0.18f;
    constexpr float sFlickerTimeRange = 0.32f;
}

namespace SceneUtil
{

    LightController::LightController()
        : mType(LT_Normal)
        , mPhase(0.25f + Misc::Rng::rollClosedProbability() * 0.75f)
        , mBrightness(0.675f)
        , mStartTime(0.0)
        , mLastTime(0.0)
        , mTicksToAdvance(0.f)
        , mFlickerLight(-1)
        , mFlickerStart(0.625f)
        , mFlickerDuration(sFlickerMinTime)
    {
    }

    void LightController::setType(LightController::LightType type)
    {
        mType = type;
    }

    void LightController::operator()(SceneUtil::LightSource* node, osg::NodeVisitor* nv)
    {
        double time = nv->getFrameStamp()->getSimulationTime();
        if (mStartTime == 0)
            mStartTime = time;

        // disabled early out, light state needs to be set every frame regardless of change, due to the double buffering
        // if (time == mLastTime)
        //    return;

        SceneUtil::Light* light = node->getLight(nv->getTraversalNumber());

        if (mType == LT_Normal)
        {
            light->setDiffuse(mDiffuseColor);
            light->setSpecular(mSpecularColor);
            traverse(node, nv);
            return;
        }

        if (mType == LT_Flicker || mType == LT_FlickerSlow)
        {
            const bool slow = mType == LT_FlickerSlow;
            const auto random = [this] { return Misc::Rng::rollProbability(mFlickerRandom); };
            const auto level = [&] { return sFlickerLow + random() * sFlickerRange; };
            const auto length = [&] { return (sFlickerMinTime + random() * sFlickerTimeRange) * (slow ? 2.f : 1.f); };
            if (mFlickerLight != node->getId())
            {
                mFlickerLight = node->getId();
                std::seed_seq seed{ static_cast<std::uint32_t>(mFlickerLight), std::bit_cast<std::uint32_t>(mPhase) };
                mFlickerRandom.seed(seed);
                mFlickerStart = level();
                mPhase = level();
                mFlickerDuration = length();
                mTicksToAdvance = random() * mFlickerDuration;
                mLastTime = time;
            }
            const double now = std::max(time, mLastTime);
            mTicksToAdvance += static_cast<float>(now - mLastTime);
            mLastTime = now;
            while (mTicksToAdvance >= mFlickerDuration)
            {
                mTicksToAdvance -= mFlickerDuration;
                mFlickerStart = mPhase;
                mPhase = level();
                mFlickerDuration = length();
            }
            const float position = std::clamp(mTicksToAdvance / mFlickerDuration, 0.f, 1.f);
            const float blend = position * position * (3.f - 2.f * position);
            mBrightness = mFlickerStart + (mPhase - mFlickerStart) * blend;
        }
        else
        {
            // Update pulses at the vanilla 15 FPS rate.
            constexpr float updateRate = 15.f;
            mTicksToAdvance
                = static_cast<float>(time - mStartTime - mLastTime) * updateRate * 0.25f + mTicksToAdvance * 0.75f;
            mLastTime = time - mStartTime;

            float speed = mType == LT_Pulse ? 0.1f : 0.05f;
            if (mBrightness >= mPhase)
                mBrightness -= mTicksToAdvance * speed;
            else
                mBrightness += mTicksToAdvance * speed;

            if (std::abs(mBrightness - mPhase) < speed)
                mPhase = mPhase <= 0.5f ? 1.f : 0.25f;
        }

        const float result = mBrightness * node->getActorFade();

        light->setDiffuse(mDiffuseColor * result);
        light->setSpecular(mSpecularColor * result);

        traverse(node, nv);
    }

    void LightController::setDiffuse(const osg::Vec4f& color)
    {
        mDiffuseColor = color;
    }

    void LightController::setSpecular(const osg::Vec4f& color)
    {
        mSpecularColor = color;
    }

}
