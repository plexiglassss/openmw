#include "framedriver.hpp"

#include "blockrecord.hpp"
#include "framedump.hpp"
#include "framepacing.hpp"
#include "preparation.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <numeric>
#include <optional>
#include <ranges>
#include <utility>

#include <osg/ClipPlane>
#include <osg/FrontFace>
#include <osg/GraphicsContext>
#include <osg/Image>
#include <osg/State>
#include <osgUtil/PositionalStateContainer>
#include <osgUtil/RenderStage>
#include <osgUtil/SceneView>
#include <osgViewer/Viewer>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/crasharena.hpp>
#include <components/diagnostics/inflight.hpp>
#include <components/diagnostics/scope.hpp>
#include <components/diagnostics/tracevideo.hpp>
#include <components/fallback/fallback.hpp>
#include <components/myguiplatform/myguirendermanager.hpp>
#include <components/sceneutil/depth.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/sceneutil/shadow.hpp>
#include <components/settings/classic.hpp>
#include <components/settings/shading.hpp>
#include <components/settings/values.hpp>
#include <components/settings/weather.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/commands.hpp>

#include "../../gpuscene.hpp"
#include "../../postprocessor.hpp"
#include "../../ripples.hpp"
#include "../../vismask.hpp"
#include "../device/renderer.hpp"
#include "../scene/terrainhorizon.hpp"

namespace MWRender::Clockwork
{
    namespace
    {
        /// Scopes whose work the Hi-Z choice counts.
        constexpr std::array<std::string_view, 3> sCountedScopes{ "gpu.prepass.seed.draws", "gpu.prepass.rest.draws",
            "gpu.main.opaque" };

        constexpr VkFormat sDepthFormat = VK_FORMAT_D32_SFLOAT;

        constexpr VkFormat sStencilFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;

        /// The classic RGB16F normals, padded.
        constexpr VkFormat sNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;

        /// The classic RGB8 distortion target at a quarter size.
        constexpr VkFormat sDistortionFormat = VK_FORMAT_R8G8B8A8_UNORM;
        constexpr float sDistortionRatio = 0.25f;

        /// Each frame slot owns its presentation values.
        constexpr VkDeviceSize sSliceBytes = 256;
        constexpr VkDeviceSize sPresentBytes = sSliceBytes * Vulkan::sFramesInFlight;

        /// The trace video's widths; the heights keep the aspect.
        constexpr std::uint32_t sVideoWidth = 320;
        constexpr std::uint32_t sDepthWidth = 160;

        /// GPU time between the timed passes.
        constexpr std::string_view sGapsScope = "gpu.gaps";
        /// Cull end to GPU end, the latency classic also carries.
        constexpr std::string_view sLatencyScope = "clockwork.latency";
        /// Cull end to the display taking the frame.
        constexpr std::string_view sDisplayScope = "clockwork.display";
        constexpr std::string_view sIntervalScope = "clockwork.interval";
        /// Present timing's display interval, where the device has it.
        constexpr std::string_view sScanoutScope = "clockwork.interval.display";
        /// Cull end to the first GPU pass, on calibrated clocks.
        constexpr std::string_view sGpuBeginScope = "clockwork.gpu_begin";
        /// The longest display wait before the display counts as lost.
        constexpr std::uint64_t sDisplayNanoseconds = 100'000'000;
        /// Record and GPU under this share fit again.
        constexpr double sFitShare = 0.7;
        constexpr unsigned sFitFrames = 30;
        /// Shorter intervals are a burst of held-back presents.
        constexpr double sBurstSeconds = 0.001;
        /// Covers the vblank that shows the previous frame.
        constexpr std::uint64_t sProbeNanoseconds = 2'000'000;

