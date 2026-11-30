#include "viewtargets.hpp"

#include <components/vulkan/commands.hpp>
#include <components/vulkan/descriptors.hpp>
#include <components/vulkan/frame.hpp>

#include <osg/Camera>
#include <osg/Texture>

#include <algorithm>

namespace MWRender::Clockwork
{
    namespace
    {
        void releaseImage(const SceneDevice& device, const Vulkan::ImageHandle& handle)
        {
            Vulkan::Device* const owner = device.mDevice;
            const VmaAllocator allocator = device.mDevice->allocator();
            const VkImageView view = handle.mView;
            const VkImageView sample = handle.mSampleView;
            const VkImage image = handle.mImage;
            const VmaAllocation memory = handle.mMemory;
            device.mRing->retire(
                [owner, allocator, view, sample, image, memory] {
                    if (sample != view && sample != VK_NULL_HANDLE)
                        owner->commands().destroyView(sample, nullptr);
                    owner->commands().destroyView(view, nullptr);
                    owner->commands().removeImage(image);
                    vmaDestroyImage(allocator, image, memory);
                },
                device.mRing->submitted() + 1);
        }
    }

    ViewTargets::ViewTargets(const SceneDevice& device)
        : mDevice(device)
    {
    }

    ViewTargets::~ViewTargets()
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        device.waitIdle();
        for (const auto& [texture, entry] : mEntries)
        {
            const Vulkan::ImageHandle& colour = entry.mTarget.mColour;
            if (colour.mImage != VK_NULL_HANDLE)
                mDevice.mSet->release(colour.mSlot, mDevice.mRing->submitted());
            Vulkan::destroyTarget(device, colour);
        }
        for (const Depth& depth : mDepths)
            Vulkan::destroyTarget(device, depth.mHandle);
    }

    const ViewTarget& ViewTargets::acquire(const osg::Texture& texture, std::uint32_t width, std::uint32_t height,
        VkFormat colour, VkFormat depth, bool opaque)
    {
        Entry& entry = mEntries[&texture];
        const Vulkan::ImageHandle& current = entry.mTarget.mColour;
        if (current.mImage != VK_NULL_HANDLE && current.mWidth == width && current.mHeight == height
            && current.mFormat == colour && entry.mTarget.mDepth.mFormat == depth)
            return entry.mTarget;
        if (current.mImage != VK_NULL_HANDLE)
        {
            releaseColour(current);
            dropDepth(entry.mTarget.mDepth);
            entry.mTarget = {};
        }
        entry.mTexture = &texture;
        entry.mInitialized = false;
        Vulkan::TargetOptions options;
        options.mFormat = colour;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mWidth = width;
        options.mHeight = height;
        options.mOpaqueSample = opaque;
        Vulkan::ImageHandle& image = entry.mTarget.mColour;
        image = Vulkan::createTarget(*mDevice.mDevice, options, "view colour");
        // The GUI samples it through set 1.
        Vulkan::SamplerOptions sampler;
        sampler.mMipmaps = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sampler.mWrapS = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sampler.mWrapT = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        image.mSampler = mDevice.mImages->sampler(sampler);
        image.mSlot = mDevice.mSet->acquire();
        mDevice.mSet->write(image.mSlot, image.mSampleView, image.mSampler);
        entry.mTarget.mDepth = depth == VK_FORMAT_UNDEFINED ? Vulkan::ImageHandle{} : takeDepth(width, height, depth);
        return entry.mTarget;
    }

    void ViewTargets::releaseColour(const Vulkan::ImageHandle& handle)
    {
        if (handle.mImage == VK_NULL_HANDLE)
            return;
        mDevice.mSet->release(handle.mSlot, mDevice.mRing->submitted() + 1);
        releaseImage(mDevice, handle);
    }

    const ViewTarget* ViewTargets::find(const osg::Texture* texture) const
    {
        const auto found = mEntries.find(texture);
        return found == mEntries.end() || found->second.mTarget.mColour.mImage == VK_NULL_HANDLE
            ? nullptr
            : &found->second.mTarget;
    }

    void ViewTargets::request(const osg::Texture& texture, const osg::Camera& camera, bool repeat)
    {
        Entry& entry = mEntries[&texture];
        entry.mTexture = &texture;
        auto& requests = entry.mRequests;
        std::erase_if(requests, [&](const Request& request) {
            if (request.mCamera.valid())
                return false;
            if (!request.mDone)
                --mPending;
            return true;
        });
        const auto found = std::find_if(
            requests.begin(), requests.end(), [&](const Request& request) { return request.mCamera.get() == &camera; });
        if (found != requests.end())
        {
            if (!repeat || !found->mDone)
                return;
            requests.erase(found);
        }
        requests.push_back({ &camera, false });
        ++mPending;
    }

    bool ViewTargets::next(const osg::Texture& texture, const osg::Camera& camera) const
    {
        const auto found = mEntries.find(&texture);
        if (found == mEntries.end())
            return false;
        const auto& requests = found->second.mRequests;
        const auto next = std::find_if(requests.begin(), requests.end(),
            [](const Request& request) { return !request.mDone && !request.mRecorded; });
        return next != requests.end() && next->mCamera.get() == &camera;
    }

    void ViewTargets::finish(const osg::Texture& texture, const osg::Camera& camera)
    {
        Entry& entry = mEntries.at(&texture);
        for (Request& request : entry.mRequests)
            if (request.mCamera.get() == &camera && !request.mDone && !request.mRecorded)
            {
                request.mRecorded = true;
                if (!entry.mRecorded)
                {
                    entry.mRecorded = true;
                    mRecorded.push_back(&entry);
                }
            }
    }

    void ViewTargets::submitted()
    {
        for (Entry* entry : mRecorded)
        {
            for (Request& request : entry->mRequests)
                if (request.mRecorded)
                {
                    request.mRecorded = false;
                    request.mDone = true;
                    --mPending;
                }
            entry->mInitialized = true;
            entry->mRecorded = false;
        }
        mRecorded.clear();
    }

    void ViewTargets::discard()
    {
        for (Entry* entry : mRecorded)
        {
            for (Request& request : entry->mRequests)
                request.mRecorded = false;
            entry->mRecorded = false;
        }
        mRecorded.clear();
    }

    bool ViewTargets::pending() const
    {
        return mPending != 0;
    }

    bool ViewTargets::pending(const osg::Texture* texture, const osg::Camera* camera) const
    {
        const auto found = mEntries.find(texture);
        return found != mEntries.end()
            && std::any_of(found->second.mRequests.begin(), found->second.mRequests.end(), [&](const Request& request) {
                   return !request.mDone && !request.mRecorded
                       && (camera == nullptr || request.mCamera.get() == camera);
               });
    }

    const ViewTarget* ViewTargets::ready(const osg::Texture* texture) const
    {
        const auto found = mEntries.find(texture);
        if (found == mEntries.end() || pending(texture))
            return nullptr;
        const Entry& entry = found->second;
        return entry.mInitialized || entry.mRecorded ? find(texture) : nullptr;
    }

    bool ViewTargets::initialized(const osg::Texture* texture) const
    {
        const auto found = mEntries.find(texture);
        return found != mEntries.end() && (found->second.mInitialized || found->second.mRecorded);
    }

    std::vector<const osg::Texture*> ViewTargets::sweep()
    {
        std::vector<const osg::Texture*> dead;
        for (auto it = mEntries.begin(); it != mEntries.end();)
        {
            if (it->second.mTexture.valid())
            {
                ++it;
                continue;
            }
            for (const Request& request : it->second.mRequests)
                if (!request.mDone)
                    --mPending;
            if (it->second.mRecorded)
                std::erase(mRecorded, &it->second);
            dead.push_back(it->first);
            releaseColour(it->second.mTarget.mColour);
            dropDepth(it->second.mTarget.mDepth);
            it = mEntries.erase(it);
        }
        return dead;
    }

    const Vulkan::ImageHandle& ViewTargets::takeDepth(std::uint32_t width, std::uint32_t height, VkFormat format)
    {
        for (Depth& depth : mDepths)
            if (depth.mHandle.mWidth == width && depth.mHandle.mHeight == height && depth.mHandle.mFormat == format)
            {
                ++depth.mUsers;
                return depth.mHandle;
            }
        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        options.mAspect = Vulkan::depthAspects(format);
        options.mWidth = width;
        options.mHeight = height;
        mDepths.push_back(Depth{ Vulkan::createTarget(*mDevice.mDevice, options, "view depth"), 1 });
        return mDepths.back().mHandle;
    }

    void ViewTargets::dropDepth(const Vulkan::ImageHandle& handle)
    {
        const auto found = std::find_if(
            mDepths.begin(), mDepths.end(), [&](const Depth& depth) { return depth.mHandle.mImage == handle.mImage; });
        if (found == mDepths.end() || --found->mUsers != 0)
            return;
        releaseImage(mDevice, found->mHandle);
        mDepths.erase(found);
    }
}
