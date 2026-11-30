#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_POSTCHAIN_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_POSTCHAIN_H

#include "../scene/scenedevice.hpp"

#include <components/fx/dialect.hpp>
#include <components/fx/technique.hpp>
#include <components/vulkan/buffers.hpp>
#include <components/vulkan/images.hpp>

#include <osg/BlendEquation>
#include <osg/BlendFunc>
#include <osg/Image>
#include <osg/Matrixd>
#include <osg/Vec4f>
#include <osg/ref_ptr>

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace Shader
{
    class ShaderManager;
}

namespace MWRender
{
    class PostProcessor;
}

namespace MWRender::Clockwork
{
    class PipelineTable;
    class PostPrograms;

    struct PostPipeline
    {
        PostPipeline() = default;
        PostPipeline(const PostPipeline&) = delete;
        PostPipeline& operator=(const PostPipeline&) = delete;
        const Vulkan::Device* mDevice = nullptr;
        VkPipeline mHandle = VK_NULL_HANDLE;
        ~PostPipeline();
    };

    /// A technique texture, uploaded when its chain swaps in.
    struct PostTexture
    {
        osg::ref_ptr<const osg::Image> mImage;
        Vulkan::SamplerOptions mSampler;
        VkImageType mType = VK_IMAGE_TYPE_2D;
    };

    /// A render target a technique declares.
    struct PostTarget
    {
        std::string mName;
        Fx::Types::SizeProxy mSize;
        VkFormat mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        /// RGB targets sample an alpha of one.
        bool mOpaque = false;
        bool mMipmaps = false;
        osg::Vec4f mClear;
        Vulkan::SamplerOptions mSampler;
    };

    /// Set 0 of post passes with one sampler count.
    struct PostLayout
    {
        VkDescriptorSetLayout mSet = VK_NULL_HANDLE;
        VkPipelineLayout mPipeline = VK_NULL_HANDLE;
    };

    struct PostPass
    {
        std::string mName;
        /// Sources until they compile.
        std::string mVertex;
        std::string mFragment;
        std::vector<Fx::PassSampler> mSamplers;
        /// Its index in the technique's targets.
        std::optional<std::size_t> mTarget;
        std::optional<osg::BlendFunc::BlendFuncMode> mBlendSource;
        std::optional<osg::BlendFunc::BlendFuncMode> mBlendDest;
        std::optional<osg::BlendEquation::Equation> mBlendEquation;
        /// Draws what the last technique shows.
        bool mResolve = false;
        PostLayout mLayout;
        VkPipeline mPipeline = VK_NULL_HANDLE;
    };

    struct PostTechnique
    {
        std::string mName;
        /// The GPU timestamp of its passes.
        std::string mScope;
        Fx::FlagsType mFlags = 0;
        bool mHdr = false;
        bool mInternal = false;
        bool mNormals = false;
        /// A pass reads the distortion target.
        bool mDistortion = false;
        std::uint32_t mUniformBytes = 0;
        std::vector<PostTarget> mTargets;
        std::vector<PostTexture> mTextures;
        std::vector<PostPass> mPasses;
    };

    /// A compiled chain; it owns its pipelines.
    struct PostChainDesc
    {
        PostChainDesc() = default;

        PostChainDesc(const PostChainDesc&) = delete;

        PostChainDesc& operator=(const PostChainDesc&) = delete;

        std::vector<std::shared_ptr<const PostPipeline>> mPipelines;
        std::vector<PostTechnique> mTechniques;
        /// A pass reads the scene depth.
        bool mDepth = false;
        /// A technique wants the eye adaptation.
        bool mHdr = false;
        /// A technique reads scene normals.
        bool mNormals = false;
        /// A pass reads the distortion target.
        bool mDistortion = false;
        /// Floats preserve range for built-in tone mapping.
        VkFormat mFormat = VK_FORMAT_R8G8B8A8_UNORM;
        /// The input pass tone maps the scene.
        bool mToneMapInput = false;
        /// Its own pass precedes this index; size means last.
        std::optional<std::size_t> mToneMapAt;
        /// Tone mapping adds bloom; a chain's own bloom wins.
        bool mBloom = false;
        /// The chain's own passes share one layout.
        PostLayout mInputLayout;
        std::array<VkPipeline, 3> mInput{};
        VkPipeline mLuminance = VK_NULL_HANDLE;
        VkPipeline mAdapt = VK_NULL_HANDLE;
        VkPipeline mToneMap = VK_NULL_HANDLE;
        /// Bright pass, downsample, then upsample.
        std::array<VkPipeline, 3> mBloomPasses{};

        bool toneMaps() const { return mToneMapInput || mToneMapAt.has_value(); }
    };