        void barrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkImage image, VkImageLayout from,
            VkImageLayout to, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
        {
            dispatch.barrier(commands,
                Vulkan::imageBarrier(image, { aspect, 0, 1, 0, 1 }, from, to, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
        }

        /// Frame targets have one level and layer.
        VkImageMemoryBarrier2 makeBarrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from,
            VkImageLayout to, VkPipelineStageFlags2 sourceStage, VkAccessFlags2 sourceAccess,
            VkPipelineStageFlags2 targetStage, VkAccessFlags2 targetAccess)
        {
            return Vulkan::imageBarrier(
                image, { aspect, 0, 1, 0, 1 }, from, to, sourceStage, sourceAccess, targetStage, targetAccess);
        }

        void copyBarrier(
            const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkBuffer buffer, VkAccessFlags2 access)
        {
            VkBufferMemoryBarrier2 memory{};
            memory.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            memory.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            memory.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            memory.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            memory.dstAccessMask = access;
            memory.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            memory.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            memory.buffer = buffer;
            memory.size = VK_WHOLE_SIZE;
            dispatch.barrier(commands, memory);
        }

        /// Copies the presented image into a buffer.
        void copyImage(const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkImage image, VkBuffer target,
            VkExtent2D size, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
        {
            dispatch.copyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target,
                Vulkan::bufferImageCopy(0, { aspect, 0, 0, 1 }, {}, { size.width, size.height, 1 }));
        }

        /// At most the width, keeping the aspect.
        VkExtent2D reducedSize(VkExtent2D size, std::uint32_t width)
        {
            const std::uint32_t reduced = std::min(size.width, width);
            return { reduced, std::max<std::uint32_t>(1, size.height * reduced / size.width) };
        }

        /// Makes a small transfer image unless it fits already.
        void fitTarget(const Vulkan::Device& device, Vulkan::ImageHandle& target, VkExtent2D size, VkFormat format,
            VkImageAspectFlags aspect, std::string_view name)
        {
            if (target.mWidth == size.width && target.mHeight == size.height && target.mFormat == format)
                return;
            device.waitIdle();
            Vulkan::resetTarget(device, target);
            Vulkan::TargetOptions options;
            options.mFormat = format;
            options.mUsage
                = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mAspect = aspect;
            options.mWidth = size.width;
            options.mHeight = size.height;
            target = Vulkan::createTarget(device, options, name);
        }

        /// Blits small, then reads out; depth blits nearest.
        void shrinkImage(const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkImage source, VkExtent2D size,
            const Vulkan::ImageHandle& target, VkBuffer buffer, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT)
        {
            const bool colour = aspect == VK_IMAGE_ASPECT_COLOR_BIT;
            const VkImageAspectFlags whole = colour ? aspect : Vulkan::depthAspects(target.mFormat);
            barrier(dispatch, commands, target.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                whole);
            const VkImageBlit2 region = Vulkan::imageBlit({ aspect, 0, 0, 1 },
                { static_cast<std::int32_t>(size.width), static_cast<std::int32_t>(size.height), 1 },
                { aspect, 0, 0, 1 },
                { static_cast<std::int32_t>(target.mWidth), static_cast<std::int32_t>(target.mHeight), 1 });
            dispatch.blitImage(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region, colour ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
            barrier(dispatch, commands, target.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, whole);
            copyImage(dispatch, commands, target.mImage, buffer, { target.mWidth, target.mHeight }, aspect);
        }

        /// Copies the opaque bins' colour for refraction.
        void copyOpaqueColour(const Vulkan::Commands& dispatch, VkCommandBuffer commands,
            const Vulkan::ImageHandle& colour, const Vulkan::ImageHandle& target, VkExtent2D size)
        {
            // The last frame's readers finish first.
            const std::array before{
                makeBarrier(colour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT),
                makeBarrier(target.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT),
            };
            dispatch.barrier(commands, before);

            dispatch.copyImage(commands, colour.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                Vulkan::imageCopy({ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                    { size.width, size.height, 1 }));

            const std::array after{
                makeBarrier(colour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
                makeBarrier(target.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            };
            dispatch.barrier(commands, after);
        }

        osg::Matrixd nativeProjection(const osg::Matrixd& projection, bool corrected)
        {
            if (corrected)
                return projection;
            return projection * depthCorrection(true);
        }

        /// Stencil depth where the device draws it.
        VkFormat sceneDepthFormat(const Vulkan::Device& device)
        {
            constexpr VkFormatFeatureFlags required
                = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
            VkFormatProperties properties{};
            vkGetPhysicalDeviceFormatProperties(device.physical(), sStencilFormat, &properties);
            const Vulkan::VulkanCaps& caps = device.caps();
            // Plain depth where the device lacks stencil.
            if ((caps.mStencilSampleCounts & caps.mSamples) == 0
                || (properties.optimalTilingFeatures & required) != required)
                return sDepthFormat;
            return sStencilFormat;
        }

        VkFormat sampledDepthFormat(const Vulkan::Device& device)
        {
            constexpr VkFormatFeatureFlags required
                = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
            for (const VkFormat format : { sDepthFormat, sStencilFormat })
            {
                VkFormatProperties properties{};
                vkGetPhysicalDeviceFormatProperties(device.physical(), format, &properties);
                if ((properties.optimalTilingFeatures & required) == required)
                    return format;
            }
            Vulkan::check(VK_ERROR_FORMAT_NOT_SUPPORTED, "sampled depth format");
            return VK_FORMAT_UNDEFINED;
        }

        /// A GI sun map's view looks away from the sun.
        osg::Vec3d giToSun(const ViewDesc& map)
        {
            return osg::Matrixd::transform3x3(osg::Vec3d(0., 0., 1.), osg::Matrixd::inverse(map.mView));
        }

        /// Seconds sun rays take to glide onto a new map.
        constexpr double sGiGlideSeconds = 0.75;

        const AttachmentDesc* depthAttachment(const ViewDesc& view)
        {
            const auto found = std::find_if(
                view.mAttachments.begin(), view.mAttachments.end(), [](const AttachmentDesc& attachment) {
                    return attachment.mPoint == osg::Camera::DEPTH_BUFFER
                        || attachment.mPoint == osg::Camera::PACKED_DEPTH_STENCIL_BUFFER;
                });
            if (found == view.mAttachments.end() || found->mWidth <= 0 || found->mHeight <= 0)
                return nullptr;
            return &*found;
        }

        void releaseCubes(const Vulkan::Device& device, Vulkan::ImageHandle& atlas, std::vector<VkImageView>& views)
        {
            Vulkan::destroyViews(device, views);
            views.clear();
            Vulkan::resetTarget(device, atlas);
        }

        /// Copies face depth to or from its cache layer.
        void copyCacheLayer(const Vulkan::Commands& dispatch, VkCommandBuffer commands,
            const Vulkan::ImageHandle& atlas, std::uint32_t atlasLayer, const Vulkan::ImageHandle& cache,
            std::uint32_t cacheLayer, bool load)
        {
            constexpr VkPipelineStageFlags2 tests
                = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            constexpr VkAccessFlags2 depth
                = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            constexpr VkAccessFlags2 copies = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
            const VkImageAspectFlags aspects = Vulkan::depthAspects(atlas.mFormat);
            const VkImageLayout atlasCopy
                = load ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            const VkImageLayout cacheCopy
                = load ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            std::array before{
                makeBarrier(atlas.mImage, aspects, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, atlasCopy, tests,
                    depth, VK_PIPELINE_STAGE_2_COPY_BIT, copies),
                makeBarrier(cache.mImage, aspects, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cacheCopy,
                    VK_PIPELINE_STAGE_2_COPY_BIT, copies, VK_PIPELINE_STAGE_2_COPY_BIT, copies),
            };
            before[0].subresourceRange.baseArrayLayer = atlasLayer;
            before[1].subresourceRange.baseArrayLayer = cacheLayer;
            dispatch.barrier(commands, before);

            dispatch.copyImage(commands, load ? cache.mImage : atlas.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                load ? atlas.mImage : cache.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                Vulkan::imageCopy({ VK_IMAGE_ASPECT_DEPTH_BIT, 0, load ? cacheLayer : atlasLayer, 1 },
                    { VK_IMAGE_ASPECT_DEPTH_BIT, 0, load ? atlasLayer : cacheLayer, 1 },
                    { cache.mWidth, cache.mHeight, 1 }));

            std::array after{
                makeBarrier(atlas.mImage, aspects, atlasCopy, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COPY_BIT, copies, tests, depth),
                makeBarrier(cache.mImage, aspects, cacheCopy, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COPY_BIT, copies, VK_PIPELINE_STAGE_2_COPY_BIT, copies),
            };
            after[0].subresourceRange.baseArrayLayer = atlasLayer;
            after[1].subresourceRange.baseArrayLayer = cacheLayer;
            dispatch.barrier(commands, after);
        }

        /// An undrawn cascade reads the far plane.
        void clearDepth(const Vulkan::Commands& dispatch, VkCommandBuffer commands, const Vulkan::ImageHandle& depth)
        {
            // Colour blocker maps hold depth as one float.
            const bool colour = depth.mFormat == VK_FORMAT_R32_SFLOAT;
            const VkImageAspectFlags aspects = colour ? static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_COLOR_BIT)
                                                      : Vulkan::depthAspects(depth.mFormat);
            VkImageMemoryBarrier2 before = makeBarrier(depth.mImage, aspects, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            before.subresourceRange.layerCount = depth.mLayers;
            dispatch.barrier(commands, before);
            const VkClearDepthStencilValue value{ 1.f, 0 };
            const VkClearColorValue far{ { 1.f, 0.f, 0.f, 0.f } };
            const VkImageSubresourceRange range{ aspects, 0, 1, 0, depth.mLayers };
            if (colour)
                vkCmdClearColorImage(commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far, 1, &range);
            else
                vkCmdClearDepthStencilImage(
                    commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
            VkImageMemoryBarrier2 after = makeBarrier(depth.mImage, aspects, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            after.subresourceRange.layerCount = depth.mLayers;
            dispatch.barrier(commands, after);
        }

        /// A far tile's texels, or the whole map's.
        VkRect2D farTileArea(std::uint32_t size, int tile)
        {
            if (tile == SceneUtil::FarShadowMap::sWhole)
                return { { 0, 0 }, { size, size } };
            // Tile rows count down from the top of clip space.
            constexpr std::uint32_t tiles = SceneUtil::FarShadowMap::sTiles;
            const std::uint32_t column = static_cast<std::uint32_t>(tile) % tiles;
            const std::uint32_t row = tiles - 1 - static_cast<std::uint32_t>(tile) / tiles;
            // Each texel goes to the tile holding its centre.
            const auto edge = [&](std::uint32_t index) { return (index * size + tiles / 2) / tiles; };
            return { { static_cast<std::int32_t>(edge(column)), static_cast<std::int32_t>(edge(row)) },
                { edge(column + 1) - edge(column), edge(row + 1) - edge(row) } };
        }

        /// A cascade map, or its blocker map, of this size.
        Vulkan::TargetOptions cascadeOptions(VkFormat format, std::uint32_t width, std::uint32_t height)
        {
            Vulkan::TargetOptions options;
            options.mFormat = format;
            const bool colour = format == VK_FORMAT_R32_SFLOAT;
            // The capture copies the depth out.
            options.mUsage
                = (colour ? VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            options.mAspect = colour ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
            options.mWidth = width;
            options.mHeight = height;
            return options;
        }

        /// How far extended reach carries.
        osg::Vec3f localReach(const SceneUtil::LocalShadowManager::Settings& settings)
        {
            if (!settings.mExtendedReach)
                return osg::Vec3f(1.f, 1.f, 1.f);
            const float reach = std::max(settings.mReachMultiplier, 1.f);
            const float linear = static_cast<float>(Fallback::Map::getInt("LightAttenuation_LinearMethod"));
            const float quadratic = static_cast<float>(Fallback::Map::getInt("LightAttenuation_QuadraticMethod"));
            return osg::Vec3f(reach, std::pow(reach, linear), std::pow(reach, quadratic));
        }

        /// World units behind a blocker that end the sun's shadow.
        float sunBlockerMargin()
        {
            return std::max(Settings::shadows().mIndoorShadowFloorMargin.get(), 4.f);
        }

        ShadowCasting shadowCasting()
        {
            ShadowCasting result;
            result.mOffsetFactor = Settings::shadows().mPolygonOffsetFactor;
            result.mOffsetUnits = Settings::shadows().mPolygonOffsetUnits;
            result.mFrontFaceCulling = Settings::shadows().mUseFrontFaceCulling;
            return result;
        }

        /// The plane the cull positioned, in view space.
        osg::Vec4f clipPlane(osgUtil::RenderStage& stage)
        {
            osgUtil::PositionalStateContainer* const positional = stage.getPositionalStateContainer();
            if (positional == nullptr)
                return {};
            for (const auto& [attribute, matrix] : positional->getAttrMatrixList())
            {
                const auto* const clip = dynamic_cast<const osg::ClipPlane*>(attribute.get());
                if (clip == nullptr)
                    continue;
                osg::Plane plane(clip->getClipPlane());
                if (matrix != nullptr)
                    plane.transform(*matrix);
                return osg::Vec4f(plane.asVec4());
            }
            return {};
        }

        /// Keeps the update visitor out of held cameras.
        struct SkipUpdate : osg::NodeCallback
        {
            void operator()(osg::Node*, osg::NodeVisitor*) override {}
        };

        void appendUniforms(const osg::StateSet* state, std::vector<ViewUniform>& result)
        {
            if (state == nullptr)
                return;
            for (const auto& [name, pair] : state->getUniformList())
            {
                const osg::Uniform* const uniform = pair.first->asUniform();
                if (uniform == nullptr)
                    continue;
                ViewUniform value;
                value.mName = name;
                value.mBytes = static_cast<std::uint32_t>(readUniform(*uniform, value.mValue));
                if (value.mBytes != 0)
                    result.push_back(std::move(value));
            }
        }

        void appendVector(std::string_view name, const osg::Vec4f& vector, std::vector<ViewUniform>& result)
        {
            ViewUniform value;
            value.mName = name;
            value.mBytes = 16;
            std::memcpy(value.mValue.data(), vector.ptr(), value.mBytes);
            result.push_back(std::move(value));
        }

        /// The light manager a view draws, within two levels.
        const SceneUtil::LightManager* viewLights(const osg::Group& group, int depth)
        {
            for (unsigned int child = 0; child < group.getNumChildren(); ++child)
            {
                const osg::Node* const node = group.getChild(child);
                if (const auto* const lights = dynamic_cast<const SceneUtil::LightManager*>(node))
                    return lights;
                if (depth > 0 && node->asGroup() != nullptr)
                    if (const SceneUtil::LightManager* const lights = viewLights(*node->asGroup(), depth - 1))
                        return lights;
            }
            return nullptr;
        }

        /// The textured quads a camera draws; false past those.
        bool describeBlits(osg::Camera& camera, std::vector<BlitDesc>& blits)
        {
            for (unsigned int child = 0; child < camera.getNumChildren(); ++child)
            {
                osg::Geometry* const geometry = camera.getChild(child)->asGeometry();
                osg::StateSet* const state = geometry != nullptr ? geometry->getStateSet() : nullptr;
                const auto* const coords = geometry != nullptr
                    ? dynamic_cast<const osg::Vec2Array*>(geometry->getTexCoordArray(0))
                    : nullptr;
                if (state == nullptr || coords == nullptr || coords->size() < 3)
                    return false;
                BlitDesc blit;
                blit.mSource
                    = dynamic_cast<osg::Texture2D*>(state->getTextureAttribute(0, osg::StateAttribute::TEXTURE));
                if (blit.mSource == nullptr)
                    return false;
                // The lower-left corner first, the upper-right third.
                blit.mSourceRect = osg::Vec4f((*coords)[0].x(), (*coords)[0].y(), (*coords)[2].x(), (*coords)[2].y());
                blit.mMask = dynamic_cast<osg::Texture2D*>(state->getTextureAttribute(1, osg::StateAttribute::TEXTURE));
                const auto* const maskCoords = dynamic_cast<const osg::Vec2Array*>(geometry->getTexCoordArray(1));
                if (blit.mMask != nullptr && maskCoords != nullptr && maskCoords->size() >= 3)
                    blit.mMaskRect = osg::Vec4f(
                        (*maskCoords)[0].x(), (*maskCoords)[0].y(), (*maskCoords)[2].x(), (*maskCoords)[2].y());
                else
                    blit.mMask = nullptr;
                blits.push_back(std::move(blit));
            }
            return true;
        }

        /// The root light manager's values, then the camera's own.
        std::vector<ViewUniform> viewUniforms(const osg::Camera& camera, const osg::Matrixd& view)
        {
            std::vector<ViewUniform> result;
            if (const SceneUtil::LightManager* const lights = viewLights(camera, 1))
            {
                // The classic cull writes the sun in view space.
                if (const std::shared_ptr<SceneUtil::Light>& sun = lights->getSunlight())
                {
                    appendVector("sun.position", sun->getPosition() * view, result);
                    appendVector("sun.diffuse", sun->getDiffuse(), result);
                    appendVector("sun.ambient", sun->getAmbient(), result);
                    appendVector("sun.specular", sun->getSpecular(), result);
                }
                appendUniforms(lights->getStateSet(), result);
            }
            appendUniforms(camera.getStateSet(), result);
            return result;
        }

        /// The step the classic cull prepared this frame.
        RippleStep rippleStep(const RipplesSurface& surface, unsigned int frame, double time)
        {
            RippleStep result;
            result.mTime = static_cast<float>(time);
            const osg::StateSet* const state = surface.getStep(frame);
            if (state == nullptr)
                return result;
            result.mStep = true;
            state->getUniform("offset")->get(result.mOffset);
            int count = 0;
            state->getUniform("positionCount")->get(count);
            result.mCount = static_cast<std::uint32_t>(count);
            const osg::Uniform* const positions = state->getUniform("positions");
            for (std::uint32_t index = 0; index < result.mCount; ++index)
            {
                osg::Vec3f position;
                positions->getElement(index, position);
                result.mPositions[index] = osg::Vec4f(position, 0.f);
            }
            return result;
        }

        /// The main pass's sub-scopes, when a ring times them.
        struct PassMarks
        {
            Vulkan::FrameRing* mRing = nullptr;

            void begin(std::string_view name) const
            {
                if (mRing != nullptr)
                    mRing->beginTimestamp(name);
            }

            /// Starts once the previous work completes.
            void follow(std::string_view name) const
            {
                if (mRing != nullptr)
                    mRing->continueTimestamp(name);
            }

            void end() const
            {
                if (mRing != nullptr)
                    mRing->endTimestamp();
            }
        };

        /// The composite reads what layers and scene wrote.
        void layerBarrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands)
        {
            constexpr VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            // Its vertices read the stored rectangle.
            dispatch.barrier(commands,
                Vulkan::memoryBarrier(stages,
                    VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                        | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    stages | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                        | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                        | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                        | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT));
        }

        /// Above one sample each half ends with its resolves.
        void drawSampledPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
            const Vulkan::ImageHandle& colour, const Vulkan::ImageHandle& depth, const Vulkan::ImageHandle& opaqueDepth,
            const Vulkan::ImageHandle* opaqueColour, const Vulkan::ImageHandle* normals, VkExtent2D size,
            VkClearColorValue clear, DrawPass pass, bool opaqueDepthReady, bool depthReady, const MainSamples& samples,
            bool resolveOpaqueDepth, PassMarks marks)
        {
            constexpr VkPipelineStageFlags2 all = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            constexpr VkAccessFlags2 access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            constexpr VkPipelineStageFlags2 tests
                = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            constexpr VkAccessFlags2 depthAccess
                = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            // Resolves run in the colour output stage, depth included.
            constexpr VkPipelineStageFlags2 resolve = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            constexpr VkAccessFlags2 colourAccess
                = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
            const VkImageAspectFlags depthAspect = Vulkan::depthAspects(depth.mFormat);

            // Colour-like outputs average, as a GL blit does.
            const std::array<std::pair<const Vulkan::ImageHandle*, const Vulkan::ImageHandle*>, 2> outputs{ {
                { samples.mColour, &colour },
                { normals != nullptr ? samples.mNormals : nullptr, normals },
            } };
            std::array<VkImageMemoryBarrier2, 8> open{};
            std::size_t opened = 0;
            std::array<VkRenderingAttachmentInfo, 2> colours{};
            std::uint32_t count = 0;
            for (const auto& [drawn, resolved] : outputs)
            {
                if (drawn == nullptr)
                    continue;
                for (const VkImage image : { drawn->mImage, resolved->mImage })
                    open[opened++] = makeBarrier(image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, all, VK_ACCESS_2_MEMORY_WRITE_BIT, all, access);
                VkRenderingAttachmentInfo& attachment = colours[count++];
                attachment = Vulkan::colourAttachment(
                    drawn->mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, clear);
                attachment.resolveImageView = resolved->mView;
                attachment.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }
            open[opened++] = makeBarrier(samples.mDepth->mImage, depthAspect,
                depthReady ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, all, VK_ACCESS_2_MEMORY_WRITE_BIT, all, access);
            if (resolveOpaqueDepth)
                open[opened++] = makeBarrier(opaqueDepth.mImage, depthAspect, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    opaqueDepthReady ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_NONE,
                    VK_ACCESS_2_NONE, resolve, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            if (samples.mResolveDepth)
                open[opened++] = makeBarrier(depth.mImage, depthAspect, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, all, VK_ACCESS_2_MEMORY_WRITE_BIT, all, access);
            // Refraction reads the opaque bins' colour.
            pass.mPhase = DrawPhase::AfterResolve;
            const bool resolveColour = opaqueColour != nullptr && scene != nullptr
                && scene->readsPassInput(pass, Vulkan::Bindings::sPassOpaqueColor);
            if (resolveColour)
            {
                open[opened++] = makeBarrier(opaqueColour->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_NONE,
                    resolve, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                colours[0].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
                colours[0].resolveImageView = opaqueColour->mView;
            }
            dispatch.barrier(commands, std::span<const VkImageMemoryBarrier2>(open.data(), opened));

            VkRenderingAttachmentInfo depthAttachment = Vulkan::depthAttachment(
                samples.mDepth->mView, depthReady ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR);
            // Sample zero, the one mode every device resolves.
            depthAttachment.resolveMode = resolveOpaqueDepth ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_NONE;
            depthAttachment.resolveImageView = opaqueDepth.mView;
            depthAttachment.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

            const VkRenderingInfo rendering
                = Vulkan::renderingInfo(size, colours.data(), count, &depthAttachment, depth.mFormat == sStencilFormat);

            // The last scope stores what later passes load.
            const auto finish = [&] {
                for (std::uint32_t index = 0; index < count; ++index)
                {
                    colours[index].storeOp
                        = samples.mResolveColours ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
                    colours[index].resolveMode
                        = samples.mResolveColours ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_NONE;
                }
                colours[0].resolveImageView = colour.mView;
                depthAttachment.storeOp
                    = samples.mStoreDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
                depthAttachment.resolveMode
                    = samples.mResolveDepth ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_NONE;
                depthAttachment.resolveImageView = samples.mResolveDepth ? depth.mView : VK_NULL_HANDLE;
            };
            // Without an opaque input one scope draws both halves.
            const bool split = resolveOpaqueDepth || resolveColour;
            if (!split)
                finish();
            pass.mNormalsFormat = normals != nullptr ? normals->mFormat : VK_FORMAT_UNDEFINED;
            pass.mSamples = samples.mColour->mSamples;
            pass.mPhase = DrawPhase::BeforeResolve;
            const bool layersBefore = scene != nullptr && scene->layered(pass);
            pass.mPhase = DrawPhase::AfterResolve;
            const bool layersAfter = scene != nullptr && scene->layered(pass);
            // A scope before a composite stores; the composite resolves.
            const auto beginScope = [&](bool hold) {
                const std::array<VkRenderingAttachmentInfo, 2> kept = colours;
                const VkRenderingAttachmentInfo keptDepth = depthAttachment;
                for (std::uint32_t index = 0; index < count && hold; ++index)
                {
                    colours[index].resolveMode = VK_RESOLVE_MODE_NONE;
                    colours[index].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                }
                if (hold)
                {
                    depthAttachment.resolveMode = VK_RESOLVE_MODE_NONE;
                    depthAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                }
                dispatch.beginRendering(commands, &rendering);
                Vulkan::setFlippedViewport(commands, size);
                colours = kept;
                depthAttachment = keptDepth;
            };
            // Composite stored layers before the half's later bins.
            const auto drawHalf = [&](bool layers, bool hold, std::string_view mark) {
                pass.mLayerPart = layers ? LayerPart::Before : LayerPart::Whole;
                if (scene != nullptr)
                    scene->draw(pass);
                marks.end();
                if (!layers)
                    return;
                marks.follow("gpu.main.layers");
                dispatch.endRendering(commands);
                layerBarrier(dispatch, commands);
                for (std::uint32_t index = 0; index < count; ++index)
                    colours[index].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                beginScope(hold);
                scene->composeLayers(pass);
                marks.end();
                pass.mLayerPart = LayerPart::After;
                marks.follow(mark);
                scene->draw(pass);
                marks.end();
                pass.mLayerPart = LayerPart::Whole;
            };
            beginScope(layersBefore || (!split && layersAfter));
            pass.mPhase = DrawPhase::BeforeResolve;
            pass.mOpaqueDepth = VK_NULL_HANDLE;
            pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            marks.begin("gpu.main.opaque");
            drawHalf(layersBefore, !split && layersAfter, "gpu.main.opaque");
            if (split)
            {
                marks.follow("gpu.main.split");
                dispatch.endRendering(commands);

                std::array<VkImageMemoryBarrier2, 5> resume{};
                std::size_t resumed = 0;
                for (std::uint32_t index = 0; index < count; ++index)
                    resume[resumed++] = makeBarrier(outputs[index].first->mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, colourAccess);
                resume[resumed++] = makeBarrier(samples.mDepth->mImage, depthAspect,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    tests | resolve, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, tests, depthAccess);
                if (resolveOpaqueDepth)
                    resume[resumed++]
                        = makeBarrier(opaqueDepth.mImage, depthAspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, resolve, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                if (resolveColour)
                    resume[resumed++] = makeBarrier(opaqueColour->mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, resolve,
                        VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                dispatch.barrier(commands, std::span<const VkImageMemoryBarrier2>(resume.data(), resumed));

                for (std::uint32_t index = 0; index < count; ++index)
                    colours[index].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                finish();
                beginScope(layersAfter);
                marks.end();
                pass.mOpaqueColour = resolveColour ? opaqueColour->mView : VK_NULL_HANDLE;
                if (resolveOpaqueDepth)
                {
                    pass.mOpaqueDepth = opaqueDepth.mSampleView;
                    pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                }
            }
            pass.mPhase = DrawPhase::AfterResolve;
            marks.follow("gpu.main.blend");
            drawHalf(layersAfter, false, "gpu.main.blend");
            marks.follow("gpu.main.final");
            dispatch.endRendering(commands);
            marks.end();

            if (!samples.mResolveDepth)
                return;
            // Single-sample readers wait for the resolve.
            const std::array settle{
                makeBarrier(samples.mDepth->mImage, depthAspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, tests | resolve,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, tests, depthAccess),
                makeBarrier(depth.mImage, depthAspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, resolve, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    tests, depthAccess),
            };
            dispatch.barrier(commands, settle);
        }

        /// A quarter second before the surface counts as hidden.
        constexpr std::uint64_t sAcquireNanoseconds = 250'000'000;
        /// A hidden surface is polled about once per frame.
        constexpr std::uint64_t sSuspendedNanoseconds = 16'000'000;

        /// Loading frames poll; a suspended surface waits briefly.
        std::uint64_t acquireTimeout(FrameKind kind, Vulkan::SwapchainState state)
        {
            if (kind == FrameKind::Loading)
                return 0;
            return state == Vulkan::SwapchainState::Suspended ? sSuspendedNanoseconds : sAcquireNanoseconds;
        }

        std::string stageName(const osgUtil::RenderStage& stage)
        {
            const osg::Camera* const camera = stage.getCamera();
            if (camera == nullptr)
                return "main";
            if (!camera->getName().empty())
                return camera->getName();
            // Nameless cameras go in by their order.
            switch (camera->getRenderOrder())
            {
                case osg::Camera::PRE_RENDER:
                    return "pre-render";
                case osg::Camera::POST_RENDER:
                    return "post-render";
                default:
                    return "nested";
            }
        }
    }

    void toImage(const LastFrame& last, osg::Image& image)
    {
        const bool swap = last.mFormat == VK_FORMAT_B8G8R8A8_UNORM || last.mFormat == VK_FORMAT_B8G8R8A8_SRGB;
        Diagnostics::readbackToImage(last.mBytes.data(), last.mWidth, last.mHeight, swap, image);
        image.dirty();
    }

    ShadowCascade shadowSpace(const ViewDesc& main, const ViewDesc& cascade)
    {
        // Texture space flips y with the viewport.
        const osg::Matrixd toTexture = osg::Matrixd::scale(0.5, -0.5, 1) * osg::Matrixd::translate(0.5, 0.5, 0);
        const osg::Matrixd toCascade = osg::Matrixd::inverse(main.mView) * cascade.mView;
        const osg::Matrixd region = toCascade * cascade.mProjection * depthCorrection(false);
        // Casters are cropped to the unwarped box; it picks cascades.
        const osg::Matrixd valid = cascade.mValidProjection.value_or(cascade.mProjection);
        ShadowCascade result;
        result.mValidRegion = osg::Matrixf(toCascade * valid * depthCorrection(false));
        result.mShadowSpace = osg::Matrixf(region * toTexture);
        return result;
    }

    bool fitBlockerMap(const Vulkan::Device& device, VkCommandBuffer commands, const Vulkan::ImageHandle& cascade,
        Vulkan::ImageHandle& blockers, bool used)
    {
        const bool wanted = used && cascade.mImage != VK_NULL_HANDLE;
        const VkFormat colour = blockerFormat(device.caps());
        const VkFormat format = colour != VK_FORMAT_UNDEFINED ? colour : cascade.mFormat;
        const bool fits = blockers.mImage != VK_NULL_HANDLE && blockers.mWidth == cascade.mWidth
            && blockers.mHeight == cascade.mHeight && blockers.mFormat == format;
        if (wanted && fits)
            return true;
        if (!wanted && blockers.mImage == VK_NULL_HANDLE)
            return false;
        // Once per interior change or cascade resize.
        device.waitIdle();
        Vulkan::resetTarget(device, blockers);
        if (!wanted)
            return false;
        blockers = Vulkan::createTarget(
            device, cascadeOptions(format, cascade.mWidth, cascade.mHeight), "shadow cascade blockers");
        clearDepth(device.commands(), commands, blockers);
        return true;
    }

    void peelBarrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands, const Vulkan::ImageHandle& atlas)
    {
        VkImageMemoryBarrier2 peel = makeBarrier(atlas.mImage, Vulkan::depthAspects(atlas.mFormat),
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        dispatch.barrier(commands, peel);
    }

    /// The record thread owns all but the sink.
    struct FrameDriver::Video
    {
        std::mutex mMutex;
        std::function<void(Diagnostics::TraceShot&&)> mSink;
        std::atomic<bool> mArmed{ false };
        bool mWasArmed = false;
        DumpClock mClock{ Diagnostics::sVideoRate };
        DumpClock mKeyClock{ 1 / Diagnostics::sKeySeconds };
        bool mDue = false;
        Vulkan::ImageHandle mImage;
        Vulkan::ImageHandle mDepth;
        std::array<Slot, Vulkan::sFramesInFlight> mFrames;
        std::array<Slot, Vulkan::sFramesInFlight> mDepths;
        /// The full readback in this slot is a keyframe.
        std::array<bool, Vulkan::sFramesInFlight> mKeys{};
    };

    void attachRequests(osg::Group& requests, osg::Group& root)
    {
        if (requests.getNumParents() == 1 && requests.getParent(0) == &root)
            return;
        // A second path culls every deferred camera twice.
        while (requests.getNumParents() > 0)
            requests.getParent(0)->removeChild(&requests);
        root.addChild(&requests);
    }

    ViewRequests::ViewRequests()
        : mGroup(new osg::Group)
    {
        // Only the cull descends into deferred cameras.
        mGroup->setName("ClockworkRequests");
        mGroup->setNodeMask(Mask_RenderToTexture);
        mGroup->setUpdateCallback(new SkipUpdate);
    }

    void ViewRequests::add(ViewRequest request)
    {
        if (request.mCamera == nullptr)
            return;
        const auto found = std::find_if(mWaiting.begin(), mWaiting.end(),
            [&](const ViewRequest& waiting) { return waiting.mCamera == request.mCamera; });
        if (found != mWaiting.end())
        {
            found->mDeferrals = std::max(found->mDeferrals, request.mDeferrals);
            return;
        }
        mGroup->addChild(request.mCamera);
        mWaiting.push_back(std::move(request));
    }

    void ViewRequests::restore()
    {
        for (const ViewRequest& waiting : mWaiting)
        {
            if (waiting.mCamera->getNodeMask() == 0)
                waiting.mCamera->setNodeMask(Mask_RenderToTexture);
            if (waiting.mCamera->getNumChildren() == 0)
                for (const osg::ref_ptr<osg::Node>& node : waiting.mScene)
                    waiting.mCamera->addChild(node);
        }
    }

    std::optional<unsigned int> ViewRequests::take(const osg::Camera* camera)
    {
        const auto found = std::find_if(
            mWaiting.begin(), mWaiting.end(), [&](const ViewRequest& waiting) { return waiting.mCamera == camera; });
        if (found == mWaiting.end())
            return std::nullopt;
        const unsigned int deferrals = found->mDeferrals;
        mGroup->removeChild(found->mCamera);
        mWaiting.erase(found);
        return deferrals;
    }

    ViewDesc describeView(osgUtil::RenderStage& stage, const osg::Matrixd& projection, const osg::Camera* mainCamera)
    {
        ViewDesc view;
        view.mName = stageName(stage);
        view.mProjection = projection;
        view.mCamera = stage.getCamera() != nullptr ? stage.getCamera() : mainCamera;
        if (view.mCamera != nullptr)
        {
            view.mCamera->getUserValue("clockworkPrecipitation", view.mPrecipitation);
            int cascade = -1;
            if (view.mCamera->getUserValue("clockworkShadowMap", cascade) && cascade >= 0
                && cascade < static_cast<int>(Vulkan::Bindings::sShadowCascades))
            {
                view.mShadowMap = static_cast<unsigned>(cascade);
                osg::Matrixd valid;
                if (view.mCamera->getUserValue("clockworkValidProjection", valid))
                    view.mValidProjection = valid;
                view.mCamera->getUserValue("clockworkSunBlockers", view.mSunBlockers);
            }
            int slot = -1;
            int slotPass = 0;
            view.mCamera->getUserValue("clockworkShadowPass", slotPass);
            if (view.mCamera->getUserValue("clockworkShadowSlot", slot) && slot >= 0
                && slot < static_cast<int>(Vulkan::Bindings::sShadowSlots) && slotPass >= 0
                && slotPass < static_cast<int>(Vulkan::Bindings::sShadowPasses))
            {
                view.mCamera->getUserValue("clockworkShadowRows", view.mShadowRows);
                view.mShadowSlot = static_cast<unsigned>(slot);
                view.mShadowPass = static_cast<unsigned>(slotPass);
            }
            bool far = false;
            if (view.mCamera->getUserValue(SceneUtil::sFarShadowTag, far) && far)
            {
                FarTile& tile = view.mFar.emplace();
                view.mCamera->getUserValue(SceneUtil::sFarTileTag, tile.mTile);
                view.mCamera->getUserValue(SceneUtil::sFarCycleTag, tile.mCycle);
                view.mCamera->getUserValue(SceneUtil::sFarProjectionTag, tile.mProjection);
            }
            bool gi = false;
            if (view.mCamera->getUserValue(SceneUtil::sGiSunTag, gi) && gi)
            {
                FarTile& tile = view.mGiSun.emplace();
                view.mCamera->getUserValue(SceneUtil::sFarTileTag, tile.mTile);
                view.mCamera->getUserValue(SceneUtil::sFarCycleTag, tile.mCycle);
                view.mCamera->getUserValue(SceneUtil::sFarProjectionTag, tile.mProjection);
            }
            int face = -1;
            // Only the face cameras carry these values.
            if (view.mName == "WorldShadowCamera" && view.mCamera->getUserValue("clockworkWorldFace", face) && face >= 0
                && face < static_cast<int>(SceneUtil::WorldShadowManager::sViews))
            {
                int layer = 0;
                view.mCamera->getUserValue("clockworkWorldLayer", layer);
                view.mCamera->getUserValue("clockworkWorldFine", view.mWorldFine);
                view.mWorldCacheOp = SceneUtil::faceCache(*view.mCamera, view.mWorldCache);
                view.mWorldFace = static_cast<unsigned>(face);
                view.mWorldLayer = static_cast<unsigned>(std::max(layer, 0));
            }
        }
        if (const osg::Camera* const camera = stage.getCamera(); camera != nullptr && view.mName == sReflectionCamera)
        {
            view.mReflection = true;
            view.mClipPlane = clipPlane(stage);
            appendUniforms(camera->getStateSet(), view.mUniforms);
        }
        view.mProjectionCorrected = view.mPrecipitation && SceneUtil::AutoDepth::isReversed();
        if (const osg::RefMatrix* const matrix = stage.getInitialViewMatrix())
            view.mView = *matrix;
        if (const osg::Viewport* const viewport = stage.getViewport())
        {
            view.mX = static_cast<int>(viewport->x());
            view.mY = static_cast<int>(viewport->y());
            view.mWidth = static_cast<int>(viewport->width());
            view.mHeight = static_cast<int>(viewport->height());
        }
        view.mClearColour = stage.getClearColor();
        view.mClearMask = stage.getClearMask();
        if (const osg::Camera* const camera = stage.getCamera())
        {
            for (const auto& [point, attachment] : camera->getBufferAttachmentMap())
            {
                AttachmentDesc target;
                target.mPoint = point;
                target.mSamples = attachment._multisampleSamples;
                target.mWidth = view.mWidth;
                target.mHeight = view.mHeight;
                if (const osg::Texture* const texture = attachment._texture.get())
                {
                    target.mTexture = texture;
                    target.mFormat = texture->getInternalFormat();
                    target.mWidth = texture->getTextureWidth();
                    target.mHeight = texture->getTextureHeight();
                }
                else if (const osg::Image* const image = attachment._image.get())
                {
                    target.mFormat = image->getInternalTextureFormat();
                    target.mWidth = image->s();
                    target.mHeight = image->t();
                }
                else
                    target.mFormat = attachment._internalFormat;
                // An image without pixels awaits its readback.
                if (attachment._image != nullptr && attachment._image->data() == nullptr)
                    target.mImage = attachment._image;
                view.mAttachments.push_back(target);
            }
            const osg::StateSet* const state = camera->getStateSet();
            const auto* const winding = state != nullptr
                ? dynamic_cast<const osg::FrontFace*>(state->getAttribute(osg::StateAttribute::FRONTFACE))
                : nullptr;
            view.mMirrored = winding != nullptr && winding->getMode() == osg::FrontFace::CLOCKWISE;
            const bool tagged = view.mReflection || view.mPrecipitation || view.mShadowMap.has_value()
                || view.mShadowSlot.has_value() || view.mWorldFace.has_value() || view.mFar.has_value()
                || view.mGiSun.has_value();
            // An untagged camera with a texture draws on request.
            view.mOnDemand = camera != mainCamera && !tagged && camera->getRenderOrder() == osg::Camera::PRE_RENDER
                && std::any_of(view.mAttachments.begin(), view.mAttachments.end(), [](const AttachmentDesc& target) {
                       return target.mPoint == osg::Camera::COLOR_BUFFER && target.mTexture != nullptr;
                   });
            if (view.mOnDemand)
            {
                view.mRequest = stage.getCamera();
                view.mUniforms = viewUniforms(*camera, view.mView);
                // The camera state's viewport bounds the draw.
                const auto* const area = state != nullptr
                    ? dynamic_cast<const osg::Viewport*>(state->getAttribute(osg::StateAttribute::VIEWPORT))
                    : nullptr;
                if (area != nullptr)
                {
                    view.mX = static_cast<int>(area->x());
                    view.mY = static_cast<int>(area->y());
                    view.mWidth = static_cast<int>(area->width());
                    view.mHeight = static_cast<int>(area->height());
                }
            }
        }
        if (view.mPrecipitation)
        {
            const osg::Matrixd projectionNative = nativeProjection(view.mProjection, view.mProjectionCorrected);
            view.mDepthSpace = osg::Matrixf(view.mView * projectionNative * osg::Matrixd::scale(1, -1, 1));
        }
        return view;
    }

    void drawMainPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& colour, const Vulkan::ImageHandle& depth, const Vulkan::ImageHandle& opaqueDepth,
        VkExtent2D size, VkClearColorValue clear, DrawPass pass, bool opaqueDepthReady, bool depthReady,
        const Vulkan::ImageHandle* opaqueColour, const Vulkan::ImageHandle* normals, const MainSamples* samples,
        Vulkan::FrameRing* ring, bool readsOpaqueDepth)
    {
        const PassMarks marks{ ring };
        if (samples != nullptr)
        {
            drawSampledPass(dispatch, commands, scene, colour, depth, opaqueDepth, opaqueColour, normals, size, clear,
                pass, opaqueDepthReady, depthReady, *samples, readsOpaqueDepth, marks);
            return;
        }
        pass.mNormalsFormat = normals != nullptr ? normals->mFormat : VK_FORMAT_UNDEFINED;
        if (scene != nullptr)
            scene->prepareBlend(pass);
        const VkImageAspectFlags depthAspect = Vulkan::depthAspects(depth.mFormat);
        barrier(dispatch, commands, colour.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (normals != nullptr)
            barrier(dispatch, commands, normals->mImage, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        barrier(dispatch, commands, depth.mImage,
            depthReady ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthAspect);

        const VkRenderingAttachmentInfo colourAttachment
            = Vulkan::colourAttachment(colour.mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, clear);
        // Classic clears every draw buffer with one colour.
        std::array<VkRenderingAttachmentInfo, 2> colours{ colourAttachment, colourAttachment };
        colours[1].imageView = normals != nullptr ? normals->mView : VK_NULL_HANDLE;
        VkRenderingAttachmentInfo depthAttachment = Vulkan::depthAttachment(
            depth.mView, depthReady ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(
            size, colours.data(), normals != nullptr ? 2 : 1, &depthAttachment, depth.mFormat == sStencilFormat);

        dispatch.beginRendering(commands, &rendering);
        Vulkan::setFlippedViewport(commands, size);
        pass.mNormalsFormat = normals != nullptr ? normals->mFormat : VK_FORMAT_UNDEFINED;
        // Composite stored layers before the half's later bins.
        const auto drawHalf = [&](std::string_view mark) {
            const bool layers = scene != nullptr && scene->layered(pass);
            pass.mLayerPart = layers ? LayerPart::Before : LayerPart::Whole;
            if (scene != nullptr)
                scene->draw(pass);
            marks.end();
            if (!layers)
                return;
            marks.follow("gpu.main.layers");
            dispatch.endRendering(commands);
            layerBarrier(dispatch, commands);
            colours[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            colours[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            dispatch.beginRendering(commands, &rendering);
            Vulkan::setFlippedViewport(commands, size);
            scene->composeLayers(pass);
            marks.end();
            pass.mLayerPart = LayerPart::After;
            marks.follow(mark);
            scene->draw(pass);
            marks.end();
            pass.mLayerPart = LayerPart::Whole;
        };
        pass.mPhase = DrawPhase::BeforeResolve;
        pass.mOpaqueDepth = VK_NULL_HANDLE;
        pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        marks.begin("gpu.main.opaque");
        drawHalf("gpu.main.opaque");

        pass.mPhase = DrawPhase::AfterResolve;
        // Copy the opaque colour only when a bucket reads it.
        const bool copyColour = opaqueColour != nullptr && scene != nullptr
            && scene->readsPassInput(pass, Vulkan::Bindings::sPassOpaqueColor);
        // Without an opaque input one scope draws both halves.
        if (!readsOpaqueDepth && !copyColour)
        {
            marks.follow("gpu.main.blend");
            drawHalf("gpu.main.blend");
            dispatch.endRendering(commands);
            return;
        }
        marks.follow("gpu.main.split");
        dispatch.endRendering(commands);
        if (readsOpaqueDepth)
        {
            // Skipped frames leave its layout unknown; the copy overwrites.
            const std::array beforeCopy{
                makeBarrier(depth.mImage, depthAspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT),
                makeBarrier(opaqueDepth.mImage, depthAspect, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    opaqueDepthReady ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_NONE,
                    VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT),
            };
            dispatch.barrier(commands, beforeCopy);

            dispatch.copyImage(commands, depth.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, opaqueDepth.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                Vulkan::imageCopy({ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 }, { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 },
                    { size.width, size.height, 1 }));
        }
        if (copyColour)
            copyOpaqueColour(dispatch, commands, colour, *opaqueColour, size);

        const std::array afterCopy{
            makeBarrier(colour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
            makeBarrier(depth.mImage, depthAspect, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT),
            makeBarrier(opaqueDepth.mImage, depthAspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        dispatch.barrier(commands,
            std::span<const VkImageMemoryBarrier2>(afterCopy.data(), readsOpaqueDepth ? afterCopy.size() : 1));
        if (normals != nullptr)
        {
            const VkImageMemoryBarrier2 resume
                = makeBarrier(normals->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            dispatch.barrier(commands, resume);
        }

        colours[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        colours[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        dispatch.beginRendering(commands, &rendering);
        marks.end();
        pass.mOpaqueColour = copyColour ? opaqueColour->mView : VK_NULL_HANDLE;
        if (readsOpaqueDepth)
        {
            pass.mOpaqueDepth = opaqueDepth.mSampleView;
            pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        marks.follow("gpu.main.blend");
        drawHalf("gpu.main.blend");
        dispatch.endRendering(commands);
    }

    void drawPostDepth(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const Vulkan::ImageHandle& opaqueDepth, DrawPass pass)
    {
        const VkImageAspectFlags aspects = Vulkan::depthAspects(opaqueDepth.mFormat);
        const VkImageMemoryBarrier2 before = makeBarrier(opaqueDepth.mImage, aspects,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        dispatch.barrier(commands, before);

        const VkRenderingAttachmentInfo attachment
            = Vulkan::depthAttachment(opaqueDepth.mView, VK_ATTACHMENT_LOAD_OP_LOAD);
        const VkExtent2D size{ opaqueDepth.mWidth, opaqueDepth.mHeight };
        const VkRenderingInfo rendering
            = Vulkan::renderingInfo(size, nullptr, 0, &attachment, opaqueDepth.mFormat == sStencilFormat);

        dispatch.beginRendering(commands, &rendering);
        Vulkan::setFlippedViewport(commands, size);
        pass.mPhase = DrawPhase::TransparentDepth;
        pass.mColourFormat = VK_FORMAT_UNDEFINED;
        pass.mNormalsFormat = VK_FORMAT_UNDEFINED;
        pass.mDepthFormat = opaqueDepth.mFormat;
        pass.mSamples = opaqueDepth.mSamples;
        // The opaque depth is this pass's attachment.
        pass.mOpaqueDepth = VK_NULL_HANDLE;
        pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        pass.mOpaqueColour = VK_NULL_HANDLE;
        scene.draw(pass);
        dispatch.endRendering(commands);

        const VkImageMemoryBarrier2 after = makeBarrier(opaqueDepth.mImage, aspects,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        dispatch.barrier(commands, after);
    }

    void drawDistortion(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& target, DrawPass pass)
    {
        barrier(dispatch, commands, target.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(
            target.mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, { { 0.f, 0.f, 0.f, 1.f } });
        const VkExtent2D size{ target.mWidth, target.mHeight };
        const VkRenderingInfo rendering = Vulkan::renderingInfo(size, &colour, 1);

        dispatch.beginRendering(commands, &rendering);
        Vulkan::setFlippedViewport(commands, size);
        pass.mPhase = DrawPhase::Distortion;
        pass.mColourFormat = target.mFormat;
        pass.mNormalsFormat = VK_FORMAT_UNDEFINED;
        pass.mDepthFormat = VK_FORMAT_UNDEFINED;
        pass.mSamples = target.mSamples;
        pass.mX = 0;
        pass.mY = 0;
        pass.mWidth = size.width;
        pass.mHeight = size.height;
        if (scene != nullptr)
        {
            scene->draw(pass);
            scene->drawHeat(pass);
        }
        dispatch.endRendering(commands);
    }

    bool drawPrepass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const Vulkan::ImageHandle& depth, VkExtent2D size, DrawPass pass, bool clear, const Vulkan::ImageHandle* colour,
        VkQueryPool query, std::uint32_t index, const Vulkan::ImageHandle* slots, bool idle, Vulkan::FrameRing* ring,
        std::string_view counted)
    {
        const VkImageAspectFlags depthAspect = Vulkan::depthAspects(depth.mFormat);
        std::array<VkImageMemoryBarrier2, 3> before{};
        std::size_t beforeCount = 1;
        before[0] = makeBarrier(depth.mImage, depthAspect,
            clear ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);

        VkRenderingAttachmentInfo colourAttachment{};
        if (colour != nullptr)
        {
            before[beforeCount++] = makeBarrier(colour->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            colourAttachment = Vulkan::colourAttachment(
                colour->mView, VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE);
        }
        // Unused first attachments keep the surface at location two.
        std::array<VkRenderingAttachmentInfo, 3> attachments{};
        attachments[0] = colourAttachment;
        for (std::size_t unused = colour != nullptr ? 1 : 0; unused < 2; ++unused)
            attachments[unused].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        if (slots != nullptr)
        {
            // The clear names pixels the prepass left empty.
            before[beforeCount++] = makeBarrier(slots->mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                clear ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            // Masked draws leave it untouched: no clear.
            attachments[2] = Vulkan::colourAttachment(
                slots->mView, clear && !idle ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD);
        }
        dispatch.barrier(commands, std::span<const VkImageMemoryBarrier2>(before.data(), beforeCount));

        const VkRenderingAttachmentInfo depthAttachment
            = Vulkan::depthAttachment(depth.mView, clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(size, attachments.data(),
            slots != nullptr        ? 3
                : colour != nullptr ? 1
                                    : 0,
            &depthAttachment, depth.mFormat == sStencilFormat);

        dispatch.beginRendering(commands, &rendering);
        Vulkan::setFlippedViewport(commands, size);
        pass.mColourFormat = colour != nullptr ? colour->mFormat : VK_FORMAT_UNDEFINED;
        pass.mSamples = depth.mSamples;
        pass.mSlotSurface = slots != nullptr;
        pass.mSlotIdle = idle;
        if (query != VK_NULL_HANDLE)
            vkCmdBeginQuery(commands, query, index, 0);
        // Some drivers count the clear's samples.
        if (ring != nullptr)
            ring->beginCount(counted);
        bool complete = false;
        const bool drawn = scene.draw(pass, &complete);
        if (ring != nullptr)
            ring->endCount();
        if (query != VK_NULL_HANDLE)
            vkCmdEndQuery(commands, query, index);
        dispatch.endRendering(commands);

        const VkImageMemoryBarrier2 after
            = makeBarrier(depth.mImage, depthAspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        dispatch.barrier(commands, after);
        return drawn && complete;
    }

    void drawFirstPerson(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const Vulkan::ImageHandle& colour, const Vulkan::ImageHandle& depth, VkExtent2D size, DrawPass pass,
        const Vulkan::ImageHandle* normals, const MainSamples* samples, bool postDepth)
    {
        const Vulkan::ImageHandle* const resolvedNormals = normals;
        if (samples != nullptr && normals != nullptr)
            normals = samples->mNormals;
        const Vulkan::ImageHandle& drawn = samples != nullptr ? *samples->mColour : colour;
        // Classic clears a private depth buffer here.
        const VkImageAspectFlags depthAspect = Vulkan::depthAspects(depth.mFormat);
        barrier(dispatch, commands, depth.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthAspect);
        // The main pass's colour store precedes this load.
        const VkImageMemoryBarrier2 afterMain
            = makeBarrier(drawn.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        dispatch.barrier(commands, afterMain);
        if (normals != nullptr)
        {
            const VkImageMemoryBarrier2 afterNormals
                = makeBarrier(normals->mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            dispatch.barrier(commands, afterNormals);
        }

        const VkRenderingAttachmentInfo colourAttachment
            = Vulkan::colourAttachment(drawn.mView, VK_ATTACHMENT_LOAD_OP_LOAD);
        std::array<VkRenderingAttachmentInfo, 2> colours{ colourAttachment, colourAttachment };
        colours[1].imageView = normals != nullptr ? normals->mView : VK_NULL_HANDLE;
        const VkRenderingAttachmentInfo depthAttachment = Vulkan::depthAttachment(depth.mView,
            VK_ATTACHMENT_LOAD_OP_CLEAR, postDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE);
        if (samples != nullptr)
        {
            // The last pass at the count resolves them.
            const std::array<const Vulkan::ImageHandle*, 2> resolved{ &colour, resolvedNormals };
            for (std::size_t index = 0; index < colours.size(); ++index)
            {
                colours[index].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                colours[index].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
                colours[index].resolveImageView = resolved[index] != nullptr ? resolved[index]->mView : VK_NULL_HANDLE;
                colours[index].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }
        }

        const VkRenderingInfo rendering = Vulkan::renderingInfo(
            size, colours.data(), normals != nullptr ? 2 : 1, &depthAttachment, depth.mFormat == sStencilFormat);

        dispatch.beginRendering(commands, &rendering);
        Vulkan::setFlippedViewport(commands, size);
        pass.mNormalsFormat = normals != nullptr ? normals->mFormat : VK_FORMAT_UNDEFINED;
        pass.mSamples = depth.mSamples;
        pass.mPhase = DrawPhase::FirstPerson;
        scene.draw(pass);
        dispatch.endRendering(commands);
        if (postDepth)
        {
            const VkImageMemoryBarrier2 after = makeBarrier(depth.mImage, depthAspect,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            dispatch.barrier(commands, after);
        }
    }

    VkRenderingAttachmentInfo viewDepthAttachment(const Vulkan::ImageHandle& depth)
    {
        // A pass without draws may discard with stale sample counts.
        return Vulkan::depthAttachment(depth.mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE);
    }

    VkExtent2D reflectionExtent(VkExtent2D texture, VkExtent2D main)
    {
        // A hidden window reports no size.
        if (main.width == 0 || main.height == 0)
            return texture;
        // Water reads one texel per screen pixel.
        return { std::min(texture.width, main.width), std::min(texture.height, main.height) };
    }

    std::vector<ViewUniform> fitScreenRes(std::span<const ViewUniform> uniforms, VkExtent2D extent)
    {
        std::vector<ViewUniform> result(uniforms.begin(), uniforms.end());
        const osg::Vec2f size(static_cast<float>(extent.width), static_cast<float>(extent.height));
        for (ViewUniform& uniform : result)
            if (uniform.mName == "screenRes")
                std::memcpy(uniform.mValue.data(), size.ptr(), sizeof(size));
        return result;
    }

    bool prepareView(GpuScene& scene, DrawPass pass)
    {
        pass.mScene.mPipelines = PipelineMode::Probe;
        pass.mPhase = DrawPhase::All;
        bool complete = false;
        scene.draw(pass, &complete);
        return complete;
    }

    bool drawViewPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene& scene,
        const ViewTarget& target, DrawPass pass, VkClearColorValue clear, bool* complete)
    {
        const Vulkan::ImageHandle& colour = target.mColour;
        const Vulkan::ImageHandle& depth = target.mDepth;
        const VkImageAspectFlags depthAspect = Vulkan::depthAspects(depth.mFormat);
        constexpr VkPipelineStageFlags2 depthStages
            = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        // The last frame's readers and writers finish first.
        const std::array before{
            makeBarrier(colour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
            makeBarrier(depth.mImage, depthAspect, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depthStages,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, depthStages,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT),
        };
        dispatch.barrier(commands, before);

        const VkRenderingAttachmentInfo colourAttachment
            = Vulkan::colourAttachment(colour.mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, clear);
        const VkRenderingAttachmentInfo depthAttachment = viewDepthAttachment(depth);
        const VkExtent2D size{ colour.mWidth, colour.mHeight };
        const VkRenderingInfo rendering
            = Vulkan::renderingInfo(size, &colourAttachment, 1, &depthAttachment, depth.mFormat == sStencilFormat);

        dispatch.beginRendering(commands, &rendering);
        if (pass.mReflection)
            scene.stampReflection(size.width, size.height);
        if (pass.mWidth == 0 || pass.mHeight == 0)
        {
            pass.mX = 0;
            pass.mY = 0;
            pass.mWidth = size.width;
            pass.mHeight = size.height;
        }
        const float x = static_cast<float>(pass.mX);
        const float y = static_cast<float>(pass.mY);
        const float width = static_cast<float>(pass.mWidth);
        const float height = static_cast<float>(pass.mHeight);
        // On-demand views keep GL's row order.
        const VkViewport viewport = pass.mViewSlice.has_value() ? VkViewport{ x, y, width, height, 0, 1 }
                                                                : VkViewport{ x, y + height, width, -height, 0, 1 };
        Vulkan::setViewport(commands, viewport, { { pass.mX, pass.mY }, { pass.mWidth, pass.mHeight } });
        pass.mPhase = DrawPhase::All;
        const bool drawn = scene.draw(pass, complete);
        dispatch.endRendering(commands);

        const VkImageMemoryBarrier2 after = makeBarrier(colour.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        dispatch.barrier(commands, after);
        return drawn;
    }

    bool drawDepthPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& depth, DrawPass pass, bool ready, float clear, const VkRect2D* area)
    {
        const VkImageAspectFlags aspects = Vulkan::depthAspects(depth.mFormat);
        const VkImageLayout oldLayout = ready ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        const VkImageMemoryBarrier2 before
            = makeBarrier(depth.mImage, aspects, oldLayout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                ready ? VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_2_NONE,
                ready ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        dispatch.barrier(commands, before);

        const VkRenderingAttachmentInfo attachment
            = Vulkan::depthAttachment(depth.mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, clear);
        const VkRect2D scissor = area != nullptr ? *area : VkRect2D{ { 0, 0 }, { depth.mWidth, depth.mHeight } };
        VkRenderingInfo rendering
            = Vulkan::renderingInfo(scissor.extent, nullptr, 0, &attachment, depth.mFormat == sStencilFormat);
        rendering.renderArea = scissor;

        dispatch.beginRendering(commands, &rendering);
        const VkViewport viewport{ 0, static_cast<float>(depth.mHeight), static_cast<float>(depth.mWidth),
            -static_cast<float>(depth.mHeight), 0, 1 };
        Vulkan::setViewport(commands, viewport, scissor);
        pass.mPhase = DrawPhase::All;
        pass.mOrthoDepth = VK_NULL_HANDLE;
        pass.mOrthoDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        const bool drawn = scene != nullptr && scene->draw(pass);
        dispatch.endRendering(commands);

        const VkImageMemoryBarrier2 after = makeBarrier(depth.mImage, aspects,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        dispatch.barrier(commands, after);
        return drawn;
    }

    bool drawBlockerPass(const Vulkan::Commands& dispatch, VkCommandBuffer commands, GpuScene* scene,
        const Vulkan::ImageHandle& casters, const Vulkan::ImageHandle& blockers, DrawPass pass)
    {
        pass.mSunBlockers = true;
        pass.mCasting = {};
        if (blockers.mFormat != VK_FORMAT_R32_SFLOAT)
            return drawDepthPass(dispatch, commands, scene, blockers, pass, true, 1.f);
        // The casters stay attached for the test, without writes.
        const VkImageAspectFlags aspects = Vulkan::depthAspects(casters.mFormat);
        constexpr VkPipelineStageFlags2 tests
            = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr VkPipelineStageFlags2 reads = tests | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        const std::array before{
            makeBarrier(casters.mImage, aspects, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_NONE, reads,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            makeBarrier(blockers.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
        };
        dispatch.barrier(commands, before);

        const VkClearColorValue far{ { 1.f, 0.f, 0.f, 0.f } };
        const VkRenderingAttachmentInfo colour
            = Vulkan::colourAttachment(blockers.mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, far);
        VkRenderingAttachmentInfo depth = Vulkan::depthAttachment(casters.mView, VK_ATTACHMENT_LOAD_OP_LOAD);
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        const VkExtent2D size{ blockers.mWidth, blockers.mHeight };
        const VkRenderingInfo rendering
            = Vulkan::renderingInfo(size, &colour, 1, &depth, casters.mFormat == sStencilFormat);
        dispatch.beginRendering(commands, &rendering);
        const VkViewport viewport{ 0, static_cast<float>(size.height), static_cast<float>(size.width),
            -static_cast<float>(size.height), 0, 1 };
        Vulkan::setViewport(commands, viewport, { { 0, 0 }, size });
        pass.mPhase = DrawPhase::All;
        pass.mOrthoDepth = VK_NULL_HANDLE;
        pass.mOrthoDepthLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        pass.mColourFormat = blockers.mFormat;
        const bool drawn = scene != nullptr && scene->draw(pass);
        dispatch.endRendering(commands);

        const std::array after{
            makeBarrier(casters.mImage, aspects, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, reads, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            makeBarrier(blockers.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        dispatch.barrier(commands, after);
        return drawn;
    }

    FrameDriver::FrameDriver(Renderer& renderer)
        : mRenderer(renderer)
        , mGui(std::make_unique<GuiPass>(renderer.sceneDevice()))
        , mDebug(std::make_unique<DebugPass>(renderer.sceneDevice()))
        , mStats(std::make_unique<StatsPass>(renderer.sceneDevice()))
        , mPostLayouts(std::make_unique<PostLayouts>(renderer.device()))
        , mPostBuild{ &renderer.device(), &renderer.layouts(), &renderer.pipelineCache(), mPostLayouts.get(), nullptr,
            renderer.sceneDevice().mTarget }
        , mPost(std::make_unique<PostChain>(renderer.sceneDevice()))
        , mSceneView(new osgUtil::SceneView)
        , mState(new osg::State)
        , mViewTargets(std::make_unique<ViewTargets>(renderer.sceneDevice()))
        , mBlit(std::make_unique<BlitPass>(renderer.sceneDevice()))
        , mVideo(std::make_unique<Video>())
    {
        // The cull reads no GL.
        mState->setContextID(osg::GraphicsContext::createNewContextID());
        mSceneView->setDefaults(0);
        mSceneView->setCullVisitor(GpuScene::makeCullVisitor());
        mSceneView->setState(mState);
        mSceneView->setFrameStamp(new osg::FrameStamp);
        mSceneDepth = sceneDepthFormat(renderer.device());

        mRenderer.ring().setTimestampSink(
            [this](std::span<const Vulkan::TimestampPair> pairs) { takeTimestamps(pairs); });
        mRenderer.ring().setCounterSink(
            [this](std::span<const Vulkan::ScopeCounters> counters) { takeCounters(counters); });
        const Vulkan::VulkanCaps& caps = renderer.device().caps();
        mOcclusion.setSupported(caps.mPipelineStatistics && caps.mTimestamps);
        mThread = std::thread([this] { run(); });
    }

    FrameDriver::~FrameDriver()
    {
        stop(false);
        osg::Group& requests = mRequests.group();
        while (requests.getNumParents() > 0)
            requests.getParent(0)->removeChild(&requests);
        // The ring outlives this sink's captures.
        mRenderer.ring().setTimestampSink(nullptr);
        mRenderer.ring().setCounterSink(nullptr);

        const Vulkan::Device& device = mRenderer.device();
        device.waitIdle();
        for (const Vulkan::ImageHandle* target :
            { &mColour, &mDepth, &mOpaqueDepth, &mOpaqueColour, &mFirstPersonDepth, &mNormals, &mColourSamples,
                &mDepthSamples, &mNormalsSamples, &mDistortion, &mSlotSurface, &mPrecipitationDepth })
            Vulkan::destroyTarget(device, *target);
        for (Vulkan::ImageHandle& shadow : mShadowMaps)
            Vulkan::destroyTarget(device, shadow);
        for (Vulkan::ImageHandle& blockers : mShadowBlockers)
            Vulkan::destroyTarget(device, blockers);
        for (Vulkan::ImageHandle& far : mFarMaps)
            Vulkan::destroyTarget(device, far);
        for (Vulkan::ImageHandle& gi : mGiMaps)
            Vulkan::destroyTarget(device, gi);
        Vulkan::destroyViews(device, mSlotLayers);
        Vulkan::destroyViews(device, std::span<VkImageView>(&mSlotCaster, 1));
        releaseCubes(device, mWorldAtlas, mWorldLayers);
        releaseCubes(device, mWorldFine, mWorldFineLayers);
        for (const Vulkan::ImageHandle* target : { &mWorldCache, &mSlotAtlas, &mSky, &mGuiSamples })
            Vulkan::destroyTarget(device, *target);
        for (const VkPipeline pipeline : { mPresent, mPresentSamples, mGuiResolve })
            if (pipeline != VK_NULL_HANDLE)
                vkDestroyPipeline(device.handle(), pipeline, nullptr);
        if (mSampler != VK_NULL_HANDLE)
            vkDestroySampler(device.handle(), mSampler, nullptr);
        Vulkan::destroyBuffer(device.allocator(), mPresentValues);
        Vulkan::destroyBuffer(device.allocator(), mHistory);
        for (Slot& slot : mSlots)
            Vulkan::destroyBuffer(device.allocator(), slot);
        for (Slot& slot : mGuiSlots)
            Vulkan::destroyBuffer(device.allocator(), slot);
        for (Slot& slot : mShadowSlots)
            Vulkan::destroyBuffer(device.allocator(), slot);
        for (Slot& slot : mAtlasSlots)
            Vulkan::destroyBuffer(device.allocator(), slot);
        Diagnostics::publishLastFrame(nullptr, 0, 0, 0);
        for (Slot& slot : mGoodSlots)
            Vulkan::destroyBuffer(device.allocator(), slot);
        Vulkan::destroyTarget(device, mGoodImage);
        for (auto* const slots : { &mVideo->mFrames, &mVideo->mDepths })
            for (Slot& slot : *slots)
                Vulkan::destroyBuffer(device.allocator(), slot);
        Vulkan::destroyTarget(device, mVideo->mImage);
        Vulkan::destroyTarget(device, mVideo->mDepth);
        for (TargetSlot& slot : std::views::values(mTargetSlots))
        {
            Vulkan::destroyBuffer(device.allocator(), slot.mSlot);
            Vulkan::destroyTarget(device, slot.mReduced);
        }
    }

    void FrameDriver::stop(bool restore)
    {
        GpuScene* scene = mScene.load(std::memory_order_relaxed);
        if (!mThread.joinable())
        {
            if (!restore && scene != nullptr)
            {
                scene->setEnabled(false, false);
                scene->detachDevice(false);
                setScene(nullptr, nullptr);
            }
            return;
        }
        quiesce();
        std::exception_ptr failure;
        try
        {
            if (scene != nullptr)
                scene->setEnabled(false, restore);
        }
        catch (...)
        {
            failure = std::current_exception();
        }
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            mStop = true;
        }
        mQueued.notify_one();
        mTaken.notify_all();
        mThread.join();
        if (scene != nullptr)
            scene->releaseParticleDriver(*this);
        // The last cull holds drawables and the viewer's pagers.
        mSceneView = nullptr;
        osg::GraphicsContext::decrementContextIDUsageCount(mState->getContextID());
        mState = nullptr;
        if (!restore && scene != nullptr)
            scene->detachDevice(false);
        if (failure != nullptr)
            std::rethrow_exception(failure);
        setScene(nullptr, nullptr);
    }

    void FrameDriver::pace()
    {
        if (mGate.load(std::memory_order_relaxed) == Gate::Start)
        {
            CLOCKWORK_SCOPE("clockwork.gate");
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mTaken.wait(lock, [this] { return mPackets.empty() && !mRecording; });
            }
            const osg::Timer* const timer = osg::Timer::instance();
            const osg::Timer_t start = mStartAt.load(std::memory_order_relaxed);
            const osg::Timer_t now = timer->tick();
            // The record thread left GPU-bound pacing meanwhile.
            if (mGate.load(std::memory_order_relaxed) == Gate::Start && start > now)
                std::this_thread::sleep_for(std::chrono::duration<double>(timer->delta_s(now, start)));
        }
        mInputTick = osg::Timer::instance()->tick();
    }

    OcclusionTerms OcclusionPolicy::terms(const OcclusionSample& sample)
    {
        OcclusionTerms terms;
        terms.mPyramid = sample.mPyramid;
        terms.mVertex = sample.mPrepassVertices > 0 ? sample.mPrepass / sample.mPrepassVertices : 0;
        terms.mHidden = sample.mHidden / std::max(sample.mHidden + sample.mDrawn, 1.);
        terms.mCasters = sample.mCastersHidden / std::max(sample.mCasters, 1.);
        return terms;
    }

    OcclusionCosts OcclusionPolicy::costs(const OcclusionSample& sample, const OcclusionTerms& terms)
    {
        // Fragments pay what vertices at the prepass price leave.
        const double vertices = terms.mVertex * sample.mVertices;
        const double fragments = std::max(0., sample.mOpaque - vertices);
        OcclusionCosts costs;
        if (sample.mSeeded)
        {
            costs.mOn = sample.mPyramid + sample.mPrepass + sample.mOpaque + sample.mShadow;
            // Hidden instances cost what drawn ones average.
            const double hidden = sample.mHidden / std::max(sample.mDrawn, 1.);
            // Hidden casters cost what tested ones average.
            const double casters = sample.mCastersHidden / std::max(sample.mCasters, 1.);
            costs.mOff = sample.mOpaque + vertices * hidden + sample.mShadow * (1 + casters);
            if (sample.mKeepsPrepass)
                costs.mOff += sample.mPrepass * (1 + hidden);
            else if (sample.mSamples > 0)
            {
                // The prepass passes what an unprepassed pass shades.
                costs.mOff += fragments * std::max(0., sample.mPrepassSamples / sample.mSamples - 1);
            }
            return costs;
        }
        costs.mOff = sample.mPrepass + sample.mOpaque + sample.mShadow;
        double on = terms.mPyramid + sample.mOpaque - vertices * terms.mHidden;
        if (sample.mKeepsPrepass)
            on += sample.mPrepass * (1 - terms.mHidden);
        else
        {
            // Samples past the screen's count shaded hidden surfaces.
            const double overdraw = sample.mScreen > 0 ? std::max(1., sample.mSamples / sample.mScreen) : 1;
            on += vertices * (1 - terms.mHidden) - fragments * (1 - 1 / overdraw);
        }
        costs.mOn = std::max(on, terms.mPyramid) + sample.mShadow / (1 + terms.mCasters);
        return costs;
    }

    void OcclusionPolicy::setSupported(bool supported)
    {
        mSupported = supported;
        mEnabled = mEnabled && supported;
    }

    bool OcclusionPolicy::next()
    {
        ++mFrames;
        mCounting = false;
        if (!mSupported)
            return false;
        // An unsettled trial returns to the mode it left.
        if (mTrial && mFrames - mTrialFrame > sTrial)
            revert();
        // Stale terms take a Hi-Z probe, rarely once settled.
        if (!mEnabled && mStale && mFrames >= mProbeFrame)
        {
            mProbeFrame = mFrames + (mFrames < sFresh ? sWarm : sProbeGap);
            ++mProbes;
            mCounting = true;
            return true;
        }
        // Settled samples span frames, so slow warm-up never settles.
        mCounting = mFrames % (mTrial ? sEarly : sStride) == 0;
        return mEnabled;
    }

    void OcclusionPolicy::reset()
    {
        ++mEpoch;
        mFrames = 0;
        mVotes = 0;
        mMeasured = {};
        mScale = { 1, 1 };
        mStale = mKnown;
        mProbeFrame = sWarm;
        mTrial = false;
        mHeld = false;
    }

    void OcclusionPolicy::restart()
    {
        reset();
        mEnabled = mSupported;
        mKnown = false;
        mStale = false;
        mTerms = {};
        mLast = {};
        mModel = {};
        mTrials = 0;
        mReverts = 0;
        mProbes = 0;
    }

    void OcclusionPolicy::revert()
    {
        mTrial = false;
        mEnabled = !mEnabled;
        mHeld = true;
        mHeldCost = mBefore;
        mHeldVertices = mBeforeVertices;
        ++mReverts;
    }

    void OcclusionPolicy::Measured::add(double value)
    {
        mValues[mCount++ % mValues.size()] = value;
    }

    double OcclusionPolicy::Measured::median() const
    {
        const std::size_t count = std::min<std::size_t>(mCount, mValues.size());
        if (count < mValues.size())
            return count == 0
                ? 0
                : std::accumulate(mValues.begin(), mValues.begin() + count, 0.) / static_cast<double>(count);
        std::array<double, 3> sorted = mValues;
        std::ranges::sort(sorted);
        return sorted[1];
    }

    bool OcclusionPolicy::Measured::settled() const
    {
        if (mCount < mValues.size())
            return false;
        const auto [low, high] = std::ranges::minmax(mValues);
        return high - low <= sSettle * median();
    }

    OcclusionPolicy::Event OcclusionPolicy::observe(unsigned epoch, const OcclusionSample& sample)
    {
        const std::array values{ sample.mPyramid, sample.mPrepass, sample.mOpaque, sample.mPrepassVertices,
            sample.mPrepassFragments, sample.mPrepassSamples, sample.mVertices, sample.mFragments, sample.mSamples,
            sample.mScreen, sample.mHidden, sample.mDrawn, sample.mShadow, sample.mCasters, sample.mCastersHidden };
        const bool valid = sample.mOpaque > 0 && std::all_of(values.begin(), values.end(), [](double value) {
            return std::isfinite(value) && value >= 0;
        });
        if (!mSupported || epoch != mEpoch || !valid)
            return Event::None;
        const bool seeded = sample.mSeeded;
        if (seeded)
        {
            mTerms = terms(sample);
            mKnown = true;
            mStale = false;
        }
        if (!mKnown)
            return Event::None;
        // Off vertices dearer than the whole pass mean stale terms.
        mStale = mStale || (!seeded && mTerms.mVertex * sample.mVertices > sample.mOpaque);
        mModel = costs(sample, mTerms);
        mMeasured[seeded].add(seeded ? mModel.mOn : mModel.mOff);
        // Probes and late samples only teach terms.
        const Measured& own = mMeasured[mEnabled];
        if (seeded != mEnabled || mFrames < sWarm || (mStale && mFrames <= sFresh))
            return Event::None;
        // Warm-up only adds cost: three cheaper trial samples confirm.
        const bool cheaper = mTrial && own.mCount >= own.mValues.size() && std::ranges::max(own.mValues) < mBefore;
        if (!own.settled() && !cheaper)
            return Event::None;
        const double current = own.median();
        const double other = (mEnabled ? mModel.mOff : mModel.mOn) * mScale[!mEnabled];
        mLast = mEnabled ? OcclusionCosts{ current, other } : OcclusionCosts{ other, current };
        if (mTrial)
        {
            // The trial's measured cost corrects the model's scale.
            mScale[mEnabled] = std::clamp(mScale[mEnabled] * current / std::max(mExpected, sFloor), 0.5, 2.);
            if (current >= mBefore)
            {
                revert();
                return Event::Reverted;
            }
            mTrial = false;
            mHeld = true;
            mHeldCost = current;
            mHeldVertices = sample.mVertices;
            return Event::Confirmed;
        }
        if (mHeld)
        {
            if (std::abs(current - mHeldCost) <= sDrift * mHeldCost
                && std::abs(sample.mVertices - mHeldVertices) <= sDrift * mHeldVertices)
                return Event::None;
            mHeld = false;
            mVotes = 0;
            return Event::Reopened;
        }
        // Moving views switch only past the model's error.
        const double margin = mFrames < sFresh ? sMargin : sError;
        mVotes = other + std::max(sFloor, current * margin) < current ? mVotes + 1 : 0;
        if (mVotes < sVotes)
            return Event::None;
        mVotes = 0;
        mExpected = other;
        mBefore = current;
        mBeforeVertices = sample.mVertices;
        mEnabled = !mEnabled;
        mMeasured[mEnabled] = {};
        mTrial = true;
        mTrialFrame = mFrames;
        ++mTrials;
        return Event::Switched;
    }

    FramePacket::FramePacket(const Settings::ClassicGroups& classic)
        : mColourFormat(sceneColourFormat(classic))
        , mClassicOcclusion(
              classic.mWater && classic.mWeather && classic.mLighting && classic.mShadows && classic.mParticles)
    {
    }

    bool FramePacket::depthPrepass(bool enabled, bool seeded, const Settings::EffectiveShading& shading) const
    {
        if (!enabled || (mScene.mWireframe && !mScene.mWireframeDepth))
            return false;
        return seeded || !mClassicOcclusion || mScene.mWireframe || mReflectionView.has_value() || mSlotSurface
            || !mSlotViews.empty() || mLocal.mCount > 0 || shading.mAmbientOcclusion || shading.mIndirectLight > 0.f
            || shading.mLocalWorldShadows;
    }

    void FrameDriver::frame(osgViewer::Viewer& viewer, FrameKind kind)
    {
        checkPreparation();
        const unsigned frame = viewer.getFrameStamp()->getFrameNumber();
        if (mLastQueuedFrame == frame)
            return;
        const Gate gate = kind == FrameKind::Game ? mGate.load(std::memory_order_relaxed) : Gate::Open;
        const osg::Timer_t gateBegin = osg::Timer::instance()->tick();
        if (gate != Gate::Open)
        {
            CLOCKWORK_SCOPE("clockwork.gate");
            std::unique_lock<std::mutex> lock(mMutex);
            mTaken.wait(lock, [&] { return mPackets.empty() && (gate == Gate::Queue || !mRecording); });
        }
        const osg::Timer_t gateEnd = osg::Timer::instance()->tick();
        if (kind == FrameKind::Game && std::exchange(mDiscoverNext, false))
            kind = FrameKind::Discover;
        const bool probe = std::exchange(mProbeNext, false) && kind == FrameKind::Discover;
        const bool build = kind == FrameKind::Game && std::exchange(mBuildNext, false);
        // Gameplay frames draw prepared shaders.
        const CompileScope compiles(kind == FrameKind::Game ? CompileScope::gameplay() : Compiles::Allowed);
        retryShadows();
        FramePacket packet(Settings::classicGroups(Settings::values(), true));
        const osg::Timer_t cullBegin = osg::Timer::instance()->tick();
        {
            CLOCKWORK_SCOPE("clockwork.cull");
            GpuScene::setDebugSink(*mSceneView->getCullVisitor(), &mDebugCollector, viewer.getCamera());
            // Deferred views cull again under the driver's group.
            attachRequests(mRequests.group(), *viewer.getSceneData()->asGroup());
            std::vector<ImageRead> reads;
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                for (ViewRequest& deferred : mDeferred)
                    mRequests.add(std::move(deferred));
                mDeferred.clear();
                reads.swap(mImageReads);
            }
            // A waiting camera's RTT node may die between culls.
            mRequests.restore();
            // Readbacks land in their images on this thread.
            for (const ImageRead& read : reads)
            {
                read.mImage->allocateImage(
                    static_cast<int>(read.mWidth), static_cast<int>(read.mHeight), 1, GL_RGBA, GL_UNSIGNED_BYTE);
                std::memcpy(read.mImage->data(), read.mBytes.data(), read.mBytes.size());
                read.mImage->dirty();
            }
            cull(viewer);
            if (GpuScene* const scene = mScene.load(std::memory_order_relaxed))
                scene->sealFrame(frame);
            // The cull just filled MyGUI's batch list.
            if (MyGUIPlatform::RenderManager* const gui = MyGUIPlatform::RenderManager::getInstancePtr())
            {
                gui->collectBatches(mBatches);
                mGui->collect(mBatches, packet.mGui);
            }
        }
        const osg::Timer_t cullEnd = osg::Timer::instance()->tick();
        // Model scripts and update/cull callbacks may introduce material state
        // after the world's ordinary preparation step. Prepare it synchronously
        // in this exact frame, preserving presentation and capture requests.
        bool prepareMaterials = false;
        if (const GpuScene* scene = mScene.load(std::memory_order_relaxed); kind == FrameKind::Game && scene != nullptr)
        {
            const std::uint64_t revision = scene->materialRevision();
            packet.mMaterialScene = scene;
            packet.mMaterialRevision = revision;
            // A queued frame may be dropped before it prepares anything.
            // Only successfully recorded game work acknowledges a revision;
            // already-queued packets conservatively retain their build mode.
            const std::lock_guard<std::mutex> lock(mMutex);
            prepareMaterials = mMaterialScene != scene || mMaterialRevision != revision;
        }
        const CompileScope packetCompiles(
            kind == FrameKind::Game && !prepareMaterials ? CompileScope::gameplay() : Compiles::Allowed);
        {
            CLOCKWORK_SCOPE("clockwork.packet");
            mDebugCollector.finish(packet.mDebug);
            // The cull just placed the classic HUD's frustum.
            packet.mDebug.mHud = Settings::shadows().mEnableShadows && Settings::shadows().mEnableDebugHud;
            const osg::Vec3Array* const corners
                = packet.mDebug.mHud ? SceneUtil::ShadowManager::instance().getDebugFrustum(frame) : nullptr;
            packet.mDebug.mHasFrustum = corners != nullptr && corners->size() == packet.mDebug.mFrustum.size();
            if (packet.mDebug.mHasFrustum)
                std::copy(corners->begin(), corners->end(), packet.mDebug.mFrustum.begin());
            packet.mScene = mSceneState;
            if (mSceneState.mWeather.mFootprintEnd > viewer.getFrameStamp()->getSimulationTime())
                packet.mFootprints = *mSceneState.mWeather.mFootprints;
            packet.mScene.mWeather.mFootprints = nullptr;
            if (mSceneState.mWeather.mSurfaceGrid != nullptr)
                packet.mSurfaceCovers = *mSceneState.mWeather.mSurfaceCovers;
            packet.mScene.mWeather.mSurfaceCovers = nullptr;
            packet.mScene.mPipelines = kind == FrameKind::Discover ? PipelineMode::Defer
                : kind == FrameKind::Game && !build && !prepareMaterials ? PipelineMode::Async
                                                                   : PipelineMode::Build;
            packet.mKind = kind;
            packet.mPrepareMaterials = prepareMaterials;
            packet.mProbe = probe;
            packet.mFrame = frame;
            packet.mSimulationTime = viewer.getFrameStamp()->getSimulationTime();
            packet.mCullEnd = cullEnd;
            packet.mCullSpan = osg::Timer::instance()->delta_s(cullBegin, cullEnd);
            packet.mGamma = Settings::video().mGamma;
            packet.mContrast = Settings::video().mContrast;
            const auto weather = Settings::effectiveWeather();
            packet.mVolumetricFog = weather.mVolumetricFog;
            packet.mFogGlowRadius = weather.mFogGlowRadius;
            packet.mFogQuality = Settings::fog().mVolumetricFogQuality;
            packet.mFirstPersonGlow = Settings::fog().mFirstPersonCarriedGlow;
            packet.mMeshlessLightShadows = Settings::fog().mMeshlessLightShadows;
            packet.mShadows = Settings::shadows().mEnableShadows;
            packet.mSlotSurface = slotSurfaceWanted(mRenderer.device().caps());
            packet.mShadowDistance = Settings::shadows().mMaximumShadowMapDistance;
            packet.mShadowFadeStart = Settings::shadows().mShadowFadeStart;
            packet.mReadGui = std::exchange(mWantGui, false) || mDumpGui.load(std::memory_order_relaxed);
            packet.mCapture = std::exchange(mWantCapture, false);
            packet.mFreeze = std::exchange(mFreeze, nullptr);
            if (mFrameCopy.has_value() && mFrameCopy->mFrame == frame)
                packet.mFrameCopy = std::exchange(mFrameCopy, std::nullopt);
            else if (mFrameCopy.has_value()
                && mFrameCopy->mFrame - frame > std::numeric_limits<unsigned int>::max() / 2)
                mFrameCopy.reset(); // A skipped frame must never capture a later image.
            if (mLocalShadows != nullptr && mLocalShadows->getMode())
            {
                packet.mLocal.mSlots = mLocalShadows->getSlotData(frame);
                packet.mLocal.mFrame = mLocalShadows->getSlotFrame(frame);
                packet.mLocal.mReach = localReach(mLocalShadows->getSettings());
                packet.mLocal.mFloorMargin = mLocalShadows->getSettings().mFloorMargin;
                packet.mLocal.mNormalOffset = Settings::shadows().mNormalOffsetDistance;
                packet.mLocal.mCount = mLocalShadows->getSlotCount();
                packet.mLocal.mBlockers = mLocalShadows->getSettings().mBlockers;
            }
            packet.mCapsules = std::move(mCapsules);
            mCapsules.clear();
            if (mWorldShadows != nullptr)
                packet.mWorldLayerCap = mWorldShadows->getLayerCap();
            if (mWorldShadows != nullptr && mWorldShadows->getMode())
            {
                packet.mWorld.mRecords = mWorldShadows->getRecords();
                packet.mWorld.mStatus = mWorldShadows->getStatus();
                packet.mWorld.mClasses = mWorldShadows->getClasses();
                packet.mWorld.mMapped = mWorldShadows->getMapped();
                packet.mWorld.mMoved = mWorldShadows->getMoved();
                packet.mWorld.mFaceSize = mWorldShadows->getMapSize();
                packet.mWorldLayers = mWorldShadows->getLayers();
                packet.mWorldFineLayers = mWorldShadows->getFineLayers();
                packet.mWorldCacheLayers = mWorldShadows->getCacheLayers();
                packet.mWorld.mQueued = mWorldShadows->getQueued();
            }
            if (mHorizon != nullptr)
                mHorizon->take(packet.mHorizon);
            packet.mFarActive = mFarShadows != nullptr && mFarShadows->getMode();
            addView(*mSceneView->getRenderStage(), mSceneView->getProjectionMatrix(), viewer.getCamera(), packet);
            // Blit sources with images upload with the GUI's.
            for (const ViewDesc& view : packet.mViews)
                for (const BlitDesc& blit : view.mBlits)
                {
                    if (blit.mSource->getImage() != nullptr)
                        mGui->stage(blit.mSource.get(), packet.mGui);
                    if (blit.mMask != nullptr && blit.mMask->getImage() != nullptr)
                        mGui->stage(blit.mMask.get(), packet.mGui);
                }
            // A masked cull keeps the others for the next frame.
            for (ViewDesc& view : packet.mViews)
                if (const std::optional<unsigned int> deferrals = mRequests.take(view.mCamera.get()))
                    view.mDeferrals = *deferrals;
            GpuScene* const scene = mScene.load(std::memory_order_relaxed);
            PipelineTable* const workers = scene != nullptr ? scene->pipelines() : nullptr;
            mPostBuild.mShaders = mShaders.load(std::memory_order_relaxed);
            if (mPostProcessor != nullptr && mPostProcessor->isEnabled() && workers != nullptr
                && mPostBuild.mShaders != nullptr)
            {
                try
                {
                    mPostCompiler.collect(*mPostProcessor, packet.mViews[packet.mMainView].mProjection,
                        viewer.getFrameStamp()->getReferenceTime(), frame, mPostBuild,
                        mWarmGeneration.load(std::memory_order_acquire), packet.mPost);
                    fitBloom(packet.mScene, packet.mPost.mToneMap);
                }
                catch (...)
                {
                    rethrowPreparation(std::current_exception());
                }
            }
            mViewNames.clear();
            for (const ViewDesc& view : packet.mViews)
                mViewNames.push_back(view.mName);
            collectStats(viewer, packet, cullBegin, cullEnd);
            packet.mOcclusionBusy = static_cast<std::uint8_t>((build ? OcclusionBuild : 0)
                | (mPostCompiler.isPreparing() ? OcclusionPost : 0) | (mRequests.pending() ? OcclusionRequests : 0)
                | (mViewsPending.load(std::memory_order_relaxed) ? OcclusionViews : 0));
        }

        const osg::Timer_t input = std::exchange(mInputTick, 0);
        if (kind == FrameKind::Game && input != 0)
        {
            const osg::Timer* const timer = osg::Timer::instance();
            packet.mMainSpan = timer->delta_s(input, timer->tick()) - timer->delta_s(gateBegin, gateEnd);
        }
        std::unique_lock<std::mutex> lock(mMutex);
        mTaken.wait(lock, [this] { return mPackets.size() < Vulkan::sFramesInFlight; });
        mPackets.push_back(std::move(packet));
        mLastQueuedFrame = frame;
        lock.unlock();
        mQueued.notify_one();
    }

    void FrameDriver::collectStats(
        osgViewer::Viewer& viewer, FramePacket& packet, osg::Timer_t cullBegin, osg::Timer_t cullEnd)
    {
        if (mProfiler == nullptr || mResources == nullptr)
            return;
        const osg::Timer* const timer = osg::Timer::instance();
        const osg::Timer_t start = viewer.getStartTick();
        if (mStatsOverlay.wantsSpans())
        {
            mStatsOverlay.addSpan(Resource::StatsSeries::Cull, packet.mFrame, timer->delta_s(start, cullBegin),
                timer->delta_s(start, cullEnd));
            std::array<StatsSpan, 8> taken;
            std::size_t count = 0;
            {
                const std::lock_guard<std::mutex> lock(mSpanMutex);
                count = std::exchange(mSpanCount, 0);
                std::copy_n(mSpans.begin(), count, taken.begin());
            }
            for (std::size_t index = 0; index < count; ++index)
                mStatsOverlay.addSpan(
                    taken[index].mSeries, taken[index].mFrame, taken[index].mBegin, taken[index].mEnd);
        }
        const osg::Viewport* const viewport = viewer.getCamera()->getViewport();
        const int width = viewport != nullptr ? static_cast<int>(viewport->width()) : 0;
        const int height = viewport != nullptr ? static_cast<int>(viewport->height()) : 0;
        Resource::StatsRings& rings = mStatsOverlay.rings();
        if (mProfiler->level() >= 2 && !rings.attached())
            rings.attach(mStats->rings());
        const bool shown = mStatsOverlay.update(*mProfiler, *mResources, viewer, width, height, timer->tick());
        if (shown)
        {
            mStats->collect(mStatsOverlay.grid(), mStatsOverlay.atlas(), mStatsOverlay.atlasVersion(),
                mStatsOverlay.projections(), packet.mStats);
            if (rings.attached())
            {
                packet.mStats.mRings = mStats->ringAddress();
                packet.mStats.mNewest = mStatsOverlay.timelineFrame();
                packet.mStats.mBlocks = static_cast<std::uint32_t>(mProfiler->layout().mBlocks);
                packet.mStats.mSamples = rings.samples();
            }
        }
        else
            mStats->close();
        packet.mStats.mSpans = shown && mStatsOverlay.wantsSpans();
        packet.mStats.mCounts = shown && mStatsOverlay.wantsCounts();
        packet.mStats.mStartTick = start;
    }

    void FrameDriver::pushSpan(Resource::StatsSeries series, unsigned frame, double begin, double end)
    {
        const std::lock_guard<std::mutex> lock(mSpanMutex);
        if (mSpanCount < mSpans.size())
            mSpans[mSpanCount++] = StatsSpan{ series, frame, begin, end };
    }

    void FrameDriver::cull(osgViewer::Viewer& viewer)
    {
        osg::Camera* const camera = viewer.getCamera();
        if (mSceneView->getCamera() != camera)
            mSceneView->setCamera(camera, false);
        if (mSceneView->getGlobalStateSet() != camera->getOrCreateStateSet())
            mSceneView->setGlobalStateSet(camera->getOrCreateStateSet());

        mSceneView->getCullVisitor()->setDatabaseRequestHandler(viewer.getDatabasePager());
        mSceneView->getCullVisitor()->setImageRequestHandler(viewer.getImagePager());
        *mSceneView->getFrameStamp() = *viewer.getFrameStamp();
        mSceneView->inheritCullSettings(*camera);
        mSceneView->cull();
    }

    void FrameDriver::addView(
        osgUtil::RenderStage& stage, const osg::Matrixd& projection, const osg::Camera* mainCamera, FramePacket& packet)
    {
        for (const auto& [order, pre] : stage.getPreRenderList())
            addView(*pre, pre->getCamera() == nullptr ? projection : pre->getCamera()->getProjectionMatrix(),
                mainCamera, packet);

        const auto* const ripples = dynamic_cast<const Ripples*>(stage.getCamera());
        if (ripples != nullptr)
            packet.mRipples = rippleStep(*ripples->mRipples, packet.mFrame, packet.mSimulationTime);
        ViewDesc view = describeView(stage, projection, mainCamera);
        // The native step replaces the ripple camera's draw.
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        const bool sceneless
            = ripples == nullptr && view.mOnDemand && (scene == nullptr || !scene->dispatching(view.mRequest));
        if (ripples != nullptr || scene == nullptr || (view.mOnDemand && !scene->dispatching(view.mRequest)))
            view.mOnDemand = false;
        // A camera of textured quads copies them.
        if (sceneless)
            view.mBlit = describeBlits(*view.mRequest, view.mBlits);
        if (view.mOnDemand || view.mBlit)
            for (unsigned int child = 0; child < view.mRequest->getNumChildren(); ++child)
                view.mRequestScene.push_back(view.mRequest->getChild(child));
        else
            view.mRequest = nullptr;
        if (view.mPrecipitation)
        {
            packet.mPrecipitationView = packet.mViews.size();
        }
        if (view.mReflection)
            packet.mReflectionView = packet.mViews.size();
        if (view.mShadowMap.has_value())
            packet.mShadowViews[*view.mShadowMap] = packet.mViews.size();
        if (view.mShadowSlot.has_value())
            packet.mSlotViews.push_back(packet.mViews.size());
        if (view.mWorldFace.has_value())
            packet.mWorldViews.push_back(packet.mViews.size());
        if (view.mFar.has_value())
            packet.mFarView = packet.mViews.size();
        if (view.mGiSun.has_value())
            packet.mGiSunView = packet.mViews.size();
        if (view.mCamera == mainCamera)
            packet.mMainView = packet.mViews.size();
        packet.mViews.push_back(std::move(view));

        for (const auto& [order, post] : stage.getPostRenderList())
            addView(*post, post->getCamera() == nullptr ? projection : post->getCamera()->getProjectionMatrix(),
                mainCamera, packet);
    }

    void FrameDriver::run()
    {
        Diagnostics::setThreadClass(Diagnostics::ScopeThread::Record);
        Diagnostics::nameThread("record");
        while (true)
        {
            FramePacket packet;
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mQueued.wait(lock, [this] { return mStop || !mPackets.empty(); });
                if (mPackets.empty())
                    return;
                packet = std::move(mPackets.front());
                mPackets.pop_front();
                mRecording = true;
            }
            mTaken.notify_one();
            Diagnostics::markThreadFrame();

            try
            {
                // Packet moves leave the table at a new address.
                if (packet.mScene.mWeather.mFootprintEnd > packet.mSimulationTime)
                    packet.mScene.mWeather.mFootprints = &packet.mFootprints;
                packet.mScene.mWeather.mSurfaceCovers = &packet.mSurfaceCovers;
                record(packet);
                if (packet.mParticleDone != nullptr)
                {
                    packet.mParticleReadback.reset();
                    packet.mParticleDone->set_value();
                }
            }
            catch (const std::exception& error)
            {
                Log(Debug::Error) << "The driver dropped a frame: " << error.what();
                if (packet.mKind != FrameKind::Game || dynamic_cast<const PreparationError*>(&error) != nullptr
                    || dynamic_cast<const Vulkan::OutOfMemory*>(&error) != nullptr)
                {
                    const std::lock_guard<std::mutex> lock(mMutex);
                    if (mPreparationError == nullptr)
                        mPreparationError = std::current_exception();
                }
                if (packet.mParticleDone != nullptr)
                {
                    packet.mParticleReadback.reset();
                    packet.mParticleDone->set_exception(std::current_exception());
                }
                else if (!packet.mReadback)
                    dropFrame(packet);
            }
            if (packet.mParticleDone == nullptr && packet.mReadback)
            {
                const std::lock_guard<std::mutex> guard(mLastMutex);
                mReadDone = true;
                mRead.notify_one();
            }
            else if (packet.mParticleDone == nullptr && packet.mKind == FrameKind::Game)
                waitForDisplay(packet);
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                mRecording = false;
            }
            mTaken.notify_all();
        }
    }

    void FrameDriver::readParticles(GpuScene& scene, std::shared_ptr<GpuScene::ParticleReadback> request)
    {
        FramePacket packet;
        packet.mParticleScene = &scene;
        packet.mParticleReadback = std::move(request);
        packet.mParticleDone = std::make_shared<std::promise<void>>();
        auto result = packet.mParticleDone->get_future();
        {
            std::unique_lock<std::mutex> lock(mMutex);
            mTaken.wait(lock, [this] { return mStop || mPackets.size() < Vulkan::sFramesInFlight; });
            if (mStop)
                throw std::runtime_error("Particle readback driver stopped");
            mPackets.push_back(std::move(packet));
        }
        mQueued.notify_one();
        result.get();
    }

    void FrameDriver::checkPreparation()
    {
        std::exception_ptr error;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            error = mPreparationError;
        }
        if (error != nullptr)
            rethrowPreparation(error);
        if (GpuScene* const scene = mScene.load(std::memory_order_relaxed))
            if (PipelineTable* const table = scene->pipelines())
                table->checkPreparation();
    }

    void FrameDriver::quiesce()
    {
        if (!mThread.joinable())
            return;
        std::unique_lock<std::mutex> lock(mMutex);
        mTaken.wait(lock, [this] { return mPackets.empty() && !mRecording; });
    }

    void FrameDriver::detachScene(bool restore)
    {
        quiesce();
        mOcclusion.restart();
        mOcclusionTimes.reset();
        if (GpuScene* scene = mScene.load(std::memory_order_relaxed))
            scene->setEnabled(false, restore);
        setDump(nullptr);
        mFreeze = nullptr;
        mFrameCopy.reset();
        mCapsules.clear();
        setScene(nullptr, nullptr);
        mPostBuild.mShaders = nullptr;
        setLocalShadows(nullptr);
        setWorldShadows(nullptr);
        setFarShadows(nullptr);
        setTerrainHorizon(nullptr);
        setPostProcessor(nullptr);
        setStats(nullptr, nullptr, nullptr);
    }

    void FrameDriver::record(const FramePacket& packet)
    {
        const CompileScope compiles(packet.mKind == FrameKind::Game && !packet.mPrepareMaterials
                ? CompileScope::gameplay() : Compiles::Allowed);
        mFrameSubmitted = false;
        GpuScene* const particleScene
            = packet.mParticleScene != nullptr ? packet.mParticleScene : mScene.load(std::memory_order_relaxed);
        struct ParticleRollback
        {
            GpuScene* mScene;
            ~ParticleRollback()
            {
                if (mScene != nullptr)
                    mScene->discardParticles();
            }
        } rollback{ particleScene };
        const auto submitted = [this, particleScene](std::uint64_t value) {
            mFrameSubmitted = true;
            mViewTargets->submitted();
            mBlit->submitted(value);
            mViewsPending.store(mViewTargets->pending(), std::memory_order_relaxed);
            if (particleScene != nullptr)
                particleScene->particlesSubmitted(value);
        };
        if (packet.mParticleReadback != nullptr)
        {
            Vulkan::FrameRing& ring = mRenderer.ring();
            const std::size_t index = mSlot;
            mSlot = (mSlot + 1) % Vulkan::sFramesInFlight;
            mTimestampFrame.mOcclusionSample = false;
            ring.begin(index);
            mOcclusionTimes.reset();
            mOcclusionCounts.reset();
            mSlotFrames[index].mOcclusionSample = false;
            packet.mParticleScene->recordParticles(*packet.mParticleReadback);
            const std::uint64_t value = ring.submit({}, {});
            submitted(value);
            if (!ring.finish(value))
            {
                // Pending commands still write the readback buffer.
                ring.retire([request = packet.mParticleReadback] {}, value);
                throw std::runtime_error("Vulkan device lost");
            }
            ring.waitAll();
            packet.mParticleScene->finishParticles(*packet.mParticleReadback);
            return;
        }
        if (packet.mReadback)
        {
            mWantBase.store(false, std::memory_order_relaxed);
            if (!mHistory.mReady)
                return;
            mRenderer.device().waitIdle();
            Slot& slot = mSlots[mHistoryIndex];
            if (!slot.mReady || slot.mFrame != mHistory.mFrame || slot.mFormat != mHistory.mFormat
                || slot.mWidth != mHistory.mWidth || slot.mHeight != mHistory.mHeight)
            {
                resizeSlot(slot, mHistory.mWidth, mHistory.mHeight, mHistoryIndex);
                slot.mReady = false;
                Vulkan::FrameRing& ring = mRenderer.ring();
                mTimestampFrame = mSlotFrames[mHistoryIndex];
                ring.begin(mHistoryIndex);
                const Vulkan::Commands& dispatch = mRenderer.device().commands();
                copyBarrier(dispatch, ring.commands(), mHistory.mBuffer, VK_ACCESS_2_TRANSFER_READ_BIT);
                dispatch.copyBuffer(ring.commands(), mHistory.mBuffer, slot.mBuffer,
                    Vulkan::bufferCopy(0, 0, VkDeviceSize{ mHistory.mWidth } * mHistory.mHeight * 4));
                ring.submit({}, {});
                ring.waitAll();
                slot.mFrame = mHistory.mFrame;
                slot.mStamp = mHistory.mStamp;
                slot.mFormat = mHistory.mFormat;
                slot.mReady = true;
            }
            readSlot(slot, mLast, mFresh);
            if (mGuiSlots[mHistoryIndex].mFrame == mHistory.mFrame)
                readSlot(mGuiSlots[mHistoryIndex], mLastGui, mFreshGui);
            return;
        }
        // A thrown frame still returns its GUI and stats buffers.
        struct OverlayRelease
        {
            GuiPass& mGui;
            const GuiFrame& mGuiFrame;
            StatsPass& mStats;
            const StatsFrame& mStatsFrame;
            bool mDone = false;
            void operator()()
            {
                if (std::exchange(mDone, true))
                    return;
                mGui.release(mGuiFrame);
                mStats.release(mStatsFrame);
            }
            ~OverlayRelease() { (*this)(); }
        } releaseOverlays{ *mGui, packet.mGui, *mStats, packet.mStats };
        // A dropped frame's tiles wait for the next.
        if (GpuScene* const scene = mScene.load(std::memory_order_relaxed))
        {
            scene->setTerrainHorizon(packet.mHorizon);
            scene->setCloudCover(packet.mScene.mWeather.mTexels);
        }
        mFramePresented = false;
        mRenderer.refreshSwapchain();
        Vulkan::FrameRing& ring = mRenderer.ring();
        Vulkan::Swapchain& swapchain = mRenderer.swapchain();
        const std::size_t index = mSlot;
        mSlot = (mSlot + 1) % Vulkan::sFramesInFlight;

        // The slot's timestamps are from its last frame.
        mTimestampFrame = mSlotFrames[index];
        mOcclusionTimes.reset();
        mOcclusionCounts.reset();
        ring.begin(index);
        mSlotFrames[index] = SlotFrame{ packet.mFrame, 0, packet.mStats.mStartTick, packet.mCullEnd,
            packet.mStats.mSpans, packet.mKind == FrameKind::Game };
        // The slot's wait finished the captured frame.
        if (mCaptureIndex == index)
            readCapture(index);
        if (packet.mCapture)
        {
            mCaptureIndex = index;
            mCaptureFrame = packet.mFrame;
            mCaptureGui = packet.mReadGui;
        }
        {
            std::vector<ImageRead> finished;
            mBlit->poll(finished);
            if (!finished.empty())
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                for (ImageRead& read : finished)
                    mImageReads.push_back(std::move(read));
            }
        }
        if (mDumping.load(std::memory_order_relaxed))
            dumpSlot(mDumpGui.load(std::memory_order_relaxed) ? mGuiSlots[index] : mSlots[index]);
        takeVideo(index);
        mSlots[index].mReady = false;
        mGuiSlots[index].mReady = false;

        std::optional<std::uint32_t> image;
        if (packet.mKind != FrameKind::Discover)
        {
            CLOCKWORK_SCOPE("clockwork.acquire");
            image = swapchain.acquire(index, acquireTimeout(packet.mKind, swapchain.state()));
        }
        // Loading work goes on while the window hides.
        if (!image.has_value() && packet.mKind == FrameKind::Game)
        {
            dropFrame(packet);
            // Staging marked these uploads done.
            mGui->prepare(packet.mGui);
            releaseOverlays();
            submitted(ring.submit({}, {}));
            return;
        }

        const VkExtent2D size = swapchain.size();
        const osg::Timer* const timer = osg::Timer::instance();
        const osg::Timer_t recordBegin = timer->tick();
        bool based = false;
        {
            CLOCKWORK_SCOPE("clockwork.record");
            const bool rebuilt = resizeTargets(size.width, size.height, packet.mColourFormat);
            resizeSlot(mSlots[index], size.width, size.height, index);
            if (packet.mReadGui)
                resizeSlot(mGuiSlots[index], size.width, size.height, index);
            resizeGui(size);
            buildPresent();
            if (mShaders.load(std::memory_order_relaxed) != nullptr && mPresent == VK_NULL_HANDLE)
                throw PreparationError{};
            if (packet.mKind != FrameKind::Game)
            {
                if (Shader::ShaderManager* const shaders = mShaders.load(std::memory_order_relaxed))
                {
                    const VkSampleCountFlagBits samples = mRenderer.device().caps().mSamples;
                    const VkFormat format = samples == VK_SAMPLE_COUNT_1_BIT ? swapchain.format() : mGuiSamples.mFormat;
                    if (!mGui->preparePipelines(*shaders, format, samples)
                        || !mStats->preparePipelines(*shaders, format, samples)
                        || !mBlit->preparePipelines(*shaders, VK_FORMAT_R8G8B8A8_UNORM)
                        || !mDebug->preparePipelines(*shaders, mColour.mFormat, mSceneDepth, packet.mDebug.mDraws))
                        throw PreparationError{};
                }
            }
            freezeView(packet, rebuilt);

            syncSlotSurface(packet.mSlotSurface);
            bool depthPrepass = false;
            GpuScene* const scene = mScene.load(std::memory_order_relaxed);
            if (scene != nullptr)
            {
                const Settings::EffectiveShading shading = Settings::vulkanShading();
                // Slot shares wait for the first live slot.
                scene->resizeDepthPyramid(mDepth, !packet.mSlotViews.empty() && packet.mLocal.mCount > 0,
                    packet.mLocal.mReach.x() > 1.f, shading.mUpgradeDivisor);
                LocalShadowState local = packet.mLocal;
                if (!packet.mSlotViews.empty() && resizeSlotAtlas(packet))
                {
                    local.mAtlas = mSlotAtlas.mView;
                    local.mCaster = mSlotCaster;
                }
                else
                    local.mCount = 0;
                scene->setLocalShadows(local);
                const bool cubes = resizeWorldAtlas(packet);
                // Bounce reads a room map per cube.
                const bool rooms = cubes && shading.mIndirectLight > 0.f;
                scene->setWorldShadows({ cubes ? mWorldAtlas.mView : VK_NULL_HANDLE, shading.mWorldCubes,
                    cubes && mWorldFine.mImage != VK_NULL_HANDLE ? mWorldFine.mView : VK_NULL_HANDLE,
                    rooms ? static_cast<std::uint32_t>(packet.mWorldLayerCap) : 0u,
                    rooms && mWorldFine.mImage != VK_NULL_HANDLE ? mWorldFine.mLayers : 0u });
                SunCascadeState cascades = resizeShadowMaps(packet);
                cascades.mFar = prepareFarShadow(packet);
                if (mFarFade > 0.f)
                    cascades.mFarPrevious = mFarMaps[mFarPrevious].mView;
                if (packet.mShadowDistance > 0.f)
                    cascades.mDistance = packet.mShadowDistance;
                cascades.mNormalOffset = Settings::shadows().mNormalOffsetDistance;
                cascades.mSoftness = shading.mSunShadowSoftness;
                // Interiors leave the sky colour unset.
                cascades.mBounce = packet.mScene.mWeather.mSkyColour.a() > 0.f;
                cascades.mGiSun = prepareGiSun(packet);
                cascades.mGiAlbedoHalf = static_cast<std::uint32_t>(mGiFront);
                if (cascades.mGiSun != VK_NULL_HANDLE)
                {
                    cascades.mGiSpace = shadowSpace(packet.mViews[packet.mMainView], mGiDrawn).mShadowSpace;
                    cascades.mGiToSun = giToSun(mGiDrawn);
                    const osg::Vec3d eye = osg::Matrixd::inverse(packet.mViews[packet.mMainView].mView).getTrans();
                    cascades.mGiEyeRays = eyeOnRays(mGiAnchor, eye, giToSun(mGiDrawn));
                    const double share
                        = osg::Timer::instance()->delta_s(mGiGlideStart, packet.mCullEnd) / sGiGlideSeconds;
                    mGiGliding = mGiGliding && share < 1.;
                    if (mGiGliding)
                    {
                        cascades.mGiOld = mGiMaps[1 - mGiFront].mView;
                        cascades.mGiOldSpace = shadowSpace(packet.mViews[packet.mMainView], mGiOld).mShadowSpace;
                        cascades.mGiOldToSun = giToSun(mGiOld);
                        cascades.mGiOldEyeRays = eyeOnRays(mGiOldAnchor, eye, giToSun(mGiOld));
                        cascades.mGiShare = static_cast<float>(std::max(share, 0.));
                    }
                }
                scene->setSunCascades(cascades);
                scene->setAmbientOcclusion(shading.mAmbientOcclusion, shading.mAmbientOcclusionStrength);
                // Game units of relief per unit of the setting.
                constexpr float reliefUnits = 4.f;
                const Settings::ShadersCategory& shaders = Settings::shaders();
                scene->setMaterialValues({ shaders.mPhysicalFalloffCap, shaders.mSurfaceRelief * reliefUnits,
                    Settings::effectiveWeather(Settings::values(), true).mBacklitFoliage });
                scene->setHeatHaze(!shading.mClassicParticles);
                const Settings::ClassicGroups classic = Settings::classicGroups(Settings::values(), true);
                scene->setLayerLight(!classic.mShadows || !classic.mWeather);
                // Devices without 64-bit atomics keep sorting.
                scene->setLayers(true, size.width, size.height, drawnDepth().mSamples);
                // Local lights ride the fog volume.
                scene->setVolumetricFog(packet.mVolumetricFog, packet.mFogQuality, packet.mFogGlowRadius);
                scene->setFogLighting(packet.mFirstPersonGlow, packet.mMeshlessLightShadows);
                scene->prepareWorldBounds(mWorldAtlas);
                scene->setActorOcclusion(packet.mCapsules);
                scene->setRipples(packet.mRipples.has_value() ? &*packet.mRipples : nullptr);
                scene->setCounting(packet.mStats.mCounts);
                // Only the capture's own packet takes its readbacks.
                if (packet.mCapture)
                {
                    scene->wantPyramid();
                    scene->wantTables();
                    scene->wantSlotGrid();
                }
                scene->setPassProfile(passProfile(packet, *scene));
                // Loading screens keep drawing while workers compile.
                scene->postTwins(packet.mKind != FrameKind::Game);
                if (packet.mKind != FrameKind::Game)
                {
                    scene->prepareCompute(drawnDepth().mSamples);
                    scene->prepareComposites();
                    scene->prepareStamp(mColour.mFormat, mDepth.mFormat);
                    if (!mRenderer.device().caps().mFloatBlend)
                        scene->prepareBlockerMarks(sampledDepthFormat(mRenderer.device()));
                }
                const bool eligible = packet.mClassicOcclusion && packet.mKind == FrameKind::Game
                    && !packet.mScene.mWireframe && !packet.mViews.empty() && !scene->compilingCompute()
                    && scene->twinsCurrent();
                bool occlusion = true;
                if (eligible)
                {
                    const auto& projection = packet.mViews[packet.mMainView].mProjection;
                    const std::array<double, 5> shape{ static_cast<double>(size.width),
                        static_cast<double>(size.height), static_cast<double>(drawnDepth().mSamples), projection(0, 0),
                        projection(1, 1) };
                    // Teleports and view shape changes start a fresh view.
                    if (shape != mOcclusionShape || packet.mPost.mChain.get() != mOcclusionPost
                        || (packet.mScene.mLodEye - mOcclusionEye).length2() > 4096.0 * 4096.0)
                    {
                        logOcclusion("view jump");
                        mOcclusion.reset();
                        mShadowSum = {};
                        mShadowFrames = {};
                        mOcclusionShape = shape;
                        mOcclusionPost = packet.mPost.mChain.get();
                    }
                    mOcclusionEye = packet.mScene.mLodEye;
                    occlusion = mOcclusion.next();
                }
                for (std::size_t bit = 0; bit < 4; ++bit)
                    mOcclusionTally[bit] += (packet.mOcclusionBusy >> bit) & 1;
                mOcclusionTally[4] += !eligible;
                SlotFrame& sample = mSlotFrames[index];
                sample.mHiZ = occlusion;
                sample.mOcclusionEpoch = mOcclusion.epoch();
                sample.mOcclusionSample = eligible && mOcclusion.counting()
                    && (packet.mOcclusionBusy & (OcclusionBuild | OcclusionPost)) == 0 && !packet.mCapture
                    && !packet.mReadGui && !packet.mReadback && !mDumping.load(std::memory_order_relaxed)
                    && !mVideo->mDue && !mRenderer.device().instance().fullDiagnostics();
                sample.mKeepsPrepass = packet.depthPrepass(true, false, shading);
                sample.mScreen
                    = static_cast<double>(size.width) * size.height * static_cast<double>(drawnDepth().mSamples);
                ring.countScopes(
                    sample.mOcclusionSample ? std::span(sCountedScopes) : std::span<const std::string_view>());
                scene->recordFrame(packet.mFrame, index, occlusion, sample.mKeepsPrepass || occlusion);
                depthPrepass = packet.depthPrepass(true, scene->occlusionSeeded(), shading);
                observeOcclusion(*scene);
            }

            mStats->prepare(packet.mStats);
            mGui->prepare(packet.mGui);
            mDebug->prepare(packet.mDebug);
            for (const osg::Texture* const dead : mViewTargets->sweep())
                mGui->forgetTarget(dead);
            prepassDepth(packet, size, depthPrepass);
            mPrecipitationActive = drawPrecipitation(packet);
            drawShadows(packet);
            drawFarShadow(packet);
            drawGiSun(packet);
            drawSlots(packet);
            drawWorldFaces(packet);
            if (scene != nullptr)
                scene->buildWorldBounds(mWorldWrites);
            measureWorldRooms(packet);
            const bool bounceReady = gatherLight(packet);
            softenWorldShadows(packet);
            shadeSlots(packet);
            drawSky(packet);
            volumetricFog(packet);
            drawOnDemand(packet);
            drawBlits(packet);
            drawReflection(packet, size);
            drawScene(packet, size);
            measureSun(packet);
            if (packet.mCapture)
                copyTargets(index, packet);
            recordVideoDepth(packet, index);
            if (image.has_value())
                based = blit(packet, *image, size, index,
                    mPost->record(packet.mPost,
                        { &mColour, &mOpaqueDepth, mNormals.mImage != VK_NULL_HANDLE ? &mNormals : nullptr, size,
                            mDistorts ? &mDistortion : nullptr,
                            scene != nullptr && scene->drawsFirstPerson() ? &mFirstPersonDepth : nullptr },
                        index),
                    bounceReady);
            else
                barrier(mRenderer.device().commands(), ring.commands(), mColour.mImage,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }

        releaseOverlays();
        if (!image.has_value())
        {
            CLOCKWORK_SCOPE("clockwork.submit");
            submitted(ring.submit({}, {}));
            mOpaqueDepthReady = true;
            if (mPrecipitationActive)
                mPrecipitationReady = true;
            mRenderer.noteFrame(std::nullopt);
            return;
        }

        VkSemaphoreSubmitInfo wait{};
        wait.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        wait.semaphore = swapchain.acquired(index);
        wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

        VkSemaphoreSubmitInfo signal{};
        signal.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
        signal.semaphore = swapchain.ready(*image);
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

        {
            CLOCKWORK_SCOPE("clockwork.submit");
            const std::uint64_t value = ring.submit({ &wait, 1 }, { &signal, 1 });
            submitted(value);
            mPreviousSubmit = std::exchange(mLastSubmit, value);
            if (packet.mPrepareMaterials)
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                if (packet.mMaterialScene == mScene.load(std::memory_order_relaxed))
                {
                    mMaterialScene = packet.mMaterialScene;
                    mMaterialRevision = packet.mMaterialRevision;
                }
            }
        }
        if (packet.mMainSpan > 0)
            mChains[mChain++ % mChains.size()] = packet.mMainSpan + timer->delta_s(recordBegin, timer->tick());
        if (mSlotFrames[index].mOcclusionSample)
        {
            // Twins or compute changed while recording.
            GpuScene* const scene = mScene.load(std::memory_order_relaxed);
            mSlotFrames[index].mOcclusionSample
                = scene != nullptr && !scene->compilingCompute() && scene->twinsCurrent();
        }
        mHistory.mReady = based;
        // Classic's Draw row: recording and submission.
        if (packet.mStats.mSpans)
        {
            const double begin = timer->delta_s(packet.mStats.mStartTick, recordBegin);
            mSlotFrames[index].mDrawBegin = begin;
            pushSpan(Resource::StatsSeries::Draw, packet.mFrame, begin,
                timer->delta_s(packet.mStats.mStartTick, timer->tick()));
        }
        mOpaqueDepthReady = true;
        if (mPrecipitationActive)
            mPrecipitationReady = true;
        {
            CLOCKWORK_SCOPE("clockwork.present");
            mPreviousPresent = mLastPresent;
            mLastPresent = swapchain.present(*image, signal.semaphore);
        }
        swapchain.displayIntervals(mDisplayIntervals);
        if (!mDisplayIntervals.empty())
            Diagnostics::setScopeSample(
                scopeSlot(sScanoutScope, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
                static_cast<std::int64_t>(mDisplayIntervals.back()));
        mFramePresented = true;
        mRenderer.noteFrame(swapchain.presentResult());
        mRecordSpan = timer->delta_s(recordBegin, timer->tick());
    }

    void FrameDriver::waitForDisplay(const FramePacket& packet)
    {
        Vulkan::Swapchain& swapchain = mRenderer.swapchain();
        const bool presentWait = mRenderer.device().caps().mPresentWait;
        const VkPresentModeKHR mode = swapchain.presentMode();
        // Mailbox standing in for adaptive vsync paces too.
        const bool vsync = mode == VK_PRESENT_MODE_FIFO_KHR || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR
            || (mode == VK_PRESENT_MODE_MAILBOX_KHR && swapchain.wantedMode() == Vulkan::PresentMode::FifoRelaxed);
        if (mFramePresented && startLate(vsync))
            return;
        if (!mFramePresented || !vsync)
        {
            mGate.store(mFramePresented ? Gate::Idle : Gate::Open, std::memory_order_relaxed);
            mLastDisplay = 0;
            return;
        }
        if (swapchain.builds() != mPeriodBuild)
        {
            mPeriodBuild = swapchain.builds();
            mPeriod = std::numeric_limits<double>::infinity();
            mLastDisplay = 0;
            mLateFrames = 0;
            mDeep = false;
            mDisplayLost = false;
        }
        const int refresh = mRenderer.refreshRate();
        const double period = refresh > 0 ? 1.0 / refresh : mPeriod;
        if (mDisplayLost)
        {
            CLOCKWORK_SCOPE("clockwork.wait");
            // Hidden: fence the GPU and probe for the display's return.
            mRenderer.ring().waitAll();
            mDisplayLost = !swapchain.waitForPresent(mPreviousPresent, sProbeNanoseconds);
            mGate.store(Gate::Open, std::memory_order_relaxed);
            mLastDisplay = 0;
            return;
        }
        if (mDeep)
        {
            // The whole chain, in busy times: spans count swapchain waits.
            const double work = packet.mCullSpan + mRecordSpan + mGpuBusy;
            // Mailbox's display delay is absent from the work estimate.
            mFitFrames = mode != VK_PRESENT_MODE_MAILBOX_KHR && work < sFitShare * period ? mFitFrames + 1 : 0;
            if (mFitFrames >= sFitFrames)
            {
                mDeep = false;
                mFitFrames = 0;
                mLastDisplay = 0;
            }
            const std::uint64_t previous = presentWait ? mPreviousPresent : mPreviousSubmit;
            if (previous == 0)
            {
                mGate.store(Gate::Open, std::memory_order_relaxed);
                return;
            }
            const DisplayWait wait = displayWait(presentWait, true);
            {
                // Two deep: the previous frame reaches the display first.
                CLOCKWORK_SCOPE("clockwork.wait");
                if (wait == DisplayWait::PreviousDone)
                {
                    // The fence fallback keeps one frame on the GPU.
                    if (!mRenderer.ring().finish(previous))
                    {
                        mGate.store(Gate::Open, std::memory_order_relaxed);
                        return;
                    }
                }
                else if (!swapchain.waitForPresent(previous, sDisplayNanoseconds))
                {
                    mDisplayLost = true;
                    mLastDisplay = 0;
                    mGate.store(Gate::Open, std::memory_order_relaxed);
                    return;
                }
            }
            const osg::Timer* const timer = osg::Timer::instance();
            const double shown = timer->delta_s(packet.mStats.mStartTick, timer->tick());
            if (mLastDisplay > 0)
                Diagnostics::setScopeSample(
                    scopeSlot(sIntervalScope, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
                    static_cast<std::int64_t>((shown - mLastDisplay) * 1e9));
            mLastDisplay = shown;
            // Behind a display wait, culling overlaps recording.
            mGate.store(cullsAhead(wait) ? Gate::Queue : Gate::Idle, std::memory_order_relaxed);
            return;
        }
        const osg::Timer* const timer = osg::Timer::instance();
        double shown = 0;
        {
            CLOCKWORK_SCOPE("clockwork.wait");
            // The fence fallback: FIFO paces the next acquire.
            if (displayWait(presentWait, false) == DisplayWait::Idle)
                mRenderer.ring().waitAll();
            else if (!swapchain.waitForPresent(mLastPresent, sDisplayNanoseconds))
            {
                mDisplayLost = true;
                mGate.store(Gate::Open, std::memory_order_relaxed);
                mLastDisplay = 0;
                return;
            }
            shown = timer->delta_s(packet.mStats.mStartTick, timer->tick());
        }
        const double cullEnd = timer->delta_s(packet.mStats.mStartTick, packet.mCullEnd);
        if (presentWait)
            Diagnostics::setScopeSample(
                scopeSlot(sDisplayScope, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
                static_cast<std::int64_t>((shown - cullEnd) * 1e9));
        if (mLastDisplay > 0)
        {
            const double interval = shown - mLastDisplay;
            Diagnostics::setScopeSample(
                scopeSlot(sIntervalScope, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
                static_cast<std::int64_t>(interval * 1e9));
            // Fence times are no display times.
            if (presentWait && interval >= sBurstSeconds)
                mPeriod = std::min(mPeriod, interval);
            // Missed vblanks: recording or the GPU is the limit.
            if (missedVblanks(mLateFrames, interval, period))
            {
                mDeep = true;
                mFitFrames = 0;
            }
        }
        mLastDisplay = shown;
        mGate.store(Gate::Idle, std::memory_order_relaxed);
    }

    bool FrameDriver::startLate(bool vsync)
    {
        const int refresh = mRenderer.refreshRate();
        const double period = !vsync ? 0 : refresh > 0 ? 1.0 / refresh : mPeriod;
        // The slowest recent chain keeps the GPU fed.
        const double chain = *std::max_element(mChains.begin(), mChains.end());
        const std::optional<double> delay = startDelay(mGpuSpan, chain, period, mBoundFrames >= sBoundFrames);
        mBoundFrames = delay.has_value() ? mBoundFrames + 1 : 0;
        if (mBoundFrames < sBoundFrames || mPreviousSubmit == 0)
        {
            mLead = 0;
            return false;
        }
        {
            // The GPU runs this frame, queued behind the previous.
            CLOCKWORK_SCOPE("clockwork.wait");
            if (!mRenderer.ring().finish(mPreviousSubmit))
            {
                mGate.store(Gate::Open, std::memory_order_relaxed);
                return true;
            }
        }
        // A predicted cell load queues one frame ahead.
        mLead = startLead(mLead, mGpuSpan, *delay, mLoadNear.load(std::memory_order_relaxed));
        const osg::Timer* const timer = osg::Timer::instance();
        const auto ticks = static_cast<osg::Timer_t>((*delay - mLead) / timer->getSecondsPerTick());
        mStartAt.store(timer->tick() + ticks, std::memory_order_relaxed);
        // Display pacing starts its intervals over.
        mLastDisplay = 0;
        mGate.store(Gate::Start, std::memory_order_relaxed);
        return true;
    }

    void FrameDriver::drawSky(const FramePacket& packet)
    {
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (mSky.mImage == VK_NULL_HANDLE || scene == nullptr)
            return;
        Vulkan::FrameRing& ring = mRenderer.ring();
        const VkCommandBuffer commands = ring.commands();
        const ViewDesc& main = packet.mViews[packet.mMainView];
        const VkExtent2D size{ mSky.mWidth, mSky.mHeight };

        barrier(mRenderer.device().commands(), commands, mSky.mImage, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        const VkClearColorValue clear{ { main.mClearColour.x(), main.mClearColour.y(), main.mClearColour.z(),
            main.mClearColour.w() } };
        const VkRenderingAttachmentInfo colour
            = Vulkan::colourAttachment(mSky.mView, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, clear);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(size, &colour, 1);

        ring.beginTimestamp("gpu.sky");
        mRenderer.device().commands().beginRendering(commands, &rendering);
        Vulkan::setFlippedViewport(commands, size);
        Clockwork::DrawPass pass;
        pass.mScene = packet.mScene;
        pass.mColourFormat = mSky.mFormat;
        pass.mWidth = size.width;
        pass.mHeight = size.height;
        pass.mSimulationTime = packet.mSimulationTime;
        pass.mCamera = main.mCamera.get();
        setDepthInputs(pass, packet);
        pass.mSkyOnly = true;
        scene->draw(pass);
        mRenderer.device().commands().endRendering(commands);
        ring.endTimestamp();

        barrier(mRenderer.device().commands(), commands, mSky.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    void FrameDriver::drawOnDemand(const FramePacket& packet)
    {
        for (const ViewDesc& view : packet.mViews)
            if (view.mOnDemand || view.mBlit)
                for (const AttachmentDesc& attachment : view.mAttachments)
                    if (attachment.mPoint == osg::Camera::COLOR_BUFFER && attachment.mTexture != nullptr)
                        mViewTargets->request(
                            *attachment.mTexture, *view.mRequest, view.mOnDemand && view.mDeferrals == 0);
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (scene == nullptr)
            return;
        Vulkan::FrameRing& ring = mRenderer.ring();
        bool timed = false;
        const auto defer = [&](const ViewDesc& view) {
            const std::lock_guard<std::mutex> lock(mMutex);
            mDeferred.push_back({ view.mRequest, view.mRequestScene, view.mDeferrals + 1 });
        };
        for (const ViewDesc& view : packet.mViews)
        {
            if (!view.mOnDemand)
                continue;
            const auto colour = std::find_if(
                view.mAttachments.begin(), view.mAttachments.end(), [](const AttachmentDesc& attachment) {
                    return attachment.mPoint == osg::Camera::COLOR_BUFFER && attachment.mTexture != nullptr;
                });
            if (!mViewTargets->next(*colour->mTexture, *view.mRequest))
            {
                if (mViewTargets->pending(colour->mTexture.get(), view.mRequest.get()))
                    defer(view);
                continue;
            }
            const std::optional<unsigned> slice = scene->viewSlice(view.mCamera.get());
            if (!slice.has_value())
            {
                defer(view);
                continue;
            }
            DrawPass pass;
            pass.mScene = packet.mScene;
            pass.mScene.mPipelines = PipelineMode::Async;
            pass.mColourFormat = mColour.mFormat;
            pass.mDepthFormat = mDepth.mFormat;
            pass.mSimulationTime = packet.mSimulationTime;
            pass.mSky = mSky.mView;
            pass.mCamera = view.mCamera.get();
            pass.mUniforms = view.mUniforms;
            pass.mViewSlice = *slice;
            // GL's row order flips the winding.
            pass.mMirrored = !view.mMirrored;
            pass.mX = view.mX;
            pass.mY = view.mY;
            pass.mWidth = static_cast<std::uint32_t>(std::max(view.mWidth, 0));
            pass.mHeight = static_cast<std::uint32_t>(std::max(view.mHeight, 0));
            if (!prepareView(*scene, pass) || packet.mProbe)
            {
                defer(view);
                continue;
            }
            const ViewTarget& target
                = mViewTargets->acquire(*colour->mTexture, static_cast<std::uint32_t>(colour->mWidth),
                    static_cast<std::uint32_t>(colour->mHeight), mColour.mFormat, mDepth.mFormat);
            VkClearColorValue clear{};
            for (int channel = 0; channel < 4; ++channel)
                clear.float32[channel] = view.mClearColour[channel];
            if (!std::exchange(timed, true))
                ring.beginTimestamp("gpu.views");
            bool complete = false;
            drawViewPass(mRenderer.device().commands(), ring.commands(), *scene, target, pass, clear, &complete);
            if (!complete)
                throw PreparationError{};
            mViewTargets->finish(*colour->mTexture, *view.mRequest);
            mGui->registerTarget(colour->mTexture.get(), target.mColour);
        }
        if (timed)
            ring.endTimestamp();
    }

    void FrameDriver::drawBlits(const FramePacket& packet)
    {
        Shader::ShaderManager* const shaders = mShaders.load(std::memory_order_relaxed);
        if (shaders == nullptr)
            return;
        Vulkan::FrameRing& ring = mRenderer.ring();
        bool timed = false;
        const auto defer = [&](const ViewDesc& view) {
            const std::lock_guard<std::mutex> lock(mMutex);
            mDeferred.push_back({ view.mRequest, view.mRequestScene, view.mDeferrals + 1 });
        };
        for (const ViewDesc& view : packet.mViews)
        {
            if (!view.mBlit)
                continue;
            const auto colour = std::find_if(
                view.mAttachments.begin(), view.mAttachments.end(), [](const AttachmentDesc& attachment) {
                    return attachment.mPoint == osg::Camera::COLOR_BUFFER && attachment.mTexture != nullptr;
                });
            if (!mViewTargets->next(*colour->mTexture, *view.mRequest))
            {
                if (mViewTargets->pending(colour->mTexture.get(), view.mRequest.get()))
                    defer(view);
                continue;
            }
            if (!readyBlits(view, *mViewTargets, *mGui))
            {
                defer(view);
                continue;
            }
            const ViewTarget& target
                = mViewTargets->acquire(*colour->mTexture, static_cast<std::uint32_t>(colour->mWidth),
                    static_cast<std::uint32_t>(colour->mHeight), VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED);
            if (!std::exchange(timed, true))
                ring.beginTimestamp("gpu.blits");
            if (!mBlit->draw(view, target, !mViewTargets->initialized(colour->mTexture.get()), *mGui, *shaders))
                throw PreparationError{};
            mViewTargets->finish(*colour->mTexture, *view.mRequest);
            mGui->registerTarget(colour->mTexture.get(), target.mColour);
            if (colour->mImage != nullptr)
                mBlit->read(view, target, *colour->mImage);
        }
        if (timed)
            ring.endTimestamp();
    }

    void FrameDriver::freezeView(const FramePacket& packet, bool rebuilt)
    {
        if (packet.mFreeze == nullptr || mLastShown.mImage == VK_NULL_HANDLE)
            return;
        // After a loading frame or a rebuild, the picture stays.
        const ViewTarget* const kept = mViewTargets->find(packet.mFreeze.get());
        const bool keep = (!mLastShownGame || rebuilt) && kept != nullptr;
        const bool stale = rebuilt || (mLastShownColour && mLastShown.mImage != mColour.mImage);
        const char* took = "takes";
        if (keep)
            took = "keeps";
        else if (stale)
            took = "skips";
        Log(Debug::Verbose) << "Loading screen " << took << " frame " << packet.mFrame;
        if (keep)
        {
            mGui->registerTarget(packet.mFreeze.get(), kept->mColour,
                mGui->targetIsDisplayEncoded(packet.mFreeze.get()));
            return;
        }
        // A rebuild freed the image the present sampled.
        if (stale)
            return;
        const Vulkan::ImageHandle& source = mLastShown;
        // Blended terrain layers leave alpha under one.
        const ViewTarget& target = mViewTargets->acquire(
            *packet.mFreeze, source.mWidth, source.mHeight, source.mFormat, VK_FORMAT_UNDEFINED, true);
        mGui->registerTarget(packet.mFreeze.get(), target.mColour);

        const VkCommandBuffer commands = mRenderer.ring().commands();
        const std::array before{
            makeBarrier(source.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT),
            makeBarrier(target.mColour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_NONE,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT),
        };
        mRenderer.device().commands().barrier(commands, before);

        const std::int32_t width = static_cast<std::int32_t>(source.mWidth);
        const std::int32_t height = static_cast<std::int32_t>(source.mHeight);
        VkImageBlit2 region = Vulkan::imageBlit({ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { width, height, 1 },
            { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { width, mLastShownColour ? 0 : height, 1 });
        // GL rows: post output has them, the colour flips.
        region.dstOffsets[0] = { 0, mLastShownColour ? height : 0, 0 };
        mRenderer.device().commands().blitImage(commands, source.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            target.mColour.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region, VK_FILTER_NEAREST);

        const std::array after{
            makeBarrier(source.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            makeBarrier(target.mColour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        mRenderer.device().commands().barrier(commands, after);
    }

    bool FrameDriver::copyFrameToTexture(const osg::Texture* texture, unsigned int frame, bool afterGui)
    {
        quiesce();
        if (texture == nullptr || !mRenderer.swapchain().readable())
            return false;
        if (mLastQueuedFrame.has_value())
        {
            // Unsigned distance also accepts the next frame when the counter wraps.
            const unsigned int distance = frame - *mLastQueuedFrame;
            if (distance == 0 || distance > std::numeric_limits<unsigned int>::max() / 2)
                return false;
        }
        mFrameCopy = FrameCopy{ texture, frame, afterGui };
        return true;
    }

    void FrameDriver::copyPresentedFrame(const FramePacket& packet, std::uint32_t image, VkExtent2D size)
    {
        if (!packet.mFrameCopy.has_value() || packet.mFrameCopy->mFrame != packet.mFrame)
            return;
        const FrameCopy& request = *packet.mFrameCopy;
        const Vulkan::Swapchain& swapchain = mRenderer.swapchain();
        if (!swapchain.readable())
            return;
        const ViewTarget& target = mViewTargets->acquire(*request.mTexture, size.width, size.height,
            swapchain.format(), VK_FORMAT_UNDEFINED, true);
        // The presented image already includes the window's gamma and contrast.
        mGui->registerTarget(request.mTexture.get(), target.mColour, true);
        const VkCommandBuffer commands = mRenderer.ring().commands();
        const Vulkan::Commands& dispatch = mRenderer.device().commands();
        const VkImage source = swapchain.image(image);
        const std::array before{
            makeBarrier(source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT),
            makeBarrier(target.mColour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_NONE, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT),
        };
        dispatch.barrier(commands, before);
        const auto width = static_cast<std::int32_t>(size.width);
        const auto height = static_cast<std::int32_t>(size.height);
        VkImageBlit2 region = Vulkan::imageBlit({ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { width, height, 1 },
            { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { width, 0, 1 });
        // MyGUI's existing loading-screen UVs expect OpenGL bottom-up rows.
        region.dstOffsets[0] = { 0, height, 0 };
        dispatch.blitImage(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, target.mColour.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region, VK_FILTER_NEAREST);
        const std::array after{
            makeBarrier(source, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
            makeBarrier(target.mColour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
        };
        dispatch.barrier(commands, after);
    }

    void FrameDriver::drawReflection(const FramePacket& packet, VkExtent2D size)
    {
        mReflectionMap = VK_NULL_HANDLE;
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (scene == nullptr || !packet.mReflectionView.has_value())
            return;
        const ViewDesc& view = packet.mViews[*packet.mReflectionView];
        const auto colour
            = std::find_if(view.mAttachments.begin(), view.mAttachments.end(), [](const AttachmentDesc& attachment) {
                  return attachment.mPoint == osg::Camera::COLOR_BUFFER && attachment.mTexture != nullptr
                      && attachment.mWidth > 0 && attachment.mHeight > 0;
              });
        if (colour == view.mAttachments.end())
            return;
        // Skip the reflection when no bucket samples it.
        DrawPass reader;
        reader.mCamera = packet.mViews[packet.mMainView].mCamera.get();
        reader.mPhase = DrawPhase::AfterResolve;
        if (!scene->readsPassInput(reader, Vulkan::Bindings::sPassReflection))
            return;

        const VkExtent2D extent = reflectionExtent(
            { static_cast<std::uint32_t>(colour->mWidth), static_cast<std::uint32_t>(colour->mHeight) }, size);
        const ViewTarget& target
            = mViewTargets->acquire(*colour->mTexture, extent.width, extent.height, mColour.mFormat, mDepth.mFormat);
        DrawPass pass;
        pass.mScene = packet.mScene;
        pass.mColourFormat = mColour.mFormat;
        pass.mDepthFormat = target.mDepth.mFormat;
        pass.mSimulationTime = packet.mSimulationTime;
        pass.mSky = mSky.mView;
        pass.mCamera = view.mCamera.get();
        pass.mReflection = true;
        pass.mMirrored = view.mMirrored;
        pass.mClipPlane = view.mClipPlane;
        // Cluster tiles use the pass size, smaller than the texture.
        const std::vector<ViewUniform> uniforms = fitScreenRes(view.mUniforms, extent);
        pass.mUniforms = uniforms;
        VkClearColorValue clear{};
        for (int channel = 0; channel < 4; ++channel)
            clear.float32[channel] = view.mClearColour[channel];

        Vulkan::FrameRing& ring = mRenderer.ring();
        scene->suppressReflection(view.mCamera.get());
        ring.beginTimestamp("gpu.reflection");
        drawViewPass(mRenderer.device().commands(), ring.commands(), *scene, target, pass, clear);
        ring.endTimestamp();
        mReflectionMap = target.mColour.mView;
    }

    bool FrameDriver::drawPrecipitation(const FramePacket& packet)
    {
        if (!packet.mPrecipitationView.has_value())
            return false;
        const ViewDesc& view = packet.mViews[*packet.mPrecipitationView];
        if (!resizePrecipitation(view))
            return false;

        Clockwork::DrawPass pass;
        pass.mScene = packet.mScene;
        pass.mDepthFormat = mPrecipitationDepth.mFormat;
        pass.mWidth = mPrecipitationDepth.mWidth;
        pass.mHeight = mPrecipitationDepth.mHeight;
        pass.mSimulationTime = packet.mSimulationTime;
        pass.mCamera = view.mCamera.get();
        pass.mProjectionCorrected = view.mProjectionCorrected;
        pass.mPrecipitation = true;

        Vulkan::FrameRing& ring = mRenderer.ring();
        ring.beginTimestamp("gpu.precipitation");
        drawDepthPass(mRenderer.device().commands(), ring.commands(), mScene.load(std::memory_order_relaxed),
            mPrecipitationDepth, pass, mPrecipitationReady, 0.f);
        ring.endTimestamp();
        return true;
    }

    SunCascadeState FrameDriver::resizeShadowMaps(const FramePacket& packet)
    {
        SunCascadeState state;
        state.mBlockerColour = blockerFormat(mRenderer.device().caps()) != VK_FORMAT_UNDEFINED;
        for (std::size_t cascade = 0; cascade < packet.mShadowViews.size(); ++cascade)
        {
            const std::optional<std::size_t>& index = packet.mShadowViews[cascade];
            const bool drawn = index.has_value() && resizeShadow(packet.mViews[*index], cascade);
            if (drawn)
                state.mDepth[cascade] = mShadowMaps[cascade].mView;
            // Only interiors keep blocker maps.
            if (fitBlockerMap(mRenderer.device(), mRenderer.ring().commands(), mShadowMaps[cascade],
                    mShadowBlockers[cascade], drawn && packet.mViews[*index].mSunBlockers))
                state.mBlockers[cascade] = mShadowBlockers[cascade].mView;
        }
        return state;
    }

    void FrameDriver::drawShadows(const FramePacket& packet)
    {
        Vulkan::FrameRing& ring = mRenderer.ring();
        mCascadeDrawn = {};
        mSunCasters = false;
        for (std::size_t cascade = 0; cascade < packet.mShadowViews.size(); ++cascade)
        {
            if (!packet.mShadowViews[cascade].has_value())
                continue;
            const ViewDesc& view = packet.mViews[*packet.mShadowViews[cascade]];
            if (!resizeShadow(view, cascade))
            {
                // An undrawn map keeps older content.
                mSunCasters = true;
                continue;
            }
            const Vulkan::ImageHandle& target = mShadowMaps[cascade];

            Clockwork::DrawPass pass;
            pass.mScene = packet.mScene;
            pass.mDepthFormat = target.mFormat;
            pass.mWidth = target.mWidth;
            pass.mHeight = target.mHeight;
            pass.mSimulationTime = packet.mSimulationTime;
            pass.mCamera = view.mCamera.get();
            pass.mShadowMap = static_cast<unsigned>(cascade);
            pass.mProjection = view.mProjection;
            pass.mCasting = shadowCasting();
            if (view.mSunBlockers)
                pass.mSunBlockerMargin = sunBlockerMargin();

            ring.beginTimestamp("gpu.shadow");
            GpuScene* const scene = mScene.load(std::memory_order_relaxed);
            mCascadeDrawn[cascade]
                = drawDepthPass(mRenderer.device().commands(), ring.commands(), scene, target, pass, true, 1.f);
            mSunCasters = mSunCasters || (scene != nullptr && scene->castersRecorded());
            // Blockers take no bias and read the casters.
            if (view.mSunBlockers && mShadowBlockers[cascade].mImage != VK_NULL_HANDLE)
                drawBlockerPass(mRenderer.device().commands(), ring.commands(), mScene.load(std::memory_order_relaxed),
                    target, mShadowBlockers[cascade], pass);
            ring.endTimestamp();
        }
    }

    float farShadowFade(float weight, double elapsed, int tile)
    {
        weight = std::max(0.f, weight - static_cast<float>(elapsed / 0.25));
        if (tile >= 0)
        {
            constexpr int tiles = SceneUtil::FarShadowMap::sTiles * SceneUtil::FarShadowMap::sTiles;
            weight = std::min(weight, static_cast<float>(tiles - tile - 1) / tiles);
        }
        return weight;
    }

    VkImageView FrameDriver::prepareFarShadow(const FramePacket& packet)
    {
        const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        double elapsed = now - mFarStamp;
        mFarStamp = now;
        // Promote before this frame's sets bind the map.
        if (std::exchange(mFarPromote, false))
        {
            mFarFade = mFarReady ? 1.f : 0.f;
            elapsed = 0.;
            mFarOld = mFarDrawn;
            const std::size_t oldest = mFarPrevious;
            mFarPrevious = mFarFront;
            mFarFront = mFarBack;
            mFarBack = oldest;
            mFarDrawn = mFarNext;
            mFarReady = true;
            mFarCompleted.store(mFarCycle, std::memory_order_relaxed);
            mFarTiles = 0;
        }
        const int tile = packet.mFarView ? packet.mViews[*packet.mFarView].mFar->mTile : -1;
        mFarFade = farShadowFade(mFarFade, elapsed, tile);
        if (packet.mFarView.has_value())
        {
            const std::uint32_t size = static_cast<std::uint32_t>(packet.mViews[*packet.mFarView].mWidth);
            if (mFarMaps[0].mWidth != size)
            {
                const Vulkan::Device& device = mRenderer.device();
                device.waitIdle();
                Vulkan::TargetOptions options;
                options.mFormat = sampledDepthFormat(device);
                options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
                options.mWidth = size;
                options.mHeight = size;
                for (Vulkan::ImageHandle& far : mFarMaps)
                {
                    Vulkan::resetTarget(device, far);
                    far = Vulkan::createTarget(device, options, "far shadow map");
                    clearDepth(mRenderer.device().commands(), mRenderer.ring().commands(), far);
                }
                mFarReady = false;
                mFarPromote = false;
                mFarTiles = 0;
                mFarCompleted.store(0, std::memory_order_relaxed);
                mFarFade = 0.f;
            }
            // A whole map draws into the front this frame reads.
            if (tile == SceneUtil::FarShadowMap::sWhole)
            {
                const FarTile& whole = *packet.mViews[*packet.mFarView].mFar;
                const std::size_t oldest = mFarPrevious;
                mFarPrevious = mFarFront;
                mFarFront = mFarBack;
                mFarBack = oldest;
                mFarFade = 0.f;
                mFarDrawn.mView = packet.mViews[*packet.mFarView].mView;
                mFarDrawn.mProjection = whole.mProjection;
                mFarReady = true;
                mFarPromote = false;
                mFarCycle = whole.mCycle;
                mFarTiles = 0;
                mFarCompleted.store(whole.mCycle, std::memory_order_relaxed);
            }
        }
        return mFarReady ? mFarMaps[mFarFront].mView : VK_NULL_HANDLE;
    }

    void FrameDriver::drawFarShadow(const FramePacket& packet)
    {
        // Without a scene nothing sized the maps.
        if (!packet.mFarView.has_value() || mFarMaps[0].mImage == VK_NULL_HANDLE)
            return;
        const ViewDesc& view = packet.mViews[*packet.mFarView];
        const FarTile& tile = *view.mFar;
        const bool whole = tile.mTile == SceneUtil::FarShadowMap::sWhole;
        const VkRect2D area = farTileArea(mFarMaps[0].mWidth, tile.mTile);
        const std::uint32_t size = mFarMaps[0].mWidth;
        Clockwork::DrawPass pass;
        pass.mScene = packet.mScene;
        pass.mDepthFormat = mFarMaps[0].mFormat;
        pass.mWidth = size;
        pass.mHeight = size;
        pass.mSimulationTime = packet.mSimulationTime;
        pass.mCamera = view.mCamera.get();
        pass.mFarShadow = true;
        pass.mProjection = tile.mProjection;
        pass.mCasting = shadowCasting();
        if (mFarCycle != tile.mCycle)
        {
            mFarCycle = tile.mCycle;
            mFarTiles = 0;
        }
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        pass.mScene.mPipelines = PipelineMode::Probe;
        bool complete = false;
        if (scene != nullptr)
            scene->draw(pass, &complete);
        Vulkan::FrameRing& ring = mRenderer.ring();
        bool drawn = false;
        if (complete)
        {
            pass.mScene.mPipelines = PipelineMode::Async;
            ring.beginTimestamp("gpu.farshadow");
            drawn = drawDepthPass(mRenderer.device().commands(), ring.commands(), scene,
                mFarMaps[whole ? mFarFront : mFarBack], pass, true, 1.f, &area);
            ring.endTimestamp();
        }
        if (!drawn)
        {
            // Receivers read an empty map, never a stale one.
            if (whole)
                clearDepth(mRenderer.device().commands(), ring.commands(), mFarMaps[mFarFront]);
            const std::lock_guard<std::mutex> lock(mMutex);
            mFarRetries.push_back(packet.mFrame);
            return;
        }
        if (whole)
            return;
        mFarTiles |= 1u << tile.mTile;
        constexpr std::uint32_t tiles = SceneUtil::FarShadowMap::sTiles;
        constexpr unsigned int allTiles = (1u << (tiles * tiles)) - 1;
        if (mFarTiles != allTiles)
            return;
        mFarPromote = true;
        mFarNext.mView = view.mView;
        mFarNext.mProjection = tile.mProjection;
    }

    VkImageView FrameDriver::prepareGiSun(const FramePacket& packet)
    {
        const osg::Vec3d eye = osg::Matrixd::inverse(packet.mViews[packet.mMainView].mView).getTrans();
        // New maps rotate rays round the eye, keeping nearby ones.
        const auto anchor = [&] {
            mGiAnchor = mGiAnchored ? moveRayAnchor(mGiAnchor, eye, giToSun(mGiDrawn)) : eye;
            mGiAnchored = true;
        };
        // Promote before this frame's sets bind the map.
        if (std::exchange(mGiPromote, false))
        {
            // Sun rays glide off a whole replaced map.
            mGiGliding = mGiReady;
            mGiOld = mGiDrawn;
            mGiOldAnchor = mGiAnchor;
            mGiGlideStart = packet.mCullEnd;
            anchor();
            mGiFront = 1 - mGiFront;
            mGiDrawn = mGiNext;
            mGiReady = true;
        }
        if (packet.mGiSunView.has_value())
        {
            const std::uint32_t size = static_cast<std::uint32_t>(packet.mViews[*packet.mGiSunView].mWidth);
            if (mGiMaps[0].mWidth != size)
            {
                const Vulkan::Device& device = mRenderer.device();
                device.waitIdle();
                Vulkan::TargetOptions options;
                options.mFormat = sampledDepthFormat(device);
                options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
                options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
                options.mWidth = size;
                options.mHeight = size;
                for (Vulkan::ImageHandle& gi : mGiMaps)
                {
                    Vulkan::resetTarget(device, gi);
                    gi = Vulkan::createTarget(device, options, "GI sun map");
                    clearDepth(mRenderer.device().commands(), mRenderer.ring().commands(), gi);
                }
                mGiReady = false;
                mGiTiles = 0;
                mGiAnchored = false;
            }
            // Tiles draw over the replaced map.
            mGiGliding = false;
            // A whole map draws into the front sun rays read.
            const FarTile& tile = *packet.mViews[*packet.mGiSunView].mGiSun;
            if (tile.mTile == SceneUtil::FarShadowMap::sWhole)
            {
                anchor();
                mGiFront = 1 - mGiFront;
                mGiDrawn.mView = packet.mViews[*packet.mGiSunView].mView;
                mGiDrawn.mProjection = tile.mProjection;
                mGiReady = true;
                mGiPromote = false;
                mGiCycle = tile.mCycle;
                mGiTiles = 0;
            }
        }
        return mGiReady ? mGiMaps[mGiFront].mView : VK_NULL_HANDLE;
    }

    void FrameDriver::drawGiSun(const FramePacket& packet)
    {
        if (!packet.mGiSunView.has_value() || mGiMaps[0].mImage == VK_NULL_HANDLE)
            return;
        const ViewDesc& view = packet.mViews[*packet.mGiSunView];
        const FarTile& tile = *view.mGiSun;
        const bool whole = tile.mTile == SceneUtil::FarShadowMap::sWhole;
        // The whole map is the front already.
        const std::size_t target = whole ? mGiFront : 1 - mGiFront;
        const std::uint32_t size = mGiMaps[0].mWidth;
        const VkRect2D area = farTileArea(size, tile.mTile);
        Clockwork::DrawPass pass;
        pass.mScene = packet.mScene;
        pass.mDepthFormat = mGiMaps[0].mFormat;
        pass.mWidth = size;
        pass.mHeight = size;
        pass.mSimulationTime = packet.mSimulationTime;
        pass.mCamera = view.mCamera.get();
        pass.mGiSun = true;
        pass.mProjection = tile.mProjection;
        pass.mCasting = shadowCasting();
        if (mGiCycle != tile.mCycle)
        {
            mGiCycle = tile.mCycle;
            mGiTiles = 0;
        }
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        pass.mScene.mPipelines = PipelineMode::Probe;
        bool complete = false;
        if (scene != nullptr)
            scene->draw(pass, &complete);
        if (!complete)
        {
            // Sun rays find no surface, never a stale one.
            if (whole)
                clearDepth(mRenderer.device().commands(), mRenderer.ring().commands(), mGiMaps[target]);
            const std::lock_guard<std::mutex> lock(mMutex);
            mGiRetries.push_back(packet.mFrame);
            return;
        }
        pass.mScene.mPipelines = PipelineMode::Async;
        // A cycle's first tile empties its half of the cells.
        const std::uint32_t half = static_cast<std::uint32_t>(target);
        if (size >= Clockwork::sAlbedoSunSide && scene->albedoReady()
            && (mGiTiles != 0 || scene->clearAlbedo(half * Clockwork::sAlbedoSunHalf, Clockwork::sAlbedoSunHalf)))
        {
            pass.mAlbedoStride = size / Clockwork::sAlbedoSunSide;
            pass.mAlbedoFirst = half * Clockwork::sAlbedoSunHalf;
            pass.mAlbedoRow = Clockwork::sAlbedoSunSide;
        }
        Vulkan::FrameRing& ring = mRenderer.ring();
        // Sun rays may still read the map this tile overwrites.
        // Earlier tiles' colour cells come before this one's.
        mRenderer.device().commands().barrier(ring.commands(),
            Vulkan::memoryBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT
                    | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT));
        ring.beginTimestamp("gpu.gisun");
        const bool drawn = drawDepthPass(
            mRenderer.device().commands(), ring.commands(), scene, mGiMaps[target], pass, true, 1.f, &area);
        ring.endTimestamp();
        if (!drawn)
        {
            if (whole)
                clearDepth(mRenderer.device().commands(), ring.commands(), mGiMaps[target]);
            const std::lock_guard<std::mutex> lock(mMutex);
            mGiRetries.push_back(packet.mFrame);
            return;
        }
        if (whole)
            return;
        mGiTiles |= 1u << tile.mTile;
        constexpr std::uint32_t tiles = SceneUtil::FarShadowMap::sTiles;
        constexpr unsigned int allTiles = (1u << (tiles * tiles)) - 1;
        if (mGiTiles != allTiles)
            return;
        mGiPromote = true;
        mGiNext.mView = view.mView;
        mGiNext.mProjection = tile.mProjection;
    }

    bool FrameDriver::resizeShadow(const ViewDesc& view, std::size_t cascade)
    {
        const AttachmentDesc* const found = depthAttachment(view);
        if (found == nullptr)
            return false;

        const std::uint32_t width = static_cast<std::uint32_t>(found->mWidth);
        const std::uint32_t height = static_cast<std::uint32_t>(found->mHeight);
        Vulkan::ImageHandle& target = mShadowMaps[cascade];
        if (target.mImage != VK_NULL_HANDLE && target.mWidth == width && target.mHeight == height)
            return true;

        const Vulkan::Device& device = mRenderer.device();
        const VkFormat format = sampledDepthFormat(device);
        device.waitIdle();
        Vulkan::resetTarget(device, target);
        target = Vulkan::createTarget(device, cascadeOptions(format, width, height), "shadow cascade");
        clearDepth(mRenderer.device().commands(), mRenderer.ring().commands(), target);
        return true;
    }

    bool FrameDriver::resizeSlotAtlas(const FramePacket& packet)
    {
        const ViewDesc& first = packet.mViews[packet.mSlotViews.front()];
        if (first.mWidth <= 0 || first.mShadowRows <= 0)
            return false;
        const std::uint32_t width = static_cast<std::uint32_t>(first.mWidth) * Vulkan::Bindings::sShadowColumns;
        const std::uint32_t height = static_cast<std::uint32_t>(first.mWidth * first.mShadowRows);
        if (mSlotAtlas.mImage != VK_NULL_HANDLE && mSlotAtlas.mWidth == width && mSlotAtlas.mHeight == height)
            return true;

        const Vulkan::Device& device = mRenderer.device();
        const VkFormat format = sampledDepthFormat(device);
        device.waitIdle();
        Vulkan::destroyViews(device, mSlotLayers);
        Vulkan::destroyViews(device, std::span<VkImageView>(&mSlotCaster, 1));
        Vulkan::resetTarget(device, mSlotAtlas);

        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = width;
        options.mHeight = height;
        options.mLayers = Vulkan::Bindings::sShadowPasses;
        mSlotAtlas = Vulkan::createTarget(device, options, "shadow slot atlas");
        for (std::uint32_t layer = 0; layer < mSlotLayers.size(); ++layer)
            mSlotLayers[layer] = Vulkan::createView(device, mSlotAtlas.mImage, VK_IMAGE_VIEW_TYPE_2D, format,
                { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1 });
        // Sampled while layer one draws.
        mSlotCaster = Vulkan::createView(
            device, mSlotAtlas.mImage, VK_IMAGE_VIEW_TYPE_2D_ARRAY, format, { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 });
        clearDepth(mRenderer.device().commands(), mRenderer.ring().commands(), mSlotAtlas);
        return true;
    }

    bool FrameDriver::resizeWorldAtlas(const FramePacket& packet)
    {
        const bool atlas = resizeCubes(mWorldAtlas, mWorldLayers, mWorldWrites, packet.mWorld.mFaceSize,
            packet.mWorldLayers, "world shadow atlas");
        // Without fine slots the fine atlas goes.
        if (packet.mWorldLayers > 0 && packet.mWorldFineLayers == 0 && mWorldFine.mImage != VK_NULL_HANDLE)
        {
            mRenderer.device().waitIdle();
            releaseCubes(mRenderer.device(), mWorldFine, mWorldFineLayers);
            mWorldFineWrites.clear();
        }
        resizeCubes(mWorldFine, mWorldFineLayers, mWorldFineWrites, SceneUtil::sWorldFineSize, packet.mWorldFineLayers,
            "world shadow fine atlas");
        resizeWorldCache(packet);
        return atlas;
    }

    void FrameDriver::resizeWorldCache(const FramePacket& packet)
    {
        const std::uint32_t size = static_cast<std::uint32_t>(std::max(packet.mWorld.mFaceSize, 0));
        const std::uint32_t layers = size > 0 ? static_cast<std::uint32_t>(std::max(packet.mWorldCacheLayers, 0)) : 0;
        if (mWorldCache.mImage == VK_NULL_HANDLE ? layers == 0
                                                 : mWorldCache.mWidth == size && mWorldCache.mLayers == layers)
            return;
        const Vulkan::Device& device = mRenderer.device();
        device.waitIdle();
        Vulkan::resetTarget(device, mWorldCache);
        mWorldCacheReady.assign(layers, false);
        if (layers == 0)
            return;
        Vulkan::TargetOptions options;
        options.mFormat = sampledDepthFormat(device);
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = size;
        options.mHeight = size;
        options.mLayers = layers;
        mWorldCache = Vulkan::createTarget(device, options, "world shadow cache");
        // Loads read only what a bake stored.
        VkImageMemoryBarrier2 ready = makeBarrier(mWorldCache.mImage, Vulkan::depthAspects(options.mFormat),
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        ready.subresourceRange.layerCount = layers;
        device.commands().barrier(mRenderer.ring().commands(), ready);
    }

    bool FrameDriver::resizeCubes(Vulkan::ImageHandle& atlas, std::vector<VkImageView>& views,
        std::vector<WorldFaceWrite>& writes, int faceSize, int layerCount, std::string_view name)
    {
        const std::uint32_t size = static_cast<std::uint32_t>(std::max(faceSize, 0));
        const std::uint32_t layers = size > 0 ? static_cast<std::uint32_t>(std::max(layerCount, 0)) : 0;
        if (layers == 0)
            return atlas.mImage != VK_NULL_HANDLE;
        if (atlas.mImage != VK_NULL_HANDLE && atlas.mWidth == size && atlas.mLayers == layers)
            return true;

        const Vulkan::Device& device = mRenderer.device();
        const VkFormat format = sampledDepthFormat(device);
        if (&atlas == &mWorldAtlas)
            if (GpuScene* const scene = mScene.load(std::memory_order_relaxed))
                scene->prepareWorldBounds({});
        device.waitIdle();
        const Vulkan::ImageHandle old = atlas;
        Vulkan::FrameRing& ring = mRenderer.ring();
        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        options.mWidth = size;
        options.mHeight = size;
        options.mLayers = layers;
        atlas = Vulkan::createTarget(device, options, name);
        // The source lives until this frame's copy completes.
        if (old.mImage != VK_NULL_HANDLE)
            ring.retire(
                [&device, old, stale = std::move(views)]() mutable {
                    Vulkan::destroyViews(device, stale);
                    Vulkan::destroyTarget(device, old);
                },
                ring.submitted() + 1);
        views.assign(layers, VK_NULL_HANDLE);
        // Copied layers keep their draws; grown layers have none.
        if (old.mWidth != size)
            writes.clear();
        writes.resize(layers);
        for (std::uint32_t layer = 0; layer < layers; ++layer)
            views[layer] = Vulkan::createView(
                device, atlas.mImage, VK_IMAGE_VIEW_TYPE_2D, format, { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, layer, 1 });
        Vulkan::growDepthTarget(device, ring.commands(), old, atlas);
        return true;
    }

    void FrameDriver::drawWorldFaces(const FramePacket& packet)
    {
        mWorldDrawn = 0;
        if (packet.mWorldViews.empty() || mWorldAtlas.mImage == VK_NULL_HANDLE)
            return;
        Vulkan::FrameRing& ring = mRenderer.ring();
        const VkCommandBuffer commands = ring.commands();
        constexpr VkPipelineStageFlags2 tests
            = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr VkPipelineStageFlags2 readers
            = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        // The coarse atlas turns whole; fine faces turn singly.
        std::array<VkImageMemoryBarrier2, SceneUtil::WorldShadowManager::sViews + 1> before{};
        std::array<VkImageMemoryBarrier2, SceneUtil::WorldShadowManager::sViews + 1> after{};
        std::size_t turned = 0;
        bool coarse = false;
        for (const std::size_t index : packet.mWorldViews)
        {
            const ViewDesc& view = packet.mViews[index];
            coarse = coarse || !view.mWorldFine;
            if (!view.mWorldFine || view.mWorldLayer >= mWorldFineLayers.size())
                continue;
            const VkImageAspectFlags aspects = Vulkan::depthAspects(mWorldFine.mFormat);
            before[turned] = makeBarrier(mWorldFine.mImage, aspects, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, tests,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            after[turned] = makeBarrier(mWorldFine.mImage, aspects, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            before[turned].subresourceRange.baseArrayLayer = view.mWorldLayer;
            after[turned].subresourceRange.baseArrayLayer = view.mWorldLayer;
            ++turned;
        }
        if (coarse)
        {
            const VkImageAspectFlags aspects = Vulkan::depthAspects(mWorldAtlas.mFormat);
            before[turned] = makeBarrier(mWorldAtlas.mImage, aspects, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, tests,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            after[turned] = makeBarrier(mWorldAtlas.mImage, aspects, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                readers, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            before[turned].subresourceRange.layerCount = mWorldAtlas.mLayers;
            after[turned].subresourceRange.layerCount = mWorldAtlas.mLayers;
            ++turned;
        }
        if (turned == 0)
            return;
        mRenderer.device().commands().barrier(commands, std::span<const VkImageMemoryBarrier2>(before.data(), turned));

        ring.beginTimestamp("gpu.worldfaces");
        for (const std::size_t index : packet.mWorldViews)
        {
            const ViewDesc& view = packet.mViews[index];
            const Vulkan::ImageHandle& atlas = view.mWorldFine ? mWorldFine : mWorldAtlas;
            const std::vector<VkImageView>& layers = view.mWorldFine ? mWorldFineLayers : mWorldLayers;
            if (view.mWorldLayer >= layers.size())
                continue;
            Clockwork::DrawPass pass;
            pass.mScene = packet.mScene;
            pass.mDepthFormat = atlas.mFormat;
            pass.mWidth = static_cast<std::uint32_t>(view.mWidth);
            pass.mHeight = static_cast<std::uint32_t>(view.mHeight);
            pass.mSimulationTime = packet.mSimulationTime;
            pass.mCamera = view.mCamera.get();
            pass.mWorldFace = view.mWorldFace;
            pass.mProjection = view.mProjection;
            pass.mCasting = shadowCasting();
            // A cube face clips at its light.
            pass.mCasting.mClamp = false;
            // Thin casters leak under a back-face map.
            pass.mCasting.mFrontFaceCulling = false;
            pass.mPhase = DrawPhase::All;

            const VkRect2D cell{ { 0, 0 },
                { static_cast<std::uint32_t>(view.mWidth), static_cast<std::uint32_t>(view.mHeight) } };
            const bool cached = !view.mWorldFine && view.mWorldCache >= 0
                && static_cast<std::uint32_t>(view.mWorldCache) < mWorldCache.mLayers
                && mWorldCache.mWidth == static_cast<std::uint32_t>(view.mWidth);
            const bool load = cached && view.mWorldCacheOp == SceneUtil::FaceCache::Load;
            const bool store = cached && view.mWorldCacheOp == SceneUtil::FaceCache::Store;
            if (store)
                mWorldCacheReady[view.mWorldCache] = false;
            GpuScene* const scene = mScene.load(std::memory_order_relaxed);
            pass.mScene.mPipelines = PipelineMode::Probe;
            bool complete = false;
            if (scene != nullptr)
                scene->draw(pass, &complete);
            if (!complete || (load && !mWorldCacheReady[view.mWorldCache]))
            {
                const std::lock_guard<std::mutex> lock(mMutex);
                if (mWorldRetries.empty() || mWorldRetries.back() != packet.mFrame)
                    mWorldRetries.push_back(packet.mFrame);
                continue;
            }
            pass.mScene.mPipelines = PipelineMode::Async;
            if (load)
                copyCacheLayer(mRenderer.device().commands(), commands, atlas, view.mWorldLayer, mWorldCache,
                    static_cast<std::uint32_t>(view.mWorldCache), true);
            // Fine faces' cells follow the largest coarse atlas's.
            const std::uint32_t slot = view.mWorldLayer + (view.mWorldFine ? Vulkan::Bindings::sWorldCoarseLayers : 0u);
            const std::uint32_t cells = Clockwork::sAlbedoFaces + slot * Clockwork::sAlbedoFaceCells;
            const bool cacheCells
                = cached && static_cast<std::uint32_t>(view.mWorldCache) < Clockwork::sAlbedoFaceSlots;
            const std::uint32_t cacheFirst = Clockwork::sAlbedoFaces
                + (Clockwork::sAlbedoFaceSlots + static_cast<std::uint32_t>(cacheCells ? view.mWorldCache : 0))
                    * Clockwork::sAlbedoFaceCells;
            const std::uint32_t side = static_cast<std::uint32_t>(view.mWidth);
            bool albedo = false;
            if (slot < Clockwork::sAlbedoFaceSlots && side >= Clockwork::sAlbedoFaceSide)
                albedo = load && cacheCells ? scene->copyAlbedo(cacheFirst, cells, Clockwork::sAlbedoFaceCells)
                                            : scene->clearAlbedo(cells, Clockwork::sAlbedoFaceCells);
            if (albedo)
            {
                pass.mAlbedoStride = side / Clockwork::sAlbedoFaceSide;
                pass.mAlbedoFirst = cells;
                pass.mAlbedoRow = Clockwork::sAlbedoFaceSide;
            }
            const VkRenderingAttachmentInfo attachment = Vulkan::depthAttachment(layers[view.mWorldLayer],
                load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, 1.f);
            VkRenderingInfo rendering = Vulkan::renderingInfo(cell.extent, nullptr, 0, &attachment);
            rendering.renderArea = cell;

            mRenderer.device().commands().beginRendering(commands, &rendering);
            const VkViewport viewport{ 0, static_cast<float>(view.mHeight), static_cast<float>(view.mWidth),
                -static_cast<float>(view.mHeight), 0, 1 };
            Vulkan::setViewport(commands, viewport, cell);
            scene->draw(pass, &complete);
            if (complete)
                ++mWorldDrawn;
            mRenderer.device().commands().endRendering(commands);
            if (store && complete)
            {
                copyCacheLayer(mRenderer.device().commands(), commands, atlas, view.mWorldLayer, mWorldCache,
                    static_cast<std::uint32_t>(view.mWorldCache), false);
                mWorldCacheReady[view.mWorldCache] = true;
                if (albedo && cacheCells)
                    scene->copyAlbedo(cells, cacheFirst, Clockwork::sAlbedoFaceCells);
            }
            WorldFaceWrite& write = (view.mWorldFine ? mWorldFineWrites : mWorldWrites)[view.mWorldLayer];
            write = { osg::Matrixf(view.mView), osg::Matrixf(view.mProjection), packet.mSimulationTime, packet.mFrame,
                true, complete };
        }
        ring.endTimestamp();
        mRenderer.device().commands().barrier(commands, std::span<const VkImageMemoryBarrier2>(after.data(), turned));
    }

    void FrameDriver::measureWorldRooms(const FramePacket& packet)
    {
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (scene == nullptr || mWorldAtlas.mImage == VK_NULL_HANDLE || Settings::vulkanShading().mIndirectLight <= 0.f)
            return;
        constexpr std::uint32_t fineBit = SceneUtil::WorldShadowManager::sFineLayer;
        mRoomDrawn.clear();
        mRoomAll.clear();
        for (std::size_t index = 0; index < packet.mWorld.mRecords.size(); ++index)
        {
            if (packet.mWorld.mStatus[index].mValid == 0)
                continue;
            const SceneUtil::WorldShadowManager::Record& record = packet.mWorld.mRecords[index];
            const WorldRoomJob cube{ record.mLayer & ~fineBit, record.mOpen, record.mDepthScale, record.mDepthBias,
                (record.mLayer & fineBit) != 0 };
            mRoomAll.push_back(cube);
            for (const std::size_t view : packet.mWorldViews)
            {
                const ViewDesc& face = packet.mViews[view];
                if (face.mWorldFine == cube.mFine && face.mWorldLayer >= cube.mLayer
                    && face.mWorldLayer < cube.mLayer + SceneUtil::WorldShadowManager::sFaces)
                {
                    mRoomDrawn.push_back(cube);
                    break;
                }
            }
        }
        scene->buildWorldRooms(mRoomDrawn, mRoomAll, SceneUtil::worldFaceTangent(packet.mWorld.mFaceSize));
    }

    void FrameDriver::drawSlots(const FramePacket& packet)
    {
        mSlotCleared = {};
        if (packet.mSlotViews.empty() || mSlotAtlas.mImage == VK_NULL_HANDLE)
            return;
        Vulkan::FrameRing& ring = mRenderer.ring();
        const VkCommandBuffer commands = ring.commands();
        const VkImageAspectFlags aspects = Vulkan::depthAspects(mSlotAtlas.mFormat);
        VkImageMemoryBarrier2 before = makeBarrier(mSlotAtlas.mImage, aspects, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        before.subresourceRange.layerCount = mSlotAtlas.mLayers;
        mRenderer.device().commands().barrier(commands, before);

        ring.beginTimestamp("gpu.slots");
        // Casters draw before the peel reads.
        for (std::uint32_t slotPass = 0; slotPass < Vulkan::Bindings::sShadowPasses; ++slotPass)
        {
            for (const std::size_t index : packet.mSlotViews)
            {
                const ViewDesc& view = packet.mViews[index];
                if (view.mShadowPass != slotPass)
                    continue;
                Clockwork::DrawPass pass;
                pass.mScene = packet.mScene;
                pass.mDepthFormat = mSlotAtlas.mFormat;
                pass.mWidth = static_cast<std::uint32_t>(view.mWidth);
                pass.mHeight = static_cast<std::uint32_t>(view.mHeight);
                pass.mSimulationTime = packet.mSimulationTime;
                pass.mCamera = view.mCamera.get();
                pass.mX = view.mX;
                pass.mY = view.mY;
                pass.mShadowSlot = view.mShadowSlot;
                pass.mShadowPass = view.mShadowPass;
                pass.mProjection = view.mProjection;
                // Blockers take neither bias nor face culling.
                if (slotPass == 0)
                    pass.mCasting = shadowCasting();
                pass.mCasting.mClamp = false;
                pass.mPhase = DrawPhase::All;

                const VkRect2D cell{ { view.mX, view.mY },
                    { static_cast<std::uint32_t>(view.mWidth), static_cast<std::uint32_t>(view.mHeight) } };
                const VkRenderingAttachmentInfo attachment = Vulkan::depthAttachment(
                    mSlotLayers[view.mShadowPass], VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, 1.f);
                VkRenderingInfo rendering = Vulkan::renderingInfo(cell.extent, nullptr, 0, &attachment);
                rendering.renderArea = cell;

                mRenderer.device().commands().beginRendering(commands, &rendering);
                if (view.mShadowSlot.has_value() && *view.mShadowSlot < mSlotCleared.size()
                    && view.mShadowPass < mSlotCleared[*view.mShadowSlot].size())
                    mSlotCleared[*view.mShadowSlot][view.mShadowPass] = true;
                const VkViewport viewport{ static_cast<float>(view.mX), static_cast<float>(view.mY + view.mHeight),
                    static_cast<float>(view.mWidth), -static_cast<float>(view.mHeight), 0, 1 };
                Vulkan::setViewport(commands, viewport, cell);
                if (GpuScene* const scene = mScene.load(std::memory_order_relaxed))
                    scene->draw(pass);
                mRenderer.device().commands().endRendering(commands);
            }
            if (slotPass == 0)
                peelBarrier(mRenderer.device().commands(), commands, mSlotAtlas);
        }
        ring.endTimestamp();
        // Layer zero already reads.
        VkImageMemoryBarrier2 after = makeBarrier(mSlotAtlas.mImage, aspects,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        after.subresourceRange.baseArrayLayer = 1;
        after.subresourceRange.layerCount = mSlotAtlas.mLayers - 1;
        mRenderer.device().commands().barrier(commands, after);
    }

    void FrameDriver::setShadowInputs(DrawPass& pass, const FramePacket& packet) const
    {
        if (!packet.mShadows)
            return;
        pass.mSunCasters = mSunCasters;
        const ViewDesc& main = packet.mViews[packet.mMainView];
        for (std::size_t cascade = 0; cascade < packet.mShadowViews.size(); ++cascade)
        {
            if (!packet.mShadowViews[cascade].has_value() || mShadowMaps[cascade].mImage == VK_NULL_HANDLE)
                continue;
            pass.mShadows[cascade] = shadowSpace(main, packet.mViews[*packet.mShadowViews[cascade]]);
            pass.mShadows[cascade].mImage = mShadowMaps[cascade].mView;
        }
        // Only a sunlit frame culls the cascades.
        if (mFarReady && packet.mFarActive && packet.mShadowViews[0].has_value())
        {
            pass.mFarSpace = shadowSpace(main, mFarDrawn).mShadowSpace;
            // An ortho box spans two clip units.
            const osg::Matrixd& box = mFarDrawn.mProjection;
            const double texel = 2. / std::min(std::abs(box(0, 0)), std::abs(box(1, 1))) / mFarMaps[0].mWidth;
            const double depth = 2. / std::abs(box(2, 2));
            pass.mFarParams = osg::Vec4f(static_cast<float>(texel), static_cast<float>(texel / depth), 1.f, 0.f);
            if (mFarFade > 0.f)
            {
                pass.mFarPrevious = shadowSpace(main, mFarOld).mShadowSpace;
                pass.mFarParams.w() = mFarFade;
            }
        }
        for (std::size_t cascade = 0; cascade < packet.mShadowViews.size(); ++cascade)
            if (packet.mShadowViews[cascade].has_value() && packet.mViews[*packet.mShadowViews[cascade]].mSunBlockers
                && mShadowBlockers[cascade].mImage != VK_NULL_HANDLE)
                pass.mSunBlockerMargin = sunBlockerMargin();
        const float distance = packet.mShadowDistance;
        pass.mShadowDistance = distance > 0 ? distance : std::numeric_limits<float>::max();
        pass.mShadowFade = distance > 0 ? distance * packet.mShadowFadeStart : std::numeric_limits<float>::max();
        if (mWorldAtlas.mImage != VK_NULL_HANDLE)
            pass.mWorldCount = packet.mWorld.mMapped;
        if (mSlotAtlas.mImage == VK_NULL_HANDLE || packet.mSlotViews.empty())
            return;
        pass.mLocalCount = packet.mLocal.mCount;
        pass.mLocalFloor = packet.mLocal.mFloorMargin;
        pass.mLocalReach = packet.mLocal.mReach;
        pass.mLocalBlockers = packet.mLocal.mBlockers;
    }

    void FrameDriver::publishShadows(const FramePacket& packet, const DrawPass& pass)
    {
        if (!packet.mCapture)
            return;
        ShadowState state;
        state.mWorld = packet.mWorld;
        state.mWorld.mDrawn = mWorldDrawn;
        state.mEnabled = packet.mShadows;
        state.mDistance = pass.mShadowDistance;
        state.mFade = pass.mShadowFade;
        state.mPacketFrame = packet.mFrame;
        state.mSlotFrame = packet.mLocal.mFrame;
        state.mLocalCount = packet.mLocal.mCount;
        state.mLocalReach = packet.mLocal.mReach;
        state.mLocalFloor = packet.mLocal.mFloorMargin;
        state.mLocalNormalOffset = packet.mLocal.mNormalOffset;
        state.mLocalBlockers = packet.mLocal.mBlockers;
        if (const GpuScene* const scene = mScene.load(std::memory_order_relaxed))
            state.mMaskFrame = scene->maskFrame();
        const ShadowCasting casting = shadowCasting();
        state.mOffsetFactor = casting.mOffsetFactor;
        state.mOffsetUnits = casting.mOffsetUnits;
        state.mFrontFaceCulling = casting.mFrontFaceCulling;
        const bool wanted = packet.mCapture;
        for (std::size_t cascade = 0; cascade < state.mCascades.size(); ++cascade)
        {
            ShadowCapture& reported = state.mCascades[cascade];
            reported.mShadowSpace = pass.mShadows[cascade].mShadowSpace;
            reported.mValidRegion = pass.mShadows[cascade].mValidRegion;
            const Vulkan::ImageHandle& target = mShadowMaps[cascade];
            reported.mWidth = target.mWidth;
            reported.mHeight = target.mHeight;
            reported.mDrawn = mCascadeDrawn[cascade];
            if (!reported.mDrawn)
                continue;
            const ViewDesc& view = packet.mViews[*packet.mShadowViews[cascade]];
            reported.mView = view.mView;
            reported.mProjection = view.mProjection;
            if (!wanted)
                continue;
            Slot& slot = mShadowSlots[cascade];
            resizeSlot(slot, target.mWidth, target.mHeight, cascade);
            if (slot.mBuffer == VK_NULL_HANDLE)
                continue;
            const VkCommandBuffer commands = mRenderer.ring().commands();
            const VkImageMemoryBarrier2 before = makeBarrier(target.mImage, Vulkan::depthAspects(target.mFormat),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            mRenderer.device().commands().barrier(commands, before);
            copyImage(mRenderer.device().commands(), commands, target.mImage, slot.mBuffer,
                { target.mWidth, target.mHeight }, VK_IMAGE_ASPECT_DEPTH_BIT);
            const VkImageMemoryBarrier2 after = makeBarrier(target.mImage, Vulkan::depthAspects(target.mFormat),
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            mRenderer.device().commands().barrier(commands, after);
            slot.mReady = true;
        }
        publishSlots(packet, state, wanted);
        const std::lock_guard<std::mutex> guard(mShadowMutex);
        for (std::size_t cascade = 0; cascade < state.mCascades.size(); ++cascade)
            state.mCascades[cascade].mDepth = std::move(mShadowState.mCascades[cascade].mDepth);
        for (std::size_t layer = 0; layer < state.mAtlas.size(); ++layer)
            state.mAtlas[layer].mDepth = std::move(mShadowState.mAtlas[layer].mDepth);
        // The main thread names the casters.
        for (std::size_t slot = 0; slot < state.mSlots.size(); ++slot)
            state.mSlots[slot].mCaster = std::move(mShadowState.mSlots[slot].mCaster);
        state.mImageFrame = mShadowState.mImageFrame;
        state.mAtlasFrame = wanted ? packet.mFrame : mShadowState.mAtlasFrame;
        mShadowState = std::move(state);
    }

    void FrameDriver::publishSlots(const FramePacket& packet, ShadowState& state, bool wanted)
    {
        const GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        for (std::size_t index = 0; index < state.mSlots.size(); ++index)
        {
            const SceneUtil::LocalShadowManager::SlotData& data = packet.mLocal.mSlots[index];
            SlotCapture& reported = state.mSlots[index];
            reported.mCasterPosition = osg::Vec3f(data.mAnchor.x(), data.mAnchor.y(), data.mAnchor.z());
            reported.mLightPosition = osg::Vec3f(data.mLight.x(), data.mLight.y(), data.mLight.z());
            reported.mLight = static_cast<int>(data.mColor.w());
            reported.mWeight = data.mWeight.x();
            reported.mReach = data.mAnchor.w();
            reported.mLightRadius = data.mLight.w();
            reported.mSourceRadius = data.mAttenuation.w();
            reported.mVolume = data.mVolume;
            reported.mProjectionParams = data.mProjection;
            reported.mMapped = data.mWeight.y() != 0.f;
            reported.mMatrix = data.mMatrix;
            reported.mRect = data.mRect;
        }
        for (const std::size_t index : packet.mSlotViews)
        {
            const ViewDesc& view = packet.mViews[index];
            SlotCapture& reported = state.mSlots[*view.mShadowSlot];
            if (view.mShadowPass < reported.mPasses.size())
            {
                SlotPassCapture& slotPass = reported.mPasses[view.mShadowPass];
                slotPass.mCleared = mSlotCleared[*view.mShadowSlot][view.mShadowPass];
                if (scene != nullptr)
                {
                    const GpuScene::SlotDraw& tally = scene->slotDraws()[*view.mShadowSlot][view.mShadowPass];
                    slotPass.mRecorded = tally.mRecorded;
                    slotPass.mRanges = tally.mRanges;
                    slotPass.mCommands = tally.mCommands;
                }
            }
            if (view.mShadowPass != 0)
                continue;
            reported.mDrawn = true;
            reported.mView = view.mView;
            reported.mProjection = view.mProjection;
            reported.mX = view.mX;
            reported.mY = view.mY;
            reported.mSize = view.mWidth;
        }
        for (std::size_t pass = 0; pass < state.mAtlas.size(); ++pass)
        {
            ShadowCapture& layer = state.mAtlas[pass];
            layer.mWidth = mSlotAtlas.mWidth;
            layer.mHeight = mSlotAtlas.mHeight;
            layer.mDrawn = !packet.mSlotViews.empty() && mSlotAtlas.mImage != VK_NULL_HANDLE;
            if (!layer.mDrawn || !wanted)
                continue;
            Slot& slot = mAtlasSlots[pass];
            resizeSlot(slot, mSlotAtlas.mWidth, mSlotAtlas.mHeight, mShadowSlots.size() + pass);
            if (slot.mBuffer == VK_NULL_HANDLE)
                continue;
            const VkCommandBuffer commands = mRenderer.ring().commands();
            VkImageMemoryBarrier2 before = makeBarrier(mSlotAtlas.mImage, Vulkan::depthAspects(mSlotAtlas.mFormat),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            before.subresourceRange.baseArrayLayer = static_cast<std::uint32_t>(pass);
            mRenderer.device().commands().barrier(commands, before);
            mRenderer.device().commands().copyImageToBuffer(commands, mSlotAtlas.mImage,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.mBuffer,
                Vulkan::bufferImageCopy(0, { VK_IMAGE_ASPECT_DEPTH_BIT, 0, static_cast<std::uint32_t>(pass), 1 }, {},
                    { mSlotAtlas.mWidth, mSlotAtlas.mHeight, 1 }));
            VkImageMemoryBarrier2 after = makeBarrier(mSlotAtlas.mImage, Vulkan::depthAspects(mSlotAtlas.mFormat),
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            after.subresourceRange.baseArrayLayer = static_cast<std::uint32_t>(pass);
            mRenderer.device().commands().barrier(commands, after);
            slot.mReady = true;
        }
    }

    void FrameDriver::readShadows()
    {
        const std::lock_guard<std::mutex> guard(mShadowMutex);
        for (std::size_t cascade = 0; cascade < mShadowSlots.size(); ++cascade)
        {
            Slot& slot = mShadowSlots[cascade];
            ShadowCapture& reported = mShadowState.mCascades[cascade];
            // An older copy would not match this image.
            if (!slot.mReady || slot.mMapped == nullptr)
            {
                reported.mDepth.clear();
                continue;
            }
            slot.mReady = false;
            reported.mDepth.resize(std::size_t{ slot.mWidth } * slot.mHeight * sizeof(float));
            std::memcpy(reported.mDepth.data(), slot.mMapped, reported.mDepth.size());
        }
        for (std::size_t pass = 0; pass < mAtlasSlots.size(); ++pass)
        {
            Slot& slot = mAtlasSlots[pass];
            ShadowCapture& reported = mShadowState.mAtlas[pass];
            if (!slot.mReady || slot.mMapped == nullptr)
            {
                reported.mDepth.clear();
                continue;
            }
            slot.mReady = false;
            reported.mDepth.resize(std::size_t{ slot.mWidth } * slot.mHeight * sizeof(float));
            std::memcpy(reported.mDepth.data(), slot.mMapped, reported.mDepth.size());
        }
    }

    ShadowState FrameDriver::takeShadowState()
    {
        const std::lock_guard<std::mutex> guard(mShadowMutex);
        return std::exchange(mShadowState, {});
    }

    void reduceColour(Vulkan::Device& device, VkCommandBuffer commands, const Vulkan::ImageHandle& image,
        Vulkan::ImageHandle& reduced, VkExtent2D size, std::string_view name)
    {
        if (reduced.mWidth != size.width || reduced.mHeight != size.height || reduced.mFormat != sCaptureColourFormat)
        {
            device.waitIdle();
            if (reduced.mImage != VK_NULL_HANDLE)
                Vulkan::resetTarget(device, reduced);
            Vulkan::TargetOptions options;
            options.mFormat = sCaptureColourFormat;
            // Sampled only so its view is valid.
            options.mUsage
                = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mWidth = size.width;
            options.mHeight = size.height;
            reduced = Vulkan::createTarget(device, options, std::format("capture target {}", name));
        }
        constexpr VkPipelineStageFlags2 transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        const VkImageMemoryBarrier2 take = makeBarrier(reduced.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
            transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        device.commands().barrier(commands, take);
        const VkImageBlit2 region = Vulkan::imageBlit({ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            { static_cast<std::int32_t>(image.mWidth), static_cast<std::int32_t>(image.mHeight), 1 },
            { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
            { static_cast<std::int32_t>(size.width), static_cast<std::int32_t>(size.height), 1 });
        device.commands().blitImage(commands, image.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, reduced.mImage,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region, VK_FILTER_LINEAR);
        const VkImageMemoryBarrier2 give = makeBarrier(reduced.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, transfer,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, transfer, VK_ACCESS_2_TRANSFER_READ_BIT);
        device.commands().barrier(commands, give);
    }

    void FrameDriver::copyTargets(std::size_t index, const FramePacket& packet)
    {
        // A target and its layout just before post.
        struct Registered
        {
            std::string mName;
            const Vulkan::ImageHandle& mImage;
            VkImageLayout mLayout;
            VkPipelineStageFlags2 mStage;
            VkAccessFlags2 mAccess;
            std::uint32_t mLayer = 0;
        };
        constexpr VkPipelineStageFlags2 tests
            = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        constexpr VkPipelineStageFlags2 readers
            = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        constexpr VkImageLayout sampled = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        std::vector<Registered> targets{ { "hdr", mColour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT } };
        // Above one sample the drawn depth has no single copy.
        if (mDepthSamples.mImage == VK_NULL_HANDLE)
            targets.push_back({ "depth", mDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, tests,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT });
        if (mOpaqueDepthMade)
            targets.push_back({ "opaque_depth", mOpaqueDepth, sampled, readers, VK_ACCESS_2_NONE });
        if (mOpaqueColourMade)
            targets.push_back({ "opaque_colour", mOpaqueColour, sampled, readers, VK_ACCESS_2_NONE });
        if (mPrecipitationActive)
            targets.push_back({ "precipitation_depth", mPrecipitationDepth, sampled, readers, VK_ACCESS_2_NONE });

        std::vector<WorldFaceCapture> faces;
        std::size_t remaining = sWorldReadbackBytes;
        for (unsigned int cube = 0; cube < packet.mWorld.mStatus.size(); ++cube)
        {
            if (packet.mWorld.mStatus[cube].mLight < 0)
                continue;
            const auto& record = packet.mWorld.mRecords[cube];
            const bool fine = (record.mLayer & SceneUtil::WorldShadowManager::sFineLayer) != 0;
            const auto& image = fine ? mWorldFine : mWorldAtlas;
            const auto& writes = fine ? mWorldFineWrites : mWorldWrites;
            const unsigned int first = record.mLayer & ~SceneUtil::WorldShadowManager::sFineLayer;
            for (unsigned int face = 0; face < SceneUtil::WorldShadowManager::sFaces; ++face)
            {
                WorldFaceCapture& captured = faces.emplace_back();
                captured.mCube = cube;
                captured.mFace = face;
                captured.mLayer = first + face;
                captured.mFine = fine;
                if (captured.mLayer < writes.size())
                    captured.mWrite = writes[captured.mLayer];
                const std::size_t bytes = std::size_t{ image.mWidth } * image.mHeight * sizeof(float);
                if (record.mOpen & (1u << face))
                    captured.mOmitted = "open face";
                else if (image.mImage == VK_NULL_HANDLE || captured.mLayer >= image.mLayers)
                    captured.mOmitted = "atlas unavailable";
                else if (!captured.mWrite.mWritten)
                    captured.mOmitted = "not rendered";
                else if (bytes > remaining)
                    captured.mOmitted = "readback budget";
                else
                {
                    captured.mTarget = std::format("world_shadow_{}_{}", fine ? "fine" : "coarse", captured.mLayer);
                    targets.push_back({ captured.mTarget, image, sampled, tests | readers,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                        captured.mLayer });
                    remaining -= bytes;
                }
            }
        }
        {
            const std::lock_guard<std::mutex> guard(mShadowMutex);
            mShadowState.mWorld.mFaces = std::move(faces);
        }
        for (TargetSlot& slot : std::views::values(mTargetSlots))
            slot.mSlot.mReady = false;
        const VkCommandBuffer commands = mRenderer.ring().commands();
        constexpr VkPipelineStageFlags2 transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        for (const Registered& target : targets)
        {
            const Vulkan::ImageHandle& image = target.mImage;
            const bool depth = image.mFormat == sDepthFormat || image.mFormat == sStencilFormat;
            const VkImageAspectFlags aspects
                = depth ? Vulkan::depthAspects(image.mFormat) : VkImageAspectFlags{ VK_IMAGE_ASPECT_COLOR_BIT };
            TargetSlot& slot = mTargetSlots[std::string(target.mName)];
            // Depth reduces on the host; colour halves here.
            const std::uint32_t width = depth ? image.mWidth : std::min(image.mWidth, sTargetWidth);
            const std::uint32_t height
                = depth ? image.mHeight : std::max<std::uint32_t>(1, image.mHeight * width / image.mWidth);
            const std::uint32_t texelBytes = depth ? 4 : 8;
            resizeSlot(slot.mSlot, width, height, index, texelBytes);
            slot.mFormat = depth ? VK_FORMAT_D32_SFLOAT : sCaptureColourFormat;
            slot.mSourceFormat = image.mFormat;
            slot.mSourceWidth = image.mWidth;
            slot.mSourceHeight = image.mHeight;

            VkImageMemoryBarrier2 open
                = makeBarrier(image.mImage, aspects, target.mLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    target.mStage, target.mAccess, transfer, VK_ACCESS_2_TRANSFER_READ_BIT);
            open.subresourceRange.baseArrayLayer = target.mLayer;
            mRenderer.device().commands().barrier(commands, open);
            VkImage source = image.mImage;
            if (!depth)
            {
                reduceColour(mRenderer.device(), commands, image, slot.mReduced, { width, height }, target.mName);
                source = slot.mReduced.mImage;
            }
            mRenderer.device().commands().copyImageToBuffer(commands, source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                slot.mSlot.mBuffer,
                Vulkan::bufferImageCopy(0,
                    { depth ? VkImageAspectFlags{ VK_IMAGE_ASPECT_DEPTH_BIT } : aspects, 0, target.mLayer, 1 }, {},
                    { width, height, 1 }));
            // Post and the next frame find it as before.
            VkImageMemoryBarrier2 close = makeBarrier(image.mImage, aspects, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                target.mLayout, transfer, VK_ACCESS_2_TRANSFER_READ_BIT, target.mStage | readers,
                target.mAccess | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            close.subresourceRange.baseArrayLayer = target.mLayer;
            mRenderer.device().commands().barrier(commands, close);
            slot.mSlot.mReady = true;
        }
    }

    void FrameDriver::readTargets()
    {
        std::vector<TargetCapture> targets;
        for (auto& [name, slot] : mTargetSlots)
        {
            if (!slot.mSlot.mReady || slot.mSlot.mMapped == nullptr)
                continue;
            slot.mSlot.mReady = false;
            TargetCapture& target = targets.emplace_back();
            target.mName = name;
            target.mFormat = slot.mFormat;
            target.mSourceFormat = slot.mSourceFormat;
            target.mWidth = slot.mSlot.mWidth;
            target.mHeight = slot.mSlot.mHeight;
            target.mSourceWidth = slot.mSourceWidth;
            target.mSourceHeight = slot.mSourceHeight;
            const std::size_t texelBytes = slot.mFormat == VK_FORMAT_D32_SFLOAT ? 4 : 8;
            target.mBytes.resize(std::size_t{ target.mWidth } * target.mHeight * texelBytes);
            std::memcpy(target.mBytes.data(), slot.mSlot.mMapped, target.mBytes.size());
        }
        std::erase_if(mTargetSlots, [&](const auto& entry) {
            if (!entry.first.starts_with("world_shadow_"))
                return false;
            const Slot& slot = entry.second.mSlot;
            vmaDestroyBuffer(mRenderer.device().allocator(), slot.mBuffer, slot.mMemory);
            return true;
        });
        const std::lock_guard<std::mutex> guard(mShadowMutex);
        mTargets = std::move(targets);
    }

    std::vector<TargetCapture> FrameDriver::takeTargets()
    {
        const std::lock_guard<std::mutex> guard(mShadowMutex);
        return std::exchange(mTargets, {});
    }

    void FrameDriver::readCapture(std::size_t index)
    {
        CapturedFrame captured;
        // A dropped frame left an older image here.
        if (mSlots[index].mFrame == mCaptureFrame)
            readSlot(mSlots[index], captured.mImage, captured.mFresh);
        if (mCaptureGui && mGuiSlots[index].mFrame == mCaptureFrame)
            readSlot(mGuiSlots[index], captured.mGui, captured.mFreshGui);
        readShadows();
        readTargets();
        if (GpuScene* const scene = mScene.load(std::memory_order_relaxed))
        {
            scene->readPyramid();
            scene->readTables();
            scene->readSlotGrid();
        }
        mCaptureIndex.reset();
        const std::lock_guard<std::mutex> lock(mLastMutex);
        mCaptured = std::move(captured);
    }

    void FrameDriver::requestCapture(bool gui)
    {
        mWantCapture = true;
        mWantGui = mWantGui || gui;
    }

    bool FrameDriver::takeCapture(CapturedFrame& captured)
    {
        const std::lock_guard<std::mutex> lock(mLastMutex);
        if (!mCaptured.has_value())
            return false;
        captured = std::move(*mCaptured);
        mCaptured.reset();
        return true;
    }

    void FrameDriver::prepassDepth(const FramePacket& packet, VkExtent2D size, bool rest)
    {
        mDepthPrepassed = false;
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (scene == nullptr)
            return;
        const bool seeded = scene->occlusionSeeded();
        if (!seeded && !rest)
            return;

        Vulkan::FrameRing& ring = mRenderer.ring();
        const VkCommandBuffer commands = ring.commands();
        Clockwork::DrawPass pass;
        pass.mScene = packet.mScene;
        pass.mDepthFormat = mDepth.mFormat;
        pass.mWidth = size.width;
        pass.mHeight = size.height;
        pass.mSimulationTime = packet.mSimulationTime;
        pass.mCamera = packet.mViews[packet.mMainView].mCamera.get();
        const Vulkan::ImageHandle& depth = drawnDepth();
        const Vulkan::ImageHandle* const colour
            = mRenderer.device().caps().mEntry == Vulkan::Entry::Vulkan12 && depth.mSamples != VK_SAMPLE_COUNT_1_BIT
            ? &mColourSamples
            : nullptr;
        const Vulkan::ImageHandle* const slots = mSlotSurface.mImage != VK_NULL_HANDLE ? &mSlotSurface : nullptr;
        // Only the slot pass reads the surface.
        const bool idle = packet.mSlotViews.empty() || packet.mLocal.mCount <= 0;
        bool pyramid = false;
        if (seeded)
        {
            pass.mPhase = Clockwork::DrawPhase::PrepassSeed;
            ring.beginTimestamp("gpu.prepass.seed");
            drawPrepass(mRenderer.device().commands(), commands, *scene, depth, size, pass, true, colour,
                VK_NULL_HANDLE, 0, slots, idle, &ring, sCountedScopes[0]);
            ring.endTimestamp();
            pyramid = scene->buildPyramid(depth);
            scene->resolveOcclusion(pyramid);
            mDepthPrepassed = true;
        }
        if (rest)
        {
            pass.mPhase = Clockwork::DrawPhase::Prepass;
            ring.beginTimestamp("gpu.prepass.rest");
            drawPrepass(mRenderer.device().commands(), commands, *scene, depth, size, pass, !seeded, colour,
                VK_NULL_HANDLE, 0, slots, idle, &ring, sCountedScopes[1]);
            ring.endTimestamp();
            mDepthPrepassed = true;
        }
        // Only probed water bounds the reflection's stamp.
        if (packet.mReflectionView.has_value() && mDepthPrepassed && scene->probeReflection(pass, depth, colour)
            && pyramid && packet.mScene.mWaterEnabled)
            scene->measureWater(packet.mScene.mWaterHeight);
        // Shortens the light lists to the depth drawn here.
        scene->boundLights(depth, packet.mViews[packet.mMainView].mProjection);
    }

    bool FrameDriver::gatherLight(const FramePacket& packet)
    {
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (scene == nullptr || !mDepthPrepassed)
            return false;
        const ViewDesc& main = packet.mViews[packet.mMainView];
        const osg::Vec4f& sun = packet.mScene.mSunPosition;
        osg::Vec3f toSun = osg::Matrixd::transform3x3(osg::Vec3d(sun.x(), sun.y(), sun.z()), main.mView);
        const float length = toSun.normalize();
        // Interiors leave the sky colour unset: no contact rays.
        const bool lit = length > 0.f && packet.mScene.mWeather.mSkyColour.a() > 0.f;
        const osg::Vec4f toward(toSun, lit ? 1.f : 0.f);
        // Without the bounce the occlusion runs alone.
        const bool bounce = Settings::vulkanShading().mIndirectLight > 0.f;
        const bool ready = bounce && scene->buildBounce(drawnDepth(), main.mProjection, toward);
        if (!ready)
            scene->buildAmbient(drawnDepth(), main.mProjection, toward);
        else
        {
            DrawPass pass;
            pass.mScene = packet.mScene;
            pass.mCamera = main.mCamera.get();
            pass.mWidth = mFirstPersonDepth.mWidth;
            pass.mHeight = mFirstPersonDepth.mHeight;
            pass.mSimulationTime = packet.mSimulationTime;
            const Vulkan::ImageHandle* const colour = mRenderer.device().caps().mEntry == Vulkan::Entry::Vulkan12
                    && mFirstPersonDepth.mSamples != VK_SAMPLE_COUNT_1_BIT
                ? &mColourSamples
                : nullptr;
            scene->buildActorBounce(pass, mFirstPersonDepth, colour);
        }
        return ready;
    }

    void FrameDriver::softenWorldShadows(const FramePacket& packet)
    {
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (scene == nullptr || !mDepthPrepassed || !Settings::vulkanShading().mLocalWorldShadows)
            return;
        scene->buildWorldSoft(drawnDepth(), packet.mViews[packet.mMainView].mProjection);
    }

    void FrameDriver::shadeSlots(const FramePacket& packet)
    {
        mSlotsShaded = false;
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        // Frames without live slots skip the pass.
        if (scene == nullptr || !mDepthPrepassed || mSlotSurface.mImage == VK_NULL_HANDLE || packet.mSlotViews.empty()
            || packet.mLocal.mCount <= 0)
            return;
        mSlotsShaded = scene->shadeSlots(mSlotSurface, packet.mViews[packet.mMainView].mProjection);
    }

    bool slotSurfaceWanted(const Vulkan::VulkanCaps& caps)
    {
        // Budgets under 3 GiB keep the surface's memory for textures.
        constexpr VkDeviceSize minimumBudget = VkDeviceSize{ 3 } << 30;
        return (caps.mIntegerSampleCounts & caps.mSamples) != 0 && caps.mBudget >= minimumBudget
            && Settings::vulkanShading().mLocalActorShadows && Settings::shadows().mActorShadows;
    }

    void FrameDriver::volumetricFog(const FramePacket& packet)
    {
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (scene == nullptr)
            return;
        // Layered surfaces read their light beside the fog.
        scene->buildLayerLight();
        // Interiors keep the closed form unless lights scatter.
        if (packet.mScene.mAerial.w() < 0.f && !scene->volumetricLights())
            return;
        const ViewDesc& main = packet.mViews[packet.mMainView];
        const osg::Vec3d eye = osg::Matrixd::inverse(main.mView).getTrans();
        // Under water the volume holds only sunlit shafts.
        if (packet.mScene.mWaterEnabled && eye.z() < packet.mScene.mWaterHeight
            && packet.mScene.mWeather.mWater.y() <= 0.f)
            return;
        scene->buildFog();
    }

    void FrameDriver::measureSun(const FramePacket& packet)
    {
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        const std::optional<SunDisc>& sun = packet.mScene.mSun;
        if (packet.mKind == FrameKind::Discover || scene == nullptr || !sun.has_value())
            return;
        const ViewDesc& main = packet.mViews[packet.mMainView];
        // The sky follows the eye; rotation alone places it.
        const auto clip = [&](const osg::Vec3f& vector, double w) {
            const osg::Vec3d eye = osg::Matrixd::transform3x3(osg::Vec3d(vector), main.mView);
            return osg::Vec4f(osg::Vec4d(eye, w) * main.mProjection);
        };
        scene->measureSun(drawnDepth(), { clip(sun->mCentre, 1), clip(sun->mRight, 0), clip(sun->mUp, 0) }, sun->mMask);
    }

    void FrameDriver::drawScene(const FramePacket& packet, VkExtent2D size)
    {
        Vulkan::FrameRing& ring = mRenderer.ring();
        const VkCommandBuffer commands = ring.commands();
        const ViewDesc& main = packet.mViews[packet.mMainView];

        Clockwork::DrawPass pass;
        pass.mScene = packet.mScene;
        pass.mColourFormat = mColour.mFormat;
        pass.mDepthFormat = mDepth.mFormat;
        pass.mWidth = size.width;
        pass.mHeight = size.height;
        pass.mSimulationTime = packet.mSimulationTime;
        pass.mSky = mSky.mView;
        pass.mCamera = main.mCamera.get();
        pass.mReflectionMap = mReflectionMap;
        setDepthInputs(pass, packet);
        setShadowInputs(pass, packet);
        pass.mSlotRead = mSlotSurface.mImage != VK_NULL_HANDLE;
        // Shares the pass never wrote must not be read.
        if (pass.mSlotRead && mDepthPrepassed && !mSlotsShaded)
            pass.mLocalCount = 0;
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        ring.beginTimestamp("gpu.main");
        VkClearColorValue clear{};
        clear.float32[0] = main.mClearColour.x();
        clear.float32[1] = main.mClearColour.y();
        clear.float32[2] = main.mClearColour.z();
        clear.float32[3] = main.mClearColour.w();
        const Vulkan::ImageHandle* const normals = sceneNormals(packet, size);
        pass.mSamples = drawnDepth().mSamples;
        MainSamples samples;
        samples.mColour = &mColourSamples;
        samples.mDepth = &mDepthSamples;
        samples.mNormals = &mNormalsSamples;
        // Debug geometry and the video read the resolved depth.
        samples.mResolveDepth = !packet.mDebug.mDraws.empty() || packet.mDebug.mHud || videoDepth();
        const bool firstPerson = scene != nullptr && scene->drawsFirstPerson();
        samples.mResolveColours = !firstPerson;
        samples.mStoreDepth = packet.mScene.mSun.has_value();
        const bool sampled = mDepthSamples.mImage != VK_NULL_HANDLE;
        const PostChainDesc* const chain = packet.mPost.mChain.get();
        DrawPass distortion = pass;
        distortion.mPhase = DrawPhase::Distortion;
        mDistorts = chain != nullptr && chain->mDistortion && scene != nullptr
            && (scene->hasRanges(distortion) || scene->hasHeat());
        // The copy or resolve costs a pass; skip unread.
        bool readsOpaqueDepth = true;
        if (scene != nullptr)
        {
            DrawPass reader = pass;
            reader.mPhase = DrawPhase::AfterResolve;
            DrawPass arms = pass;
            arms.mPhase = DrawPhase::FirstPerson;
            readsOpaqueDepth = (chain != nullptr && chain->mDepth) || mDistorts
                || scene->readsPassInput(reader, Vulkan::Bindings::sPassOpaqueDepth)
                || (firstPerson && scene->readsPassInput(arms, Vulkan::Bindings::sPassOpaqueDepth));
            if (packet.mCapture)
                mOpaqueColourMade = scene->readsPassInput(reader, Vulkan::Bindings::sPassOpaqueColor);
        }
        if (packet.mCapture)
            mOpaqueDepthMade = readsOpaqueDepth;
        drawMainPass(mRenderer.device().commands(), commands, scene, mColour, mDepth, mOpaqueDepth, size, clear, pass,
            mOpaqueDepthReady, mDepthPrepassed && (!packet.mScene.mWireframe || packet.mScene.mWireframeDepth),
            &mOpaqueColour, normals, sampled ? &samples : nullptr, &ring, readsOpaqueDepth);
        ring.endTimestamp();
        // Runs when post reads depth or distortion draws.
        if (scene != nullptr && chain != nullptr && (chain->mDepth || mDistorts)
            && Settings::postProcessing().mTransparentPostpass)
        {
            ring.beginTimestamp("gpu.postdepth");
            drawPostDepth(mRenderer.device().commands(), commands, *scene, mOpaqueDepth, pass);
            ring.endTimestamp();
        }
        // Above one sample it draws over the final resolve.
        if (!sampled)
            drawDebug(packet, size);
        // The heat haze keeps arm pixels still.
        const bool armsRead = firstPerson && mDistorts && scene->hasHeat();
        if (firstPerson)
        {
            ring.beginTimestamp("gpu.firstperson");
            pass.mOpaqueDepth = mOpaqueDepth.mSampleView;
            pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            drawFirstPerson(mRenderer.device().commands(), commands, *scene, mColour, mFirstPersonDepth, size, pass,
                normals, sampled ? &samples : nullptr, (chain != nullptr && chain->mDepth) || armsRead);
            ring.endTimestamp();
        }
        if (sampled)
            drawDebug(packet, size);
        if (mDistorts)
        {
            ring.beginTimestamp("gpu.distortion");
            pass.mOpaqueDepth = mOpaqueDepth.mSampleView;
            pass.mOpaqueDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            pass.mArmsDepth = armsRead ? mFirstPersonDepth.mSampleView : VK_NULL_HANDLE;
            pass.mArmsSamples = mFirstPersonDepth.mSamples;
            drawDistortion(mRenderer.device().commands(), commands, scene, sceneDistortion(size), pass);
            ring.endTimestamp();
        }
        publishShadows(packet, pass);
        if (scene != nullptr)
            warmNextChain(packet, pass, *scene, size);
    }

    std::vector<PassProfile> FrameDriver::materialProfiles() const
    {
        const Vulkan::Device& device = mRenderer.device();
        const Vulkan::VulkanCaps& caps = device.caps();
        PassProfile profile;
        profile.mColourFormat = sceneColourFormat(Settings::classicGroups(Settings::values(), true));
        profile.mDepthFormat = mSceneDepth;
        profile.mShadowFormat = sampledDepthFormat(device);
        profile.mCasting = shadowCasting();
        profile.mSamples = caps.mSamples;
        profile.mFirstPersonSamples = caps.mSamples;
        profile.mPrepass = true;
        profile.mSlotSurface = slotSurfaceWanted(caps);
        profile.mWireframe = mSceneState.mWireframe;
        bool normals = false;
        if (mPostProcessor != nullptr && mPostProcessor->isEnabled())
        {
            profile.mDistortionFormat = sDistortionFormat;
            profile.mPostDepth = Settings::postProcessing().mTransparentPostpass;
            normals = true;
        }
        std::vector<PassProfile> result{ profile };
        if (normals)
        {
            const std::size_t plain = result.size();
            for (std::size_t index = 0; index < plain; ++index)
            {
                profile = result[index];
                profile.mNormalsFormat = sNormalsFormat;
                result.push_back(profile);
            }
        }
        return result;
    }

    PassProfile FrameDriver::passProfile(const FramePacket& packet, const GpuScene& scene) const
    {
        PassProfile profile;
        profile.mColourFormat = mColour.mFormat;
        profile.mDepthFormat = mDepth.mFormat;
        const PostChainDesc* const chain = packet.mPost.mChain.get();
        profile.mNormalsFormat = chain != nullptr && chain->mNormals ? sNormalsFormat : VK_FORMAT_UNDEFINED;
        profile.mDistortionFormat = chain != nullptr && chain->mDistortion ? sDistortionFormat : VK_FORMAT_UNDEFINED;
        profile.mShadowFormat = packet.mShadows ? mShadowMaps[0].mFormat : VK_FORMAT_UNDEFINED;
        profile.mCasting = shadowCasting();
        profile.mWireframe = packet.mScene.mWireframe;
        profile.mSamples = drawnDepth().mSamples;
        profile.mFirstPersonSamples = mFirstPersonDepth.mSamples;
        profile.mPostDepthSamples = mOpaqueDepth.mSamples;
        profile.mPrepass = !packet.mScene.mWireframe || packet.mScene.mWireframeDepth;
        profile.mSlotSurface = mSlotSurface.mImage != VK_NULL_HANDLE;
        profile.mPostDepth = chain != nullptr && (chain->mDepth || chain->mDistortion)
            && Settings::postProcessing().mTransparentPostpass;
        return profile;
    }

    void FrameDriver::warmNextChain(const FramePacket& packet, DrawPass pass, GpuScene& scene, VkExtent2D size)
    {
        const PostChainDesc* const next = packet.mPost.mNext.get();
        // Discovery frames switch chains, so play compiles nothing.
        if (next == nullptr || !scene.twinsCurrent() || packet.mKind == FrameKind::Game)
            return;
        // Probe each pass without consuming discovery misses.
        pass.mScene.mPipelines = PipelineMode::Probe;
        bool ready = true;
        const auto probe = [&] {
            bool complete = false;
            scene.draw(pass, &complete);
            ready = ready && complete;
        };
        pass.mNormalsFormat = next->mNormals ? sNormalsFormat : VK_FORMAT_UNDEFINED;
        for (const DrawPhase phase : { DrawPhase::BeforeResolve, DrawPhase::AfterResolve, DrawPhase::FirstPerson })
        {
            pass.mPhase = phase;
            pass.mSamples = phase == DrawPhase::FirstPerson ? mFirstPersonDepth.mSamples : drawnDepth().mSamples;
            probe();
        }
        pass.mNormalsFormat = VK_FORMAT_UNDEFINED;
        pass.mSamples = VK_SAMPLE_COUNT_1_BIT;
        pass.mPhase = DrawPhase::Distortion;
        const bool distorts = next->mDistortion && scene.hasRanges(pass);
        if (distorts)
        {
            pass.mColourFormat = sDistortionFormat;
            pass.mDepthFormat = VK_FORMAT_UNDEFINED;
            pass.mWidth = sceneDistortion(size).mWidth;
            pass.mHeight = sceneDistortion(size).mHeight;
            probe();
        }
        if ((next->mDepth || distorts) && Settings::postProcessing().mTransparentPostpass)
        {
            pass.mPhase = DrawPhase::TransparentDepth;
            pass.mColourFormat = VK_FORMAT_UNDEFINED;
            pass.mDepthFormat = mOpaqueDepth.mFormat;
            pass.mWidth = size.width;
            pass.mHeight = size.height;
            probe();
        }
        if (ready)
            mWarmGeneration.store(packet.mPost.mNextGeneration, std::memory_order_release);
    }

    bool FrameDriver::preparingViews()
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        return mRequests.pending() || !mDeferred.empty() || mViewsPending.load(std::memory_order_relaxed);
    }

    void FrameDriver::preparePost()
    {
        if (mPostProcessor == nullptr || !mPostProcessor->isEnabled())
            return;
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        mPostBuild.mShaders = mShaders.load(std::memory_order_relaxed);
        if (scene == nullptr || scene->pipelines() == nullptr || mPostBuild.mShaders == nullptr)
            throw PreparationError{};
        std::vector<VFS::Path::Normalized> files(
            mPostProcessor->getTechniqueFiles().begin(), mPostProcessor->getTechniqueFiles().end());
        std::sort(files.begin(), files.end());
        std::vector<std::shared_ptr<Fx::Technique>> templates;
        templates.reserve(files.size());
        for (const VFS::Path::Normalized& path : files)
            templates.push_back(mPostProcessor->loadTechnique(VFS::Path::NormalizedView(path), false));
        for (const std::shared_ptr<Fx::Technique>& technique : mPostProcessor->getTemplates())
            if (std::find(templates.begin(), templates.end(), technique) == templates.end())
                templates.push_back(technique);
        std::vector<PostTechnique> techniques;
        for (const std::shared_ptr<Fx::Technique>& technique : templates)
            if (technique->isValid())
                techniques.push_back(describeTechnique(*technique));
        mPostBuild.mExposureSpeed = Settings::postProcessing().mAutoExposureSpeed;
        mPostBuild.mToneMap = Settings::vulkanShading().mToneMapping;
        mPostCompiler.prepare(std::move(techniques), *scene->pipelines(), mPostBuild);
        mWarmGeneration.store(std::numeric_limits<std::uint64_t>::max(), std::memory_order_release);
    }

    void FrameDriver::enablePost()
    {
        // A launch without post processing compiled no programs.
        if (!mPostCompiler.hasPrograms())
            preparePost();
    }

    std::optional<PostWish> FrameDriver::postWish() const
    {
        if (mPostProcessor == nullptr || !mPostProcessor->isEnabled())
            return PostWish{};
        const PostChainDesc* const chain = mPostCompiler.latest();
        if (chain == nullptr || mPostCompiler.isCompiling())
            return std::nullopt;
        PostWish wish;
        // Frames skip a chain that draws nothing.
        if (chain->mTechniques.empty() && !chain->toneMaps())
            return wish;
        wish.mNormalsFormat = chain->mNormals ? sNormalsFormat : VK_FORMAT_UNDEFINED;
        wish.mDistortionFormat = chain->mDistortion ? sDistortionFormat : VK_FORMAT_UNDEFINED;
        wish.mPostDepth = (chain->mDepth || chain->mDistortion) && Settings::postProcessing().mTransparentPostpass;
        return wish;
    }

    bool FrameDriver::takePostChange()
    {
        const std::optional<PostWish> wish = postWish();
        if (!wish.has_value())
            return false;
        // The first wish is the one preparation followed.
        const std::optional<PostWish> taken = std::exchange(mTakenPost, wish);
        return taken.has_value() && *taken != *wish;
    }

    void FrameDriver::completeMaterials()
    {
        if (mPostProcessor != nullptr && mPostProcessor->isEnabled())
            mPostCompiler.completeMaterials();
    }

    bool FrameDriver::compilingPost() const
    {
        return mPostProcessor != nullptr && mPostProcessor->isEnabled() && mPostCompiler.isCompiling();
    }

    bool FrameDriver::preparingPost() const
    {
        return mPostProcessor != nullptr && mPostProcessor->isEnabled() && mPostCompiler.isPreparing();
    }

    const Vulkan::ImageHandle& FrameDriver::sceneDistortion(VkExtent2D size)
    {
        if (mDistortion.mImage == VK_NULL_HANDLE)
        {
            Vulkan::TargetOptions options;
            options.mFormat = sDistortionFormat;
            options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            options.mWidth
                = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(size.width) * sDistortionRatio));
            options.mHeight
                = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(size.height) * sDistortionRatio));
            mDistortion = Vulkan::createTarget(mRenderer.device(), options, "scene distortion");
        }
        return mDistortion;
    }

    const Vulkan::ImageHandle* FrameDriver::sceneNormals(const FramePacket& packet, VkExtent2D size)
    {
        if (packet.mPost.mChain == nullptr || !packet.mPost.mChain->mNormals)
            return nullptr;
        if (mNormals.mImage == VK_NULL_HANDLE)
        {
            Vulkan::TargetOptions options;
            options.mFormat = sNormalsFormat;
            options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mWidth = size.width;
            options.mHeight = size.height;
            mNormals = Vulkan::createTarget(mRenderer.device(), options, "scene normals");
            options.mSamples = mDepthSamples.mSamples;
            options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
            if (options.mSamples != VK_SAMPLE_COUNT_1_BIT)
                mNormalsSamples = Vulkan::createTarget(mRenderer.device(), options, "scene normals samples");
        }
        return &mNormals;
    }

    void FrameDriver::drawDebug(const FramePacket& packet, VkExtent2D size)
    {
        Shader::ShaderManager* const shaders = mShaders.load(std::memory_order_relaxed);
        if ((packet.mDebug.mDraws.empty() && !packet.mDebug.mHud) || shaders == nullptr)
            return;
        mHudMaps.clear();
        if (packet.mDebug.mHud)
        {
            // The classic HUD's squares along the bottom.
            constexpr std::int32_t side = 200;
            const std::int32_t top = static_cast<std::int32_t>(size.height) - side;
            std::int32_t next = 0;
            for (std::size_t cascade = 0; cascade < packet.mShadowViews.size(); ++cascade)
            {
                if (!packet.mShadowViews[cascade].has_value() || mShadowMaps[cascade].mImage == VK_NULL_HANDLE)
                    continue;
                const ViewDesc& view = packet.mViews[*packet.mShadowViews[cascade]];
                DebugHudMap& map = mHudMaps.emplace_back();
                map.mView = mShadowMaps[cascade].mView;
                map.mRect = { { side * static_cast<std::int32_t>(cascade), top }, { side, side } };
                map.mViewProjection = osg::Matrixf(view.mView * view.mProjection);
                next = side * static_cast<std::int32_t>(cascade + 1);
            }
            if (!packet.mSlotViews.empty() && mSlotAtlas.mImage != VK_NULL_HANDLE && mSlotAtlas.mHeight != 0)
            {
                const auto width = static_cast<std::uint32_t>(side * mSlotAtlas.mWidth / mSlotAtlas.mHeight);
                for (const VkImageView layer : mSlotLayers)
                {
                    DebugHudMap& map = mHudMaps.emplace_back();
                    map.mView = layer;
                    map.mRect = { { next, top }, { width, side } };
                    next += static_cast<std::int32_t>(width);
                }
            }
        }
        const VkCommandBuffer commands = mRenderer.ring().commands();
        const VkImageAspectFlags depthAspect = Vulkan::depthAspects(mDepth.mFormat);
        const std::array before{
            makeBarrier(mColour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
            makeBarrier(mDepth.mImage, depthAspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT),
        };
        mRenderer.device().commands().barrier(commands, before);
        DebugTarget target;
        target.mColour = mColour.mView;
        target.mColourFormat = mColour.mFormat;
        target.mDepth = mDepth.mView;
        target.mDepthFormat = mDepth.mFormat;
        target.mSize = size;
        if (!mDebug->draw(packet.mDebug, *shaders, target, mHudMaps))
            return;
        // The first person pass draws over it.
        const VkImageMemoryBarrier2 after
            = makeBarrier(mColour.mImage, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        mRenderer.device().commands().barrier(commands, after);
    }

    bool FrameDriver::resizePrecipitation(const ViewDesc& view)
    {
        const AttachmentDesc* const found = depthAttachment(view);
        if (found == nullptr)
            return false;

        const std::uint32_t width = static_cast<std::uint32_t>(found->mWidth);
        const std::uint32_t height = static_cast<std::uint32_t>(found->mHeight);
        if (mPrecipitationDepth.mImage != VK_NULL_HANDLE && mPrecipitationDepth.mWidth == width
            && mPrecipitationDepth.mHeight == height)
            return true;

        const Vulkan::Device& device = mRenderer.device();
        const VkFormat format = sampledDepthFormat(device);
        device.waitIdle();
        Vulkan::resetTarget(device, mPrecipitationDepth);
        mPrecipitationReady = false;

        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mAspect = Vulkan::depthAspects(format);
        options.mWidth = width;
        options.mHeight = height;
        mPrecipitationDepth = Vulkan::createTarget(device, options, "precipitation depth");
        return true;
    }

    void FrameDriver::setDepthInputs(DrawPass& pass, const FramePacket& packet) const
    {
        if (!mPrecipitationActive || !packet.mPrecipitationView.has_value())
            return;
        const ViewDesc& view = packet.mViews[*packet.mPrecipitationView];
        pass.mOrthoDepth = mPrecipitationDepth.mSampleView;
        pass.mOrthoDepthLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        pass.mDepthSpace = view.mDepthSpace;
        pass.mHasDepthSpace = true;
    }

    bool FrameDriver::blit(const FramePacket& packet, std::uint32_t image, VkExtent2D size, std::size_t index,
        const Vulkan::ImageHandle* shown, bool bounceReady)
    {
        Vulkan::FrameRing& ring = mRenderer.ring();
        Vulkan::Swapchain& swapchain = mRenderer.swapchain();
        const VkCommandBuffer commands = ring.commands();
        const VkImage present = swapchain.image(image);
        const bool multisample = mGuiSamples.mImage != VK_NULL_HANDLE
            && ((packet.mGui.mHeld && !packet.mGui.mDraws.empty())
                || (packet.mStats.mHeld && packet.mStats.mQuads != 0));
        const VkImage drawn = multisample ? mGuiSamples.mImage : present;

        // The post chain already reads the colour.
        if (shown == nullptr)
            barrier(mRenderer.device().commands(), commands, mColour.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        barrier(mRenderer.device().commands(), commands, present, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        if (multisample)
            barrier(mRenderer.device().commands(), commands, drawn, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(
            multisample ? mGuiSamples.mView : swapchain.view(image), VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(size, &colour, 1);

        mLastShown = shown != nullptr ? *shown : mColour;
        mLastShownColour = shown == nullptr;
        mLastShownGame = packet.mKind == FrameKind::Game;
        ring.beginTimestamp("gpu.present");
        GpuScene* const scene = mScene.load(std::memory_order_relaxed);
        if (mPresent != VK_NULL_HANDLE && (mPresentGiView == 0 || scene != nullptr))
        {
            std::byte* const mapped = static_cast<std::byte*>(mPresentValues.mMapped) + sSliceBytes * index;
            const std::array<float, 3> gamma{ packet.mGamma, packet.mContrast,
                mPresentGiView == 0 && shown != nullptr ? 1.f : 0.f };
            std::memcpy(mapped, gamma.data(), sizeof(gamma));

            mRenderer.device().commands().beginRendering(commands, &rendering);
            Vulkan::setViewport(commands, size);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, multisample ? mPresentSamples : mPresent);
            const VkDescriptorImageInfo source = mPresentGiView != 0
                ? scene->bounceView(bounceReady)
                : VkDescriptorImageInfo{ mSampler, shown != nullptr ? shown->mView : mColour.mView,
                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            bindPresent(index, source);
            vkCmdDraw(commands, 3, 1, 0, 0);
            mRenderer.device().commands().endRendering(commands);
        }
        else
        {
            // Without a present program the GUI draws over black.
            colour.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            colour.clearValue.color = { { 0.f, 0.f, 0.f, 1.f } };
            mRenderer.device().commands().beginRendering(commands, &rendering);
            mRenderer.device().commands().endRendering(commands);
        }
        ring.endTimestamp();

        mHistory.mReady = false;
        if (swapchain.readable())
            resizeHistory(size);
        const auto take = [&](Slot& slot) {
            copyImage(mRenderer.device().commands(), commands, present, slot.mBuffer, size);
            slot.mReady = true;
            slot.mFrame = packet.mFrame;
            slot.mFormat = swapchain.format();
            slot.mStamp = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        };
        const bool read = swapchain.readable()
            && (packet.mCapture || packet.mReadGui || mDumping.load(std::memory_order_relaxed) || mVideo->mDue
                || mRenderer.device().instance().fullDiagnostics());
        const auto takeBase = [&] {
            copyBarrier(mRenderer.device().commands(), commands, mHistory.mBuffer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            take(mHistory);
            mHistory.mReady = false;
            mHistoryIndex = index;
            if (read)
            {
                take(mSlots[index]);
                mSlots[index].mStamp = mHistory.mStamp;
            }
            recordVideo(present, size, index);
        };
        // A loading frame shows the GUI alone.
        const bool afterGui = packet.mKind == FrameKind::Loading && swapchain.readable();
        // Only a waiting reader pays for the copy.
        const bool base = afterGui || (swapchain.readable() && (read || mWantBase.load(std::memory_order_relaxed)));
        // A capture reads the frame before the GUI draws.
        if (base && !afterGui)
        {
            if (multisample)
            {
                resolveGui(image, size, index);
                barrier(mRenderer.device().commands(), commands, drawn, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            }
            barrier(mRenderer.device().commands(), commands, present, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            takeBase();
            if (mRenderer.device().instance().fullDiagnostics())
                keepGoodFrame(present, size);
            barrier(mRenderer.device().commands(), commands, present, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
        else
        {
            // The GUI loads what the present pass stored.
            const VkImageMemoryBarrier2 afterPresent
                = makeBarrier(drawn, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            mRenderer.device().commands().barrier(commands, afterPresent);
        }

        if (packet.mFrameCopy.has_value() && !packet.mFrameCopy->mAfterGui)
        {
            if (multisample)
            {
                resolveGui(image, size, index);
                barrier(mRenderer.device().commands(), commands, drawn, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            }
            copyPresentedFrame(packet, image, size);
        }
        drawGui(packet, image, size, multisample);
        if (multisample)
            resolveGui(image, size, index);
        if (packet.mFrameCopy.has_value() && packet.mFrameCopy->mAfterGui)
            copyPresentedFrame(packet, image, size);
        Slot& over = mGuiSlots[index];
        over.mReady = packet.mReadGui && swapchain.readable();
        if (over.mReady || afterGui)
        {
            barrier(mRenderer.device().commands(), commands, present, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            if (afterGui)
                takeBase();
            if (over.mReady)
                take(over);
            barrier(mRenderer.device().commands(), commands, present, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }
        barrier(mRenderer.device().commands(), commands, present, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
        return base;
    }

    void FrameDriver::keepGoodFrame(VkImage present, VkExtent2D size)
    {
        const auto [width, height] = reducedSize(size, Diagnostics::sLastFrameWidth);
        // Two frames back finished; no frame writes it yet.
        if (mGoodFrames >= mGoodSlots.size() - 1)
        {
            const Slot& done = mGoodSlots[(mGoodFrames + 1) % mGoodSlots.size()];
            Diagnostics::publishLastFrame(done.mMapped, done.mWidth, done.mHeight, done.mFrame);
        }
        if (mGoodImage.mWidth != width || mGoodImage.mHeight != height)
        {
            // Nothing is published across a resize.
            Diagnostics::publishLastFrame(nullptr, 0, 0, 0);
            mRenderer.device().waitIdle();
            Vulkan::resetTarget(mRenderer.device(), mGoodImage);
            Vulkan::TargetOptions options;
            options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
            options.mUsage
                = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mWidth = width;
            options.mHeight = height;
            mGoodImage = Vulkan::createTarget(mRenderer.device(), options, "last good frame");
            mGoodFrames = 0;
        }
        Slot& slot = mGoodSlots[mGoodFrames % mGoodSlots.size()];
        resizeSlot(slot, width, height, mSlots.size() + mGoodFrames % mGoodSlots.size());
        slot.mFrame = mGoodFrames++;
        shrinkImage(
            mRenderer.device().commands(), mRenderer.ring().commands(), present, size, mGoodImage, slot.mBuffer);
    }

    void FrameDriver::drawGui(const FramePacket& packet, std::uint32_t image, VkExtent2D size, bool multisample)
    {
        Shader::ShaderManager* shaders = mShaders.load(std::memory_order_relaxed);
        if (shaders == nullptr)
            shaders = mGuiShaders.load(std::memory_order_relaxed);
        if (shaders == nullptr)
            return;
        GuiTarget target;
        target.mView = multisample ? mGuiSamples.mView : mRenderer.swapchain().view(image);
        target.mFormat = multisample ? mGuiSamples.mFormat : mRenderer.swapchain().format();
        target.mSamples = multisample ? mGuiSamples.mSamples : VK_SAMPLE_COUNT_1_BIT;
        target.mSize = size;
        target.mGamma = packet.mGamma;
        target.mContrast = packet.mContrast;
        mGui->draw(packet.mGui, *shaders, target);
        if (packet.mStats.mHeld && packet.mStats.mQuads != 0)
            barrier(mRenderer.device().commands(), mRenderer.ring().commands(),
                multisample ? mGuiSamples.mImage : mRenderer.swapchain().image(image),
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        mStats->draw(packet.mStats, *shaders, target);
    }

    void FrameDriver::buildPresent()
    {
        Shader::ShaderManager* shaders = mShaders.load(std::memory_order_relaxed);
        if (shaders == nullptr)
            shaders = mGuiShaders.load(std::memory_order_relaxed);
        const VkFormat format = mRenderer.swapchain().format();
        unsigned int giView = mPresentGiView;
        if (shaders != nullptr && mPresentGeneration != shaders->getDefineGeneration())
        {
            mPresentGeneration = shaders->getDefineGeneration();
            const auto defines = shaders->getGlobalDefines();
            const auto found = defines.find("giView");
            giView = found != defines.end() && found->second == "2" ? 2u
                : found != defines.end() && found->second == "1"    ? 1u
                                                                    : 0u;
        }
        if (shaders != nullptr && mPresentTried && (mPresentFormat != format || mPresentGiView != giView))
        {
            CompileScope::require("present format");
            for (VkPipeline* pipeline : { &mPresent, &mPresentSamples, &mGuiResolve })
            {
                if (*pipeline != VK_NULL_HANDLE)
                    mRenderer.ring().retire([device = mRenderer.device().handle(),
                                                held = *pipeline] { vkDestroyPipeline(device, held, nullptr); },
                        mRenderer.ring().submitted());
                *pipeline = VK_NULL_HANDLE;
            }
            mPresentTried = false;
        }
        if (mPresentTried || shaders == nullptr)
        {
            if (mPresent == VK_NULL_HANDLE && shaders != nullptr)
                CompileScope::require("present pipeline");
            return;
        }
        CompileScope::require("present pipeline");
        mPresentTried = true;
        mPresentFormat = format;
        mPresentGiView = giView;

        const Vulkan::Device& device = mRenderer.device();
        const Shader::SpirvTarget target = mRenderer.sceneDevice().mTarget;
        const Shader::ShaderManager::DefineMap defines{ { "disableNormals", "1" },
            { "guiLinearResolve", device.caps().mLinearGuiResolve ? "1" : "0" }, { "giView", std::to_string(giView) } };
        const std::unique_ptr<Shader::SpirvProgram> program
            = shaders->compileFixedProgram("clockwork/present.vert", "clockwork/present.frag", target, defines);
        if (program == nullptr)
        {
            Log(Debug::Error) << "The present pass has no shaders";
            throw PreparationError{};
        }

        if (mPresentValues.mBuffer == VK_NULL_HANDLE)
        {
            VkSamplerCreateInfo samplerInfo{};
            samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            samplerInfo.magFilter = VK_FILTER_LINEAR;
            samplerInfo.minFilter = VK_FILTER_LINEAR;
            samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            Vulkan::check(vkCreateSampler(device.handle(), &samplerInfo, nullptr, &mSampler), "vkCreateSampler");
            device.setName(Vulkan::objectHandle(mSampler), VK_OBJECT_TYPE_SAMPLER, "present sampler");

            Vulkan::requireBuffer(device,
                { .mBytes = sPresentBytes,
                    .mUsage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                    .mHost = Vulkan::HostAccess::Write },
                "present values", mPresentValues);
            if (mPresentValues.mMapped == nullptr)
            {
                Log(Debug::Error) << "The present values are not mapped";
                return;
            }
            std::memset(mPresentValues.mMapped, 0, sPresentBytes);
        }

        Clockwork::PipelineKey key;
        key.mColourFormat = mRenderer.swapchain().format();
        key.mCullMode = VK_CULL_MODE_NONE;
        key.mDepthTest = false;
        key.mDepthWrite = false;
        key.mPostPass = true;
        mPresent = Clockwork::buildPipeline(device, mRenderer.layouts(), mRenderer.pipelineCache(), key, *program);
        if (mPresent == VK_NULL_HANDLE)
            throw PreparationError{};
        device.setName(Vulkan::objectHandle(mPresent), VK_OBJECT_TYPE_PIPELINE, "present pipeline");
        if (mGuiSamples.mImage == VK_NULL_HANDLE)
            return;
        key.mColourFormat = mGuiSamples.mFormat;
        key.mSamples = mGuiSamples.mSamples;
        mPresentSamples
            = Clockwork::buildPipeline(device, mRenderer.layouts(), mRenderer.pipelineCache(), key, *program);
        std::optional<std::vector<std::uint32_t>> resolve
            = shaders->compileTemplate("clockwork/guiresolve.frag", defines, Shader::SpirvStage::Fragment, target);
        if (!resolve.has_value())
            throw PreparationError{};
        program->mFragment = std::move(*resolve);
        key.mColourFormat = format;
        key.mSamples = VK_SAMPLE_COUNT_1_BIT;
        mGuiResolve = Clockwork::buildPipeline(device, mRenderer.layouts(), mRenderer.pipelineCache(), key, *program);
        if (mPresentSamples == VK_NULL_HANDLE || mGuiResolve == VK_NULL_HANDLE)
            throw PreparationError{};
        device.setName(Vulkan::objectHandle(mPresentSamples), VK_OBJECT_TYPE_PIPELINE, "multisample present pipeline");
        device.setName(Vulkan::objectHandle(mGuiResolve), VK_OBJECT_TYPE_PIPELINE, "GUI resolve pipeline");
    }

    void FrameDriver::resizeGui(VkExtent2D size)
    {
        const Vulkan::Device& device = mRenderer.device();
        if (device.caps().mSamples == VK_SAMPLE_COUNT_1_BIT
            || (mGuiSamples.mWidth == size.width && mGuiSamples.mHeight == size.height))
            return;
        device.waitIdle();
        Vulkan::resetTarget(device, mGuiSamples);
        Vulkan::TargetOptions options;
        options.mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        if (device.caps().mLinearGuiResolve)
            options.mSampleFormat = VK_FORMAT_R8G8B8A8_SRGB;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mSamples = device.caps().mSamples;
        options.mWidth = size.width;
        options.mHeight = size.height;
        mGuiSamples = Vulkan::createTarget(device, options, "GUI samples");
    }

    void FrameDriver::resolveGui(std::uint32_t image, VkExtent2D size, std::size_t index)
    {
        Vulkan::FrameRing& ring = mRenderer.ring();
        const VkCommandBuffer commands = ring.commands();
        barrier(mRenderer.device().commands(), commands, mGuiSamples.mImage, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        barrier(mRenderer.device().commands(), commands, mRenderer.swapchain().image(image),
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const VkRenderingAttachmentInfo colour
            = Vulkan::colourAttachment(mRenderer.swapchain().view(image), VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(size, &colour, 1);
        ring.beginTimestamp("gpu.gui.resolve");
        mRenderer.device().commands().beginRendering(commands, &rendering);
        Vulkan::setViewport(commands, size);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mGuiResolve);
        bindPresent(index, { mSampler, mGuiSamples.mSampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
        vkCmdDraw(commands, 3, 1, 0, 0);
        mRenderer.device().commands().endRendering(commands);
        ring.endTimestamp();
    }

    void FrameDriver::bindPresent(std::size_t index, const VkDescriptorImageInfo& image)
    {
        const Vulkan::Layouts& layouts = mRenderer.layouts();
        const VkCommandBuffer commands = mRenderer.ring().commands();

        const VkDescriptorBufferInfo buffer{ mPresentValues.mBuffer, sSliceBytes * index, sSliceBytes };
        std::array writes{ Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassLastShader, &image),
            Vulkan::bufferWrite(
                VK_NULL_HANDLE, Vulkan::Bindings::sBlockFragment, &buffer, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) };
        layouts.bindPass(mRenderer.ring(), commands, VK_PIPELINE_BIND_POINT_GRAPHICS, writes);
    }

    void FrameDriver::createSlotSurface(std::uint32_t width, std::uint32_t height)
    {
        Vulkan::TargetOptions slots;
        slots.mFormat = Clockwork::sSlotSurfaceFormat;
        slots.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        slots.mWidth = width;
        slots.mHeight = height;
        slots.mSamples = mRenderer.device().caps().mSamples;
        mSlotSurface = Vulkan::createTarget(mRenderer.device(), slots, "slot surface");
    }

    void FrameDriver::syncSlotSurface(bool wanted)
    {
        // Shadow settings can change it without a resize.
        if (wanted == (mSlotSurface.mImage != VK_NULL_HANDLE) || mDepth.mImage == VK_NULL_HANDLE)
            return;
        mRenderer.device().waitIdle();
        Vulkan::resetTarget(mRenderer.device(), mSlotSurface);
        if (wanted)
            createSlotSurface(mDepth.mWidth, mDepth.mHeight);
    }

    VkFormat sceneColourFormat(const Settings::ClassicGroups& classic)
    {
        return classic.mWater && classic.mWeather && classic.mLighting && classic.mShadows && classic.mParticles
            ? VK_FORMAT_R8G8B8A8_UNORM
            : VK_FORMAT_R16G16B16A16_SFLOAT;
    }

    bool FrameDriver::resizeTargets(std::uint32_t width, std::uint32_t height, VkFormat format)
    {
        const Vulkan::VulkanCaps& caps = mRenderer.device().caps();
        if (mSky.mImage != VK_NULL_HANDLE && mSky.mFormat != format)
        {
            mRenderer.device().waitIdle();
            Vulkan::resetTarget(mRenderer.device(), mSky);
        }
        if (mSky.mImage == VK_NULL_HANDLE && Shader::skyBlendingEnabled())
        {
            const osg::Vec2f resolution = Settings::fog().mSkyRttResolution;
            Vulkan::TargetOptions sky;
            sky.mFormat = format;
            sky.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            sky.mWidth = std::max(1u, static_cast<std::uint32_t>(resolution.x()));
            sky.mHeight = std::max(1u, static_cast<std::uint32_t>(resolution.y()));
            mSky = Vulkan::createTarget(mRenderer.device(), sky, "sky colour");
        }
        if (mColour.mWidth == width && mColour.mHeight == height && mColour.mFormat == format
            && mDepth.mFormat == mSceneDepth)
            return false;

        mRenderer.device().waitIdle();
        for (Vulkan::ImageHandle* target : { &mColour, &mDepth, &mOpaqueDepth, &mOpaqueColour, &mFirstPersonDepth,
                 &mNormals, &mColourSamples, &mDepthSamples, &mNormalsSamples, &mDistortion, &mSlotSurface })
            Vulkan::resetTarget(mRenderer.device(), *target);
        mOpaqueDepthReady = false;

        Vulkan::TargetOptions options;
        options.mFormat = format;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mWidth = width;
        options.mHeight = height;
        mColour = Vulkan::createTarget(mRenderer.device(), options, "scene colour");

        options.mUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        // Above one sample a resolve writes it.
        if (caps.mSamples != VK_SAMPLE_COUNT_1_BIT)
            options.mUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        mOpaqueColour = Vulkan::createTarget(mRenderer.device(), options, "opaque colour");

        options.mFormat = mSceneDepth;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mAspect = Vulkan::depthAspects(mSceneDepth);
        mDepth = Vulkan::createTarget(mRenderer.device(), options, "scene depth");

        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        // It draws into the main pass's samples.
        options.mSamples = caps.mSamples;
        mFirstPersonDepth = Vulkan::createTarget(mRenderer.device(), options, "first person depth");
        options.mSamples = VK_SAMPLE_COUNT_1_BIT;

        // The post-pass draws blended depth into it.
        options.mUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        mOpaqueDepth = Vulkan::createTarget(mRenderer.device(), options, "opaque depth");
        if (slotSurfaceWanted(caps))
            createSlotSurface(width, height);
        if (caps.mSamples == VK_SAMPLE_COUNT_1_BIT)
            return true;

        // The images above take the resolves.
        options.mSamples = caps.mSamples;
        options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        mDepthSamples = Vulkan::createTarget(mRenderer.device(), options, "scene depth samples");
        options.mFormat = format;
        options.mAspect = VK_IMAGE_ASPECT_COLOR_BIT;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        mColourSamples = Vulkan::createTarget(mRenderer.device(), options, "scene colour samples");
        return true;
    }

    void FrameDriver::resizeHistory(VkExtent2D size)
    {
        if (mHistory.mWidth == size.width && mHistory.mHeight == size.height)
            return;
        const Vulkan::Device& device = mRenderer.device();
        device.waitIdle();
        Vulkan::destroyBuffer(device.allocator(), mHistory);
        mHistory = {};
        Vulkan::requireBuffer(device,
            { .mBytes = VkDeviceSize{ size.width } * size.height * 4,
                .mUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                .mMemory = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                .mRequired = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT },
            "frame history", mHistory);
        mHistory.mWidth = size.width;
        mHistory.mHeight = size.height;
    }

    void FrameDriver::resizeSlot(
        Slot& slot, std::uint32_t width, std::uint32_t height, std::size_t index, std::uint32_t texelBytes)
    {
        if (slot.mWidth == width && slot.mHeight == height)
            return;

        mRenderer.device().waitIdle();
        Vulkan::destroyBuffer(mRenderer.device().allocator(), slot);
        slot.mReady = false;
        const Vulkan::BufferOptions options{ .mBytes = VkDeviceSize{ width } * height * texelBytes,
            .mUsage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .mHost = Vulkan::HostAccess::Random };
        Vulkan::check(Vulkan::createBuffer(mRenderer.device(), options, std::format("frame readback {}", index), slot),
            "vmaCreateBuffer", "frame readback", options.mBytes);
        slot.mWidth = width;
        slot.mHeight = height;
    }

    void FrameDriver::readSlot(Slot& slot, LastFrame& last, bool& fresh)
    {
        if (!slot.mReady || slot.mMapped == nullptr)
            return;

        CLOCKWORK_SCOPE("clockwork.readback");
        const std::size_t bytes = std::size_t{ slot.mWidth } * slot.mHeight * 4;
        {
            const std::lock_guard<std::mutex> guard(mShadowMutex);
            mShadowState.mImageFrame = slot.mFrame;
        }
        const std::lock_guard<std::mutex> lock(mLastMutex);
        last.mBytes.resize(bytes);
        std::memcpy(last.mBytes.data(), slot.mMapped, bytes);
        last.mWidth = slot.mWidth;
        last.mHeight = slot.mHeight;
        last.mFormat = slot.mFormat;
        fresh = true;
    }

    void FrameDriver::dumpSlot(const Slot& slot)
    {
        if (!slot.mReady || slot.mMapped == nullptr)
            return;
        CLOCKWORK_SCOPE("clockwork.dump");
        const std::lock_guard<std::mutex> lock(mDumpMutex);
        if (mDump == nullptr)
            return;
        const bool swap = slot.mFormat == VK_FORMAT_B8G8R8A8_UNORM || slot.mFormat == VK_FORMAT_B8G8R8A8_SRGB;
        mDump->offer(slot.mMapped, slot.mWidth, slot.mHeight, swap, slot.mFrame, slot.mStamp);
        if (mDump->closed())
        {
            mDumping.store(false, std::memory_order_relaxed);
            mDumpGui.store(false, std::memory_order_relaxed);
        }
    }

    void FrameDriver::setDump(std::unique_ptr<FrameDump> dump)
    {
        const std::lock_guard<std::mutex> lock(mDumpMutex);
        mDump = std::move(dump);
        mDumping.store(mDump != nullptr, std::memory_order_relaxed);
        mDumpGui.store(mDump != nullptr && mDump->withGui(), std::memory_order_relaxed);
    }

    bool FrameDriver::dumping() const
    {
        const std::lock_guard<std::mutex> lock(mDumpMutex);
        return mDump != nullptr && !mDump->closed();
    }

    void FrameDriver::setTraceVideo(std::function<void(Diagnostics::TraceShot&&)> sink)
    {
        const std::lock_guard<std::mutex> lock(mVideo->mMutex);
        mVideo->mArmed.store(sink != nullptr, std::memory_order_relaxed);
        mVideo->mSink = std::move(sink);
    }

    void FrameDriver::takeVideo(std::size_t index)
    {
        Video& video = *mVideo;
        const bool armed = video.mArmed.load(std::memory_order_relaxed);
        if (!armed && !video.mWasArmed)
            return;
        CLOCKWORK_SCOPE("clockwork.video");
        video.mDue = false;
        if (!armed)
        {
            // A stopped trace drops its readbacks in flight.
            video.mWasArmed = false;
            for (auto* const slots : { &video.mFrames, &video.mDepths })
                for (Slot& slot : *slots)
                    slot.mReady = false;
            video.mKeys = {};
            return;
        }
        // Each trace times from its own first frame.
        if (!std::exchange(video.mWasArmed, true))
        {
            video.mClock = DumpClock(Diagnostics::sVideoRate);
            video.mKeyClock = DumpClock(1 / Diagnostics::sKeySeconds);
        }
        {
            const std::lock_guard<std::mutex> lock(video.mMutex);
            const auto hand = [&](const Slot& slot, Diagnostics::ShotKind kind) {
                Diagnostics::TraceShot shot;
                shot.mKind = kind;
                const auto* const bytes = static_cast<const std::byte*>(slot.mMapped);
                shot.mBytes.assign(bytes, bytes + std::size_t{ slot.mWidth } * slot.mHeight * 4);
                shot.mWidth = slot.mWidth;
                shot.mHeight = slot.mHeight;
                shot.mSwap = kind != Diagnostics::ShotKind::Depth
                    && (slot.mFormat == VK_FORMAT_B8G8R8A8_UNORM || slot.mFormat == VK_FORMAT_B8G8R8A8_SRGB);
                shot.mFrame = slot.mFrame;
                shot.mWallTime = slot.mStamp;
                video.mSink(std::move(shot));
            };
            Slot& frame = video.mFrames[index];
            const bool key = std::exchange(video.mKeys[index], false);
            if (video.mSink != nullptr && std::exchange(frame.mReady, false))
            {
                hand(frame, Diagnostics::ShotKind::Frame);
                if (key)
                    hand(mSlots[index], Diagnostics::ShotKind::Key);
            }
            if (video.mSink != nullptr && std::exchange(video.mDepths[index].mReady, false))
                hand(video.mDepths[index], Diagnostics::ShotKind::Depth);
        }
        const double stamp = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        video.mDue = video.mClock.due(stamp);
    }

    void FrameDriver::recordVideo(VkImage present, VkExtent2D size, std::size_t index)
    {
        Video& video = *mVideo;
        if (!video.mDue)
            return;
        const VkExtent2D small = reducedSize(size, sVideoWidth);
        fitTarget(mRenderer.device(), video.mImage, small, mRenderer.swapchain().format(), VK_IMAGE_ASPECT_COLOR_BIT,
            "trace video frame");
        Slot& slot = video.mFrames[index];
        resizeSlot(slot, small.width, small.height, index);
        shrinkImage(
            mRenderer.device().commands(), mRenderer.ring().commands(), present, size, video.mImage, slot.mBuffer);
        slot.mReady = true;
        slot.mFrame = mSlots[index].mFrame;
        slot.mStamp = mSlots[index].mStamp;
        slot.mFormat = mSlots[index].mFormat;
        video.mKeys[index] = video.mKeyClock.due(slot.mStamp);
    }

    bool FrameDriver::videoDepth() const
    {
        if (!mVideo->mDue)
            return false;
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(mRenderer.device().physical(), mDepth.mFormat, &properties);
        constexpr VkFormatFeatureFlags blits = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        return (properties.optimalTilingFeatures & blits) == blits;
    }

    void FrameDriver::recordVideoDepth(const FramePacket& packet, std::size_t index)
    {
        if (!videoDepth())
            return;
        Video& video = *mVideo;
        const VkExtent2D size{ mDepth.mWidth, mDepth.mHeight };
        const VkExtent2D small = reducedSize(size, sDepthWidth);
        const VkImageAspectFlags aspects = Vulkan::depthAspects(mDepth.mFormat);
        fitTarget(mRenderer.device(), video.mDepth, small, mDepth.mFormat, aspects, "trace video depth");
        Slot& slot = video.mDepths[index];
        resizeSlot(slot, small.width, small.height, index);
        const Vulkan::Commands& dispatch = mRenderer.device().commands();
        const VkCommandBuffer commands = mRenderer.ring().commands();
        barrier(dispatch, commands, mDepth.mImage, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects);
        shrinkImage(dispatch, commands, mDepth.mImage, size, video.mDepth, slot.mBuffer, VK_IMAGE_ASPECT_DEPTH_BIT);
        barrier(dispatch, commands, mDepth.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, aspects);
        slot.mReady = true;
        slot.mFrame = packet.mFrame;
        slot.mStamp = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    bool FrameDriver::lastFrame(osg::Image& image, osgViewer::Viewer& viewer, osg::Image* withGui)
    {
        {
            const std::lock_guard<std::mutex> guard(mLastMutex);
            mFresh = false;
            mFreshGui = false;
            mReadDone = false;
        }

        // A frame queued already keeps its GUI unread.
        mWantGui = withGui != nullptr;
        mWantBase.store(true, std::memory_order_relaxed);
        frame(viewer);
        mWantGui = false;
        FramePacket packet;
        packet.mReadback = true;
        std::unique_lock<std::mutex> packetLock(mMutex);
        mTaken.wait(packetLock, [this] { return mPackets.size() < Vulkan::sFramesInFlight; });
        mPackets.push_back(std::move(packet));
        packetLock.unlock();
        mQueued.notify_one();

        std::unique_lock<std::mutex> lock(mLastMutex);
        mRead.wait(lock, [this] { return mReadDone; });
        if (!mFresh)
            return false;
        toImage(mLast, image);
        if (withGui != nullptr && mFreshGui)
            toImage(mLastGui, *withGui);
        return true;
    }

    bool FrameDriver::retryShadows()
    {
        std::vector<unsigned int> dropped;
        std::vector<unsigned int> farRetries;
        std::vector<unsigned int> giRetries;
        std::vector<unsigned int> worldRetries;
        {
            const std::lock_guard<std::mutex> lock(mMutex);
            dropped.swap(mDropped);
            farRetries.swap(mFarRetries);
            giRetries.swap(mGiRetries);
            worldRetries.swap(mWorldRetries);
        }
        for (const unsigned int lost : dropped)
        {
            if (mWorldShadows != nullptr)
                mWorldShadows->discardFrame(lost);
            if (mFarShadows != nullptr)
                mFarShadows->discardFrame(lost);
            if (mGiSunMap != nullptr)
                mGiSunMap->discardFrame(lost);
        }
        for (const unsigned int retry : farRetries)
            if (mFarShadows != nullptr)
                mFarShadows->discardFrame(retry);
        for (const unsigned int retry : giRetries)
            if (mGiSunMap != nullptr)
                mGiSunMap->discardFrame(retry);
        for (const unsigned int retry : worldRetries)
            if (mWorldShadows != nullptr)
                mWorldShadows->discardFrame(retry);
        return !dropped.empty() || !farRetries.empty() || !giRetries.empty() || !worldRetries.empty();
    }

    void FrameDriver::dropFrame(const FramePacket& packet)
    {
        if (!mFrameSubmitted)
        {
            mViewTargets->discard();
            mBlit->discard();
            const std::lock_guard<std::mutex> lock(mMutex);
            for (const ViewDesc& view : packet.mViews)
            {
                if (!view.mOnDemand && !view.mBlit)
                    continue;
                for (const AttachmentDesc& attachment : view.mAttachments)
                    if (attachment.mPoint == osg::Camera::COLOR_BUFFER && attachment.mTexture != nullptr)
                    {
                        mViewTargets->request(
                            *attachment.mTexture, *view.mRequest, view.mOnDemand && view.mDeferrals == 0);
                        mGui->forgetTarget(attachment.mTexture.get());
                    }
                mDeferred.push_back({ view.mRequest, view.mRequestScene, view.mDeferrals + 1 });
            }
            mViewsPending.store(mViewTargets->pending(), std::memory_order_relaxed);
        }
        if (packet.mFarView.has_value())
        {
            const FarTile& tile = *packet.mViews[*packet.mFarView].mFar;
            if (tile.mCycle == mFarCycle)
            {
                mFarTiles &= ~(1u << tile.mTile);
                mFarPromote = false;
                // Its promoted front holds no drawing.
                mFarReady = mFarReady && tile.mTile != SceneUtil::FarShadowMap::sWhole;
            }
        }
        if (packet.mGiSunView.has_value())
        {
            const FarTile& tile = *packet.mViews[*packet.mGiSunView].mGiSun;
            if (tile.mCycle == mGiCycle)
            {
                mGiTiles &= ~(1u << tile.mTile);
                mGiPromote = false;
                mGiReady = mGiReady && tile.mTile != SceneUtil::FarShadowMap::sWhole;
            }
        }
        for (const std::size_t index : packet.mWorldViews)
        {
            const ViewDesc& view = packet.mViews[index];
            if (view.mWorldCacheOp == SceneUtil::FaceCache::Store && view.mWorldCache >= 0
                && static_cast<std::size_t>(view.mWorldCache) < mWorldCacheReady.size())
                mWorldCacheReady[view.mWorldCache] = false;
        }
        if (GpuScene* const scene = mScene.load(std::memory_order_relaxed))
            scene->discardFrame(packet.mFrame);
        const std::lock_guard<std::mutex> lock(mMutex);
        mDropped.push_back(packet.mFrame);
    }

    std::size_t FrameDriver::scopeSlot(
        std::string_view name, Diagnostics::ScopeThread thread, Diagnostics::ScopeKind kind)
    {
        auto found = mGpuScopes.find(name);
        if (found == mGpuScopes.end())
        {
            const std::size_t slot = Diagnostics::scopeRegistry().add(name, __FILE__, __LINE__, thread, kind);
            found = mGpuScopes.emplace(name, slot).first;
        }
        return found->second;
    }

    namespace
    {
        std::optional<OcclusionSample> occlusionTimes(std::span<const Vulkan::TimestampPair> pairs)
        {
            OcclusionSample sample;
            bool main = false;
            for (const Vulkan::TimestampPair& pair : pairs)
            {
                if (pair.mEnd < pair.mBegin)
                    return std::nullopt;
                const double seconds = static_cast<double>(pair.mEnd - pair.mBegin) * 1e-9;
                const std::string_view name = pair.mName;
                sample.mSeeded = sample.mSeeded || name == "gpu.prepass.seed";
                if (name == "gpu.hiz" || name == "gpu.cull.resolve")
                    sample.mPyramid += seconds;
                else if (name == "gpu.prepass.seed" || name == "gpu.prepass.rest")
                    sample.mPrepass += seconds;
                else if (name == "gpu.main.opaque")
                    sample.mOpaque += seconds;
                else if (name == "gpu.shadow")
                    sample.mShadow += seconds;
                main = main || name == "gpu.main";
            }
            if (!main)
                return std::nullopt;
            return sample;
        }
    }

    void FrameDriver::takeCounters(std::span<const Vulkan::ScopeCounters> counters)
    {
        if (!mTimestampFrame.mOcclusionSample)
            return;
        OcclusionSample sample;
        for (const Vulkan::ScopeCounters& counter : counters)
        {
            if (counter.mName == sCountedScopes[2])
            {
                sample.mVertices += static_cast<double>(counter.mVertices);
                sample.mFragments += static_cast<double>(counter.mFragments);
                sample.mSamples += static_cast<double>(counter.mSamples);
                continue;
            }
            sample.mPrepassVertices += static_cast<double>(counter.mVertices);
            sample.mPrepassFragments += static_cast<double>(counter.mFragments);
            sample.mPrepassSamples += static_cast<double>(counter.mSamples);
        }
        mOcclusionCounts = sample;
    }

    void FrameDriver::observeOcclusion(GpuScene& scene)
    {
        const auto instances = scene.takeOcclusionCounts();
        if (++mOcclusionQuiet >= 1024)
            logOcclusion("steady");
        if (!mTimestampFrame.mOcclusionSample)
            return;
        mTimestampFrame.mOcclusionSample = false;
        const std::optional<OcclusionSample> times = std::exchange(mOcclusionTimes, std::nullopt);
        const std::optional<OcclusionSample> counts = std::exchange(mOcclusionCounts, std::nullopt);
        if (!times.has_value() || !counts.has_value() || (times->mSeeded && !instances.has_value()))
        {
            ++mOcclusionDropped;
            return;
        }
        OcclusionSample sample = *counts;
        sample.mSeeded = times->mSeeded;
        sample.mPyramid = times->mPyramid;
        sample.mPrepass = times->mPrepass;
        sample.mOpaque = times->mOpaque;
        // Cascades redraw unevenly; every frame since counts.
        const std::size_t mode = sample.mSeeded ? 1 : 0;
        sample.mShadow
            = mShadowFrames[mode] > 0 ? mShadowSum[mode] / static_cast<double>(mShadowFrames[mode]) : times->mShadow;
        mShadowSum[mode] = 0;
        mShadowFrames[mode] = 0;
        sample.mKeepsPrepass = mTimestampFrame.mKeepsPrepass;
        sample.mScreen = mTimestampFrame.mScreen;
        if (sample.mSeeded)
        {
            sample.mHidden = instances->mHidden;
            sample.mDrawn = instances->mDrawn;
            sample.mCasters = instances->mCasters;
            sample.mCastersHidden = instances->mCastersHidden;
        }
        if (mTimestampFrame.mOcclusionEpoch != mOcclusion.epoch())
        {
            ++mOcclusionDropped;
            return;
        }
        mOcclusionSeen = sample;
        ++mOcclusionArrived;
        switch (mOcclusion.observe(mTimestampFrame.mOcclusionEpoch, sample))
        {
            case OcclusionPolicy::Event::Switched:
                logOcclusion("switched");
                break;
            case OcclusionPolicy::Event::Confirmed:
                logOcclusion("confirmed");
                break;
            case OcclusionPolicy::Event::Reverted:
                logOcclusion("reverted");
                break;
            case OcclusionPolicy::Event::Reopened:
                logOcclusion("reopened");
                break;
            case OcclusionPolicy::Event::None:
                break;
        }
    }

    void FrameDriver::logOcclusion(std::string_view what)
    {
        const OcclusionSample& seen = mOcclusionSeen;
        const OcclusionCosts& costs = mOcclusion.last();
        const OcclusionCosts& model = mOcclusion.model();
        const OcclusionTerms& terms = mOcclusion.known();
        Log(Debug::Verbose) << std::format(
            "Occlusion {}: Hi-Z {}{} at frame {} of the view; {} sample: used on {:.3f} off {:.3f}, model on {:.3f} "
            "off {:.3f}, measured on {:.3f} off {:.3f} ms; pyramid {:.3f} prepass {:.3f} opaque {:.3f} ms; "
            "vertices {} fragments {} samples {}; prepass {} {} {}; screen {}; hidden {} drawn {}; shadow {:.3f} ms; "
            "casters {} hidden {}; vertex {:.3f} ns hidden share {:.3f} caster share {:.3f}; probes {} trials {} "
            "reverts {}, samples {} dropped {}, unsampled build {} post {} requests {} views {} ineligible {}",
            what, mOcclusion.enabled() ? "on" : "off", mOcclusion.held() ? " held" : "", mOcclusion.frames(),
            seen.mSeeded ? "on" : "off", costs.mOn * 1e3, costs.mOff * 1e3, model.mOn * 1e3, model.mOff * 1e3,
            mOcclusion.measured(true) * 1e3, mOcclusion.measured(false) * 1e3, seen.mPyramid * 1e3, seen.mPrepass * 1e3,
            seen.mOpaque * 1e3, seen.mVertices, seen.mFragments, seen.mSamples, seen.mPrepassVertices,
            seen.mPrepassFragments, seen.mPrepassSamples, seen.mScreen, seen.mHidden, seen.mDrawn, seen.mShadow * 1e3,
            seen.mCasters, seen.mCastersHidden, terms.mVertex * 1e9, terms.mHidden, terms.mCasters, mOcclusion.probes(),
            mOcclusion.trials(), mOcclusion.reverts(), mOcclusionArrived, mOcclusionDropped, mOcclusionTally[0],
            mOcclusionTally[1], mOcclusionTally[2], mOcclusionTally[3], mOcclusionTally[4]);
        mOcclusionTally = {};
        mOcclusionArrived = 0;
        mOcclusionDropped = 0;
        mOcclusionQuiet = 0;
    }

    void FrameDriver::takeTimestamps(std::span<const Vulkan::TimestampPair> pairs)
    {
        if (pairs.empty())
            return;
        // Spans start at the frame's first timestamp.
        std::int64_t start = pairs.front().mBegin;
        for (const Vulkan::TimestampPair& pair : pairs)
            start = std::min(start, pair.mBegin);
        for (const Vulkan::TimestampPair& pair : pairs)
        {
            const std::size_t slot = scopeSlot(pair.mName, Diagnostics::ScopeThread::Gpu, Diagnostics::ScopeKind::Gpu);
            Diagnostics::addScopeTime(slot, pair.mEnd - pair.mBegin);
            Diagnostics::addScopeSpan(slot, pair.mBegin - start, pair.mEnd - start);
        }
        // The overlay's own pass is not the frame's.
        mIntervals.clear();
        for (const Vulkan::TimestampPair& pair : pairs)
            if (pair.mName != sStatsScope)
                mIntervals.emplace_back(pair.mBegin, pair.mEnd);
        if (mIntervals.empty())
            return;
        std::sort(mIntervals.begin(), mIntervals.end());
        const std::int64_t first = mIntervals.front().first;
        std::int64_t last = first;
        std::int64_t covered = 0;
        for (const auto& [begin, end] : mIntervals)
        {
            covered += std::max<std::int64_t>(0, end - std::max(begin, last));
            last = std::max(last, end);
        }
        const osg::Timer* const timer = osg::Timer::instance();
        double begin = mTimestampFrame.mDrawBegin;
        const double length = static_cast<double>(last - first) * 1e-9;
        // Loading screens leave GPU-bound pacing alone.
        if (mTimestampFrame.mGame)
            mGpuSpan = length;
        mGpuBusy = static_cast<double>(covered) * 1e-9;
        if (mTimestampFrame.mOcclusionSample)
            mOcclusionTimes = occlusionTimes(pairs);
        if (mTimestampFrame.mGame)
        {
            const std::size_t mode = mTimestampFrame.mHiZ ? 1 : 0;
            for (const Vulkan::TimestampPair& pair : pairs)
                if (pair.mName == "gpu.shadow")
                    mShadowSum[mode] += static_cast<double>(pair.mEnd - pair.mBegin) * 1e-9;
            ++mShadowFrames[mode];
        }
        if (pairs.front().mAligned)
        {
            // Both clocks read at once; pairs are monotonic nanoseconds.
            const double now = timer->delta_s(mTimestampFrame.mStartTick, timer->tick());
            const std::int64_t steady = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                                            .count();
            begin = now - static_cast<double>(steady - first) * 1e-9;
            const double cullEnd = timer->delta_s(mTimestampFrame.mStartTick, mTimestampFrame.mCullEnd);
            // Readbacks land late; a sum would double a frame.
            Diagnostics::setScopeSample(
                scopeSlot(sLatencyScope, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
                static_cast<std::int64_t>((begin + length - cullEnd) * 1e9));
            Diagnostics::setScopeSample(
                scopeSlot(sGpuBeginScope, Diagnostics::ScopeThread::Record, Diagnostics::ScopeKind::Cpu),
                static_cast<std::int64_t>((begin - cullEnd) * 1e9));
        }
        if (!mTimestampFrame.mSpans)
            return;
        // Span time no timed pass covers.
        Diagnostics::addScopeTime(
            scopeSlot(sGapsScope, Diagnostics::ScopeThread::Gpu, Diagnostics::ScopeKind::Gpu), last - first - covered);
        pushSpan(Resource::StatsSeries::Gpu, mTimestampFrame.mFrame, begin, begin + length);
    }
}
