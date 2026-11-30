#include "postchain.hpp"

#include "blockrecord.hpp"
#include "pipelinetable.hpp"
#include "preparation.hpp"

#include "../../postprocessor.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>
#include <utility>

#include <SDL_opengl_glext.h>

#include <osg/StateSet>
#include <osg/Texture>

#include <components/debug/debuglog.hpp>
#include <components/fx/pass.hpp>
#include <components/fx/stateupdater.hpp>
#include <components/misc/mathutil.hpp>
#include <components/misc/strings/algorithm.hpp>
#include <components/sceneutil/lightmanager.hpp>
#include <components/settings/shading.hpp>
#include <components/settings/values.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/device.hpp>
#include <components/vulkan/frame.hpp>

namespace MWRender::Clockwork
{
    class PostPrograms
    {
    public:
        struct Missing : PreparationError
        {
        };

        struct Code
        {
            Shader::SpirvProgram mProgram;
            std::string mError;
        };

        const Code& code(const PostBuild& build, const std::string& vertex, const std::string& fragment, bool linked,
            std::string_view name)
        {
            const auto key = std::tie(build.mTarget, linked, vertex, fragment);
            if (const auto found = mPrograms.find(key); found != mPrograms.end())
                return found->second;
            if (!build.mCompile)
                throw Missing{};
            CompileScope::require("post shader");
            Code result;
            result.mProgram.mTemplate = name;
            if (linked)
            {
                auto compiled = build.mShaders->compileLinkedSpirv(build.mTarget, vertex, fragment, name);
                if (!compiled.mError.empty())
                {
                    const auto mixedVertex = Fx::withBoolMix(vertex);
                    const auto mixedFragment = Fx::withBoolMix(fragment);
                    auto retry = build.mShaders->compileLinkedSpirv(build.mTarget, mixedVertex, mixedFragment, name);
                    if (!retry.mError.empty())
                        retry = build.mShaders->compileLinkedSpirv(build.mTarget,
                            Fx::withScalarConditions(mixedVertex), Fx::withScalarConditions(mixedFragment), name);
                    if (retry.mError.empty())
                        compiled = std::move(retry);
                }
                result.mProgram.mVertex = std::move(compiled.mVertex);
                result.mProgram.mFragment = std::move(compiled.mFragment);
                result.mError = std::move(compiled.mError);
            }
            else
            {
                auto compiledVertex
                    = build.mShaders->compileSpirv(Shader::SpirvStage::Vertex, build.mTarget, vertex, name);
                auto compiledFragment
                    = build.mShaders->compileSpirv(Shader::SpirvStage::Fragment, build.mTarget, fragment, name);
                if (compiledVertex && compiledFragment)
                {
                    result.mProgram.mVertex = std::move(*compiledVertex);
                    result.mProgram.mFragment = std::move(*compiledFragment);
                }
                else
                    result.mError = "No SPIR-V program";
            }
            return mPrograms.emplace(key, std::move(result)).first->second;
        }

        std::shared_ptr<const PostPipeline> pipeline(
            const PostBuild& build, PipelineKey key, const Code& code, std::string_view name)
        {
            key.mPostPass = true;
            key.mCullMode = VK_CULL_MODE_NONE;
            const Key lookup{ &code, key };
            if (const auto found = mPipelines.find(lookup); found != mPipelines.end())
                return found->second;
            if (!build.mCompile)
                throw Missing{};
            CompileScope::require("post pipeline");
            auto result = std::make_shared<PostPipeline>();
            result->mDevice = build.mDevice;
            result->mHandle = buildPipeline(*build.mDevice, *build.mLayouts, *build.mCache, key, code.mProgram);
            if (result->mHandle != VK_NULL_HANDLE)
                build.mDevice->setName(Vulkan::objectHandle(result->mHandle), VK_OBJECT_TYPE_PIPELINE, name);
            mPipelines.emplace(lookup, result);
            return result;
        }

    private:
        struct Key
        {
            const Code* mCode;
            PipelineKey mPipeline;
            bool operator==(const Key&) const = default;
        };

        struct Hash
        {
            std::size_t operator()(const Key& key) const
            {
                return PipelineKeyHash{}(key.mPipeline) ^ std::hash<const Code*>{}(key.mCode);
            }
        };

        std::map<std::tuple<Shader::SpirvTarget, bool, std::string, std::string>, Code, std::less<>> mPrograms;
        std::unordered_map<Key, std::shared_ptr<const PostPipeline>, Hash> mPipelines;
    };

    PostPipeline::~PostPipeline()
    {
        if (mHandle != VK_NULL_HANDLE)
            vkDestroyPipeline(mDevice->handle(), mHandle, nullptr);
    }

    namespace
    {
        /// The classic scene and chain targets are RGBA8.
        constexpr VkFormat sChainFormat = VK_FORMAT_R8G8B8A8_UNORM;
        /// The scene's own format, for its range above one.
        constexpr VkFormat sRangeFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        constexpr VkFormat sDepthFormat = VK_FORMAT_D32_SFLOAT;
        /// The classic GL_RGB16F, padded.
        constexpr VkFormat sNormalsFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
        /// The classic calculator's GL_R16F.
        constexpr VkFormat sLuminanceFormat = VK_FORMAT_R16_SFLOAT;
        /// Half floats drop small adaptation steps at high frame rates.
        constexpr VkFormat sAdaptationFormat = VK_FORMAT_R32_SFLOAT;
        /// scaling, target, deltaTime and blank of postluminance.frag.
        struct LuminanceBlock
        {
            std::array<float, 2> mScaling;
            std::array<float, 2> mTarget;
            float mDeltaTime;
            float mBlank;
        };
        /// The largest uniform offset alignment a device may ask.
        constexpr std::size_t sBlockAlign = 256;
        /// omw_PointLights, then its count.
        constexpr std::size_t sLightBytes = std::size_t{ SceneUtil::PPLightBuffer::sMaxPPLightsArraySize } * 16 + 16;
        /// The first sampled binding of every pass.
        constexpr std::uint32_t sFirstImage = Fx::VulkanBinding::sLastShader;
        /// An image binding no chain-owned pass reads otherwise.
        constexpr std::uint32_t sBloomBinding = Fx::VulkanBinding::sDistortion;
        /// Bloom's share of the light in clear air.
        constexpr float sBloomStrength = 0.4f;
        /// World units over which fog glow takes bloom's place.
        constexpr float sBloomReach = 8192.f;
        /// The lowest bloom threshold, in the dark.
        constexpr float sBloomFloor = 0.6f;
        /// Fainter bloom vanishes under the fog glow.
        constexpr float sBloomFaintest = 0.02f;

        std::size_t alignBlock(std::size_t bytes)
        {
            return (bytes + sBlockAlign - 1) / sBlockAlign * sBlockAlign;
        }

        VkFormat targetFormat(GLint format, bool& opaque)
        {
            opaque = format == GL_RGB || format == GL_RGB16F || format == GL_RGB32F;
            switch (format)
            {
                case GL_RED:
                    return VK_FORMAT_R8_UNORM;
                case GL_R16F:
                    return VK_FORMAT_R16_SFLOAT;
                case GL_R32F:
                case GL_DEPTH_COMPONENT16:
                case GL_DEPTH_COMPONENT24:
                case GL_DEPTH_COMPONENT32:
                case GL_DEPTH_COMPONENT32F:
                    return VK_FORMAT_R32_SFLOAT;
                case GL_RG:
                    return VK_FORMAT_R8G8_UNORM;
                case GL_RG16F:
                    return VK_FORMAT_R16G16_SFLOAT;
                case GL_RG32F:
                    return VK_FORMAT_R32G32_SFLOAT;
                case GL_RGB16F:
                case GL_RGBA16F:
                    return VK_FORMAT_R16G16B16A16_SFLOAT;
                case GL_RGB32F:
                case GL_RGBA32F:
                    return VK_FORMAT_R32G32B32A32_SFLOAT;
                default:
                    return VK_FORMAT_R8G8B8A8_UNORM;
            }
        }

        VkSamplerAddressMode addressMode(osg::Texture::WrapMode mode)
        {
            switch (mode)
            {
                case osg::Texture::REPEAT:
                    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
                case osg::Texture::MIRROR:
                    return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                case osg::Texture::CLAMP_TO_BORDER:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                default:
                    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            }
        }

