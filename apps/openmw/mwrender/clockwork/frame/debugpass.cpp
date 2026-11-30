#include "debugpass.hpp"

#include "preparation.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>
#include <string>

#include <osg/Array>
#include <osg/Geometry>
#include <osg/PolygonMode>
#include <osg/PrimitiveSet>
#include <osg/StateSet>
#include <osg/Switch>
#include <osg/TemplatePrimitiveIndexFunctor>
#include <osg/Transform>
#include <osgUtil/CullVisitor>
#include <osgUtil/StateGraph>

#include <components/debug/debugdraw.hpp>
#include <components/debug/debuglog.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/vulkan/commands.hpp>

namespace MWRender::Clockwork
{
    namespace
    {
        constexpr std::array<VkPrimitiveTopology, sDebugTopologies> sTopologies = {
            VK_PRIMITIVE_TOPOLOGY_POINT_LIST,
            VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
            VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
        };

        constexpr std::size_t sTriangles = 2;

        /// Splits strips, loops, fans and quads into lists.
        struct Split
        {
            std::array<std::vector<unsigned int>, sDebugTopologies> mIndices;
            unsigned int mBound = 0;

            void operator()(unsigned int a)
            {
                if (a < mBound)
                    mIndices[0].push_back(a);
            }

            void operator()(unsigned int a, unsigned int b)
            {
                if (a < mBound && b < mBound)
                    mIndices[1].insert(mIndices[1].end(), { a, b });
            }

            void operator()(unsigned int a, unsigned int b, unsigned int c)
            {
                if (a < mBound && b < mBound && c < mBound)
                    mIndices[2].insert(mIndices[2].end(), { a, b, c });
            }

            void operator()(unsigned int a, unsigned int b, unsigned int c, unsigned int d)
            {
                operator()(a, b, c);
                operator()(a, c, d);
            }
        };

        /// The colour GL feeds one vertex.
        osg::Vec4f vertexColour(const osg::Array* colours, unsigned int index)
        {
            const osg::Vec4f white(1.f, 1.f, 1.f, 1.f);
            if (colours == nullptr)
                return white;
            const unsigned int element = colours->getBinding() == osg::Array::BIND_PER_VERTEX ? index : 0;
            if (element >= colours->getNumElements() || colours->getType() != osg::Array::Vec4ArrayType)
                return white;
            return static_cast<const osg::Vec4Array&>(*colours)[element];
        }

        /// Rounds without a libm call per channel.
        void packColour(const osg::Vec4f& colour, std::uint8_t (&target)[4])
        {
            for (int channel = 0; channel < 4; ++channel)
                target[channel] = static_cast<std::uint8_t>(std::clamp(colour[channel], 0.f, 1.f) * 255.f + 0.5f);
        }

        /// A shape vertex's normal, stored as signed bytes.
        void packNormal(const osg::Array* normals, unsigned int index, std::uint8_t (&target)[4])
        {
            osg::Vec3f normal(1.f, 1.f, 1.f);
            if (normals != nullptr && normals->getType() == osg::Array::Vec3ArrayType)
            {
                const unsigned int element = normals->getBinding() == osg::Array::BIND_PER_VERTEX ? index : 0;
                if (element < normals->getNumElements())
                    normal = static_cast<const osg::Vec3Array&>(*normals)[element];
            }
            for (int axis = 0; axis < 3; ++axis)
                target[axis] = static_cast<std::uint8_t>(
                    static_cast<std::int8_t>(std::lround(std::clamp(normal[axis], -1.f, 1.f) * 127.f)));
            target[3] = 127;
        }

        /// Topology and vertex range of a single list array.
        struct ListArray
        {
            std::size_t mTopology = 0;
            unsigned int mFirst = 0;
            unsigned int mCount = 0;
        };

        /// A single list array's range, trimmed as Split trims it.
        std::optional<ListArray> listArray(const osg::Geometry& geometry, unsigned int bound)
        {
            if (geometry.getNumPrimitiveSets() != 1)
                return std::nullopt;
            const osg::PrimitiveSet& set = *geometry.getPrimitiveSet(0);
            if (set.getType() != osg::PrimitiveSet::DrawArraysPrimitiveType)
                return std::nullopt;
            const auto& arrays = static_cast<const osg::DrawArrays&>(set);
            ListArray list;
            unsigned int size = 1;
            switch (arrays.getMode())
            {
                case GL_POINTS:
                    break;
                case GL_LINES:
                    list.mTopology = 1;
                    size = 2;
                    break;
                case GL_TRIANGLES:
                    list.mTopology = sTriangles;
                    size = 3;
                    break;
                default:
                    return std::nullopt;
            }
            if (arrays.getFirst() < 0 || arrays.getCount() < 0)
                return std::nullopt;
            list.mFirst = static_cast<unsigned int>(arrays.getFirst());
            // Split skips primitives that index outside the vertex array.
            const unsigned int inside = list.mFirst < bound ? (bound - list.mFirst) / size : 0;
            list.mCount = std::min(static_cast<unsigned int>(arrays.getCount()) / size, inside) * size;
            return list;
        }

