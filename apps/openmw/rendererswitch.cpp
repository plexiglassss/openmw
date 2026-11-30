#include "rendererswitch.hpp"

#include <components/debug/debuglog.hpp>
#include <components/settings/values.hpp>

#include <utility>

namespace OMW
{
    std::optional<RendererSwitch> lowerRenderer(const RendererSwitch& current)
    {
        using Entry = Settings::RendererEntry;
        switch (current.mEntry)
        {
            case Entry::Vulkan14:
                return RendererSwitch{ Entry::Vulkan13, current.mDevice };
            case Entry::Vulkan13:
                return RendererSwitch{ Entry::Vulkan12, current.mDevice };
            case Entry::Vulkan12:
                return RendererSwitch{ Entry::OpenGL, -1 };
            case Entry::OpenGL:
                return std::nullopt;
        }
        return std::nullopt;
    }

    void RendererSwitches::request(const RendererSwitch& target)
    {
        mRecovering = false;
        mFallback.reset();
        mFailure.clear();
        mPending = target;
    }

    RendererSwitch RendererSwitches::take()
    {
        const RendererSwitch target = *mPending;
        mPending.reset();
        mKept = Settings::video().mVulkanDevice;
        return target;
    }

    void RendererSwitches::open(const RendererSwitch& target)
    {
        Settings::video().mVulkanDevice.set(target.mDevice);
    }

    void RendererSwitches::restore()
    {
        Settings::video().mVulkanDevice.set(mKept);
    }

    void RendererSwitches::leave(Settings::RendererEntry entry)
    {
        if (mRecovering)
            mPrevious.reset();
        else
            mPrevious = RendererSwitch{ entry, mKept };
    }

    std::string RendererSwitches::present(const RendererSwitch& target)
    {
        mPresented = target;
        if (mRecovering && !mFailure.empty())
            return std::exchange(mFailure, {});
        return {};
    }

    bool RendererSwitches::fail(const std::exception& error)
    {
        const std::optional<RendererSwitch> back = mRecovering ? mFallback : mPrevious;
        if (!back)
            return false;
        Log(Debug::Error) << "Renderer switch failed, returning: " << error.what();
        // A failure inside the switch leaves the target's device.
        restore();
        mPending = back;
        mFallback = lowerRenderer(*back);
        mRecovering = true;
        mPresented.reset();
        mFailure = error.what();
        return true;
    }

    bool RendererSwitches::failFrame(const std::exception& error)
    {
        // The left renderer repeats its failure until the return.
        if (mPending && !mFailure.empty())
            return true;
        return mPresented && fail(error);
    }

    bool RendererSwitches::stepDown()
    {
        if (!mFallback)
            return false;
        mPending = mFallback;
        mFallback = lowerRenderer(*mFallback);
        return true;
    }

    void RendererSwitches::recoverTo(const RendererSwitch& target)
    {
        mPending = target;
        mRecovering = true;
        mFallback.reset();
    }

    bool RendererSwitches::lose(const RendererSwitch& current)
    {
        mPresented.reset();
        if (mPending)
            return true;
        if (mRecovering)
            return stepDown();
        const RendererSwitch retry = mPrevious.value_or(current);
        mPending = retry;
        mFallback = lowerRenderer(retry);
        mRecovering = true;
        return true;
    }

    std::optional<RendererSwitch> RendererSwitches::finish()
    {
        const std::optional<RendererSwitch> done = std::exchange(mPresented, std::nullopt);
        if (!done)
            return std::nullopt;
        Settings::video().mRenderer.set(done->mEntry);
        Settings::video().mVulkanDevice.set(done->mDevice);
        mPrevious.reset();
        mRecovering = false;
        mFallback.reset();
        return done;
    }
}