        Vulkan::SamplerOptions samplerOptions(const osg::Texture& texture)
        {
            Vulkan::SamplerOptions options;
            const osg::Texture::FilterMode min = texture.getFilter(osg::Texture::MIN_FILTER);
            const bool nearest = min == osg::Texture::NEAREST || min == osg::Texture::NEAREST_MIPMAP_NEAREST
                || min == osg::Texture::NEAREST_MIPMAP_LINEAR;
            options.mMinFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
            options.mMagFilter = texture.getFilter(osg::Texture::MAG_FILTER) == osg::Texture::NEAREST
                ? VK_FILTER_NEAREST
                : VK_FILTER_LINEAR;
            options.mMipmaps = min == osg::Texture::NEAREST_MIPMAP_NEAREST || min == osg::Texture::LINEAR_MIPMAP_NEAREST
                ? VK_SAMPLER_MIPMAP_MODE_NEAREST
                : VK_SAMPLER_MIPMAP_MODE_LINEAR;
            if (min == osg::Texture::NEAREST || min == osg::Texture::LINEAR)
                options.mMaxLod = 0.25f;
            options.mWrapS = addressMode(texture.getWrap(osg::Texture::WRAP_S));
            options.mWrapT = addressMode(texture.getWrap(osg::Texture::WRAP_T));
            options.mWrapR = addressMode(texture.getWrap(osg::Texture::WRAP_R));
            return options;
        }

        std::string_view firstLine(std::string_view log)
        {
            const std::size_t error = log.find("ERROR: ");
            const std::size_t start = error == std::string_view::npos ? 0 : error;
            return log.substr(start, log.find('\n', start) - start);
        }

        VkPipelineStageFlags2 stageOf(VkImageLayout layout)
        {
            switch (layout)
            {
                case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                    return VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
                case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                    return VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
                case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                    return VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
                case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
                case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
                    return VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
                default:
                    return VK_PIPELINE_STAGE_2_NONE;
            }
        }

        VkAccessFlags2 accessOf(VkImageLayout layout)
        {
            switch (layout)
            {
                case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                    return VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
                case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
                    return VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                        | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                    return VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
                case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
                    return VK_ACCESS_2_TRANSFER_READ_BIT;
                case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
                    return VK_ACCESS_2_TRANSFER_WRITE_BIT;
                default:
                    return VK_ACCESS_2_NONE;
            }
        }

        void barrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkImage image,
            VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, std::uint32_t level, std::uint32_t levels)
        {
            dispatch.barrier(commands,
                Vulkan::imageBarrier(image, { aspect, level, levels, 0, 1 }, from, to, stageOf(from), accessOf(from),
                    stageOf(to), accessOf(to)));
        }

        VkImageAspectFlags aspectOf(VkFormat format)
        {
            return format == sDepthFormat ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
        }

        VkImageView makeView(const Vulkan::Device& device, const Vulkan::ImageHandle& handle, std::uint32_t levels,
            VkComponentSwizzle alpha)
        {
            VkComponentMapping components{};
            components.a = alpha;
            return Vulkan::createView(device, handle.mImage, VK_IMAGE_VIEW_TYPE_2D, handle.mFormat,
                { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 }, components);
        }

        VkPipeline buildProgram(const PostBuild& build, PostChainDesc& chain, PipelineKey key,
            const PostPrograms::Code& code, std::string_view name)
        {
            const auto pipeline = build.mPrograms->pipeline(build, key, code, name);
            chain.mPipelines.push_back(pipeline);
            return pipeline->mHandle;
        }

        /// One of the chain's own fullscreen passes.
        VkPipeline buildInternal(const PostBuild& build, PostChainDesc& chain, const std::string& fragment,
            const Shader::ShaderManager::DefineMap& defines, PipelineKey key)
        {
            Shader::ShaderManager& shaders = *build.mShaders;
            const std::optional<std::string> vertexSource
                = shaders.getUnifiedSource("clockwork/postinput.vert", {}, osg::Shader::VERTEX);
            const std::optional<std::string> fragmentSource
                = shaders.getUnifiedSource("clockwork/" + fragment, defines, osg::Shader::FRAGMENT);
            if (!vertexSource.has_value() || !fragmentSource.has_value())
                return VK_NULL_HANDLE;
            const auto& code = build.mPrograms->code(build, *vertexSource, *fragmentSource, false, fragment);
            if (!code.mError.empty())
                return VK_NULL_HANDLE;
            key.mLayout = chain.mInputLayout.mPipeline;
            return buildProgram(build, chain, key, code, "post " + fragment);
        }