        /// Copies a list array, packing colours only when they change.
        bool appendArray(const osg::Vec3Array& vertices, const ListArray& list, const osg::Array* colours,
            std::vector<DebugVertex>& out, DebugRanges& ranges)
        {
            if (list.mCount == 0)
                return false;
            const auto base = static_cast<std::uint32_t>(out.size());
            ranges.fill({ base, 0 });
            ranges[list.mTopology] = { base, list.mCount };
            out.resize(base + list.mCount);
            DebugVertex* target = out.data() + base;
            const osg::Vec3f* const positions = vertices.asVector().data();
            const bool perVertex = colours != nullptr && colours->getBinding() == osg::Array::BIND_PER_VERTEX
                && colours->getType() == osg::Array::Vec4ArrayType;
            const osg::Vec4f* const table
                = perVertex ? static_cast<const osg::Vec4Array&>(*colours).asVector().data() : nullptr;
            const unsigned int tableSize = perVertex ? colours->getNumElements() : 0;
            const osg::Vec4f white(1.f, 1.f, 1.f, 1.f);
            osg::Vec4f last = vertexColour(colours, 0);
            std::uint8_t packed[4];
            packColour(last, packed);
            const unsigned int end = list.mFirst + list.mCount;
            for (unsigned int index = list.mFirst; index < end; ++index, ++target)
            {
                std::memcpy(target->mPosition, positions[index].ptr(), sizeof(target->mPosition));
                if (perVertex)
                {
                    const osg::Vec4f& colour = index < tableSize ? table[index] : white;
                    if (colour != last)
                    {
                        last = colour;
                        packColour(last, packed);
                    }
                }
                std::memcpy(target->mColour, packed, sizeof(packed));
            }
            return true;
        }

        /// Appends point, line and triangle lists; false when empty.
        bool appendLists(
            const osg::Geometry& geometry, bool normals, std::vector<DebugVertex>& out, DebugRanges& ranges)
        {
            const auto* vertices = dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
            if (vertices == nullptr || vertices->empty())
                return false;
            const osg::Array* const colours = normals ? geometry.getNormalArray() : geometry.getColorArray();
            const std::optional<ListArray> list
                = normals ? std::nullopt : listArray(geometry, vertices->getNumElements());
            if (list)
                return appendArray(*vertices, *list, colours, out, ranges);
            osg::TemplatePrimitiveIndexFunctor<Split> split;
            split.mBound = vertices->getNumElements();
            geometry.accept(split);

            std::size_t total = 0;
            for (const std::vector<unsigned int>& indices : split.mIndices)
                total += indices.size();
            if (total == 0)
                return false;
            out.reserve(out.size() + total);
            for (std::size_t topology = 0; topology < sDebugTopologies; ++topology)
            {
                const auto first = static_cast<std::uint32_t>(out.size());
                for (const unsigned int index : split.mIndices[topology])
                {
                    DebugVertex& vertex = out.emplace_back();
                    const osg::Vec3f& position = (*vertices)[index];
                    std::copy(position.ptr(), position.ptr() + 3, vertex.mPosition);
                    if (normals)
                    {
                        packNormal(colours, index, vertex.mColour);
                        continue;
                    }
                    packColour(vertexColour(colours, index), vertex.mColour);
                }
                ranges[topology] = { first, static_cast<std::uint32_t>(out.size()) - first };
            }
            return true;
        }

        /// The HUD's unit square; image rows run top down.
        constexpr std::array<DebugVertex, 6> sHudQuad{ {
            { { 0.f, 0.f, 0.f }, { 0, 255, 0, 255 } },
            { { 1.f, 0.f, 0.f }, { 255, 255, 0, 255 } },
            { { 1.f, 1.f, 0.f }, { 255, 0, 0, 255 } },
            { { 0.f, 0.f, 0.f }, { 0, 255, 0, 255 } },
            { { 1.f, 1.f, 0.f }, { 255, 0, 0, 255 } },
            { { 0.f, 1.f, 0.f }, { 0, 0, 0, 255 } },
        } };

        /// The classic HUD's frustum strip and ribs, as pairs.
        constexpr std::array<std::uint8_t, 24> sFrustumLines
            = { 0, 1, 1, 2, 2, 3, 3, 0, 0, 4, 4, 5, 5, 6, 6, 7, 7, 4, 1, 5, 2, 6, 3, 7 };

        /// What shadowhud.vert and .frag read.
        struct HudParams
        {
            float mTransform[16];
            std::uint32_t mMap = 0;
        };
        static_assert(sizeof(HudParams) <= Vulkan::sPushBlockBytes);
        static_assert(sizeof(osg::Matrixf) <= Vulkan::sPushBlockBytes);

        /// Finds the drawer's read side.
        class ReadSide : public osg::NodeVisitor
        {
        public:
            void apply(osg::Drawable& drawable) override { mDraw = dynamic_cast<Debug::DebugCustomDraw*>(&drawable); }

            Debug::DebugCustomDraw* mDraw = nullptr;
        };

        constexpr std::array<osg::StateAttribute::GLMode, 5> sFoldModes
            = { GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_POLYGON_OFFSET_FILL, GL_STENCIL_TEST };

