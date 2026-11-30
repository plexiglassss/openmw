#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_VIEWTARGETS_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_VIEWTARGETS_H

#include "../scene/scenedevice.hpp"

#include <components/vulkan/images.hpp>

#include <osg/observer_ptr>

#include <cstdint>
#include <map>
#include <vector>

namespace osg
{
    class Camera;
    class Texture;
}

namespace MWRender::Clockwork
{
    /// The images one on-demand view draws into.
    struct ViewTarget
    {
        Vulkan::ImageHandle mColour;
        Vulkan::ImageHandle mDepth;
    };

    /// View targets keyed by the texture a camera attaches.
    class ViewTargets
    {
    public:
        explicit ViewTargets(const SceneDevice& device);

        ~ViewTargets();

        ViewTargets(const ViewTargets&) = delete;

        ViewTargets& operator=(const ViewTargets&) = delete;

        /// @note The record thread calls this; creates on first use.
        /// @param depth Undefined makes a colour-only target.
        /// @param opaque The GUI reads its alpha as one.
        const ViewTarget& acquire(const osg::Texture& texture, std::uint32_t width, std::uint32_t height,
            VkFormat colour, VkFormat depth, bool opaque = false);

        /// Null without an allocated target.
        const ViewTarget* find(const osg::Texture* texture) const;

        void request(const osg::Texture& texture, const osg::Camera& camera, bool repeat);
        bool next(const osg::Texture& texture, const osg::Camera& camera) const;
        void finish(const osg::Texture& texture, const osg::Camera& camera);
        void submitted();
        void discard();
        bool pending() const;
        bool pending(const osg::Texture* texture, const osg::Camera* camera = nullptr) const;
        const ViewTarget* ready(const osg::Texture* texture) const;
        bool initialized(const osg::Texture* texture) const;

        /// Releases dead textures' targets; returns those textures.
        std::vector<const osg::Texture*> sweep();

    private:
        struct Request
        {
            osg::observer_ptr<const osg::Camera> mCamera;
            bool mDone = false;
            bool mRecorded = false;
        };

        struct Entry
        {
            osg::observer_ptr<const osg::Texture> mTexture;
            ViewTarget mTarget;
            std::vector<Request> mRequests;
            bool mInitialized = false;
            bool mRecorded = false;
        };

        /// One depth target per size and format.
        struct Depth
        {
            Vulkan::ImageHandle mHandle;
            std::uint32_t mUsers = 0;
        };

        const Vulkan::ImageHandle& takeDepth(std::uint32_t width, std::uint32_t height, VkFormat format);

        void dropDepth(const Vulkan::ImageHandle& handle);

        /// Frees the slot and the image through the ring.
        void releaseColour(const Vulkan::ImageHandle& handle);

        SceneDevice mDevice;
        std::map<const osg::Texture*, Entry> mEntries;
        std::vector<Entry*> mRecorded;
        std::size_t mPending = 0;
        std::vector<Depth> mDepths;
    };
}

#endif