    /// The block lib/core/tonemap.glsl reads.
    struct ToneMapValues
    {
        float mExposure = 1.f;
        float mThreshold = 1.f;
        float mRate = 0.35f;
        /// The linear level that maps to full brightness.
        float mWhitePoint = 2.f;
        /// Bloom's share of the light; zero draws none.
        float mBloom = 0.f;
        /// Bloom starts softly a knee below this linear level.
        float mBloomThreshold = 1.f;
        float mBloomKnee = 0.5f;
        /// Each coarser level's share, from a tight core outward.
        float mBloomSpread = 0.5f;
    };

    /// Bloom's strength and threshold for this frame's light and fog.
    void fitBloom(const SceneState& scene, ToneMapValues& values);

    /// What one frame hands the chain.
    struct PostFrame
    {
        std::shared_ptr<const PostChainDesc> mChain;
        /// Compiled, drawn once its scene pipelines exist.
        std::shared_ptr<const PostChainDesc> mNext;
        std::uint64_t mNextGeneration = 0;
        /// The data block, the lights, then each technique's block.
        std::vector<std::byte> mBytes;
        /// Techniques with one of these flags sit out.
        Fx::FlagsType mMask = 0;
        /// Seconds since the last frame.
        float mDeltaTime = 0;
        ToneMapValues mToneMap;
    };

    /// Where each block of PostFrame::mBytes starts.
    struct PostOffsets
    {
        std::size_t mData = 0;
        std::size_t mLights = 0;
        /// The chain writes this one and the next itself.
        std::size_t mLuminance = 0;
        std::size_t mToneMap = 0;
        std::vector<std::size_t> mTechniques;
        std::size_t mBytes = 0;
    };

    PostOffsets postOffsets(const PostChainDesc& chain);

    /// Post pass layouts by sampler count, kept until shutdown.
    class PostLayouts
    {
    public:
        explicit PostLayouts(const Vulkan::Device& device);

        ~PostLayouts();

        PostLayouts(const PostLayouts&) = delete;

        PostLayouts& operator=(const PostLayouts&) = delete;

        /// @note Any thread may call this.
        PostLayout get(std::uint32_t samplers);

    private:
        const Vulkan::Device& mDevice;
        std::mutex mMutex;
        std::map<std::uint32_t, PostLayout> mLayouts;
    };

    /// What a chain compiles against.
    struct PostBuild
    {
        const Vulkan::Device* mDevice = nullptr;
        const Vulkan::Layouts* mLayouts = nullptr;
        const Vulkan::PipelineCache* mCache = nullptr;
        PostLayouts* mPostLayouts = nullptr;
        Shader::ShaderManager* mShaders = nullptr;
        Shader::SpirvTarget mTarget = Shader::SpirvTarget::Vulkan14;
        float mExposureSpeed = 0;
        bool mToneMap = false;
        std::shared_ptr<PostPrograms> mPrograms{};
        std::optional<VkFormat> mFormat{};
        bool mCompile = true;
    };

    /// The uncompiled Vulkan technique; main thread only.
    PostTechnique describeTechnique(Fx::Technique& technique);

    /// @param kept Receives the techniques that compiled.
    std::shared_ptr<const PostChainDesc> buildPostChain(
        std::vector<PostTechnique> techniques, const PostBuild& build, std::vector<std::size_t>& kept);

    /// Follows the post processor on the main thread.
    class PostCompiler
    {
    public:
        /// Call after preparing every material profile for this device.
        void completeMaterials();

        bool isCompiling() const { return mJob != nullptr; }

        void prepare(std::vector<PostTechnique> techniques, PipelineTable& workers, const PostBuild& build);

        /// Missing passes queue a rebuild and return null.
        std::shared_ptr<const PostChainDesc> compose(
            std::vector<PostTechnique> techniques, const PostBuild& build, std::vector<std::size_t>& kept);

        /// @param projection The main view's, uncorrected for depth.
        /// @param time The frame stamp's reference time.
        /// @param warm The next chain's generation the record thread warmed.
        void collect(PostProcessor& processor, const osg::Matrixd& projection, double time, unsigned frameNumber,
            const PostBuild& build, std::uint64_t warm, PostFrame& frame);

        /// The main thread waits for compilation and activation.
        bool isPreparing() const { return mJob != nullptr || mNext != nullptr; }

        bool hasPrograms() const { return mPrograms != nullptr; }

        /// The chain drawn next, else the drawn one.
        const PostChainDesc* latest() const { return mNext != nullptr ? mNext.get() : mChain.get(); }

    private:
        /// Values of one compiled technique.
        struct Uniforms
        {
            Fx::Technique::UniformMap mMap;
            Fx::UniformLayout mLayout;
        };

        struct Job
        {
            std::mutex mMutex;
            std::exception_ptr mError;
            bool mDone = false;
        };