        constexpr std::array<osg::StateAttribute::Type, 8> sFoldAttributes
            = { osg::StateAttribute::BLENDFUNC, osg::StateAttribute::BLENDEQUATION, osg::StateAttribute::DEPTH,
                  osg::StateAttribute::POLYGONMODE, osg::StateAttribute::POLYGONOFFSET, osg::StateAttribute::CULLFACE,
                  osg::StateAttribute::COLORMASK, osg::StateAttribute::STENCIL };

        /// The fixed-function state a path asks for.
        PipelineKey resolve(
            const std::vector<const osg::StateSet*>& prefix, const std::vector<const osg::StateSet*>& local)
        {
            osg::ref_ptr<osg::StateSet> merged = new osg::StateSet;
            for (const osg::StateSet* state : prefix)
                merged->merge(*state);
            for (const osg::StateSet* state : local)
                merged->merge(*state);
            // The pass owns the program and the formats.
            const Shader::SpirvProgram program;
            PipelineKey key = pipelineKey(*merged, program, VK_FORMAT_UNDEFINED, VK_FORMAT_D32_SFLOAT);
            // The scene's depth stays for later passes.
            key.mDepthWrite = false;
            const auto* polygon
                = dynamic_cast<const osg::PolygonMode*>(merged->getAttribute(osg::StateAttribute::POLYGONMODE));
            key.mPolygonLine
                = polygon != nullptr && polygon->getMode(osg::PolygonMode::FRONT) == osg::PolygonMode::LINE;
            // GL culls nothing unless a state set asks.
            if (merged->getMode(GL_CULL_FACE) == osg::StateAttribute::INHERIT)
                key.mCullMode = VK_CULL_MODE_NONE;
            return key;
        }
    }

    DebugCollector::Fold DebugCollector::fold(const std::vector<const osg::StateSet*>& path)
    {
        Fold result;
        result.mModes.fill(osg::StateAttribute::INHERIT);
        for (const osg::StateSet* state : path)
        {
            for (std::size_t index = 0; index < sFoldModes.size(); ++index)
            {
                const unsigned int value = state->getMode(sFoldModes[index]);
                if (value != osg::StateAttribute::INHERIT
                    && (!(result.mModes[index] & osg::StateAttribute::OVERRIDE)
                        || (value & osg::StateAttribute::PROTECTED)))
                    result.mModes[index] = value;
            }
            for (std::size_t index = 0; index < sFoldAttributes.size(); ++index)
            {
                const osg::StateSet::RefAttributePair* pair = state->getAttributePair(sFoldAttributes[index]);
                if (pair != nullptr
                    && (!(result.mFlags[index] & osg::StateAttribute::OVERRIDE)
                        || (pair->second & osg::StateAttribute::PROTECTED)))
                {
                    result.mAttributes[index] = pair->first.get();
                    result.mFlags[index] = pair->second;
                }
            }
        }
        return result;
    }

    void DebugCollector::take(osg::Node& node, osgUtil::CullVisitor& cv)
    {
        mCull = &cv;
        mPrefixed = false;
        mLocal.clear();
        if (const osg::RefMatrix* projection = cv.getProjectionMatrix())
            mProjection = *projection;
        visit(node, *cv.getModelViewMatrix(), true, false);
        mCull = nullptr;
    }

    void DebugCollector::visit(osg::Node& node, const osg::Matrixd& modelView, bool shared, bool dynamic)
    {
        if (!mCull->validNodeMask(node) || (shared && mCull->isCulled(node)))
            return;
        dynamic = dynamic || node.getDataVariance() == osg::Object::DYNAMIC;
        const osg::StateSet* const state = node.getStateSet();
        if (state != nullptr)
            mLocal.push_back(state);
        if (osg::Geometry* const geometry = node.asGeometry())
            record(*geometry, modelView, dynamic);
        else if (osg::Transform* const transform = node.asTransform())
        {
            osg::Matrix local(modelView);
            transform->computeLocalToWorldMatrix(local, mCull);
            for (unsigned int child = 0; child < transform->getNumChildren(); ++child)
                visit(*transform->getChild(child), local, false, dynamic);
        }
        else if (osg::Switch* const choice = node.asSwitch())
        {
            for (unsigned int child = 0; child < choice->getNumChildren(); ++child)
                if (choice->getValue(child))
                    visit(*choice->getChild(child), modelView, shared, dynamic);
        }
        else if (osg::Group* const group = node.asGroup())
        {
            for (unsigned int child = 0; child < group->getNumChildren(); ++child)
                visit(*group->getChild(child), modelView, shared, dynamic);
        }
        else if (auto* const drawer = dynamic_cast<Debug::DebugDrawer*>(&node))
            recordDrawer(*drawer, modelView);
        if (state != nullptr)
            mLocal.pop_back();
    }

