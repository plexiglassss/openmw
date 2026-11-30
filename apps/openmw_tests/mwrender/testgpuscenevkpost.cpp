#include "gpuscenevkfixture.hpp"

#include <apps/openmw/mwrender/clockwork/frame/framedriver.hpp>
#include <apps/openmw/mwrender/clockwork/frame/pipelinetable.hpp>
#include <apps/openmw/mwrender/clockwork/frame/postchain.hpp>
#include <apps/openmw/mwrender/clockwork/frame/preparation.hpp>

#include <components/fx/stateupdater.hpp>
#include <components/fx/technique.hpp>
#include <components/resource/imagemanager.hpp>
#include <components/settings/classic.hpp>
#include <components/settings/values.hpp>
#include <components/testing/util.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>
#include <components/vulkan/images.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <osg/Geometry>
#include <osg/Group>
#include <osg/MatrixTransform>
#include <osg/Matrixf>
#include <osgUtil/SceneView>

namespace
{
    using namespace MWRender;
    using namespace MWRender::GpuSceneVkTest;

    constexpr std::string_view sInvert = R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(1.0 - omw_GetLastShader(omw_TexCoord).rgb, 1.0); }
    }
    technique { passes = main; }
)";

    constexpr std::string_view sOrientation = R"(
    fragment first {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            omw_FragColor = vec4(omw_GetLastShader(omw_TexCoord).r, omw_TexCoord.y,
                gl_FragCoord.y / omw.resolution.y, 1.0);
        }
    }
    fragment second {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(omw_GetLastPass(omw_TexCoord).rgb, omw_GetLastShader(omw_TexCoord).r); }
    }
    technique { passes = first, second; }
)";

    constexpr std::string_view sMips = R"(
    render_target RT_Half {
        width_ratio = 0.5;
        height_ratio = 0.5;
        mipmaps = true;
        internal_format = rgba;
        min_filter = linear_mipmap_linear;
        mag_filter = linear;
    }
    fragment checker(target=RT_Half) {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(float((int(gl_FragCoord.x) + int(gl_FragCoord.y)) % 2)); }
    }
    fragment read(rt1=RT_Half) {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            ivec2 size = textureSize(RT_Half, 0);
            omw_FragColor = vec4(textureLod(RT_Half, omw_TexCoord, 1.0).r, float(size.x) / 255.0,
                float(size.y) / 255.0, texelFetch(RT_Half, ivec2(1, 0), 0).r);
        }
    }
    technique { passes = checker, read; }
)";

    constexpr std::string_view sDepth = R"(
    uniform_vec3 uExpected { default = vec3(1.25, 1.25, -10.0); static = false; }
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            vec3 error = abs(omw_GetWorldPosFromUV(omw_TexCoord) - uExpected);
            omw_FragColor = vec4(clamp(error * 10.0, 0.0, 1.0), omw_GetLinearDepth(omw_TexCoord) / 20.0);
        }
    }
    technique { passes = main; }
)";

    constexpr std::string_view sEyes = R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(omw_GetEyeAdaptation()); }
    }
    technique { passes = main; hdr = true; }
)";

    // The adapted value around a 2^-2.5 average, a hundredfold.
    constexpr std::string_view sEyeGap = R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4((omw_GetEyeAdaptation() - exp2(-2.5)) * 100.0 + 0.5); }
    }
    technique { passes = main; hdr = true; }
)";

    constexpr std::string_view sLevel = R"(
    uniform_float uLevel { default = 0.25; static = false; }
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(uLevel); }
    }
    technique { passes = main; }
)";

    constexpr std::string_view sNormals = R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(omw_GetNormals(omw_TexCoord) * 0.5 + 0.5, 1.0); }
    }
    technique { passes = main; pass_normals = true; }
)";

    constexpr std::string_view sDistortion = R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(omw_GetDistortion(omw_TexCoord).rgb, 1.0); }
    }
    technique { passes = main; }
)";

    constexpr std::string_view sCopy = R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = omw_GetLastShader(omw_TexCoord); }
    }
    technique { passes = main; }
)";

    constexpr std::string_view sBroken = R"(
    fragment main {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = undeclared; }
    }
    technique { passes = main; }
)";

    /// Scene colour, depth and one chain on the shared device.
    struct PostHarness
    {
        Device& mValue;
        Scene mScene;
        Clockwork::PostLayouts mLayouts;
        Clockwork::PostChain mChain;
        std::uint32_t mWidth;
        std::uint32_t mHeight;
        Vulkan::ImageHandle mColour;
        Vulkan::ImageHandle mDepth;
        Vulkan::ImageHandle mNormals;
        Vulkan::ImageHandle mDistortion;
        /// Scene normals to upload; none when empty.
        std::vector<float> mNormalValues;
        /// The distortion target, rows from the top; none when empty.
        std::vector<float> mDistortionValues;
        std::vector<std::unique_ptr<TestingOpenMW::VFSTestFile>> mFiles;
        /// Other files to serve, by path.
        std::vector<std::pair<std::string, std::string>> mExtraFiles;
        std::unique_ptr<VFS::Manager> mVFS;
        std::unique_ptr<Resource::ImageManager> mImages;
        std::vector<std::shared_ptr<Fx::Technique>> mTechniques;
        osg::ref_ptr<Fx::StateUpdater> mData = new Fx::StateUpdater(true);
        bool mToneMap = false;

        PostHarness(Device& value, std::uint32_t width, std::uint32_t height)
            : mValue(value)
            , mScene(value)
            , mLayouts(*value.mDevice)
            , mChain(sceneDevice(value))
            , mWidth(width)
            , mHeight(height)
        {
            Vulkan::TargetOptions options;
            options.mFormat = VK_FORMAT_R32G32B32A32_SFLOAT;
            options.mUsage
                = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            options.mWidth = width;
            options.mHeight = height;
            mColour = Vulkan::createTarget(*value.mDevice, options, "post test colour");
            mNormals = Vulkan::createTarget(*value.mDevice, options, "post test normals");
            options.mUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            mDistortion = Vulkan::createTarget(*value.mDevice, options, "post test distortion");
            options.mFormat = VK_FORMAT_D32_SFLOAT;
            options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            mDepth = Vulkan::createTarget(*value.mDevice, options, "post test depth");
            mData->setResolution(osg::Vec2f(static_cast<float>(width), static_cast<float>(height)));
        }

        ~PostHarness()
        {
            mValue.mDevice->waitIdle();
            Vulkan::destroyTarget(*mValue.mDevice, mColour);
            Vulkan::destroyTarget(*mValue.mDevice, mNormals);
            Vulkan::destroyTarget(*mValue.mDevice, mDistortion);
            Vulkan::destroyTarget(*mValue.mDevice, mDepth);
        }

        PostHarness(const PostHarness&) = delete;

        PostHarness& operator=(const PostHarness&) = delete;

        Clockwork::PostBuild build()
        {
            return { mValue.mDevice.get(), mValue.mLayouts.get(), mValue.mCache.get(), &mLayouts, &mScene.mShaders,
                deviceTarget(mValue), 1.f, mToneMap };
        }

        /// Parses each source as a technique of that name.
        void load(const std::vector<std::pair<std::string, std::string_view>>& sources)
        {
            VFS::FileMap files;
            std::vector<VFS::Path::Normalized> paths;
            for (const auto& [name, source] : sources)
            {
                mFiles.push_back(std::make_unique<TestingOpenMW::VFSTestFile>(std::string(source)));
                paths.push_back(Fx::Technique::makeFileName(name));
                files.emplace(paths.back(), mFiles.back().get());
            }
            for (const auto& [path, content] : mExtraFiles)
            {
                mFiles.push_back(std::make_unique<TestingOpenMW::VFSTestFile>(content));
                files.emplace(VFS::Path::Normalized(path), mFiles.back().get());
            }
            mVFS = TestingOpenMW::createTestVFS(std::move(files));
            mImages = std::make_unique<Resource::ImageManager>(mVFS.get(), 0);
            for (std::size_t index = 0; index < sources.size(); ++index)
            {
                auto technique = std::make_shared<Fx::Technique>(*mVFS, *mImages, paths[index], sources[index].first,
                    static_cast<int>(mWidth), static_cast<int>(mHeight), true, true);
                EXPECT_TRUE(technique->compile()) << sources[index].first;
                mTechniques.push_back(std::move(technique));
            }
        }

        /// Compiles every loaded technique on this thread.
        Clockwork::PostFrame compile(std::vector<std::size_t>& kept)
        {
            std::vector<Clockwork::PostTechnique> techniques;
            techniques.reserve(mTechniques.size());
            for (const auto& technique : mTechniques)
                techniques.push_back(Clockwork::describeTechnique(*technique));
            Clockwork::PostFrame frame;
            frame.mChain = Clockwork::buildPostChain(std::move(techniques), build(), kept);
            fill(frame, kept);
            return frame;
        }

        /// A chain of the one loaded technique.
        Clockwork::PostFrame compileOne(std::size_t index)
        {
            std::vector<Clockwork::PostTechnique> techniques;
            techniques.push_back(Clockwork::describeTechnique(*mTechniques[index]));
            std::vector<std::size_t> kept;
            Clockwork::PostFrame frame;
            frame.mChain = Clockwork::buildPostChain(std::move(techniques), build(), kept);
            EXPECT_EQ(kept.size(), 1u);
            kept = { index };
            fill(frame, kept);
            return frame;
        }

        /// A chain of the loaded techniques at these indices.
        Clockwork::PostFrame compileSome(
            const std::vector<std::size_t>& indices, std::optional<VkFormat> format = std::nullopt)
        {
            std::vector<Clockwork::PostTechnique> techniques;
            techniques.reserve(indices.size());
            for (const std::size_t index : indices)
                techniques.push_back(Clockwork::describeTechnique(*mTechniques[index]));
            std::vector<std::size_t> kept;
            Clockwork::PostFrame frame;
            Clockwork::PostBuild settings = build();
            settings.mFormat = format;
            frame.mChain = Clockwork::buildPostChain(std::move(techniques), settings, kept);
            EXPECT_EQ(kept.size(), indices.size());
            for (std::size_t& index : kept)
                index = indices[index];
            fill(frame, kept);
            return frame;
        }

        void prepare(Clockwork::PostCompiler& compiler)
        {
            std::vector<Clockwork::PostTechnique> techniques;
            techniques.reserve(mTechniques.size());
            for (const auto& technique : mTechniques)
                techniques.push_back(Clockwork::describeTechnique(*technique));
            auto& workers = *mScene.mScene->pipelines();
            compiler.prepare(std::move(techniques), workers, build());
            ASSERT_TRUE(workers.waitDone(std::chrono::seconds(30)));
        }

        Clockwork::PostFrame compose(Clockwork::PostCompiler& compiler, const std::vector<std::size_t>& indices)
        {
            std::vector<Clockwork::PostTechnique> techniques;
            techniques.reserve(indices.size());
            for (const std::size_t index : indices)
                techniques.push_back(Clockwork::describeTechnique(*mTechniques[index]));
            std::vector<std::size_t> kept;
            Clockwork::PostFrame frame;
            frame.mChain = compiler.compose(std::move(techniques), build(), kept);
            for (std::size_t& index : kept)
                index = indices[index];
            if (frame.mChain != nullptr)
                fill(frame, kept);
            return frame;
        }

        void fill(Clockwork::PostFrame& frame, const std::vector<std::size_t>& kept) const
        {
            const Clockwork::PostOffsets offsets = Clockwork::postOffsets(*frame.mChain);
            frame.mBytes.assign(offsets.mBytes, std::byte{ 0 });
            mData->copyData(
                std::span(frame.mBytes).subspan(offsets.mData, Fx::StateUpdater::getDataSize()), mProjection);
            for (std::size_t index = 0; index < kept.size(); ++index)
            {
                Fx::Technique& technique = *mTechniques[kept[index]];
                Fx::writeUniforms(technique.getUniformMap(), Fx::uniformLayout(technique.getUniformMap()),
                    std::span(frame.mBytes)
                        .subspan(offsets.mTechniques[index], frame.mChain->mTechniques[index].mUniformBytes));
            }
        }

        /// Writes the scene, runs the chain, reads what present shows.
        std::vector<std::uint8_t> run(
            const Clockwork::PostFrame& frame, const std::vector<float>& colour, float depth, std::size_t slot = 0)
        {
            const Vulkan::ImageHandle* shown = submit(frame, colour, depth, slot);
            mValue.mDevice->waitIdle();
            return read(shown, slot);
        }

        /// Eight bits a channel, as a UNORM target rounds.
        std::vector<std::uint8_t> read(const Vulkan::ImageHandle* shown, std::size_t slot)
        {
            if (shown == nullptr)
                return {};
            if (shown->mFormat != VK_FORMAT_R16G16B16A16_SFLOAT)
            {
                const std::vector<std::byte> read = readLevel(mValue, slot, *shown, 0, mWidth * mHeight * 4);
                std::vector<std::uint8_t> pixels(read.size());
                std::memcpy(pixels.data(), read.data(), read.size());
                return pixels;
            }
            const std::vector<std::byte> read = readLevel(mValue, slot, *shown, 0, mWidth * mHeight * 8);
            std::vector<std::uint8_t> pixels(read.size() / 2);
            for (std::size_t index = 0; index < pixels.size(); ++index)
            {
                std::uint16_t bits = 0;
                std::memcpy(&bits, read.data() + index * 2, 2);
                pixels[index] = static_cast<std::uint8_t>(std::lround(std::clamp(halfValue(bits), 0.f, 1.f) * 255));
            }
            return pixels;
        }

        static float halfValue(std::uint16_t bits)
        {
            const float sign = (bits & 0x8000) != 0 ? -1.f : 1.f;
            const int exponent = (bits >> 10) & 0x1f;
            const float mantissa = static_cast<float>(bits & 0x3ff);
            if (exponent == 0)
                return sign * std::ldexp(mantissa, -24);
            return sign * std::ldexp(1.f + mantissa / 1024.f, exponent - 15);
        }

        /// Copies floats into a colour target, left as an attachment.
        void upload(const Vulkan::ImageHandle& image, const std::vector<float>& values)
        {
            Vulkan::FrameRing& ring = *mValue.mRing;
            const VkCommandBuffer commands = ring.commands();
            const std::size_t bytes = values.size() * sizeof(float);
            const Vulkan::StagingAllocation staging = ring.allocate(bytes, 16);
            std::memcpy(staging.mMapped, values.data(), bytes);
            imageBarrier(commands, image.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy2 region{};
            region.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2;
            region.bufferOffset = staging.mOffset;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.imageExtent = { mWidth, mHeight, 1 };
            VkCopyBufferToImageInfo2 copy{};
            copy.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2;
            copy.srcBuffer = staging.mBuffer;
            copy.dstImage = image.mImage;
            copy.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            copy.regionCount = 1;
            copy.pRegions = &region;
            mValue.mDevice->commands().copyBufferToImage(commands, &copy);
            imageBarrier(
                commands, image.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        }

        /// Records and submits one frame without waiting.
        const Vulkan::ImageHandle* submit(
            const Clockwork::PostFrame& frame, const std::vector<float>& colour, float depth, std::size_t slot)
        {
            Vulkan::FrameRing& ring = *mValue.mRing;
            ring.begin(slot);
            const VkCommandBuffer commands = ring.commands();
            upload(mColour, colour);
            if (!mNormalValues.empty())
                upload(mNormals, mNormalValues);
            if (!mDistortionValues.empty())
                upload(mDistortion, mDistortionValues);

            imageBarrier(commands, mDepth.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_ASPECT_DEPTH_BIT);
            const VkClearDepthStencilValue clear{ depth, 0 };
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
            vkCmdClearDepthStencilImage(
                commands, mDepth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
            imageBarrier(commands, mDepth.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);

            const Clockwork::PostInputs inputs{ &mColour, &mDepth, mNormalValues.empty() ? nullptr : &mNormals,
                { mWidth, mHeight }, mDistortionValues.empty() ? nullptr : &mDistortion };
            const Vulkan::ImageHandle* shown = mChain.record(frame, inputs, slot);
            ring.submit({}, {});
            return shown;
        }

        /// A texel of the chain's output, rows from the bottom.
        std::array<int, 4> texel(const std::vector<std::uint8_t>& pixels, std::uint32_t x, std::uint32_t row) const
        {
            const std::size_t at = (std::size_t{ row } * mWidth + x) * 4;
            return { pixels[at], pixels[at + 1], pixels[at + 2], pixels[at + 3] };
        }

        osg::Matrixf mProjection;
    };

    std::vector<float> gradient(std::uint32_t width, std::uint32_t height)
    {
        std::vector<float> colour;
        for (std::uint32_t row = 0; row < height; ++row)
            for (std::uint32_t column = 0; column < width; ++column)
            {
                colour.push_back(static_cast<float>(column) / static_cast<float>(width));
                colour.push_back(static_cast<float>(row) / static_cast<float>(height));
                colour.push_back(0.5f);
                colour.push_back(1.f);
            }
        return colour;
    }

    std::string readData(const std::string& path)
    {
        std::ifstream stream(
            std::filesystem::path(OPENMW_PROJECT_SOURCE_DIR) / "files" / "data" / path, std::ios::binary);
        return { std::istreambuf_iterator<char>(stream), {} };
    }

    /// White from column split(row) on; rows from the bottom.
    std::vector<float> stepEdge(std::uint32_t size, std::uint32_t (*split)(std::uint32_t))
    {
        std::vector<float> colour;
        for (std::uint32_t top = 0; top < size; ++top)
            for (std::uint32_t column = 0; column < size; ++column)
            {
                const float value = column >= split(size - 1 - top) ? 1.f : 0.f;
                colour.insert(colour.end(), { value, value, value, 1.f });
            }
        return colour;
    }

    /// Ramps from black to four, exact in half floats.
    std::vector<float> highlightRamps(std::uint32_t width)
    {
        constexpr std::array<std::array<float, 3>, 8> tints{ { { 1, 1, 1 }, { 1, 0.25f, 0.125f }, { 0.125f, 1, 0.25f },
            { 0.25f, 0.5f, 1 }, { 1, 1, 0 }, { 0, 0, 0 }, { 0.25f, 0.125f, 0.0625f }, { 1, 0, 0.75f } } };
        std::vector<float> colour;
        for (const std::array<float, 3>& tint : tints)
            for (std::uint32_t column = 0; column < width; ++column)
            {
                const float level = 4.f * static_cast<float>(column) / static_cast<float>(width);
                colour.insert(colour.end(), { level * tint[0], level * tint[1], level * tint[2], 1.f });
            }
        return colour;
    }

    /// exposure.omwfx 1.3, curve at every exposure, with a white point.
    std::array<double, 3> exposureModel(std::array<float, 3> colour, const Clockwork::ToneMapValues& values)
    {
        std::array<double, 3> level{};
        for (std::size_t channel = 0; channel < 3; ++channel)
            level[channel] = std::pow(std::max<double>(colour[channel], 0), 2.2) * values.mExposure;
        const double grey = (level[0] + level[1] + level[2]) * 0.3333;
        const double over = std::max(
            { 0.0, level[0] - values.mThreshold, level[1] - values.mThreshold, level[2] - values.mThreshold });
        const double overshoot = std::clamp(over * values.mRate * 0.333, 0.0, 1.0);
        for (double& channel : level)
            channel += (grey - channel) * overshoot;
        const double mean = (level[0] + level[1] + level[2]) * 0.333;
        const double white = values.mWhitePoint;
        const double scale = 1 / (std::sqrt(mean * mean + 1) * white / std::sqrt(white * white + 1));
        for (double& channel : level)
            channel = std::clamp(std::pow(channel * scale, 1 / 2.2), 0.0, 1.0);
        return level;
    }

    /// The largest channel difference, alpha left out.
    int largestDifference(const std::vector<std::uint8_t>& first, const std::vector<std::uint8_t>& second)
    {
        int largest = first.size() == second.size() ? 0 : 255;
        for (std::size_t index = 0; index < std::min(first.size(), second.size()); ++index)
            if (index % 4 != 3)
                largest = std::max(largest, std::abs(int{ first[index] } - int{ second[index] }));
        return largest;
    }

    TEST_F(MWRenderGpuSceneVk, selects_classic_colour_precision)
    {
        for (unsigned int mask = 0; mask < 32; ++mask)
        {
            SCOPED_TRACE(mask);
            const Settings::ClassicGroups classic{ (mask & 1) != 0, (mask & 2) != 0, (mask & 4) != 0, (mask & 8) != 0,
                (mask & 16) != 0 };
            EXPECT_EQ(Clockwork::sceneColourFormat(classic),
                mask == 31 ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT);
        }
    }

    TEST_F(MWRenderGpuSceneVk, keeps_queued_colour_format)
    {
        auto& values = Settings::values();
        const std::array<Settings::SettingValue<bool>*, 5> switches{ &values.mWater.mUpgrades,
            &values.mWeather.mUpgrades, &values.mShaders.mLightingUpgrades, &values.mShadows.mUpgrades,
            &values.mShaders.mParticleUpgrades };
        std::array<bool, 5> saved;
        const auto changed = Settings::Manager::mChangedSettings;
        for (std::size_t index = 0; index < switches.size(); ++index)
        {
            saved[index] = switches[index]->get();
            switches[index]->set(false);
        }
        std::deque<Clockwork::FramePacket> queued;
        queued.emplace_back(Settings::classicGroups(values, true));
        values.mShaders.mLightingUpgrades.set(true);
        queued.emplace_back(Settings::classicGroups(values, true));
        EXPECT_EQ(queued.front().mColourFormat, VK_FORMAT_R8G8B8A8_UNORM);
        values.mShaders.mLightingUpgrades.set(false);
        queued.emplace_back(Settings::classicGroups(values, true));
        for (const VkFormat expected :
            { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM })
        {
            Clockwork::FramePacket recorded = std::move(queued.front());
            queued.pop_front();
            EXPECT_EQ(recorded.mColourFormat, expected);
        }
        for (std::size_t index = 0; index < switches.size(); ++index)
            switches[index]->set(saved[index]);
        Settings::Manager::mChangedSettings = changed;
    }

    TEST_F(MWRenderGpuSceneVk, captures_half_float_colour)
    {
        Device& value = shared();
        Vulkan::ImageHandle target;
        VkImage reused = VK_NULL_HANDLE;
        for (const VkFormat format :
            { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM })
        {
            SCOPED_TRACE(format);
            VkFormatProperties properties{};
            vkGetPhysicalDeviceFormatProperties(value.mDevice->physical(), format, &properties);
            ASSERT_NE(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT, 0u);
            ASSERT_NE(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT, 0u);
            vkGetPhysicalDeviceFormatProperties(
                value.mDevice->physical(), Clockwork::sCaptureColourFormat, &properties);
            ASSERT_NE(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT, 0u);
            Vulkan::TargetOptions options;
            options.mFormat = format;
            options.mUsage
                = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mWidth = 4;
            options.mHeight = 4;
            const Vulkan::ImageHandle source = Vulkan::createTarget(*value.mDevice, options, "capture source");
            const std::array<float, 4> expected = format == VK_FORMAT_R8G8B8A8_UNORM
                ? std::array<float, 4>{ 64.f / 255.f, 128.f / 255.f, 192.f / 255.f, 1.f }
                : std::array<float, 4>{ 4.f, -0.25f, 0.125f, 1.f };
            value.mRing->begin(0);
            const VkCommandBuffer commands = value.mRing->commands();
            imageBarrier(commands, source.mImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkClearColorValue clear{};
            std::copy(expected.begin(), expected.end(), clear.float32);
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(commands, source.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
            imageBarrier(
                commands, source.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            Clockwork::reduceColour(*value.mDevice, commands, source, target, { 2, 2 }, "test");
            value.mRing->submit({}, {});
            const std::vector<std::byte> pixels = readLevel(
                value, 1, target, 0, 2 * 2 * 8, VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            value.mDevice->waitIdle();
            Vulkan::destroyTarget(*value.mDevice, source);
            EXPECT_EQ(target.mFormat, VK_FORMAT_R16G16B16A16_SFLOAT);
            if (reused != VK_NULL_HANDLE)
            {
                EXPECT_EQ(target.mImage, reused);
            }
            reused = target.mImage;
            ASSERT_EQ(pixels.size(), 2 * 2 * 8);
            for (std::size_t index = 0; index < pixels.size() / 2; ++index)
            {
                SCOPED_TRACE(index);
                std::uint16_t bits = 0;
                std::memcpy(&bits, pixels.data() + index * 2, 2);
                EXPECT_NEAR(PostHarness::halfValue(bits), expected[index % 4], 0.0005f);
            }
        }
        Vulkan::destroyTarget(*value.mDevice, target);
    }

    TEST_F(MWRenderGpuSceneVk, post_inverts_the_scene)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "invert", sInvert } });
        std::vector<std::size_t> kept;
        const Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);

        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        for (std::uint32_t row = 0; row < 4; ++row)
            for (std::uint32_t column = 0; column < 4; ++column)
            {
                // The chain's rows run from the picture's bottom.
                const std::array<int, 4> got = harness.texel(pixels, column, row);
                EXPECT_NEAR(got[0], std::lround(255 * (1 - column / 4.0)), 1) << column << ',' << row;
                EXPECT_NEAR(got[1], std::lround(255 * (1 - (3 - row) / 4.0)), 1) << column << ',' << row;
                EXPECT_NEAR(got[2], 128, 1);
            }
    }

    TEST_F(MWRenderGpuSceneVk, post_keeps_orientation_over_two_passes)
    {
        Device& value = shared();
        PostHarness harness(value, 8, 8);
        harness.load({ { "orientation", sOrientation } });
        std::vector<std::size_t> kept;
        const Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);

        // One lit texel at the picture's top left.
        std::vector<float> colour(std::size_t{ 8 } * 8 * 4, 0.f);
        colour[0] = 1.f;
        const std::vector<std::uint8_t> pixels = harness.run(frame, colour, 0.f);
        ASSERT_FALSE(pixels.empty());
        for (std::uint32_t row = 0; row < 8; ++row)
            for (std::uint32_t column = 0; column < 8; ++column)
            {
                const std::array<int, 4> got = harness.texel(pixels, column, row);
                const bool lit = column == 0 && row == 7;
                EXPECT_EQ(got[0], lit ? 255 : 0) << column << ',' << row;
                EXPECT_EQ(got[3], lit ? 255 : 0) << column << ',' << row;
                // Texture and window rows both count from the bottom.
                const long expected = std::lround(255 * (row + 0.5) / 8);
                EXPECT_NEAR(got[1], expected, 1) << column << ',' << row;
                EXPECT_NEAR(got[2], expected, 1) << column << ',' << row;
            }
    }

    TEST_F(MWRenderGpuSceneVk, post_draws_a_half_size_target_with_mips)
    {
        Device& value = shared();
        PostHarness harness(value, 16, 16);
        harness.load({ { "mips", sMips } });
        std::vector<std::size_t> kept;
        const Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);

        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(16, 16), 0.f);
        ASSERT_FALSE(pixels.empty());
        const std::array<int, 4> got = harness.texel(pixels, 5, 9);
        // Level one averages the checker.
        EXPECT_NEAR(got[0], 128, 2);
        EXPECT_EQ(got[1], 8);
        EXPECT_EQ(got[2], 8);
        EXPECT_EQ(got[3], 255);
    }

    TEST_F(MWRenderGpuSceneVk, post_reconstructs_a_world_position_from_depth)
    {
        Device& value = shared();
        PostHarness harness(value, 8, 8);
        const osg::Matrixd perspective = osg::Matrixd::perspective(90.0, 1.0, 1.0, 100.0);
        harness.mProjection = osg::Matrixf(perspective * Clockwork::depthCorrection(true));
        harness.mData->setNearFar(1.f, 100.f);
        harness.load({ { "depth", sDepth } });
        std::vector<std::size_t> kept;
        const Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);
        EXPECT_TRUE(frame.mChain->mDepth);

        // The stored depth of a point ten units ahead.
        const osg::Vec4d clip = osg::Vec4d(1.25, 1.25, -10.0, 1.0) * perspective * Clockwork::depthCorrection(true);
        const float depth = static_cast<float>(clip.z() / clip.w());
        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(8, 8), depth);
        ASSERT_FALSE(pixels.empty());
        // Texel 4 sits at uv 0.5625: (1.25, 1.25).
        const std::array<int, 4> got = harness.texel(pixels, 4, 4);
        EXPECT_LE(got[0], 3);
        EXPECT_LE(got[1], 3);
        EXPECT_LE(got[2], 3);
        EXPECT_NEAR(got[3], 128, 1);
    }

    TEST_F(MWRenderGpuSceneVk, post_reads_hand_depth)
    {
        Device& value = shared();
        constexpr std::uint32_t size = 32;
        constexpr std::string_view diagnostic = R"(
        fragment main {
            omw_In vec2 omw_TexCoord;
            void main()
            {
                float distance = omw_GetLinearDepth(omw_TexCoord);
                vec3 position = omw_GetWorldPosFromUV(omw_TexCoord);
                vec2 error = abs(position.xy - (omw_TexCoord * 2.0 - 1.0) * distance);
                omw_FragColor = vec4(float(distance < 15.0), min(max(error.x, error.y), 1.0),
                    -position.z / 100.0, omw_GetLastShader(omw_TexCoord).a);
            }
        }
        technique { passes = main; }
        )";
        for (const float near : { 1.f, 2.f })
        {
            PostHarness harness(value, size, size);
            const osg::Matrixd projection = osg::Matrixd::perspective(90.0, 1.0, near, 100.0);
            harness.mProjection = osg::Matrixf(projection * Clockwork::depthCorrection(true));
            harness.mData->setNearFar(near, 100.f);
            harness.load({ { "hand-depth", diagnostic } });
            std::vector<std::size_t> kept;
            const Clockwork::PostFrame frame = harness.compile(kept);
            ASSERT_EQ(kept.size(), 1u);
            ASSERT_TRUE(frame.mChain->mDepth);
            Scene& scene = harness.mScene;
            osg::ref_ptr<osg::Program> program = makeColdProgram(scene);
            ASSERT_NE(program, nullptr);
            TransparencySurface world = makeColdSurface(*program, 0.f, 0.75f);
            auto& worldVertices = *static_cast<osg::Vec3Array*>(world.mGeometry->getVertexArray());
            worldVertices[0] = { -40.f, -40.f, -40.f };
            worldVertices[1] = { 0.f, -40.f, -40.f };
            worldVertices[2] = { 0.f, 40.f, -40.f };
            worldVertices[3] = { -40.f, 40.f, -40.f };
            worldVertices.dirty();
            world.mGeometry->dirtyBound();
            TransparencySurface hand = makeColdSurface(*program, 0.f, 0.25f);
            auto& handVertices = *static_cast<osg::Vec3Array*>(hand.mGeometry->getVertexArray());
            handVertices[0] = { -3.f, -3.f, -10.f };
            handVertices[1] = { 3.f, -3.f, -10.f };
            handVertices[2] = { 1.3f, 3.f, -10.f };
            handVertices[3] = { -2.2f, 3.f, -10.f };
            handVertices.dirty();
            hand.mGeometry->dirtyBound();
            hand.mGeometry->getOrCreateStateSet()->setRenderBinDetails(
                MWRender::RenderBin_FirstPerson, "DepthClear", osg::StateSet::OVERRIDE_RENDERBIN_DETAILS);
            osg::ref_ptr<osg::MatrixTransform> firstPerson = new osg::MatrixTransform;
            // Match the first-person FOV callback's modelview correction.
            firstPerson->setMatrix(
                osg::Matrixd::perspective(60.0, 1.0, near, 100.0) * osg::Matrixd::inverse(projection));
            firstPerson->addChild(hand.mRoot);
            osg::ref_ptr<osg::Group> captured = new osg::Group;
            captured->addChild(world.mRoot);
            captured->addChild(firstPerson);
            scene.mScene->capture(*captured, GpuProducer::Animation);
            osg::Group* root = scene.mScene->getNode();
            root->addChild(captured);
            osg::ref_ptr<osgUtil::SceneView> view = makeDepthView(*root);
            view->setProjectionMatrix(projection);
            view->setViewport(0, 0, size, size);
            scene.mScene->setPrepassCamera(view->getCamera());
            const DepthTargets targets = makeTargets(value, size, size, VK_FORMAT_D32_SFLOAT);
            unsigned int frameNumber = 0;
            for (const VkSampleCountFlagBits samples : { VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_4_BIT })
            {
                SCOPED_TRACE(testing::Message() << "near " << near << " samples " << samples);
                if ((value.mDevice->caps().mSampleCounts & samples) == 0)
                    continue;
                SampledTargets sampled;
                if (samples != VK_SAMPLE_COUNT_1_BIT)
                    sampled = makeSampledTargets(value, targets, samples);
                Clockwork::MainSamples drawn = sampled.samples();
                drawn.mResolveColours = false;
                Vulkan::TargetOptions options;
                options.mFormat = VK_FORMAT_D32_SFLOAT;
                options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
                options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
                options.mWidth = size;
                options.mHeight = size;
                options.mSamples = samples;
                const Vulkan::ImageHandle arms = Vulkan::createTarget(*value.mDevice, options, "post test hands");
                for (const bool hands : { true, false })
                {
                    SCOPED_TRACE(hands);
                    const unsigned int current = frameNumber++;
                    cullFrame(*root, *view, current);
                    scene.mScene->sealFrame(current);
                    value.mRing->begin(0);
                    scene.mScene->recordFrame(current, 0);
                    const VkCommandBuffer commands = value.mRing->commands();
                    Clockwork::DrawPass pass;
                    pass.mScene.mSunAmbient = { 1.f, 1.f, 1.f, 1.f };
                    pass.mScene.mFogStart = 100.f;
                    pass.mScene.mFogEnd = 200.f;
                    pass.mScene.mNear = near;
                    pass.mScene.mFar = 100.f;
                    pass.mColourFormat = targets.mColour.mFormat;
                    pass.mDepthFormat = targets.mDepth.mFormat;
                    pass.mWidth = size;
                    pass.mHeight = size;
                    drawn.mResolveColours = !hands;
                    const Clockwork::MainSamples* const msaa = samples == VK_SAMPLE_COUNT_1_BIT ? nullptr : &drawn;
                    VkClearColorValue clear{};
                    clear.float32[3] = 0.75f;
                    Clockwork::drawMainPass(value.mDevice->commands(), commands, scene.mScene.get(), targets.mColour,
                        targets.mDepth, targets.mOpaque, { size, size }, clear, pass, current != 0, false, nullptr,
                        nullptr, msaa);
                    if (hands)
                        Clockwork::drawFirstPerson(value.mDevice->commands(), commands, *scene.mScene, targets.mColour,
                            arms, { size, size }, pass, nullptr, msaa, true);
                    const Clockwork::PostInputs inputs{ &targets.mColour, &targets.mOpaque, nullptr, { size, size },
                        nullptr, hands ? &arms : nullptr };
                    const Vulkan::ImageHandle* shown = harness.mChain.record(frame, inputs, 0);
                    value.mRing->submit({}, {});
                    value.mDevice->waitIdle();
                    const std::vector<std::uint8_t> pixels = harness.read(shown, 1);
                    ASSERT_EQ(pixels.size(), size * size * 4);
                    unsigned int handPixels = 0;
                    unsigned int mixedPixels = 0;
                    for (std::uint32_t y = 0; y < size; ++y)
                        for (std::uint32_t x = 0; x < size; ++x)
                        {
                            const std::array<int, 4> pixel = harness.texel(pixels, x, y);
                            const bool covered = pixel[3] < 185;
                            const float distance = covered ? 10.f : (x < size / 2 ? 40.f : 100.f);
                            EXPECT_NEAR(pixel[0], covered ? 255 : 0, 1) << x << ',' << y;
                            EXPECT_LE(pixel[1], 1) << x << ',' << y;
                            EXPECT_NEAR(pixel[2], std::lround(distance * 2.55f), 1) << x << ',' << y;
                            handPixels += covered;
                            mixedPixels += covered && pixel[3] > 70;
                        }
                    EXPECT_EQ(handPixels > 0, hands);
                    if (hands && samples == VK_SAMPLE_COUNT_4_BIT)
                    {
                        EXPECT_GT(mixedPixels, 0u);
                    }
                }
                Vulkan::destroyTarget(*value.mDevice, arms);
                dropSampledTargets(value, sampled);
            }
            dropTargets(value, targets);
        }
    }

    TEST_F(MWRenderGpuSceneVk, post_matches_classic_range)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "range", R"(
    render_target RT_Wide { internal_format = rgba16f; }
    fragment wide(target=RT_Wide) {
        void main() { omw_FragColor = vec4(2.0); }
    }
    fragment first(rt1=RT_Wide) {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            omw_FragColor = vec4(omw_GetLastShader(omw_TexCoord).r,
                texture2D(RT_Wide, omw_TexCoord).r, -0.25, 1.0);
        }
    }
    fragment second(rt1=RT_Wide) {
        omw_In vec2 omw_TexCoord;
        void main()
        {
            vec3 previous = omw_GetLastPass(omw_TexCoord).rgb;
            omw_FragColor = vec4(previous.rg / 4.0, 0.5 + previous.b,
                texture2D(RT_Wide, omw_TexCoord).r / 4.0);
        }
    }
    technique { passes = wide, first, second; hdr = true; }
)" },
            { "copy", sCopy } });
        std::vector<std::size_t> kept;
        const Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 2u);
        ASSERT_TRUE(frame.mChain->mHdr);
        EXPECT_EQ(frame.mChain->mFormat, VK_FORMAT_R8G8B8A8_UNORM);
        const std::vector<float> colour(std::size_t{ 4 } * 4 * 4, 4.f);
        const std::vector<std::uint8_t> pixels = harness.run(frame, colour, 0.f);
        ASSERT_FALSE(pixels.empty());
        const std::array<int, 4> got = harness.texel(pixels, 1, 1);
        // OpenGL clamps scene and implicit buffers, preserving explicit floats.
        EXPECT_NEAR(got[0], 64, 1);
        EXPECT_NEAR(got[1], 64, 1);
        EXPECT_NEAR(got[2], 128, 1);
        EXPECT_NEAR(got[3], 128, 1);
        harness.mToneMap = true;
        kept.clear();
        const Clockwork::PostFrame upgraded = harness.compile(kept);
        ASSERT_EQ(kept.size(), 2u);
        EXPECT_EQ(upgraded.mChain->mFormat, VK_FORMAT_R16G16B16A16_SFLOAT);
        const std::vector<std::uint8_t> mapped = harness.run(upgraded, colour, 0.f, 1);
        ASSERT_FALSE(mapped.empty());
        const std::array<int, 4> wide = harness.texel(mapped, 1, 1);
        const auto expected = exposureModel({ 1.f, 0.5f, 0.25f }, upgraded.mToneMap);
        for (std::size_t channel = 0; channel < 3; ++channel)
            EXPECT_NEAR(wide[channel], expected[channel] * 255, 1);
        EXPECT_NEAR(wide[3], 128, 1);
    }

    TEST_F(MWRenderGpuSceneVk, post_adapts_to_the_scene_luminance)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "eyes", sEyes } });
        std::vector<std::size_t> kept;
        Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);
        ASSERT_TRUE(frame.mChain->mHdr);

        const std::vector<float> grey(std::size_t{ 4 } * 4 * 4, 0.5f);
        // The scene's grey sets the encoded average.
        const double luminance = 0.5;
        const double encoded = (std::log2(luminance) + 9.0) / 13.0;
        // The classic first frame starts from the encoded average.
        std::vector<std::uint8_t> pixels = harness.run(frame, grey, 0.f);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 1, 1)[0], encoded * 255, 1.5);

        // Half the way to the average, one frame later.
        frame.mDeltaTime = static_cast<float>(std::log(2.0));
        pixels = harness.run(frame, grey, 0.f, 1);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 1, 1)[0], (encoded + (luminance - encoded) / 2) * 255, 1.5);
    }

    TEST_F(MWRenderGpuSceneVk, post_adapts_fully_in_small_steps)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "gap", sEyeGap } });
        std::vector<std::size_t> kept;
        Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);
        ASSERT_TRUE(frame.mChain->mHdr);

        // The technique centres its output on this average.
        const std::vector<float> grey(std::size_t{ 4 } * 4 * 4, static_cast<float>(std::exp2(-2.5)));
        const std::vector<float> dark(grey.size(), 1.f / 64.f);
        std::vector<std::uint8_t> pixels = harness.run(frame, grey, 0.f);
        ASSERT_FALSE(pixels.empty());
        EXPECT_EQ(harness.texel(pixels, 1, 1)[0], 255);

        // Five percent a frame; half floats stall tens of levels short.
        frame.mDeltaTime = static_cast<float>(-std::log(0.95));
        std::size_t step = 1;
        const auto settle = [&](const std::vector<float>& colour, std::size_t frames) {
            for (std::size_t last = step + frames; step < last; ++step)
                harness.submit(frame, colour, 0.f, step % 2);
            return harness.texel(harness.run(frame, colour, 0.f, step++ % 2), 1, 1)[0];
        };
        // From above, then from below after a dark spell.
        const int above = settle(grey, 200);
        EXPECT_NEAR(above, 128, 20);
        settle(dark, 60);
        EXPECT_NEAR(settle(grey, 200), above, 1);
    }

    TEST_F(MWRenderGpuSceneVk, post_samples_full_scene)
    {
        Device& value = shared();
        for (const bool vertical : { false, true })
        {
            SCOPED_TRACE(vertical);
            const std::uint32_t width = vertical ? 64 : 128;
            const std::uint32_t height = vertical ? 128 : 64;
            PostHarness harness(value, width, height);
            harness.load({ { "eyes", sEyes } });
            std::vector<std::size_t> kept;
            Clockwork::PostFrame frame = harness.compile(kept);
            ASSERT_EQ(kept.size(), 1u);
            std::vector<float> colour;
            for (std::uint32_t row = 0; row < height; ++row)
                for (std::uint32_t column = 0; column < width; ++column)
                {
                    const float level = (vertical ? height - 1 - row : column) < 64 ? 16.f / 255.f : 1.f;
                    colour.insert(colour.end(), { level, level, level, 1.f });
                }
            // OpenGL's scene viewport cancels the fullscreen triangle's scaling.
            const double luminance = std::sqrt(16.0 / 255.0);
            const double encoded = (std::log2(luminance) + 9.0) / 13.0;
            auto pixels = harness.run(frame, colour, 0.f);
            ASSERT_FALSE(pixels.empty());
            EXPECT_NEAR(harness.texel(pixels, 1, 1)[0], encoded * 255, 1.5);
            frame.mDeltaTime = static_cast<float>(std::log(2.0));
            pixels = harness.run(frame, colour, 0.f, 1);
            ASSERT_FALSE(pixels.empty());
            EXPECT_NEAR(harness.texel(pixels, 1, 1)[0], (encoded + luminance) * 127.5, 1.5);
        }
    }

    TEST_F(MWRenderGpuSceneVk, post_takes_a_uniform_change_without_a_rebuild)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "level", sLevel } });
        std::vector<std::size_t> kept;
        Clockwork::PostFrame frame = harness.compile(kept);
        const Clockwork::PostChainDesc* const chain = frame.mChain.get();
        std::vector<std::uint8_t> pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 64, 1);

        // A HUD or Lua edit changes the value only.
        harness.mTechniques[0]->getUniformMap()[0]->setValue(0.75f);
        harness.fill(frame, kept);
        EXPECT_EQ(frame.mChain.get(), chain);
        pixels = harness.run(frame, gradient(4, 4), 0.f, 1);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 191, 1);
    }

    TEST_F(MWRenderGpuSceneVk, post_reuses_prepared_passes)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "level", sLevel }, { "invert", sInvert }, { "eyes", sEyes } });
        Clockwork::PostCompiler compiler;
        harness.prepare(compiler);
        const Clockwork::PostFrame first = harness.compose(compiler, { 0, 1 });
        const Clockwork::PostFrame reordered = harness.compose(compiler, { 1, 0 });
        EXPECT_EQ(
            first.mChain->mTechniques[0].mPasses[0].mPipeline, reordered.mChain->mTechniques[1].mPasses[0].mPipeline);
        EXPECT_EQ(
            first.mChain->mTechniques[1].mPasses[0].mPipeline, reordered.mChain->mTechniques[0].mPasses[0].mPipeline);
        auto pixels = harness.run(first, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 191, 1);
        pixels = harness.run(reordered, gradient(4, 4), 0.f, 1);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 64, 1);

        harness.mTechniques[0]->getUniformMap()[0]->setValue(0.5f);
        const Clockwork::PostFrame selected = harness.compose(compiler, { 0 });
        EXPECT_EQ(
            first.mChain->mTechniques[0].mPasses[0].mPipeline, selected.mChain->mTechniques[0].mPasses[0].mPipeline);
        pixels = harness.run(selected, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 128, 1);

        harness.mToneMap = true;
        const Clockwork::PostFrame hdr = harness.compose(compiler, { 2, 0 });
        const Clockwork::PostFrame hdrReordered = harness.compose(compiler, { 0, 2 });
        ASSERT_EQ(hdr.mChain->mFormat, VK_FORMAT_R16G16B16A16_SFLOAT);
        EXPECT_EQ(
            hdr.mChain->mTechniques[1].mPasses[0].mPipeline, hdrReordered.mChain->mTechniques[0].mPasses[0].mPipeline);
        EXPECT_NE(
            selected.mChain->mTechniques[0].mPasses[0].mPipeline, hdr.mChain->mTechniques[1].mPasses[0].mPipeline);
        pixels = harness.run(hdr, gradient(4, 4), 0.f, 1);
        ASSERT_FALSE(pixels.empty());
        const double mapped = exposureModel({ 0.5f, 0.5f, 0.5f }, hdr.mToneMap)[0];
        EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], mapped * 255, 1);
    }

    TEST_F(MWRenderGpuSceneVk, post_rebuilds_editor_variants)
    {
        Device& value = shared();
        auto& settings = Settings::ShaderManager::get();
        const auto previous = settings.getMode();
        const auto exercise = [&] {
            settings.setMode(Settings::ShaderManager::Mode::Normal);
            PostHarness harness(value, 4, 4);
            std::string source(sLevel);
            source.erase(source.find(" static = false;"), std::string_view(" static = false;").size());
            harness.load({ { "editor", source } });
            Clockwork::PostCompiler compiler;
            harness.prepare(compiler);
            const Clockwork::CompileScope scope(Clockwork::Compiles::Rejected);
            const auto normal = harness.compose(compiler, { 0 });
            ASSERT_NE(normal.mChain, nullptr);
            auto pixels = harness.run(normal, gradient(4, 4), 0.f);
            ASSERT_FALSE(pixels.empty());
            EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 64, 1);

            settings.setMode(Settings::ShaderManager::Mode::Debug);
            ASSERT_TRUE(harness.mTechniques[0]->compile());
            EXPECT_EQ(harness.compose(compiler, { 0 }).mChain, nullptr);
            ASSERT_TRUE(harness.mScene.mScene->pipelines()->waitDone(std::chrono::seconds(30)));
            auto editing = harness.compose(compiler, { 0 });
            ASSERT_NE(editing.mChain, nullptr);
            const auto pipeline = editing.mChain->mTechniques[0].mPasses[0].mPipeline;
            pixels = harness.run(editing, gradient(4, 4), 0.f);
            ASSERT_FALSE(pixels.empty());
            EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 64, 1);

            harness.mTechniques[0]->getUniformMap()[0]->setValue(0.75f);
            harness.fill(editing, { 0 });
            pixels = harness.run(editing, gradient(4, 4), 0.f, 1);
            ASSERT_FALSE(pixels.empty());
            EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 191, 1);
            settings.setMode(Settings::ShaderManager::Mode::Normal);
            EXPECT_EQ(harness.compose(compiler, { 0 }).mChain, nullptr);
            ASSERT_TRUE(harness.mScene.mScene->pipelines()->waitDone(std::chrono::seconds(30)));
            const auto closed = harness.compose(compiler, { 0 });
            ASSERT_NE(closed.mChain, nullptr);
            pixels = harness.run(closed, gradient(4, 4), 0.f);
            ASSERT_FALSE(pixels.empty());
            EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 191, 1);

            settings.setMode(Settings::ShaderManager::Mode::Debug);
            const auto reopened = harness.compose(compiler, { 0 });
            ASSERT_NE(reopened.mChain, nullptr);
            EXPECT_EQ(reopened.mChain->mTechniques[0].mPasses[0].mPipeline, pipeline);
            EXPECT_FALSE(compiler.isCompiling());
            pixels = harness.run(normal, gradient(4, 4), 0.f, 1);
            ASSERT_FALSE(pixels.empty());
            EXPECT_NEAR(harness.texel(pixels, 2, 2)[0], 64, 1);
        };
        EXPECT_NO_THROW(exercise());
        settings.setMode(previous);
    }

    TEST_F(MWRenderGpuSceneVk, post_caches_optional_rejections)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "broken", sBroken }, { "invert", sInvert } });
        Clockwork::PostCompiler compiler;
        harness.prepare(compiler);
        const Clockwork::PostFrame frame = harness.compose(compiler, { 1 });
        EXPECT_THROW(harness.compose(compiler, { 0 }), Clockwork::PreparationError);
        EXPECT_THROW(harness.compose(compiler, { 0 }), Clockwork::PreparationError);
        auto changed = Clockwork::describeTechnique(*harness.mTechniques[1]);
        changed.mPasses[0].mFragment += "\n// changed source\n";
        std::vector<std::size_t> kept;
        EXPECT_EQ(compiler.compose({ changed }, harness.build(), kept), nullptr);
        ASSERT_TRUE(harness.mScene.mScene->pipelines()->waitDone(std::chrono::seconds(30)));
        EXPECT_NE(compiler.compose({ changed }, harness.build(), kept), nullptr);
        const auto pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        EXPECT_EQ(harness.texel(pixels, 0, 3)[0], 255);
    }

    TEST_F(MWRenderGpuSceneVk, post_finishes_without_scene)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "invert", sInvert } });
        Clockwork::PostCompiler compiler;
        harness.prepare(compiler);
        Clockwork::PostFrame frame = harness.compose(compiler, { 0 });
        ASSERT_NE(frame.mChain, nullptr);
        const std::weak_ptr<const Clockwork::PostChainDesc> prepared = frame.mChain;
        frame.mChain.reset();
        EXPECT_FALSE(compiler.isCompiling());
        EXPECT_TRUE(compiler.isPreparing());
        compiler.completeMaterials();
        EXPECT_FALSE(compiler.isPreparing());
        EXPECT_FALSE(prepared.expired());
    }

    TEST_F(MWRenderGpuSceneVk, post_swaps_chains_with_a_frame_in_flight)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "invert", sInvert }, { "level", sLevel } });
        Clockwork::PostCompiler compiler;
        harness.prepare(compiler);
        Clockwork::PostFrame first = harness.compose(compiler, { 0 });
        Clockwork::PostFrame second = harness.compose(compiler, { 1 });
        compiler = Clockwork::PostCompiler{};
        const std::weak_ptr<const Clockwork::PostChainDesc> old = first.mChain;

        harness.submit(first, gradient(4, 4), 0.f, 0);
        const Vulkan::ImageHandle* shown = harness.submit(second, gradient(4, 4), 0.f, 1);
        first.mChain.reset();
        // The ring keeps the first chain until its frame completes.
        EXPECT_FALSE(old.expired());
        value.mDevice->waitIdle();
        value.mRing->pollRetired();
        EXPECT_TRUE(old.expired());

        const std::vector<std::uint8_t> pixels = harness.read(shown, 1);
        ASSERT_FALSE(pixels.empty());
        EXPECT_NEAR(harness.texel(pixels, 0, 0)[0], 64, 1);
    }

    TEST_F(MWRenderGpuSceneVk, post_reads_the_scene_normals_upright)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "normals", sNormals } });
        std::vector<std::size_t> kept;
        const Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);
        ASSERT_TRUE(frame.mChain->mNormals);

        // Encoded as the twins write them; the top-left texel differs.
        harness.mNormalValues.assign(std::size_t{ 4 } * 4 * 4, 0.5f);
        harness.mNormalValues[0] = 1.f;
        harness.mNormalValues[1] = 0.25f;
        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        const std::array<int, 4> corner = harness.texel(pixels, 0, 3);
        EXPECT_NEAR(corner[0], 255, 1);
        EXPECT_NEAR(corner[1], 64, 1);
        EXPECT_NEAR(corner[2], 128, 1);
        const std::array<int, 4> plain = harness.texel(pixels, 0, 0);
        EXPECT_NEAR(plain[0], 128, 1);
    }

    TEST_F(MWRenderGpuSceneVk, post_reads_the_distortion_upright)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "distortion", sDistortion } });
        std::vector<std::size_t> kept;
        const Clockwork::PostFrame frame = harness.compile(kept);
        ASSERT_EQ(kept.size(), 1u);
        ASSERT_TRUE(frame.mChain->mDistortion);
        EXPECT_FALSE(frame.mChain->mDepth);

        // Stored from the top, as the scene draws it.
        harness.mDistortionValues.assign(std::size_t{ 4 } * 4 * 4, 0.f);
        harness.mDistortionValues[0] = 1.f;
        harness.mDistortionValues[1] = 0.25f;
        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        const std::array<int, 4> corner = harness.texel(pixels, 0, 3);
        EXPECT_NEAR(corner[0], 255, 1);
        EXPECT_NEAR(corner[1], 64, 1);
        EXPECT_EQ(harness.texel(pixels, 0, 0)[0], 0);
    }

    TEST_F(MWRenderGpuSceneVk, post_skips_the_internal_resample_without_distortion)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "invert", sInvert }, { "distortion", sDistortion } });
        harness.mTechniques[1]->setInternal(true);
        const Clockwork::PostFrame frame = harness.compileSome({ 0, 1 });
        ASSERT_TRUE(frame.mChain->mDistortion);

        // Run, the resample would show the blank distortion target.
        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        for (std::uint32_t row = 0; row < 4; ++row)
            for (std::uint32_t column = 0; column < 4; ++column)
            {
                const std::array<int, 4> got = harness.texel(pixels, column, row);
                EXPECT_NEAR(got[0], std::lround(255 * (1 - column / 4.0)), 1) << column << ',' << row;
                EXPECT_NEAR(got[2], 128, 1);
            }
    }

    TEST_F(MWRenderGpuSceneVk, post_keeps_a_lone_resample_that_converts)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "distortion", sDistortion } });
        harness.mTechniques[0]->setInternal(true);
        const Clockwork::PostFrame frame = harness.compileOne(0);

        // The input copy narrows the float scene; the chain runs.
        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        EXPECT_EQ(harness.texel(pixels, 2, 1)[0], 0);
        EXPECT_EQ(harness.texel(pixels, 2, 1)[3], 255);
    }

    TEST_F(MWRenderGpuSceneVk, post_drops_a_technique_that_does_not_compile)
    {
        Device& value = shared();
        PostHarness harness(value, 4, 4);
        harness.load({ { "broken", sBroken }, { "invert", sInvert } });
        std::vector<std::size_t> kept;
        testing::internal::CaptureStdout();
        const Clockwork::PostFrame frame = harness.compile(kept);
        const std::string log = testing::internal::GetCapturedStdout();
        ASSERT_EQ(kept, std::vector<std::size_t>{ 1 });
        EXPECT_NE(log.find("Technique broken does not run under Vulkan"), std::string::npos) << log;

        const std::vector<std::uint8_t> pixels = harness.run(frame, gradient(4, 4), 0.f);
        ASSERT_FALSE(pixels.empty());
        const std::array<int, 4> got = harness.texel(pixels, 0, 3);
        EXPECT_EQ(got[0], 255);
        EXPECT_EQ(got[1], 255);
    }

    TEST_F(MWRenderGpuSceneVk, smaa_marks_a_known_edge)
    {
        Device& value = shared();
        const std::string source = readData("shaders/smaa.omwfx");
        ASSERT_FALSE(source.empty());
        // The shipped edge pass, shown by a copying pass.
        const std::string edges = source.substr(0, source.find("technique {")) + R"(
    fragment smaa_show(rt1=smaa_Edges) {
        omw_In vec2 omw_TexCoord;
        void main() { omw_FragColor = vec4(textureLod(smaa_Edges, omw_TexCoord, 0.0).rg, 0.0, 1.0); }
    }
    technique { passes = smaa_edges, smaa_show; glsl_version = 330; }
)";
        constexpr std::uint32_t size = 16;
        PostHarness harness(value, size, size);
        harness.mExtraFiles = { { "textures/smaa/area.dds", readData("textures/smaa/area.dds") },
            { "textures/smaa/search.dds", readData("textures/smaa/search.dds") } };
        harness.load({ { "smaaedges", edges }, { "smaa", source } });
        const Clockwork::PostFrame edgeFrame = harness.compileOne(0);
        const Clockwork::PostFrame fullFrame = harness.compileOne(1);

        // The edge steps right one column at row 8.
        const auto split = [](std::uint32_t row) -> std::uint32_t { return row < 8 ? 8 : 9; };
        const std::vector<std::uint8_t> marked = harness.run(edgeFrame, stepEdge(size, split), 0.f);
        ASSERT_FALSE(marked.empty());
        for (std::uint32_t row = 0; row < size; ++row)
            for (std::uint32_t column = 0; column < size; ++column)
            {
                const std::array<int, 4> got = harness.texel(marked, column, row);
                EXPECT_EQ(got[0], column == split(row) ? 255 : 0) << column << ',' << row;
                EXPECT_EQ(got[1], row == 8 && column == 8 ? 255 : 0) << column << ',' << row;
            }

        const std::vector<std::uint8_t> blended = harness.run(fullFrame, stepEdge(size, split), 0.f);
        ASSERT_FALSE(blended.empty());
        // Column 8 ramps across the step; the rest stays.
        for (std::uint32_t row = 0; row < size; ++row)
        {
            for (std::uint32_t column = 0; column < size; ++column)
            {
                if (column != 8)
                {
                    EXPECT_EQ(harness.texel(blended, column, row)[0], column >= split(row) ? 255 : 0)
                        << column << ',' << row;
                }
            }
            const int got = harness.texel(blended, 8, row)[0];
            EXPECT_GT(got, 16) << row;
            EXPECT_LT(got, 240) << row;
            if (row > 0)
            {
                EXPECT_LT(got, harness.texel(blended, 8, row - 1)[0]) << row;
            }
            EXPECT_NEAR(got + harness.texel(blended, 8, size - 1 - row)[0], 255, 3) << row;
        }
    }

    TEST_F(MWRenderGpuSceneVk, post_tone_maps_scene_highlights)
    {
        Device& value = shared();
        constexpr std::uint32_t width = 64;
        PostHarness harness(value, width, 8);
        harness.load({ { "smaa", sCopy }, { "effect", sCopy } });
        const std::vector<float> scene = highlightRamps(width);
        harness.mToneMap = true;
        Clockwork::PostFrame folded = harness.compileSome({ 0 });
        Clockwork::PostFrame passed = harness.compileSome({ 1, 0 });
        ASSERT_TRUE(folded.mChain->mToneMapInput);
        EXPECT_EQ(folded.mChain->mFormat, VK_FORMAT_R8G8B8A8_UNORM);
        // A leading effect needs the scene's range and a pass.
        ASSERT_EQ(passed.mChain->mToneMapAt, std::optional<std::size_t>(1));
        EXPECT_EQ(passed.mChain->mFormat, VK_FORMAT_R16G16B16A16_SFLOAT);

        const auto check = [&](const Clockwork::ToneMapValues& values, std::size_t slot, const std::string& name) {
            folded.mToneMap = values;
            passed.mToneMap = values;
            const std::vector<std::uint8_t> fold = harness.run(folded, scene, 0.f, slot);
            const std::vector<std::uint8_t> pass = harness.run(passed, scene, 0.f, slot);
            ASSERT_FALSE(fold.empty());
            const int passing = largestDifference(fold, pass);
            RecordProperty("pass " + name, passing);
            EXPECT_LE(passing, 1) << name;
            int largest = 0;
            for (std::uint32_t row = 0; row < 8; ++row)
                for (std::uint32_t column = 0; column < width; ++column)
                {
                    const std::size_t at = (std::size_t{ 7 - row } * width + column) * 4;
                    const std::array<double, 3> expected
                        = exposureModel({ scene[at], scene[at + 1], scene[at + 2] }, values);
                    const std::array<int, 4> got = harness.texel(fold, column, row);
                    for (std::size_t channel = 0; channel < 3; ++channel)
                        largest = std::max(
                            largest, std::abs(got[channel] - static_cast<int>(std::lround(expected[channel] * 255))));
                }
            RecordProperty("model " + name, largest);
            EXPECT_LE(largest, 1) << name;
        };
        check({}, 0, "defaults");
        check({ .mExposure = 2.f }, 1, "exposure 2");
        check({ .mWhitePoint = 1.f }, 0, "white point 1");
        check({ .mWhitePoint = 8.f }, 1, "white point 8");
    }

    TEST_F(MWRenderGpuSceneVk, post_blooms_highlights_alone)
    {
        Device& value = shared();
        constexpr std::uint32_t width = 128;
        constexpr std::uint32_t height = 64;
        PostHarness harness(value, width, height);
        harness.load({ { "smaa", sCopy } });
        harness.mToneMap = true;
        Clockwork::PostFrame frame = harness.compileSome({ 0 });
        ASSERT_TRUE(frame.mChain->mBloom);
        // A dark field, a highlight, flat fog at right.
        std::vector<float> scene;
        for (std::uint32_t row = 0; row < height; ++row)
            for (std::uint32_t column = 0; column < width; ++column)
            {
                const bool highlight = column >= 28 && column < 36 && row >= 28 && row < 36;
                const float level = highlight ? 2.f : (column >= 80 ? 0.7f : 0.1f);
                scene.insert(scene.end(), { level, level, level, 1.f });
            }
        const std::vector<std::uint8_t> plain = harness.run(frame, scene, 0.f, 0);
        frame.mToneMap.mBloom = 0.3f;
        const std::vector<std::uint8_t> bloomed = harness.run(frame, scene, 0.f, 1);
        ASSERT_FALSE(plain.empty());
        // Rows from the bottom; the field is symmetric.
        int halo = 0;
        for (std::uint32_t column = 37; column < 41; ++column)
            halo = std::max(halo, harness.texel(bloomed, column, 32)[0] - harness.texel(plain, column, 32)[0]);
        RecordProperty("halo", halo);
        EXPECT_GE(halo, 8);
        int fog = 0;
        for (std::uint32_t row = 0; row < height; ++row)
            for (std::uint32_t column = 80; column < width; ++column)
                for (std::size_t channel = 0; channel < 3; ++channel)
                    fog = std::max(fog,
                        std::abs(
                            harness.texel(bloomed, column, row)[channel] - harness.texel(plain, column, row)[channel]));
        RecordProperty("fog", fog);
        EXPECT_LE(fog, 1);
    }

    TEST_F(MWRenderGpuSceneVk, bloom_gives_way_to_fog)
    {
        struct FogModel
        {
            bool exponential = Settings::fog().mExponentialFog;
            ~FogModel() { Settings::fog().mExponentialFog.set(exponential); }
        } restore;
        Settings::fog().mExponentialFog.set(true);
        Clockwork::SceneState scene;
        scene.mAerial = osg::Vec4f(1.f, 1.f, 1.f, 1.f);
        scene.mSunDiffuse = osg::Vec4f(0.8f, 0.8f, 0.8f, 1.f);
        scene.mSunAmbient = osg::Vec4f(0.4f, 0.4f, 0.4f, 1.f);
        // Clear and foggy Balmora's ranges, from captures.
        scene.mFogStart = 16384;
        scene.mFogEnd = 40960;
        Clockwork::ToneMapValues clear;
        Clockwork::fitBloom(scene, clear);
        scene.mFogStart = 819.2f;
        scene.mFogEnd = 5734.4f;
        Clockwork::ToneMapValues foggy;
        Clockwork::fitBloom(scene, foggy);
        EXPECT_GT(clear.mBloom, 0.f);
        // Too faint to show beside the fog glow: no passes.
        EXPECT_EQ(foggy.mBloom, 0.f);
        // Snow's thinner fog keeps it.
        scene.mFogStart = 0.f;
        scene.mFogEnd = 12288.f;
        Clockwork::ToneMapValues snow;
        Clockwork::fitBloom(scene, snow);
        EXPECT_GT(snow.mBloom, 0.f);
        EXPECT_LT(snow.mBloom, clear.mBloom);
        scene.mFogStart = 16384;
        scene.mFogEnd = 40960;
        // Daylight raises the threshold above a sunlit white.
        EXPECT_GT(clear.mBloomThreshold, 1.f);
        scene.mSunDiffuse = osg::Vec4f(0.1f, 0.1f, 0.15f, 1.f);
        scene.mSunAmbient = osg::Vec4f(0.1f, 0.1f, 0.1f, 1.f);
        Clockwork::ToneMapValues night;
        Clockwork::fitBloom(scene, night);
        EXPECT_LT(night.mBloomThreshold, clear.mBloomThreshold);
    }
}
