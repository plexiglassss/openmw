#ifndef OPENMW_MWRENDER_CLOCKWORK_FRAME_DEBUGPASS_H
#define OPENMW_MWRENDER_CLOCKWORK_FRAME_DEBUGPASS_H

#include "pipelinetable.hpp"

#include "../../debugsink.hpp"
#include "../scene/scenedevice.hpp"

#include <components/vulkan/buffers.hpp>

#include <osg/Matrixd>
#include <osg/Matrixf>
#include <osg/observer_ptr>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace osg
{
    class Array;
    class Geometry;
    class StateAttribute;
    class StateSet;
}

namespace Debug
{
    struct DebugDrawer;
}

namespace Shader
{
    class ShaderManager;
    struct SpirvProgram;
}

namespace MWRender::Clockwork
{
    /// One vertex of debug geometry.
    struct DebugVertex
    {
        float mPosition[3];
        /// A shape's vertex keeps its normal here.
        std::uint8_t mColour[4];
    };

    /// One shape the debug drawer asked for.
    struct DebugInstance
    {
        /// The w component draws normals as colour.
        float mPlace[4];
        float mScale[4];
        float mColour[4];
    };

    /// Points, lines, then triangles.
    inline constexpr std::size_t sDebugTopologies = 3;

    /// First vertex and count per topology.
    using DebugRanges = std::array<std::pair<std::uint32_t, std::uint32_t>, sDebugTopologies>;

    /// Converted geometry the pass uploads once.
    struct DebugMesh
    {
        /// @note The record thread empties this after upload.
        std::vector<DebugVertex> mVertices;
        DebugRanges mRanges{};
        std::uint64_t mId = 0;
    };

    /// One draw of the debug pass.
    struct DebugDraw
    {
        /// Null draws from the frame's own vertices.
        std::shared_ptr<DebugMesh> mMesh;
        /// Formats and program hashes are the pass's.
        PipelineKey mKey;
        /// Model to clip space.
        osg::Matrixf mTransform;
        std::uint32_t mFirst = 0;
        std::uint32_t mCount = 0;
        std::uint32_t mFirstInstance = 0;
        std::uint32_t mInstances = 1;
    };

    /// What one frame's debug pass draws.
    struct DebugFrame
    {
        std::vector<DebugDraw> mDraws;
        /// Lists rebuilt every frame.
        std::vector<DebugVertex> mVertices;
        std::vector<DebugInstance> mInstances;
        /// The shadow HUD's view frustum, world space.
        std::array<osg::Vec3f, 8> mFrustum{};
        bool mHasFrustum = false;
        /// The shadow HUD is on.
        bool mHud = false;
    };

    /// One shadow map the HUD shows.
    struct DebugHudMap
    {
        VkImageView mView = VK_NULL_HANDLE;
        /// Framebuffer pixels, from the top left.
        VkRect2D mRect{};
        /// World to the map's clip space, for its frustum.
        std::optional<osg::Matrixf> mViewProjection;
    };

    /// The scene targets the debug pass draws over.
    struct DebugTarget
    {
        VkImageView mColour = VK_NULL_HANDLE;
        VkFormat mColourFormat = VK_FORMAT_UNDEFINED;
        VkImageView mDepth = VK_NULL_HANDLE;
        VkFormat mDepthFormat = VK_FORMAT_UNDEFINED;
        VkExtent2D mSize{};
    };

    /// The main view's debug geometry, converted on the main thread.
    class DebugCollector final : public DebugSink
    {
    public:
        void take(osg::Node& node, osgUtil::CullVisitor& cv) override;

        /// Hands the frame's draws over.
        void finish(DebugFrame& frame);

        std::size_t cached() const { return mMeshes.size(); }

    private:
        /// The fixed-function state a path sets.
        struct Fold
        {
            std::array<unsigned int, 5> mModes{};
            std::array<const osg::StateAttribute*, 8> mAttributes{};
            std::array<unsigned int, 8> mFlags{};

            bool operator==(const Fold& other) const = default;
        };

        /// One geometry's converted mesh and state.
        struct Cached
        {
            osg::observer_ptr<osg::Geometry> mGeometry;
            const osg::Array* mVertices = nullptr;
            const osg::Array* mColours = nullptr;
            unsigned int mVertexCount = 0;
            unsigned int mColourCount = 0;
            std::shared_ptr<DebugMesh> mMesh;
            /// The state sets that resolve mKey.
            std::vector<const osg::StateSet*> mLocal;
            Fold mPrefix;
            PipelineKey mKey;
        };