    void DebugCollector::takePrefix()
    {
        if (mPrefixed)
            return;
        mPrefixed = true;
        mScratch.clear();
        for (osgUtil::StateGraph* graph = mCull->getCurrentStateGraph(); graph != nullptr; graph = graph->_parent)
            if (graph->getStateSet() != nullptr)
                mScratch.push_back(graph->getStateSet());
        std::reverse(mScratch.begin(), mScratch.end());
        if (mPrefixKnown && mScratch == mPrefix)
            return;
        mPrefix.swap(mScratch);
        mPrefixFold = fold(mPrefix);
        mPrefixKnown = true;
    }

    DebugCollector::Cached& DebugCollector::resolved(osg::Geometry& geometry)
    {
        Cached& cached = mMeshes[&geometry];
        osg::ref_ptr<osg::Geometry> alive;
        if (!cached.mGeometry.lock(alive) || alive != &geometry)
        {
            cached = Cached();
            cached.mGeometry = &geometry;
        }
        // State sets edited in place keep their key.
        takePrefix();
        if (cached.mLocal != mLocal || !(cached.mPrefix == mPrefixFold))
        {
            cached.mLocal = mLocal;
            cached.mPrefix = mPrefixFold;
            cached.mKey = resolve(mPrefix, mLocal);
        }
        return cached;
    }

    const std::shared_ptr<DebugMesh>& DebugCollector::mesh(Cached& cached, const osg::Geometry& geometry, bool normals)
    {
        const osg::Array* const vertices = geometry.getVertexArray();
        const osg::Array* const colours = normals ? geometry.getNormalArray() : geometry.getColorArray();
        const unsigned int vertexCount = vertices != nullptr ? vertices->getModifiedCount() : 0;
        const unsigned int colourCount = colours != nullptr ? colours->getModifiedCount() : 0;
        if (cached.mMesh != nullptr && cached.mVertices == vertices && cached.mVertexCount == vertexCount
            && cached.mColours == colours && cached.mColourCount == colourCount)
            return cached.mMesh;
        cached.mVertices = vertices;
        cached.mVertexCount = vertexCount;
        cached.mColours = colours;
        cached.mColourCount = colourCount;
        auto converted = std::make_shared<DebugMesh>();
        if (appendLists(geometry, normals, converted->mVertices, converted->mRanges))
        {
            converted->mId = ++mNextId;
            cached.mMesh = std::move(converted);
        }
        else
            cached.mMesh = nullptr;
        return cached.mMesh;
    }

    void DebugCollector::record(osg::Geometry& geometry, const osg::Matrixd& modelView, bool dynamic)
    {
        Cached& cached = resolved(geometry);
        if (!dynamic)
        {
            const std::shared_ptr<DebugMesh>& converted = mesh(cached, geometry, false);
            if (converted != nullptr)
                emit(cached.mKey, converted, converted->mRanges, modelView, 0, 1, false);
            return;
        }
        DebugRanges ranges{};
        if (appendLists(geometry, false, mFrame.mVertices, ranges))
            emit(cached.mKey, nullptr, ranges, modelView, 0, 1, false);
    }

    void DebugCollector::recordDrawer(Debug::DebugDrawer& drawer, const osg::Matrixd& modelView)
    {
        ReadSide side;
        side.setTraversalNumber(mCull->getTraversalNumber());
        drawer.traverse(side);
        Debug::DebugCustomDraw* const custom = side.mDraw;
        if (custom == nullptr)
            return;

        // The classic draw lights lines as a normal of ones.
        osg::Geometry& lines = *custom->mLinesToDraw;
        DebugRanges ranges{};
        if (appendLists(lines, true, mFrame.mVertices, ranges))
        {
            const auto first = static_cast<std::uint32_t>(mFrame.mInstances.size());
            mFrame.mInstances.push_back({ { 0.f, 0.f, 0.f, 1.f }, { 1.f, 1.f, 1.f, 0.f }, { 1.f, 1.f, 1.f, 1.f } });
            emit(resolved(lines).mKey, nullptr, ranges, modelView, first, 1, true);
        }

        const std::array<osg::Geometry*, 4> shapes{ custom->mCubeGeometry.get(), custom->mCylinderGeometry.get(),
            custom->mSphereGeometry.get(), custom->mWireCubeGeometry.get() };
        for (std::size_t shape = 0; shape < shapes.size(); ++shape)
        {
            const auto first = static_cast<std::uint32_t>(mFrame.mInstances.size());
            for (const Debug::DrawCall& call : custom->mShapesToDraw)
                if (static_cast<std::size_t>(call.mDrawShape) == shape)
                    mFrame.mInstances.push_back({ { call.mPosition.x(), call.mPosition.y(), call.mPosition.z(), 0.f },
                        { call.mDims.x(), call.mDims.y(), call.mDims.z(), 0.f },
                        { call.mColor.x(), call.mColor.y(), call.mColor.z(), 1.f } });
            const auto count = static_cast<std::uint32_t>(mFrame.mInstances.size()) - first;
            if (count == 0)
                continue;
            Cached& cached = resolved(*shapes[shape]);
            const std::shared_ptr<DebugMesh>& converted = mesh(cached, *shapes[shape], true);
            if (converted != nullptr)
                emit(cached.mKey, converted, converted->mRanges, modelView, first, count, true);
        }

        // The classic draw empties its read side.
        custom->mShapesToDraw.clear();
        static_cast<osg::Vec3Array*>(lines.getVertexArray())->clear();
        static_cast<osg::Vec3Array*>(lines.getNormalArray())->clear();
        static_cast<osg::DrawArrays*>(lines.getPrimitiveSet(0))->setCount(0);
    }

