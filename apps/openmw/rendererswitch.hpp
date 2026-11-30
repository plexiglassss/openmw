#ifndef OPENMW_APPS_OPENMW_RENDERERSWITCH_H
#define OPENMW_APPS_OPENMW_RENDERERSWITCH_H

#include <components/settings/rendererentry.hpp>

#include <exception>
#include <optional>
#include <string>

namespace OMW
{
    struct RendererSwitch
    {
        Settings::RendererEntry mEntry = Settings::RendererEntry::OpenGL;
        int mDevice = -1;
    };

    /// The next entry down: 1.4, 1.3, 1.2, OpenGL.
    std::optional<RendererSwitch> lowerRenderer(const RendererSwitch& current);

    /// Renderer switch state on the main thread, without windows.
    class RendererSwitches
    {
    public:
        void request(const RendererSwitch& target);

        bool pending() const { return mPending.has_value(); }

        /// A switched renderer runs but is not confirmed yet.
        bool presented() const { return mPresented.has_value(); }

        bool recovering() const { return mRecovering; }

        /// Starts the pending switch from the Settings device.
        RendererSwitch take();

        /// Settings name the target's device while it opens.
        void open(const RendererSwitch& target);

        /// Settings return to the device the switch started from.
        void restore();

        /// Records the renderer to return to.
        void leave(Settings::RendererEntry entry);

        /// Returns the failure to show after a recovery.
        std::string present(const RendererSwitch& target);

        /// Queues a return; false leaves the error fatal.
        bool fail(const std::exception& error);

        /// A frame failed preparation; false leaves it fatal.
        bool failFrame(const std::exception& error);

        /// Queues the next lower renderer; false when none.
        bool stepDown();

        void recoverTo(const RendererSwitch& target);

        /// The output is gone; false means quit.
        bool lose(const RendererSwitch& current);

        /// Writes the presented renderer into Settings.
        std::optional<RendererSwitch> finish();

    private:
        std::optional<RendererSwitch> mPending;
        std::optional<RendererSwitch> mPresented;
        std::optional<RendererSwitch> mPrevious;
        std::optional<RendererSwitch> mFallback;
        bool mRecovering = false;
        /// Shown once a failed switch returns.
        std::string mFailure;
        /// The Settings device when the switch started.
        int mKept = -1;
    };
}

#endif