        static Fold fold(const std::vector<const osg::StateSet*>& path);

        /// Shared: bound in cull space. Dynamic: lists change per frame.
        void visit(osg::Node& node, const osg::Matrixd& modelView, bool shared, bool dynamic);

        /// The geometry's cache entry, its key resolved.
        Cached& resolved(osg::Geometry& geometry);

        /// Converts once per array identity and modified count.
        const std::shared_ptr<DebugMesh>& mesh(Cached& cached, const osg::Geometry& geometry, bool normals);

        void record(osg::Geometry& geometry, const osg::Matrixd& modelView, bool dynamic);

        /// Reads the drawer's shapes and lines, then clears them.
        void recordDrawer(Debug::DebugDrawer& drawer, const osg::Matrixd& modelView);

        /// @param mesh Null draws from the frame's lists.
        void emit(const PipelineKey& key, const std::shared_ptr<DebugMesh>& mesh, const DebugRanges& ranges,
            const osg::Matrixd& modelView, std::uint32_t firstInstance, std::uint32_t instances, bool shape);

        /// Folds the state above the taken node.
        void takePrefix();

        osgUtil::CullVisitor* mCull = nullptr;
        std::unordered_map<const osg::Geometry*, Cached> mMeshes;
        /// Double-buffered state sets share a fold.
        std::vector<const osg::StateSet*> mPrefix;
        std::vector<const osg::StateSet*> mScratch;
        Fold mPrefixFold;
        /// The state sets inside the taken node.
        std::vector<const osg::StateSet*> mLocal;
        DebugFrame mFrame;
        osg::Matrixd mProjection;
        std::uint64_t mNextId = 0;
        /// This take's prefix is folded.
        bool mPrefixed = false;
        /// A freed state set's address may return next frame.
        bool mPrefixKnown = false;
    };

    /// Draws debug geometry over the scene on the record thread.
    class DebugPass
    {
    public:
        explicit DebugPass(const SceneDevice& device);

        ~DebugPass();

        DebugPass(const DebugPass&) = delete;

        DebugPass& operator=(const DebugPass&) = delete;

        /// Uploads first-seen meshes and retires dead ones.
        void prepare(const DebugFrame& frame);

        /// @return True when the pass recorded.
        bool draw(const DebugFrame& frame, Shader::ShaderManager& shaders, const DebugTarget& target,
            std::span<const DebugHudMap> hud = {});

        bool preparePipelines(
            Shader::ShaderManager& shaders, VkFormat colour, VkFormat depth, std::span<const DebugDraw> draws = {});

        std::size_t meshes() const { return mMeshes.size(); }

        std::size_t pipelines() const { return mPipelines.size(); }

    private:
        struct Mesh : Vulkan::BufferHandle
        {
            std::weak_ptr<DebugMesh> mSource;
        };

        /// One host-visible buffer of per-frame lists.
        struct Pooled : Vulkan::BufferHandle
        {
            /// Free once the timeline passes this.
            std::uint64_t mValue = 0;
        };

        /// Compiles both programs, once per session.
        bool buildPrograms(Shader::ShaderManager& shaders);

        /// @note Null when the device refuses it.
        VkPipeline pipeline(const PipelineKey& key);
        VkPipeline hudPipeline(VkPrimitiveTopology topology, VkFormat colour, VkFormat depth);

        void upload(const std::shared_ptr<DebugMesh>& mesh);

        /// Copies the frame's lists into a free pooled buffer.
        void stream(const DebugFrame& frame);

        /// Draws each map and its frustum over its rectangle.
        void drawHud(const DebugFrame& frame, std::span<const DebugHudMap> hud, const DebugTarget& target);

        /// Binds a map where the HUD program samples it.
        void bindMap(VkImageView view);

        SceneDevice mDevice;
        std::unordered_map<std::uint64_t, Mesh> mMeshes;
        std::vector<Pooled> mPool;
        /// The pooled buffer this frame streamed into.
        std::optional<std::size_t> mStreamed;
        VkDeviceSize mInstanceOffset = 0;
        std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> mPipelines;
        /// Lists, then the drawer's shapes, then the HUD.
        std::array<std::unique_ptr<Shader::SpirvProgram>, 3> mPrograms;
        /// The HUD's pipelines, keyed as the rest.
        std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> mHudPipelines;
        VkSampler mHudSampler = VK_NULL_HANDLE;
        /// Where the HUD's quad starts in the lists.
        std::uint32_t mHudFirst = 0;
        bool mProgramsTried = false;
        bool mLineWarned = false;
    };
}

#endif