    void DebugCollector::emit(const PipelineKey& key, const std::shared_ptr<DebugMesh>& mesh, const DebugRanges& ranges,
        const osg::Matrixd& modelView, std::uint32_t firstInstance, std::uint32_t instances, bool shape)
    {
        const osg::Matrixf transform(modelView * mProjection * depthCorrection(true));
        for (std::size_t topology = 0; topology < sDebugTopologies; ++topology)
        {
            const auto [first, count] = ranges[topology];
            if (count == 0)
                continue;
            DebugDraw& draw = mFrame.mDraws.emplace_back();
            draw.mMesh = mesh;
            draw.mKey = key;
            draw.mKey.mTopology = sTopologies[topology];
            draw.mKey.mPolygonLine = key.mPolygonLine && topology == sTriangles;
            draw.mKey.mDebugVertex = !shape;
            draw.mKey.mDebugShape = shape;
            draw.mTransform = transform;
            draw.mFirst = first;
            draw.mCount = count;
            draw.mFirstInstance = firstInstance;
            draw.mInstances = instances;
        }
    }

    void DebugCollector::finish(DebugFrame& frame)
    {
        // Classic draws the opaque bin first.
        std::stable_partition(
            mFrame.mDraws.begin(), mFrame.mDraws.end(), [](const DebugDraw& draw) { return !draw.mKey.mBlend; });
        frame.mDraws = std::move(mFrame.mDraws);
        frame.mVertices = std::move(mFrame.mVertices);
        frame.mInstances = std::move(mFrame.mInstances);
        mFrame = DebugFrame();
        mPrefixKnown = false;
        if (mMeshes.empty())
            return;
        std::erase_if(mMeshes, [](const auto& entry) { return !entry.second.mGeometry.valid(); });
    }

    DebugPass::DebugPass(const SceneDevice& device)
        : mDevice(device)
    {
    }

    DebugPass::~DebugPass()
    {
        const VmaAllocator allocator = mDevice.mDevice->allocator();
        for (auto& [id, mesh] : mMeshes)
            Vulkan::destroyBuffer(allocator, mesh);
        for (Pooled& pooled : mPool)
            Vulkan::destroyBuffer(allocator, pooled);
        for (const auto& [key, held] : mPipelines)
            if (held != VK_NULL_HANDLE)
                vkDestroyPipeline(mDevice.mDevice->handle(), held, nullptr);
        for (const auto& [key, held] : mHudPipelines)
            if (held != VK_NULL_HANDLE)
                vkDestroyPipeline(mDevice.mDevice->handle(), held, nullptr);
        if (mHudSampler != VK_NULL_HANDLE)
            vkDestroySampler(mDevice.mDevice->handle(), mHudSampler, nullptr);
    }

    void DebugPass::prepare(const DebugFrame& frame)
    {
        mStreamed.reset();
        if (mMeshes.empty() && frame.mDraws.empty() && !frame.mHud)
            return;
        const std::uint64_t value = mDevice.mRing->submitted() + 1;
        const VmaAllocator allocator = mDevice.mDevice->allocator();
        for (auto entry = mMeshes.begin(); entry != mMeshes.end();)
        {
            if (!entry->second.mSource.expired())
            {
                ++entry;
                continue;
            }
            // Frames in flight may still draw from it.
            Vulkan::retireBuffer(*mDevice.mRing, allocator, entry->second, value);
            entry = mMeshes.erase(entry);
        }
        for (const DebugDraw& draw : frame.mDraws)
            if (draw.mMesh != nullptr && !mMeshes.contains(draw.mMesh->mId))
                upload(draw.mMesh);
        stream(frame);
    }

    void DebugPass::upload(const std::shared_ptr<DebugMesh>& mesh)
    {
        if (mesh->mVertices.empty())
            return;
        const Vulkan::BufferOptions options{ .mBytes = mesh->mVertices.size() * sizeof(DebugVertex),
            .mUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
            .mHost = Vulkan::HostAccess::Write,
            .mMemory = VMA_MEMORY_USAGE_AUTO,
            .mRequired = 0 };
        Mesh uploaded;
        uploaded.mSource = mesh;
        const VmaAllocator allocator = mDevice.mDevice->allocator();
        if (Vulkan::createBuffer(*mDevice.mDevice, options, "debug vertices", uploaded) != VK_SUCCESS
            || uploaded.mMapped == nullptr)
        {
            Vulkan::destroyBuffer(allocator, uploaded);
            Log(Debug::Error) << "No buffer for debug geometry";
            return;
        }
        std::memcpy(uploaded.mMapped, mesh->mVertices.data(), options.mBytes);
        vmaFlushAllocation(allocator, uploaded.mMemory, 0, VK_WHOLE_SIZE);
        mMeshes.emplace(mesh->mId, uploaded);
        // Later frames draw from the device copy.
        mesh->mVertices = {};
    }