        void buildInput(const PostBuild& build, PostChainDesc& chain)
        {
            chain.mInputLayout = build.mPostLayouts->get(0);
            PipelineKey key;
            key.mColourFormat = chain.mFormat;
            key.mNormalsFormat = chain.mNormals ? sNormalsFormat : VK_FORMAT_UNDEFINED;
            key.mDepthFormat = chain.mDepth ? sDepthFormat : VK_FORMAT_UNDEFINED;
            key.mDepthTest = chain.mDepth;
            key.mDepthWrite = chain.mDepth;
            key.mDepthCompare = VK_COMPARE_OP_ALWAYS;
            for (std::size_t index = 0; index < (chain.mDepth ? chain.mInput.size() : 1); ++index)
                chain.mInput[index] = buildInternal(build, chain, "postinput.frag",
                    { { "postDepth", chain.mDepth ? "1" : "0" }, { "postNormals", chain.mNormals ? "1" : "0" },
                        { "firstPersonDepth", std::to_string(index) }, { "toneMap", chain.mToneMapInput ? "1" : "0" } },
                    key);
            key = PipelineKey{};
            key.mColourFormat = chain.mFormat;
            key.mDepthTest = false;
            key.mDepthWrite = false;
            if (chain.mToneMapAt.has_value())
                chain.mToneMap = buildInternal(build, chain, "posttonemap.frag", {}, key);
            if (chain.mBloom)
            {
                key.mColourFormat = sRangeFormat;
                for (std::size_t stage = 0; stage < chain.mBloomPasses.size(); ++stage)
                    chain.mBloomPasses[stage] = buildInternal(
                        build, chain, "postbloom.frag", { { "bloomStage", std::to_string(stage) } }, key);
            }
            if (!chain.mHdr)
                return;
            // The classic calculator bakes the speed in too.
            const Shader::ShaderManager::DefineMap exposure
                = { { "hdrExposureTime", std::to_string(build.mExposureSpeed) } };
            key = PipelineKey{};
            key.mColourFormat = sLuminanceFormat;
            key.mDepthTest = false;
            key.mDepthWrite = false;
            chain.mLuminance = buildInternal(build, chain, "postluminance.frag", exposure, key);
            key.mColourFormat = sAdaptationFormat;
            chain.mAdapt = buildInternal(build, chain, "postadapt.frag", exposure, key);
        }
    } // namespace

    PostOffsets postOffsets(const PostChainDesc& chain)
    {
        PostOffsets offsets;
        offsets.mLights = alignBlock(Fx::StateUpdater::getDataSize());
        offsets.mLuminance = offsets.mLights + alignBlock(sLightBytes);
        offsets.mToneMap = offsets.mLuminance + sBlockAlign;
        std::size_t at = offsets.mToneMap + sBlockAlign;
        for (const PostTechnique& technique : chain.mTechniques)
        {
            offsets.mTechniques.push_back(at);
            at += alignBlock(technique.mUniformBytes);
        }
        offsets.mBytes = at;
        return offsets;
    }

    void fitBloom(const SceneState& scene, ToneMapValues& values)
    {
        const bool underwater = scene.mWaterEnabled && scene.mLodEye.z() < scene.mWaterHeight;
        const float start = underwater ? scene.mUnderwaterFogStart : scene.mFogStart;
        const float end = underwater ? scene.mUnderwaterFogEnd : scene.mFogEnd;
        // The fog's density, as fogMedium in gpuscene_fogintegrate.comp.
        const float medium = Settings::fog().mExponentialFog ? 2.f / std::max(end - start / 2.f, 1.f)
                                                             : 1.f / std::max(end - start, 1.f);
        // Interior air glows at its own share.
        const float glow = scene.mAerial.w() < 0.f ? Settings::fog().mVolumetricFogInteriorGlow : 1.f;
        values.mBloom = sBloomStrength * std::exp(-medium * glow * sBloomReach);
        if (values.mBloom < sBloomFaintest)
            values.mBloom = 0.f;
        // Only what outshines a sunlit white surface glows.
        const osg::Vec4f light = scene.mSunAmbient + scene.mSunDiffuse;
        const float white = std::max({ light.r(), light.g(), light.b(), 0.f });
        values.mBloomThreshold = std::max(std::pow(white, 2.2f) * values.mExposure, sBloomFloor);
        values.mBloomKnee = values.mBloomThreshold * 0.5f;
    }

    PostLayouts::PostLayouts(const Vulkan::Device& device)
        : mDevice(device)
    {
    }

    PostLayouts::~PostLayouts()
    {
        for (const auto& [samplers, layout] : mLayouts)
        {
            vkDestroyPipelineLayout(mDevice.handle(), layout.mPipeline, nullptr);
            vkDestroyDescriptorSetLayout(mDevice.handle(), layout.mSet, nullptr);
        }
    }

    PostLayout PostLayouts::get(std::uint32_t samplers)
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        const auto found = mLayouts.find(samplers);
        if (found != mLayouts.end())
            return found->second;

        std::vector<VkDescriptorSetLayoutBinding> bindings(Fx::VulkanBinding::sFirstSampler + samplers);
        for (std::uint32_t binding = 0; binding < bindings.size(); ++binding)
        {
            bindings[binding].binding = binding;
            bindings[binding].descriptorType
                = binding < sFirstImage ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            bindings[binding].descriptorCount = 1;
            bindings[binding].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo setInfo{};
        setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        setInfo.bindingCount = static_cast<std::uint32_t>(bindings.size());
        setInfo.pBindings = bindings.data();
        PostLayout layout;
        Vulkan::check(vkCreateDescriptorSetLayout(mDevice.handle(), &setInfo, nullptr, &layout.mSet),
            "vkCreateDescriptorSetLayout");

        VkPipelineLayoutCreateInfo pipelineInfo{};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        pipelineInfo.setLayoutCount = 1;
        pipelineInfo.pSetLayouts = &layout.mSet;
        Vulkan::check(vkCreatePipelineLayout(mDevice.handle(), &pipelineInfo, nullptr, &layout.mPipeline),
            "vkCreatePipelineLayout");
        mDevice.setName(Vulkan::objectHandle(layout.mPipeline), VK_OBJECT_TYPE_PIPELINE_LAYOUT,
            std::format("post layout {}", samplers));
        mLayouts.emplace(samplers, layout);
        return layout;
    }

    PostTechnique describeTechnique(Fx::Technique& technique)
    {
        PostTechnique result;
        result.mName = technique.getName();
        result.mScope = "gpu.post." + result.mName;
        result.mFlags = technique.getFlags();
        result.mHdr = technique.getHDR();
        result.mInternal = technique.getInternal();
        result.mNormals = technique.getNormals();
        result.mUniformBytes = Fx::uniformLayout(technique.getUniformMap()).mBytes;

        std::map<std::string, std::size_t, std::less<>> targets;
        for (const auto& [name, target] : technique.getRenderTargetsMap())
        {
            PostTarget& added = result.mTargets.emplace_back();
            added.mName = name;
            added.mSize = target.mSize;
            added.mFormat = targetFormat(target.mTarget->getInternalFormat(), added.mOpaque);
            added.mMipmaps = target.mMipMap;
            added.mClear = target.mClearColor;
            added.mSampler = samplerOptions(*target.mTarget);
            targets.emplace(added.mName, result.mTargets.size() - 1);
        }
        for (const osg::ref_ptr<osg::Texture>& texture : technique.getTextures())
        {
            const GLenum target = texture->getTextureTarget();
            const VkImageType type = target == GL_TEXTURE_1D
                ? VK_IMAGE_TYPE_1D
                : (target == GL_TEXTURE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D);
            result.mTextures.push_back({ texture->getImage(0), samplerOptions(*texture), type });
        }

        for (const auto& pass : technique.getPasses())
        {
            // The classic canvas never dispatches one either.
            if (pass->getType() != Fx::Pass::Type::Pixel)
            {
                Log(Debug::Warning) << "Technique " << result.mName << " skips compute pass " << pass->getName();
                continue;
            }
            PostPass& added = result.mPasses.emplace_back();
            added.mName = pass->getName();
            added.mVertex = pass->getVulkanSource(technique, osg::Shader::VERTEX);
            added.mFragment = pass->getVulkanSource(technique, osg::Shader::FRAGMENT);
            added.mSamplers = Fx::passSamplers(technique, *pass);
            for (Fx::PassSampler& sampler : added.mSamplers)
                if (!sampler.mTexture)
                    sampler.mIndex = targets.at(sampler.mName);
            if (!pass->getTarget().empty())
                added.mTarget = targets.at(pass->getTarget());
            added.mBlendSource = pass->getBlendSource();
            added.mBlendDest = pass->getBlendDest();
            added.mBlendEquation = pass->getBlendEquation();
        }
        // As DispatchNode::compile picks it.
        const auto resolve = std::find_if(result.mPasses.rbegin(), result.mPasses.rend(),
            [](const PostPass& pass) { return !pass.mTarget.has_value(); });
        if (resolve != result.mPasses.rend())
            resolve->mResolve = true;
        return result;
    }

    std::shared_ptr<const PostChainDesc> buildPostChain(
        std::vector<PostTechnique> techniques, const PostBuild& sourceBuild, std::vector<std::size_t>& kept)
    {
        PostBuild build = sourceBuild;
        if (build.mPrograms == nullptr)
            build.mPrograms = std::make_shared<PostPrograms>();
        auto chain = std::make_shared<PostChainDesc>();
        // Tone mapping sits before SMAA, else after the last technique.
        const auto isSmaa
            = [](const PostTechnique& technique) { return Misc::StringUtils::ciEqual(technique.mName, "smaa"); };
        const auto smaa = std::find_if(techniques.begin(), techniques.end(), isSmaa);
        // Tone mapping folds before internal distortion, a scene resample.
        const bool effectsFirst = std::any_of(
            techniques.begin(), smaa, [](const PostTechnique& technique) { return !technique.mInternal; });
        const bool hdr = std::any_of(
            techniques.begin(), techniques.end(), [](const PostTechnique& technique) { return technique.mHdr; });
        chain->mToneMapInput = build.mToneMap && !effectsFirst;
        chain->mFormat = build.mFormat.value_or(build.mToneMap && (hdr || effectsFirst) ? sRangeFormat : sChainFormat);
        for (std::size_t index = 0; index < techniques.size(); ++index)
        {
            PostTechnique& technique = techniques[index];
            std::string error;
            bool depth = false;
            bool distortion = false;
            for (PostPass& pass : technique.mPasses)
            {
                const std::string name = technique.mName + "/" + pass.mName;
                const auto& code = build.mPrograms->code(build, pass.mVertex, pass.mFragment, true, name);
                if (!code.mError.empty())
                {
                    error = firstLine(code.mError);
                    break;
                }
                depth = depth || readsBinding(code.mProgram.mVertex, 0, Fx::VulkanBinding::sDepth)
                    || readsBinding(code.mProgram.mFragment, 0, Fx::VulkanBinding::sDepth);
                distortion = distortion || readsBinding(code.mProgram.mVertex, 0, Fx::VulkanBinding::sDistortion)
                    || readsBinding(code.mProgram.mFragment, 0, Fx::VulkanBinding::sDistortion);
                pass.mLayout = build.mPostLayouts->get(static_cast<std::uint32_t>(pass.mSamplers.size()));

                osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
                if (pass.mBlendSource.has_value() && pass.mBlendDest.has_value())
                    state->setAttributeAndModes(new osg::BlendFunc(*pass.mBlendSource, *pass.mBlendDest));
                if (pass.mBlendEquation.has_value())
                    state->setAttributeAndModes(new osg::BlendEquation(*pass.mBlendEquation));
                const VkFormat format
                    = pass.mTarget.has_value() ? technique.mTargets[*pass.mTarget].mFormat : chain->mFormat;
                PipelineKey key = pipelineKey(*state, Shader::SpirvProgram{}, format, VK_FORMAT_UNDEFINED);
                key.mLayout = pass.mLayout.mPipeline;
                pass.mPipeline
                    = buildProgram(build, *chain, key, code, std::format("post {}/{}", technique.mName, pass.mName));
                if (pass.mPipeline == VK_NULL_HANDLE)
                {
                    error = "no pipeline";
                    break;
                }
                pass.mVertex = {};
                pass.mFragment = {};
            }
            if (!error.empty())
            {
                Log(Debug::Error) << "Technique " << technique.mName << " does not run under Vulkan: " << error;
                continue;
            }
            chain->mDepth = chain->mDepth || depth;
            chain->mDistortion = chain->mDistortion || distortion;
            chain->mHdr = chain->mHdr || technique.mHdr;
            chain->mNormals = chain->mNormals || technique.mNormals;
            technique.mDistortion = distortion;
            kept.push_back(index);
            chain->mTechniques.push_back(std::move(technique));
        }
        if (build.mToneMap && effectsFirst)
            chain->mToneMapAt
                = static_cast<std::size_t>(std::find_if(chain->mTechniques.begin(), chain->mTechniques.end(), isSmaa)
                    - chain->mTechniques.begin());
        // A technique named for bloom draws its own.
        chain->mBloom = build.mToneMap
            && std::none_of(chain->mTechniques.begin(), chain->mTechniques.end(), [](const PostTechnique& technique) {
                   return Misc::StringUtils::ciFind(technique.mName, "bloom") != std::string_view::npos;
               });
        buildInput(build, *chain);
        if (chain->mInput[0] == VK_NULL_HANDLE
            || (chain->mDepth && (chain->mInput[1] == VK_NULL_HANDLE || chain->mInput[2] == VK_NULL_HANDLE))
            || (chain->mHdr && (chain->mLuminance == VK_NULL_HANDLE || chain->mAdapt == VK_NULL_HANDLE))
            || (chain->mToneMapAt.has_value() && chain->mToneMap == VK_NULL_HANDLE)
            || (chain->mBloom && std::ranges::find(chain->mBloomPasses, VK_NULL_HANDLE) != chain->mBloomPasses.end()))
        {
            Log(Debug::Error) << "The post chain has no input pass";
            chain->mTechniques.clear();
            chain->mToneMapInput = false;
            chain->mToneMapAt.reset();
            chain->mBloom = false;
            kept.clear();
        }
        return chain;
    }

    void PostCompiler::prepare(std::vector<PostTechnique> techniques, PipelineTable& workers, const PostBuild& build)
    {
        if (mJob != nullptr && !collectPreparation())
            throw PreparationError{};
        mWorkers = &workers;
        if (mPrograms == nullptr)
            mPrograms = std::make_shared<PostPrograms>();
        mJob = std::make_shared<Job>();
        mGeneration.reset();
        mMaterialsReady = false;
        mNext.reset();
        mNextUniforms.clear();
        PostBuild settings = build;
        settings.mPrograms = mPrograms;
        settings.mCompile = true;
        const CompileScope scope(Compiles::Allowed);
        workers.post(
            [job = mJob, techniques = std::move(techniques), settings]() mutable {
                std::exception_ptr error;
                try
                {
                    for (const PostTechnique& technique : techniques)
                        for (const VkFormat format : { sChainFormat, sRangeFormat })
                        {
                            settings.mFormat = format;
                            std::vector<std::size_t> kept;
                            buildPostChain({ technique }, settings, kept);
                        }
                    for (const VkFormat format : { sChainFormat, sRangeFormat })
                        for (const bool depth : { false, true })
                            for (const bool normals : { false, true })
                                for (const bool toneMap : { false, true })
                                {
                                    PostChainDesc chain;
                                    chain.mFormat = format;
                                    chain.mDepth = depth;
                                    chain.mNormals = normals;
                                    chain.mToneMapInput = toneMap;
                                    chain.mToneMapAt = 0;
                                    chain.mHdr = true;
                                    chain.mBloom = true;
                                    buildInput(settings, chain);
                                    if (chain.mInput[0] == VK_NULL_HANDLE
                                        || (depth
                                            && (chain.mInput[1] == VK_NULL_HANDLE || chain.mInput[2] == VK_NULL_HANDLE))
                                        || chain.mToneMap == VK_NULL_HANDLE || chain.mLuminance == VK_NULL_HANDLE
                                        || chain.mAdapt == VK_NULL_HANDLE
                                        || std::ranges::find(chain.mBloomPasses, VK_NULL_HANDLE)
                                            != chain.mBloomPasses.end())
                                        throw PreparationError{};
                                }
                }
                catch (...)
                {
                    error = std::current_exception();
                }
                const std::lock_guard<std::mutex> lock(job->mMutex);
                job->mError = std::move(error);
                job->mDone = true;
            },
            true);
    }

    bool PostCompiler::collectPreparation()
    {
        if (mJob == nullptr)
            return mPrograms != nullptr;
        {
            const std::lock_guard<std::mutex> lock(mJob->mMutex);
            if (!mJob->mDone)
                return false;
            if (mJob->mError != nullptr)
                rethrowPreparation(mJob->mError);
        }
        mJob = nullptr;
        return true;
    }

    std::shared_ptr<const PostChainDesc> PostCompiler::compose(
        std::vector<PostTechnique> techniques, const PostBuild& build, std::vector<std::size_t>& kept)
    {
        if (!collectPreparation())
            throw PreparationError{};
        PostBuild settings = build;
        settings.mPrograms = mPrograms;
        settings.mCompile = false;
        const std::size_t required = techniques.size();
        std::shared_ptr<const PostChainDesc> chain;
        try
        {
            chain = buildPostChain(techniques, settings, kept);
        }
        catch (const PostPrograms::Missing&)
        {
            kept.clear();
            prepare(std::move(techniques), *mWorkers, build);
            return {};
        }
        if (kept.size() != required || (settings.mToneMap && !chain->toneMaps()))
        {
            Log(Debug::Error) << "A required post-processing pass was not prepared";
            throw PreparationError{};
        }
        mNext = std::move(chain);
        return mNext;
    }

    void PostCompiler::activate()
    {
        if (mNext == nullptr)
            return;
        mChain = std::move(mNext);
        mOffsets = postOffsets(*mChain);
        mUniforms = std::move(mNextUniforms);
    }

    void PostCompiler::completeMaterials()
    {
        if (!collectPreparation())
            throw PreparationError{};
        mMaterialsReady = true;
        activate();
    }

    void PostCompiler::collect(PostProcessor& processor, const osg::Matrixd& projection, double time,
        unsigned frameNumber, const PostBuild& build, std::uint64_t warm, PostFrame& frame)
    {
        const float delta = mTime.has_value() ? static_cast<float>(time - *mTime) : 0.f;
        mTime = time;
        const Settings::PostProcessingCategory& values = Settings::postProcessing();
        const bool toneMap = Settings::vulkanShading().mToneMapping;
        if (collectPreparation() && (mGeneration != processor.getGeneration() || mToneMap != toneMap))
        {
            std::vector<PostTechnique> techniques;
            std::vector<Uniforms> uniforms;
            for (const std::shared_ptr<Fx::Technique>& technique : processor.getTechniques())
            {
                if (!technique->isValid())
                    continue;
                techniques.push_back(describeTechnique(*technique));
                uniforms.push_back({ technique->getUniformMap(), Fx::uniformLayout(technique->getUniformMap()) });
            }
            PostBuild settings = build;
            settings.mExposureSpeed = values.mAutoExposureSpeed;
            settings.mToneMap = toneMap;
            std::vector<std::size_t> kept;
            if (compose(std::move(techniques), settings, kept) != nullptr)
            {
                mGeneration = processor.getGeneration();
                mToneMap = toneMap;
                mNextGeneration = *mGeneration;
                mNextUniforms = std::move(uniforms);
            }
        }
        // Inventory or view probing proves the material profiles complete.
        if (mMaterialsReady || warm == mNextGeneration)
            activate();
        frame.mNext = mNext;
        frame.mNextGeneration = mNextGeneration;
        if (mChain == nullptr || (mChain->mTechniques.empty() && !mChain->toneMaps()))
            return;

        frame.mChain = mChain;
        const PostOffsets& offsets = mOffsets;
        frame.mBytes.assign(offsets.mBytes, std::byte{ 0 });
        // Classic reverse-Z, which the header's functions assume.
        const osg::Matrixf reversed(projection * depthCorrection(true));
        processor.getStateUpdater()->copyData(
            std::span(frame.mBytes).subspan(offsets.mData, Fx::StateUpdater::getDataSize()), reversed);
        if (const SceneUtil::PPLightBuffer* const lights = processor.getStateUpdater()->getPointLights())
            lights->copyTo(frameNumber, std::span(frame.mBytes).subspan(offsets.mLights, sLightBytes));
        for (std::size_t index = 0; index < mUniforms.size(); ++index)
            Fx::writeUniforms(mUniforms[index].mMap, mUniforms[index].mLayout,
                std::span(frame.mBytes).subspan(offsets.mTechniques[index], mChain->mTechniques[index].mUniformBytes));
        frame.mDeltaTime = delta;
        frame.mToneMap = { values.mToneMappingExposure.get(), values.mToneMappingThreshold.get(),
            values.mToneMappingRate.get(), values.mToneMappingWhitePoint.get() };
        frame.mMask = (processor.getUnderwaterFlag() ? Fx::Technique::Flag_Disable_Underwater
                                                     : Fx::Technique::Flag_Disable_Abovewater)
            | (processor.getExteriorFlag() ? Fx::Technique::Flag_Disable_Exteriors
                                           : Fx::Technique::Flag_Disable_Interiors);
    }

    PostChain::PostChain(const SceneDevice& device)
        : mDevice(device)
    {
        Vulkan::SamplerOptions nearest;
        nearest.mMinFilter = VK_FILTER_NEAREST;
        nearest.mMagFilter = VK_FILTER_NEAREST;
        nearest.mMaxLod = 0.25f;
        nearest.mWrapS = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        nearest.mWrapT = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        mNearest = mDevice.mImages->sampler(nearest);
        Vulkan::SamplerOptions linear = nearest;
        linear.mMinFilter = VK_FILTER_LINEAR;
        linear.mMagFilter = VK_FILTER_LINEAR;
        mLinear = mDevice.mImages->sampler(linear);
    }

    PostChain::~PostChain()
    {
        const Vulkan::Device& device = *mDevice.mDevice;
        device.waitIdle();
        const auto destroy = [&](const Image& image) {
            if (image.mDraw != image.mHandle.mView)
                device.commands().destroyView(image.mDraw, nullptr);
            if (image.mSample != image.mHandle.mView)
                device.commands().destroyView(image.mSample, nullptr);
            Vulkan::destroyTarget(device, image.mHandle);
        };
        for (const Image& image : mBuffers)
            destroy(image);
        destroy(mDepth);
        destroy(mNormals);
        destroy(mDistortion);
        destroy(mPlaceholder);
        destroy(mLuminance);
        for (const Image& image : mAdaptation)
            destroy(image);
        for (const Image& image : mBloomDown)
            destroy(image);
        for (const Image& image : mBloomUp)
            destroy(image);
        for (const std::vector<Image>& targets : mTargets)
            for (const Image& image : targets)
                destroy(image);
        for (const std::vector<Vulkan::ImageHandle>& textures : mTextures)
            for (const Vulkan::ImageHandle& texture : textures)
                mDevice.mImages->release(texture, 0);
        for (Uniforms& uniforms : mUniforms)
            Vulkan::destroyBuffer(device.allocator(), uniforms);
    }

    void PostChain::retire(Image& image)
    {
        if (image.mHandle.mImage == VK_NULL_HANDLE)
            return;
        const Vulkan::Device* device = mDevice.mDevice;
        mDevice.mRing->retire(
            [device, handle = image.mHandle, draw = image.mDraw, sample = image.mSample] {
                if (draw != handle.mView)
                    device->commands().destroyView(draw, nullptr);
                if (sample != handle.mView)
                    device->commands().destroyView(sample, nullptr);
                Vulkan::destroyTarget(*device, handle);
            },
            mDevice.mRing->submitted() + 1);
        image = Image{};
    }

    void PostChain::transition(Image& image, VkImageLayout layout)
    {
        if (image.mLayout == layout && layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
            return;
        barrier(mDevice.mDevice->commands(), mDevice.mRing->commands(), image.mHandle.mImage,
            aspectOf(image.mHandle.mFormat), image.mLayout, layout, 0, image.mHandle.mLevels);
        image.mLayout = layout;
    }

    PostChain::Image PostChain::makeTarget(const PostTarget& target, VkExtent2D size)
    {
        const auto [width, height] = target.mSize.get(static_cast<int>(size.width), static_cast<int>(size.height));
        Vulkan::TargetOptions options;
        options.mFormat = target.mFormat;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
            | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        options.mWidth = static_cast<std::uint32_t>(std::max(width, 1));
        options.mHeight = static_cast<std::uint32_t>(std::max(height, 1));
        if (target.mMipmaps)
            options.mLevels = std::bit_width(std::max(options.mWidth, options.mHeight));
        Image image;
        image.mHandle = Vulkan::createTarget(*mDevice.mDevice, options, "post target " + target.mName);
        image.mDraw = options.mLevels > 1 ? makeView(*mDevice.mDevice, image.mHandle, 1, VK_COMPONENT_SWIZZLE_IDENTITY)
                                          : image.mHandle.mView;
        image.mSample = target.mOpaque
            ? makeView(*mDevice.mDevice, image.mHandle, options.mLevels, VK_COMPONENT_SWIZZLE_ONE)
            : image.mHandle.mView;
        image.mSampler = mDevice.mImages->sampler(target.mSampler);

        // The classic chain clears a target when it makes one.
        transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue clear{};
        std::copy_n(target.mClear.ptr(), 4, clear.float32);
        const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, options.mLevels, 0, 1 };
        vkCmdClearColorImage(
            mDevice.mRing->commands(), image.mHandle.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear, 1, &range);
        transition(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return image;
    }

    void PostChain::resize(VkExtent2D size)
    {
        mSize = size;
        for (Image& image : mBuffers)
            retire(image);
        retire(mDepth);
        retire(mNormals);
        retire(mDistortion);
        retire(mLuminance);
        for (Image& image : mBloomDown)
            retire(image);
        for (Image& image : mBloomUp)
            retire(image);
        for (std::vector<Image>& targets : mTargets)
            for (Image& image : targets)
                retire(image);
        mTargets.clear();
        if (mChain == nullptr)
            return;
        if (mChain->mHdr)
        {
            // The classic calculator's power-of-two halves.
            PostTarget luminance;
            luminance.mName = "luminance";
            luminance.mFormat = sLuminanceFormat;
            luminance.mMipmaps = true;
            luminance.mSize.mWidth = std::max(64, Misc::nextPowerOfTwo(static_cast<int>(size.width)) / 2);
            luminance.mSize.mHeight = std::max(64, Misc::nextPowerOfTwo(static_cast<int>(size.height)) / 2);
            luminance.mSampler.mWrapS = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            luminance.mSampler.mWrapT = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            luminance.mSampler.mMipmaps = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            mLuminance = makeTarget(luminance, size);
        }

        Vulkan::TargetOptions options;
        options.mFormat = mChain->mFormat;
        // Tests read the buffers back.
        options.mUsage
            = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        options.mWidth = size.width;
        options.mHeight = size.height;
        for (std::size_t index = 0; index < mBuffers.size(); ++index)
        {
            Image& image = mBuffers[index];
            image.mHandle = Vulkan::createTarget(*mDevice.mDevice, options, std::format("post buffer {}", index));
            image.mDraw = image.mHandle.mView;
            image.mSample = image.mHandle.mView;
            image.mSampler = mLinear;
        }
        if (mChain->mDepth)
        {
            options.mFormat = sDepthFormat;
            options.mUsage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mAspect = VK_IMAGE_ASPECT_DEPTH_BIT;
            mDepth.mHandle = Vulkan::createTarget(*mDevice.mDevice, options, "post depth");
            mDepth.mDraw = mDepth.mHandle.mView;
            mDepth.mSample = mDepth.mHandle.mView;
            mDepth.mSampler = mNearest;
        }
        if (mChain->mNormals)
        {
            options.mFormat = sNormalsFormat;
            options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mAspect = VK_IMAGE_ASPECT_COLOR_BIT;
            mNormals.mHandle = Vulkan::createTarget(*mDevice.mDevice, options, "post normals");
            mNormals.mDraw = mNormals.mHandle.mView;
            mNormals.mSample = mNormals.mHandle.mView;
            mNormals.mSampler = mLinear;
        }
        for (const PostTechnique& technique : mChain->mTechniques)
        {
            std::vector<Image>& targets = mTargets.emplace_back();
            for (const PostTarget& target : technique.mTargets)
                targets.push_back(makeTarget(target, size));
        }
        if (!mChain->mBloom)
            return;
        options = Vulkan::TargetOptions{};
        options.mFormat = sRangeFormat;
        options.mUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        options.mWidth = size.width;
        options.mHeight = size.height;
        for (std::size_t level = 0; level < mBloomDown.size(); ++level)
        {
            // Halves as the shader's own sizes round.
            options.mWidth = std::max(1u, options.mWidth / 2);
            options.mHeight = std::max(1u, options.mHeight / 2);
            for (Image* image : { &mBloomDown[level], level < mBloomUp.size() ? &mBloomUp[level] : nullptr })
            {
                if (image == nullptr)
                    continue;
                image->mHandle = Vulkan::createTarget(*mDevice.mDevice, options, std::format("post bloom {}", level));
                image->mDraw = image->mHandle.mView;
                image->mSample = image->mHandle.mView;
                image->mSampler = mLinear;
            }
        }
    }

    void PostChain::swap(const std::shared_ptr<const PostChainDesc>& chain, VkExtent2D size)
    {
        Vulkan::FrameRing& ring = *mDevice.mRing;
        for (std::vector<Vulkan::ImageHandle>& textures : mTextures)
            for (const Vulkan::ImageHandle& texture : textures)
                mDevice.mImages->release(texture, ring.submitted() + 1);
        mTextures.clear();
        // Frames in flight still draw with the retiring pipelines.
        ring.retire([old = std::move(mChain)] {}, ring.submitted() + 1);
        for (Image& image : mAdaptation)
            retire(image);
        mChain = chain;
        resize(size);
        if (mChain == nullptr)
            return;
        mOffsets = postOffsets(*mChain);
        if (mChain->mHdr)
        {
            PostTarget adaptation;
            adaptation.mName = "eye adaptation";
            adaptation.mFormat = sAdaptationFormat;
            adaptation.mSize.mWidth = 1;
            adaptation.mSize.mHeight = 1;
            for (Image& image : mAdaptation)
            {
                image = makeTarget(adaptation, size);
                // One texel needs no filter; float32 filtering is optional.
                image.mSampler = mNearest;
            }
            mBlank = true;
        }
        for (const PostTechnique& technique : mChain->mTechniques)
        {
            std::vector<Vulkan::ImageHandle>& textures = mTextures.emplace_back();
            for (const PostTexture& texture : technique.mTextures)
            {
                Vulkan::ImageOptions options;
                options.mSampler = texture.mSampler;
                options.mType = texture.mType;
                textures.push_back(mDevice.mImages->upload(*texture.mImage, options));
            }
        }
    }

    void PostChain::writeUniforms(const PostFrame& frame, std::size_t slot)
    {
        Uniforms& uniforms = mUniforms[slot];
        if (uniforms.mBytes < frame.mBytes.size())
        {
            Vulkan::retireBuffer(
                *mDevice.mRing, mDevice.mDevice->allocator(), uniforms, mDevice.mRing->submitted() + 1);
            const Vulkan::BufferOptions options{ .mBytes = std::bit_ceil(frame.mBytes.size()),
                .mUsage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                .mHost = Vulkan::HostAccess::Write };
            Vulkan::check(
                Vulkan::createBuffer(*mDevice.mDevice, options, std::format("post values {}", slot), uniforms),
                "vmaCreateBuffer", "post values", options.mBytes);
            if (uniforms.mMapped == nullptr)
                throw std::runtime_error("The post values are not mapped");
        }
        std::memcpy(uniforms.mMapped, frame.mBytes.data(), frame.mBytes.size());
        if (mChain->toneMaps())
            std::memcpy(
                static_cast<std::byte*>(uniforms.mMapped) + mOffsets.mToneMap, &frame.mToneMap, sizeof(frame.mToneMap));
        if (!mChain->mHdr)
            return;
        const float width = static_cast<float>(mLuminance.mHandle.mWidth);
        const float height = static_cast<float>(mLuminance.mHandle.mHeight);
        const LuminanceBlock block{ { static_cast<float>(mSize.width) / width,
                                        static_cast<float>(mSize.height) / height },
            { width, height }, frame.mDeltaTime, mBlank ? 1.f : 0.f };
        std::memcpy(static_cast<std::byte*>(uniforms.mMapped) + mOffsets.mLuminance, &block, sizeof(block));
    }

    void PostChain::drawInput(const PostInputs& inputs, std::size_t slot)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const bool normals = mChain->mNormals && inputs.mNormals != nullptr;
        const Vulkan::ImageHandle* const arms = mChain->mDepth ? inputs.mFirstPersonDepth : nullptr;
        if (normals)
            barrier(mDevice.mDevice->commands(), commands, inputs.mNormals->mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1);
        Image& scene = mBuffers[0];
        transition(scene, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (mChain->mNormals)
            transition(mNormals, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        if (mChain->mDepth)
            transition(mDepth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);

        const VkDescriptorSet set = mDevice.mRing->allocateSet(mChain->mInputLayout.mSet);
        // A missing normals input reads the colour instead.
        const std::array<VkDescriptorImageInfo, 4> images{ {
            { mNearest, inputs.mColour->mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            { mNearest, inputs.mDepth->mSampleView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            { mNearest, normals ? inputs.mNormals->mView : inputs.mColour->mView,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            { mNearest, arms != nullptr ? arms->mSampleView : inputs.mDepth->mSampleView,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
        } };
        constexpr std::array<std::uint32_t, 4> bindings{ Fx::VulkanBinding::sLastShader, Fx::VulkanBinding::sDepth,
            Fx::VulkanBinding::sNormals, Fx::VulkanBinding::sLastPass };
        std::array<VkWriteDescriptorSet, 6> writes{};
        for (std::size_t index = 0; index < images.size(); ++index)
            writes[index] = Vulkan::imageWrite(set, bindings[index], &images[index]);
        const VkDescriptorBufferInfo toneMap{ mUniforms[slot].mBuffer, mOffsets.mToneMap, sizeof(ToneMapValues) };
        writes[4] = Vulkan::bufferWrite(set, Fx::VulkanBinding::sUniforms, &toneMap, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        const VkDescriptorImageInfo bloom = bloomImage();
        writes[5] = Vulkan::imageWrite(set, sBloomBinding, &bloom);
        const std::uint32_t count = mChain->mToneMapInput ? 6 : 4;
        vkUpdateDescriptorSets(mDevice.mDevice->handle(), count, writes.data(), 0, nullptr);

        const VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(scene.mDraw, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        std::array<VkRenderingAttachmentInfo, 2> colours{ colour, colour };
        colours[1].imageView = mNormals.mDraw;
        const VkRenderingAttachmentInfo depth = Vulkan::depthAttachment(mDepth.mDraw, VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        const VkRenderingInfo rendering
            = Vulkan::renderingInfo(mSize, colours.data(), mChain->mNormals ? 2 : 1, mChain->mDepth ? &depth : nullptr);

        mDevice.mDevice->commands().beginRendering(commands, &rendering);
        Vulkan::setViewport(commands, mSize);
        const std::size_t input = arms == nullptr ? 0 : (arms->mSamples == VK_SAMPLE_COUNT_1_BIT ? 1 : 2);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mChain->mInput[input]);
        vkCmdBindDescriptorSets(
            commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mChain->mInputLayout.mPipeline, 0, 1, &set, 0, nullptr);
        vkCmdDraw(commands, 3, 1, 0, 0);
        mDevice.mDevice->commands().endRendering(commands);

        transition(scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (mChain->mNormals)
            transition(mNormals, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (mChain->mDepth)
            transition(mDepth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        mDistorted = mChain->mDistortion && inputs.mDistortion != nullptr;
        if (mDistorted)
            flipDistortion(*inputs.mDistortion);
    }

    void PostChain::flipDistortion(const Vulkan::ImageHandle& input)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const Vulkan::ImageHandle& held = mDistortion.mHandle;
        if (held.mWidth != input.mWidth || held.mHeight != input.mHeight || held.mFormat != input.mFormat)
        {
            retire(mDistortion);
            Vulkan::TargetOptions options;
            options.mFormat = input.mFormat;
            options.mUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            options.mWidth = input.mWidth;
            options.mHeight = input.mHeight;
            mDistortion.mHandle = Vulkan::createTarget(*mDevice.mDevice, options, "post distortion");
            mDistortion.mDraw = mDistortion.mHandle.mView;
            mDistortion.mSample = mDistortion.mHandle.mView;
            mDistortion.mSampler = mLinear;
        }
        barrier(mDevice.mDevice->commands(), commands, input.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 1);
        transition(mDistortion, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const std::int32_t width = static_cast<std::int32_t>(input.mWidth);
        const std::int32_t height = static_cast<std::int32_t>(input.mHeight);
        VkImageBlit2 region = Vulkan::imageBlit({ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { width, height, 1 },
            { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { width, 0, 1 });
        region.dstOffsets[0] = { 0, height, 0 };
        mDevice.mDevice->commands().blitImage(commands, input.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            mDistortion.mHandle.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, region, VK_FILTER_NEAREST);
        transition(mDistortion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    void PostChain::drawToneMap(Image& target, const Image& source, std::size_t slot)
    {
        const PostLayout& layout = mChain->mInputLayout;
        const VkDescriptorSet set = mDevice.mRing->allocateSet(layout.mSet);
        const VkDescriptorBufferInfo block{ mUniforms[slot].mBuffer, mOffsets.mToneMap, sizeof(ToneMapValues) };
        const VkDescriptorImageInfo image{ source.mSampler, source.mSample, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo bloom = bloomImage();
        const std::array writes{ Vulkan::bufferWrite(
                                     set, Fx::VulkanBinding::sUniforms, &block, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
            Vulkan::imageWrite(set, Fx::VulkanBinding::sLastShader, &image),
            Vulkan::imageWrite(set, sBloomBinding, &bloom) };
        vkUpdateDescriptorSets(
            mDevice.mDevice->handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
        drawFullscreen(target, mChain->mToneMap, layout.mPipeline, set, false);
    }

    VkDescriptorImageInfo PostChain::bloomImage() const
    {
        const Image& image = mBloomed ? mBloomUp[0] : mPlaceholder;
        return { image.mSampler, image.mSample, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    }

    void PostChain::drawBloom(const Vulkan::ImageHandle& scene, std::size_t slot)
    {
        const PostLayout& layout = mChain->mInputLayout;
        const VkDescriptorBufferInfo block{ mUniforms[slot].mBuffer, mOffsets.mToneMap, sizeof(ToneMapValues) };
        const auto sampled = [](const Image& image) {
            return VkDescriptorImageInfo{ image.mSampler, image.mSample, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        };
        const auto draw = [&](Image& target, std::size_t stage, const VkDescriptorImageInfo& finer,
                              const VkDescriptorImageInfo& coarser) {
            const VkDescriptorSet set = mDevice.mRing->allocateSet(layout.mSet);
            const std::array writes{ Vulkan::bufferWrite(
                                         set, Fx::VulkanBinding::sUniforms, &block, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                Vulkan::imageWrite(set, Fx::VulkanBinding::sLastShader, &finer),
                Vulkan::imageWrite(set, Fx::VulkanBinding::sLastPass, &coarser) };
            vkUpdateDescriptorSets(
                mDevice.mDevice->handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
            drawFullscreen(target, mChain->mBloomPasses[stage], layout.mPipeline, set, false);
        };
        const VkDescriptorImageInfo source{ mLinear, scene.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        draw(mBloomDown[0], 0, source, source);
        for (std::size_t level = 1; level < mBloomDown.size(); ++level)
            draw(mBloomDown[level], 1, sampled(mBloomDown[level - 1]), sampled(mBloomDown[level - 1]));
        const Image* coarser = &mBloomDown.back();
        for (std::size_t level = mBloomUp.size(); level-- > 0;)
        {
            draw(mBloomUp[level], 2, sampled(mBloomDown[level]), sampled(*coarser));
            coarser = &mBloomUp[level];
        }
    }

    void PostChain::generateMips(Image& image)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const Vulkan::ImageHandle& handle = image.mHandle;
        barrier(mDevice.mDevice->commands(), commands, handle.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 1);
        barrier(mDevice.mDevice->commands(), commands, handle.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, handle.mLevels - 1);
        for (std::uint32_t level = 1; level < handle.mLevels; ++level)
        {
            const VkImageBlit2 blit = Vulkan::imageBlit({ VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 },
                { static_cast<std::int32_t>(std::max(1u, handle.mWidth >> (level - 1))),
                    static_cast<std::int32_t>(std::max(1u, handle.mHeight >> (level - 1))), 1 },
                { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 },
                { static_cast<std::int32_t>(std::max(1u, handle.mWidth >> level)),
                    static_cast<std::int32_t>(std::max(1u, handle.mHeight >> level)), 1 });
            mDevice.mDevice->commands().blitImage(commands, handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                handle.mImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, blit, VK_FILTER_LINEAR);
            barrier(mDevice.mDevice->commands(), commands, handle.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, level, 1);
        }
        barrier(mDevice.mDevice->commands(), commands, handle.mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, handle.mLevels);
    }

    void PostChain::drawPass(const PostTechnique& technique, std::size_t index, const PostPass& pass, Image& target,
        Image& lastShader, Image& lastPass, std::size_t slot, const PostOffsets& offsets)
    {
        const VkDescriptorSet set = mDevice.mRing->allocateSet(pass.mLayout.mSet);
        std::vector<VkDescriptorImageInfo>& images = mImageInfos;
        images.assign(Fx::VulkanBinding::sFirstSampler - sFirstImage + pass.mSamplers.size(), {});
        const auto sampled = [](const Image& image) {
            return VkDescriptorImageInfo{ image.mSampler, image.mSample, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        };
        const VkDescriptorImageInfo placeholder = sampled(mPlaceholder);
        images[Fx::VulkanBinding::sLastShader - sFirstImage] = sampled(lastShader);
        images[Fx::VulkanBinding::sLastPass - sFirstImage] = sampled(lastPass);
        images[Fx::VulkanBinding::sDepth - sFirstImage] = mChain->mDepth ? sampled(mDepth) : placeholder;
        images[Fx::VulkanBinding::sNormals - sFirstImage] = mChain->mNormals ? sampled(mNormals) : placeholder;
        images[Fx::VulkanBinding::sDistortion - sFirstImage] = mDistorted ? sampled(mDistortion) : placeholder;
        images[Fx::VulkanBinding::sEyeAdaptation - sFirstImage] = mChain->mHdr ? sampled(mAdaptation[0]) : placeholder;
        for (const Fx::PassSampler& sampler : pass.mSamplers)
        {
            VkDescriptorImageInfo& info = images[sampler.mBinding - sFirstImage];
            if (sampler.mTexture)
            {
                const Vulkan::ImageHandle& texture = mTextures[index][sampler.mIndex];
                info = { texture.mSampler, texture.mView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            }
            else
                info = sampled(mTargets[index][sampler.mIndex]);
        }

        const VkBuffer buffer = mUniforms[slot].mBuffer;
        const std::array<VkDescriptorBufferInfo, 3> blocks{ {
            { buffer, offsets.mData, alignBlock(Fx::StateUpdater::getDataSize()) },
            { buffer, offsets.mTechniques[index], alignBlock(technique.mUniformBytes) },
            { buffer, offsets.mLights, alignBlock(sLightBytes) },
        } };
        std::vector<VkWriteDescriptorSet>& writes = mWrites;
        writes.clear();
        for (std::uint32_t binding = 0; binding < blocks.size(); ++binding)
        {
            // A technique without uniforms declares no block.
            if (binding == Fx::VulkanBinding::sUniforms && technique.mUniformBytes == 0)
                continue;
            writes.push_back(Vulkan::bufferWrite(set, binding, &blocks[binding], VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER));
        }
        for (std::size_t image = 0; image < images.size(); ++image)
            writes.push_back(Vulkan::imageWrite(set, static_cast<std::uint32_t>(sFirstImage + image), &images[image]));
        vkUpdateDescriptorSets(
            mDevice.mDevice->handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);

        // Blending reads what the target already holds.
        drawFullscreen(target, pass.mPipeline, pass.mLayout.mPipeline, set, pass.mBlendSource.has_value());
    }

    void PostChain::drawFullscreen(
        Image& target, VkPipeline pipeline, VkPipelineLayout layout, VkDescriptorSet set, bool load)
    {
        const VkCommandBuffer commands = mDevice.mRing->commands();
        transition(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        const VkExtent2D size{ target.mHandle.mWidth, target.mHandle.mHeight };
        const VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(
            target.mDraw, load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(size, &colour, 1);

        mDevice.mDevice->commands().beginRendering(commands, &rendering);
        Vulkan::setViewport(commands, size);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
        vkCmdDraw(commands, 3, 1, 0, 0);
        mDevice.mDevice->commands().endRendering(commands);

        transition(target, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (target.mHandle.mLevels > 1)
            generateMips(target);
    }

    void PostChain::adaptEyes(std::size_t slot)
    {
        std::swap(mAdaptation[0], mAdaptation[1]);
        const VkDescriptorBufferInfo block{ mUniforms[slot].mBuffer, mOffsets.mLuminance, sizeof(LuminanceBlock) };
        const auto write = [&](VkDescriptorSet set, Image& read, Image* previous) {
            const std::array<VkDescriptorImageInfo, 2> images{ {
                { read.mSampler, read.mSample, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                { mNearest, previous != nullptr ? previous->mSample : read.mSample,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
            } };
            const std::array writes{ Vulkan::bufferWrite(
                                         set, Fx::VulkanBinding::sUniforms, &block, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER),
                Vulkan::imageWrite(set, Fx::VulkanBinding::sLastShader, &images[0]),
                Vulkan::imageWrite(set, Fx::VulkanBinding::sLastPass, &images[1]) };
            vkUpdateDescriptorSets(
                mDevice.mDevice->handle(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
        };
        const PostLayout& layout = mChain->mInputLayout;
        const VkDescriptorSet average = mDevice.mRing->allocateSet(layout.mSet);
        write(average, mBuffers[0], nullptr);
        drawFullscreen(mLuminance, mChain->mLuminance, layout.mPipeline, average, false);
        const VkDescriptorSet adapt = mDevice.mRing->allocateSet(layout.mSet);
        write(adapt, mLuminance, &mAdaptation[1]);
        drawFullscreen(mAdaptation[0], mChain->mAdapt, layout.mPipeline, adapt, false);
        mBlank = false;
    }

    const Vulkan::ImageHandle* PostChain::record(const PostFrame& frame, const PostInputs& inputs, std::size_t slot)
    {
        if (frame.mChain != mChain)
            swap(frame.mChain, inputs.mSize);
        else if (mChain != nullptr && (inputs.mSize.width != mSize.width || inputs.mSize.height != mSize.height))
            resize(inputs.mSize);
        if (mChain == nullptr)
            return nullptr;

        const PostChainDesc& chain = *mChain;
        std::vector<std::size_t>& active = mActive;
        active.clear();
        for (std::size_t index = 0; index < chain.mTechniques.size(); ++index)
            if ((chain.mTechniques[index].mFlags & frame.mMask) == 0)
                active.push_back(index);
        // Skipping a lone input copy is exact at equal formats.
        const bool exact
            = chain.toneMaps() || active.size() > 1 || (!chain.mHdr && chain.mFormat == inputs.mColour->mFormat);
        // Undistorted, the internal resample only copies the image.
        if (inputs.mDistortion == nullptr && exact)
            std::erase_if(active, [&](std::size_t index) {
                return chain.mTechniques[index].mInternal && chain.mTechniques[index].mDistortion;
            });
        if (active.empty() && !chain.toneMaps())
            return nullptr;

        Vulkan::FrameRing& ring = *mDevice.mRing;
        if (mPlaceholder.mHandle.mImage == VK_NULL_HANDLE)
        {
            PostTarget black;
            black.mName = "placeholder";
            black.mClear = osg::Vec4f(0, 0, 0, 1);
            black.mSize.mWidth = 1;
            black.mSize.mHeight = 1;
            black.mSampler.mWrapS = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            black.mSampler.mWrapT = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            mPlaceholder = makeTarget(black, { 1, 1 });
        }
        writeUniforms(frame, slot);
        const PostOffsets& offsets = mOffsets;

        barrier(mDevice.mDevice->commands(), ring.commands(), inputs.mColour->mImage, VK_IMAGE_ASPECT_COLOR_BIT,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 1);
        mBloomed = chain.mBloom && frame.mToneMap.mBloom > 0.f;
        if (mBloomed)
        {
            ring.beginTimestamp("gpu.bloom");
            drawBloom(*inputs.mColour, slot);
            ring.endTimestamp();
        }
        ring.beginTimestamp("gpu.post");
        drawInput(inputs, slot);
        if (chain.mHdr)
            adaptEyes(slot);
        ring.endTimestamp();

        // PingPongCanvas's order: the scene, then three buffers.
        constexpr std::array<std::array<std::size_t, 2>, 4> next{ { { 2, 3 }, { 2, 3 }, { 1, 3 }, { 1, 2 } } };
        std::size_t lastShader = 0;
        std::size_t lastDraw = 0;
        std::array<std::size_t, 2> buffer = next[0];
        std::optional<std::size_t> shown;
        bool toneMapped = !chain.mToneMapAt.has_value();
        const auto toneMap = [&] {
            ring.beginTimestamp("gpu.tonemap");
            const std::size_t drawn = buffer[0];
            drawToneMap(mBuffers[drawn], mBuffers[lastShader], slot);
            ring.endTimestamp();
            lastDraw = drawn;
            lastShader = drawn;
            buffer = next[drawn];
            toneMapped = true;
        };
        for (std::size_t position = 0; position < active.size(); ++position)
        {
            const std::size_t index = active[position];
            if (!toneMapped && index >= *chain.mToneMapAt)
                toneMap();
            const PostTechnique& technique = chain.mTechniques[index];
            const bool lastTechnique = position + 1 == active.size() && toneMapped;
            ring.beginTimestamp(technique.mScope);
            for (std::size_t passIndex = 0; passIndex < technique.mPasses.size(); ++passIndex)
            {
                const PostPass& pass = technique.mPasses[passIndex];
                Image& shaderImage = mBuffers[lastShader];
                Image& passImage = mBuffers[lastDraw];
                if (pass.mTarget.has_value())
                    drawPass(
                        technique, index, pass, mTargets[index][*pass.mTarget], shaderImage, passImage, slot, offsets);
                else if (pass.mResolve && lastTechnique)
                {
                    drawPass(technique, index, pass, mBuffers[buffer[0]], shaderImage, passImage, slot, offsets);
                    shown = buffer[0];
                }
                else if (passIndex + 1 == technique.mPasses.size())
                {
                    const std::size_t drawn = buffer[0];
                    drawPass(technique, index, pass, mBuffers[drawn], shaderImage, passImage, slot, offsets);
                    lastDraw = drawn;
                    lastShader = drawn;
                    buffer = next[drawn];
                }
                else
                {
                    const std::size_t drawn = buffer[0];
                    drawPass(technique, index, pass, mBuffers[drawn], shaderImage, passImage, slot, offsets);
                    lastDraw = drawn;
                    std::swap(buffer[0], buffer[1]);
                }
            }
            ring.endTimestamp();
        }
        if (!toneMapped)
            toneMap();
        return &mBuffers[shown.value_or(lastShader)].mHandle;
    }
}