        std::optional<std::uint64_t> mGeneration;
        std::optional<bool> mToneMap;
        std::optional<double> mTime;
        std::shared_ptr<Job> mJob;
        PipelineTable* mWorkers = nullptr;
        std::shared_ptr<PostPrograms> mPrograms;

        bool collectPreparation();
        bool mMaterialsReady = false;
        void activate();
        std::shared_ptr<const PostChainDesc> mNext;
        std::uint64_t mNextGeneration = 0;
        std::vector<Uniforms> mNextUniforms;
        std::shared_ptr<const PostChainDesc> mChain;
        PostOffsets mOffsets;
        std::vector<Uniforms> mUniforms;
    };

    /// What the chain reads from the frame.
    struct PostInputs
    {
        /// In the colour attachment layout.
        const Vulkan::ImageHandle* mColour = nullptr;
        /// Sampled; rows run from the top.
        const Vulkan::ImageHandle* mDepth = nullptr;
        /// In the colour attachment layout, when the chain reads it.
        const Vulkan::ImageHandle* mNormals = nullptr;
        VkExtent2D mSize{};
        /// In the colour attachment layout; rows from the top.
        const Vulkan::ImageHandle* mDistortion = nullptr;
        /// Sampled first-person depth; shares the world depth projection.
        const Vulkan::ImageHandle* mFirstPersonDepth = nullptr;
    };

    /// Runs between main pass and present; record thread.
    class PostChain
    {
    public:
        explicit PostChain(const SceneDevice& device);

        ~PostChain();

        PostChain(const PostChain&) = delete;

        PostChain& operator=(const PostChain&) = delete;

        /// @return What present samples; null leaves the scene.
        const Vulkan::ImageHandle* record(const PostFrame& frame, const PostInputs& inputs, std::size_t slot);

    private:
        struct Image
        {
            Vulkan::ImageHandle mHandle;
            /// Level zero, for drawing.
            VkImageView mDraw = VK_NULL_HANDLE;
            /// What passes sample.
            VkImageView mSample = VK_NULL_HANDLE;
            VkSampler mSampler = VK_NULL_HANDLE;
            VkImageLayout mLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        };

        using Uniforms = Vulkan::BufferHandle;

        void swap(const std::shared_ptr<const PostChainDesc>& chain, VkExtent2D size);

        void resize(VkExtent2D size);

        /// Hands every image to the ring's retirement.
        void retire(Image& image);

        Image makeTarget(const PostTarget& target, VkExtent2D size);

        void transition(Image& image, VkImageLayout layout);

        void writeUniforms(const PostFrame& frame, std::size_t slot);

        void drawInput(const PostInputs& inputs, std::size_t slot);

        void drawToneMap(Image& target, const Image& source, std::size_t slot);

        void drawBloom(const Vulkan::ImageHandle& scene, std::size_t slot);

        /// The bloom sum, else the black placeholder.
        VkDescriptorImageInfo bloomImage() const;

        /// Copies the distortion target upside down.
        void flipDistortion(const Vulkan::ImageHandle& input);

        void drawPass(const PostTechnique& technique, std::size_t index, const PostPass& pass, Image& target,
            Image& lastShader, Image& lastPass, std::size_t slot, const PostOffsets& offsets);

        void generateMips(Image& image);

        /// @param load Keeps what the target holds.
        void drawFullscreen(
            Image& target, VkPipeline pipeline, VkPipelineLayout layout, VkDescriptorSet set, bool load);

        /// The classic eye adaptation, from the flipped scene.
        void adaptEyes(std::size_t slot);

        SceneDevice mDevice;
        std::shared_ptr<const PostChainDesc> mChain;
        VkExtent2D mSize{};
        /// The flipped scene colour, then three to alternate.
        std::array<Image, 4> mBuffers;
        Image mDepth;
        Image mNormals;
        Image mDistortion;
        /// This frame's chain reads mDistortion.
        bool mDistorted = false;
        Image mPlaceholder;
        Image mLuminance;
        /// This frame's result, then the last one's.
        std::array<Image, 2> mAdaptation;
        /// Halves of the bright scene, then sums with coarser ones.
        std::array<Image, 6> mBloomDown;
        std::array<Image, 5> mBloomUp;
        bool mBloomed = false;
        bool mBlank = true;
        std::vector<std::vector<Image>> mTargets;
        std::vector<std::vector<Vulkan::ImageHandle>> mTextures;
        std::array<Uniforms, Vulkan::sFramesInFlight> mUniforms;
        VkSampler mLinear = VK_NULL_HANDLE;
        VkSampler mNearest = VK_NULL_HANDLE;
        PostOffsets mOffsets;
        /// Reused every frame.
        std::vector<std::size_t> mActive;
        std::vector<VkDescriptorImageInfo> mImageInfos;
        std::vector<VkWriteDescriptorSet> mWrites;
    };
}

#endif