    void DebugPass::stream(const DebugFrame& frame)
    {
        if (frame.mVertices.empty() && frame.mInstances.empty() && !frame.mHud)
            return;
        // The HUD's quad and frustum follow the frame's lists.
        mHudFirst = static_cast<std::uint32_t>(frame.mVertices.size());
        const std::size_t hudVertices = frame.mHud ? sHudQuad.size() + sFrustumLines.size() : 0;
        const VkDeviceSize vertexBytes = (frame.mVertices.size() + hudVertices) * sizeof(DebugVertex);
        const VkDeviceSize instanceOffset = (vertexBytes + 15) / 16 * 16;
        const VkDeviceSize bytes = instanceOffset + frame.mInstances.size() * sizeof(DebugInstance);
        const std::uint64_t reached = mDevice.mRing->completed();
        const VmaAllocator allocator = mDevice.mDevice->allocator();
        std::size_t index = mPool.size();
        for (std::size_t slot = 0; slot < mPool.size(); ++slot)
            if (mPool[slot].mValue <= reached)
            {
                index = slot;
                if (mPool[slot].mBytes >= bytes)
                    break;
            }
        if (index == mPool.size())
            mPool.emplace_back();
        Pooled& pooled = mPool[index];
        if (pooled.mBytes < bytes)
        {
            Vulkan::destroyBuffer(allocator, pooled);
            pooled = Pooled();
            const Vulkan::BufferOptions options{ .mBytes = bytes * 2,
                .mUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                .mHost = Vulkan::HostAccess::Write,
                .mRequired = 0 };
            if (Vulkan::createBuffer(*mDevice.mDevice, options, "debug lists", pooled) != VK_SUCCESS
                || pooled.mMapped == nullptr)
            {
                Vulkan::destroyBuffer(allocator, pooled);
                pooled = Pooled();
                Log(Debug::Error) << "No buffer for debug lists";
                return;
            }
        }
        std::byte* const mapped = static_cast<std::byte*>(pooled.mMapped);
        // Either list may be empty, so no memcpy from null.
        std::copy(frame.mVertices.begin(), frame.mVertices.end(), reinterpret_cast<DebugVertex*>(mapped));
        if (frame.mHud)
        {
            auto* const hud = reinterpret_cast<DebugVertex*>(mapped) + mHudFirst;
            std::copy(sHudQuad.begin(), sHudQuad.end(), hud);
            for (std::size_t end = 0; end < sFrustumLines.size(); ++end)
            {
                const osg::Vec3f& corner = frame.mFrustum[sFrustumLines[end]];
                hud[sHudQuad.size() + end] = { { corner.x(), corner.y(), corner.z() }, { 0, 0, 0, 255 } };
            }
        }
        std::copy(frame.mInstances.begin(), frame.mInstances.end(),
            reinterpret_cast<DebugInstance*>(mapped + instanceOffset));
        vmaFlushAllocation(allocator, pooled.mMemory, 0, VK_WHOLE_SIZE);
        pooled.mValue = mDevice.mRing->submitted() + 1;
        mStreamed = index;
        mInstanceOffset = instanceOffset;
    }

    bool DebugPass::draw(const DebugFrame& frame, Shader::ShaderManager& shaders, const DebugTarget& target,
        std::span<const DebugHudMap> hud)
    {
        if ((frame.mDraws.empty() && hud.empty()) || !buildPrograms(shaders))
            return false;
        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkPipelineLayout layout = mDevice.mLayouts->pipeline();

        const VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(target.mColour, VK_ATTACHMENT_LOAD_OP_LOAD);
        const VkRenderingAttachmentInfo depth = Vulkan::depthAttachment(target.mDepth, VK_ATTACHMENT_LOAD_OP_LOAD);
        const VkRenderingInfo rendering = Vulkan::renderingInfo(
            target.mSize, &colour, 1, &depth, target.mDepthFormat == VK_FORMAT_D32_SFLOAT_S8_UINT);

        mDevice.mRing->beginTimestamp("gpu.debug");
        mDevice.mDevice->commands().beginRendering(commands, &rendering);
        // The main pass's viewport: NDC y up.
        Vulkan::setFlippedViewport(commands, target.mSize);

        const VkBuffer lists = mStreamed.has_value() ? mPool[*mStreamed].mBuffer : VK_NULL_HANDLE;
        if (lists != VK_NULL_HANDLE && !frame.mInstances.empty())
            vkCmdBindVertexBuffers(commands, 1, 1, &lists, &mInstanceOffset);
        // Neighbouring draws share a mesh and a state.
        PipelineKey key;
        VkPipeline bound = VK_NULL_HANDLE;
        VkBuffer vertices = VK_NULL_HANDLE;
        std::uint64_t meshId = 0;
        VkBuffer meshBuffer = VK_NULL_HANDLE;
        for (const DebugDraw& item : frame.mDraws)
        {
            VkBuffer source = lists;
            if (item.mMesh != nullptr && item.mMesh->mId != meshId)
            {
                const auto mesh = mMeshes.find(item.mMesh->mId);
                if (mesh == mMeshes.end())
                    continue;
                meshId = item.mMesh->mId;
                meshBuffer = mesh->second.mBuffer;
            }
            if (item.mMesh != nullptr)
                source = meshBuffer;
            if (source == VK_NULL_HANDLE)
                continue;
            if (source != vertices)
            {
                vertices = source;
                constexpr VkDeviceSize offset = 0;
                vkCmdBindVertexBuffers(commands, 0, 1, &vertices, &offset);
            }
            if (item.mKey.mPolygonLine && !mDevice.mDevice->caps().mFillModeNonSolid)
            {
                if (!mLineWarned)
                    Log(Debug::Warning) << "This device draws no line polygons";
                mLineWarned = true;
                continue;
            }
            if (bound == VK_NULL_HANDLE || !(item.mKey == key))
            {
                key = item.mKey;
                PipelineKey full = key;
                full.mColourFormat = target.mColourFormat;
                full.mDepthFormat = target.mDepthFormat;
                bound = pipeline(full);
                if (bound == VK_NULL_HANDLE)
                    continue;
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, bound);
            }
            vkCmdPushConstants(commands, layout,
                VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                sizeof(osg::Matrixf), item.mTransform.ptr());
            vkCmdDraw(commands, item.mCount, item.mInstances, item.mFirst, item.mFirstInstance);
        }
        drawHud(frame, hud, target);
        mDevice.mDevice->commands().endRendering(commands);
        mDevice.mRing->endTimestamp();
        return true;
    }

    void DebugPass::drawHud(const DebugFrame& frame, std::span<const DebugHudMap> hud, const DebugTarget& target)
    {
        if (hud.empty() || !mStreamed.has_value())
            return;
        const VkDevice device = mDevice.mDevice->handle();
        if (mHudSampler == VK_NULL_HANDLE)
        {
            // The classic HUD reads depth, not a comparison.
            VkSamplerCreateInfo samplerInfo{};
            samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
            samplerInfo.magFilter = VK_FILTER_NEAREST;
            samplerInfo.minFilter = VK_FILTER_NEAREST;
            samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            Vulkan::check(vkCreateSampler(device, &samplerInfo, nullptr, &mHudSampler), "vkCreateSampler");
            mDevice.mDevice->setName(Vulkan::objectHandle(mHudSampler), VK_OBJECT_TYPE_SAMPLER, "shadow hud sampler");
        }
        const VkPipeline quad
            = hudPipeline(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, target.mColourFormat, target.mDepthFormat);
        const VkPipeline lines
            = hudPipeline(VK_PRIMITIVE_TOPOLOGY_LINE_LIST, target.mColourFormat, target.mDepthFormat);
        if (quad == VK_NULL_HANDLE || lines == VK_NULL_HANDLE)
            return;

        const VkCommandBuffer commands = mDevice.mRing->commands();
        const VkBuffer vertices = mPool[*mStreamed].mBuffer;
        constexpr VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(commands, 0, 1, &vertices, &offset);
        const float width = static_cast<float>(target.mSize.width);
        const float height = static_cast<float>(target.mSize.height);
        for (const DebugHudMap& map : hud)
        {
            const std::int32_t x = std::max(map.mRect.offset.x, 0);
            const std::int32_t y = std::max(map.mRect.offset.y, 0);
            const auto right = std::min(map.mRect.offset.x + static_cast<std::int32_t>(map.mRect.extent.width),
                static_cast<std::int32_t>(target.mSize.width));
            const auto bottom = std::min(map.mRect.offset.y + static_cast<std::int32_t>(map.mRect.extent.height),
                static_cast<std::int32_t>(target.mSize.height));
            if (right <= x || bottom <= y)
                continue;
            const VkRect2D scissor{ { x, y },
                { static_cast<std::uint32_t>(right - x), static_cast<std::uint32_t>(bottom - y) } };
            vkCmdSetScissor(commands, 0, 1, &scissor);
            bindMap(map.mView);

            // The rectangle in normalised coordinates, y up.
            const float left = 2.f * static_cast<float>(map.mRect.offset.x) / width - 1.f;
            const float wide = 2.f * static_cast<float>(map.mRect.extent.width) / width;
            const float low = 1.f - 2.f * static_cast<float>(map.mRect.offset.y + map.mRect.extent.height) / height;
            const float tall = 2.f * static_cast<float>(map.mRect.extent.height) / height;
            HudParams params;
            const osg::Matrixf place = osg::Matrixf::scale(wide, tall, 1.f) * osg::Matrixf::translate(left, low, 0.f);
            std::copy(place.ptr(), place.ptr() + 16, params.mTransform);
            params.mMap = 1;
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, quad);
            vkCmdPushConstants(commands, mDevice.mLayouts->pipeline(),
                VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                sizeof(params), &params);
            vkCmdDraw(commands, static_cast<std::uint32_t>(sHudQuad.size()), 1, mHudFirst, 0);

            if (!map.mViewProjection.has_value() || !frame.mHasFrustum)
                continue;
            // The map's clip square lands on the rectangle.
            const osg::Matrixf fit = *map.mViewProjection * osg::Matrixf::scale(wide / 2.f, tall / 2.f, 1.f)
                * osg::Matrixf::translate(left + wide / 2.f, low + tall / 2.f, 0.f);
            std::copy(fit.ptr(), fit.ptr() + 16, params.mTransform);
            params.mMap = 0;
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, lines);
            vkCmdPushConstants(commands, mDevice.mLayouts->pipeline(),
                VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                sizeof(params), &params);
            vkCmdDraw(commands, static_cast<std::uint32_t>(sFrustumLines.size()), 1,
                mHudFirst + static_cast<std::uint32_t>(sHudQuad.size()), 0);
        }
    }

    void DebugPass::bindMap(VkImageView view)
    {
        VkDescriptorImageInfo image{};
        image.sampler = mHudSampler;
        image.imageView = view;
        image.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet write = Vulkan::imageWrite(VK_NULL_HANDLE, Vulkan::Bindings::sPassLastShader, &image);
        mDevice.mLayouts->bindPass(
            *mDevice.mRing, mDevice.mRing->commands(), VK_PIPELINE_BIND_POINT_GRAPHICS, { &write, 1 });
    }

    bool DebugPass::preparePipelines(
        Shader::ShaderManager& shaders, VkFormat colour, VkFormat depth, std::span<const DebugDraw> draws)
    {
        if (!buildPrograms(shaders))
            return false;
        for (const DebugDraw& draw : draws)
        {
            PipelineKey key = draw.mKey;
            if (key.mPolygonLine && !mDevice.mDevice->caps().mFillModeNonSolid)
                continue;
            key.mColourFormat = colour;
            key.mDepthFormat = depth;
            if (pipeline(key) == VK_NULL_HANDLE)
                return false;
        }
        return hudPipeline(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, colour, depth) != VK_NULL_HANDLE
            && hudPipeline(VK_PRIMITIVE_TOPOLOGY_LINE_LIST, colour, depth) != VK_NULL_HANDLE;
    }

    VkPipeline DebugPass::hudPipeline(VkPrimitiveTopology topology, VkFormat colour, VkFormat depth)
    {
        PipelineKey key;
        key.mColourFormat = colour;
        key.mDepthFormat = depth;
        key.mCullMode = VK_CULL_MODE_NONE;
        key.mDepthTest = false;
        key.mDepthWrite = false;
        key.mDebugVertex = true;
        key.mTopology = topology;
        const auto found = mHudPipelines.find(key);
        if (found != mHudPipelines.end())
        {
            if (found->second == VK_NULL_HANDLE)
                CompileScope::require("debug HUD pipeline");
            return found->second;
        }
        CompileScope::require("debug HUD pipeline");
        const VkPipeline built
            = buildPipeline(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, key, *mPrograms[2]);
        if (built != VK_NULL_HANDLE)
            mDevice.mDevice->setName(Vulkan::objectHandle(built), VK_OBJECT_TYPE_PIPELINE, "shadow hud pipeline");
        mHudPipelines.emplace(key, built);
        return built;
    }

    bool DebugPass::buildPrograms(Shader::ShaderManager& shaders)
    {
        if (mProgramsTried)
        {
            const bool ready = mPrograms[0] != nullptr && mPrograms[1] != nullptr && mPrograms[2] != nullptr;
            if (!ready)
                CompileScope::require("debug programs");
            return ready;
        }
        CompileScope::require("debug programs");
        mProgramsTried = true;

        constexpr std::array<std::pair<const char*, const char*>, 3> sources{ {
            { "clockwork/debug.vert", "clockwork/debug.frag" },
            { "clockwork/debug.vert", "clockwork/debug.frag" },
            { "clockwork/shadowhud.vert", "clockwork/shadowhud.frag" },
        } };
        for (std::size_t index = 0; index < mPrograms.size(); ++index)
        {
            mPrograms[index] = shaders.compileFixedProgram(sources[index].first, sources[index].second, mDevice.mTarget,
                { { "debugShapes", index == 1 ? "1" : "0" } });
            if (mPrograms[index] == nullptr)
            {
                Log(Debug::Error) << "The debug pass has no shaders";
                return false;
            }
        }
        return true;
    }

    VkPipeline DebugPass::pipeline(const PipelineKey& key)
    {
        const auto found = mPipelines.find(key);
        if (found != mPipelines.end())
        {
            if (found->second == VK_NULL_HANDLE)
                CompileScope::require("debug pipeline");
            return found->second;
        }
        CompileScope::require("debug pipeline");
        const Shader::SpirvProgram& program = *mPrograms[key.mDebugShape ? 1 : 0];
        const VkPipeline built = buildPipeline(*mDevice.mDevice, *mDevice.mLayouts, *mDevice.mCache, key, program);
        if (built != VK_NULL_HANDLE)
            mDevice.mDevice->setName(Vulkan::objectHandle(built), VK_OBJECT_TYPE_PIPELINE, "debug pipeline");
        mPipelines.emplace(key, built);
        return built;
    }
}
