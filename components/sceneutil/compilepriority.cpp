#include "compilepriority.hpp"

#include <components/diagnostics/timing.hpp>
#include <components/misc/combinedperformance.hpp>

#include <osg/Drawable>
#include <osg/Program>
#include <osg/StateSet>
#include <osg/Texture>
#include <osg/Geometry>
#include <osg/GraphicsContext>
#include <osg/State>
#include <osg/BufferObject>
#include <osg/GLExtensions>

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <typeinfo>

namespace SceneUtil
{
    namespace
    {
        using Operation = osgUtil::IncrementalCompileOperation;

        // Visit the same slots in the same order as Geometry::getArrayList.
        // The geometry owns them throughout preparation, so there is no need
        // to build a temporary vector of ref_ptrs for every drawable.
        template <class Geometry, class Visitor>
        void visitGeometryArrays(Geometry& geometry, const Visitor& visit)
        {
            const auto add = [&](auto* array) {
                if (array)
                    visit(array);
            };
            add(geometry.getVertexArray());
            add(geometry.getNormalArray());
            add(geometry.getColorArray());
            add(geometry.getSecondaryColorArray());
            add(geometry.getFogCoordArray());
            for (const auto& array : geometry.getTexCoordArrayList())
                add(array.get());
            for (const auto& array : geometry.getVertexAttribArrayList())
                add(array.get());
        }

        class CompileShader final : public Operation::CompileOp
        {
            osg::ref_ptr<osg::Shader> mShader;
        public:
            explicit CompileShader(osg::Shader* shader) : mShader(shader) {}
            double estimatedTimeForCompile(Operation::CompileInfo&) const override { return 0; }
            bool compile(Operation::CompileInfo& info) override
            {
                Diagnostics::Scope timing("graphics", "preparation", "shader");
                const auto* extensions = info.getState()->get<osg::GLExtensions>();
                if (extensions && extensions->isGlslSupported)
                    mShader->compileShader(*info.getState());
                return true;
            }
        };

        class CompileBuffer final : public Operation::CompileOp
        {
            osg::ref_ptr<osg::BufferObject> mBuffer;
        public:
            explicit CompileBuffer(osg::BufferObject* buffer) : mBuffer(buffer) {}
            double estimatedTimeForCompile(Operation::CompileInfo&) const override { return 0; }
            bool compile(Operation::CompileInfo& info) override
            {
                Diagnostics::Scope timing("graphics", "preparation", "buffer");
                auto& state = *info.getState();
                auto* extensions = state.get<osg::GLExtensions>();
                const auto target = mBuffer->getTarget();
                if (!state.useVertexBufferObject(true) || !extensions || !extensions->glBindBuffer
                    || (target != GL_ARRAY_BUFFER_ARB && target != GL_ELEMENT_ARRAY_BUFFER_ARB))
                    return true;
                auto* buffer = mBuffer->getOrCreateGLBufferObject(state.getContextID());
                if (buffer && buffer->isDirty())
                {
                    // EBO binding belongs to the current VAO. Restore the actual
                    // binding so an intervening draw and OSG's state cache agree.
                    GLint previous = 0;
                    glGetIntegerv(target == GL_ARRAY_BUFFER_ARB ? GL_ARRAY_BUFFER_BINDING_ARB
                                                               : GL_ELEMENT_ARRAY_BUFFER_BINDING_ARB, &previous);
                    struct Restore
                    {
                        osg::GLExtensions* mExtensions;
                        GLenum mTarget;
                        GLuint mPrevious;
                        ~Restore() { mExtensions->glBindBuffer(mTarget, mPrevious); }
                    } restore{ extensions, target, static_cast<GLuint>(previous) };
                    buffer->compileBuffer();
                }
                return true;
            }
        };

#ifdef OSG_GL_DISPLAYLISTS_AVAILABLE
        // A visible draw can win the race with a queued precompile. OSG's regular
        // draw path reuses that display list, but compileGLObjects deletes it and
        // rebuilds it. Check at execution on the graphics thread, never at enqueue.
        bool alreadyDrawn(const osg::Geometry& geometry, const osg::State& state)
        {
            if (geometry.getDataVariance() == osg::Object::DYNAMIC
                || geometry.getDrawCallback() || geometry.getUpdateCallback() || geometry.getCullCallback()
                || !geometry.getUseDisplayList() || !geometry.getSupportsDisplayList()
                || geometry.getUseVertexBufferObjects() || geometry.getUseVertexArrayObject()
                || state.useVertexBufferObject(false) || state.useVertexArrayObject(false))
                return false;

            // OSG clears this slot on dirtyGLObjects or context release. Do not
            // cache an ID across frames or infer readiness from another context.
            const GLuint list = geometry.getDisplayList(state.getContextID());
            if (!list)
                return false;

            // An array can also be dirtied independently of the geometry. Be
            // conservative even if the edit happened before the first draw.
            const auto changed = [](const osg::BufferData* data) {
                return data && (data->getModifiedCount() != 0 || data->getDataVariance() == osg::Object::DYNAMIC);
            };
            if (changed(geometry.getVertexArray()) || changed(geometry.getNormalArray())
                || changed(geometry.getColorArray()) || changed(geometry.getSecondaryColorArray())
                || changed(geometry.getFogCoordArray()))
                return false;
            const auto modified = [&](const auto& data) { return changed(data.get()); };
            for (const auto* arrays : { &geometry.getTexCoordArrayList(), &geometry.getVertexAttribArrayList() })
                if (std::any_of(arrays->begin(), arrays->end(), modified))
                    return false;
            const auto& primitives = geometry.getPrimitiveSetList();
            return !std::any_of(primitives.begin(), primitives.end(), modified) && glIsList(list) == GL_TRUE;
        }
#endif

        class MeasuredCompile final : public Operation::CompileOp
        {
            osg::ref_ptr<Operation::CompileOp> mOperation;
            const char* mStage;
        public:
            MeasuredCompile(Operation::CompileOp* operation, const char* stage) : mOperation(operation), mStage(stage) {}
            double estimatedTimeForCompile(Operation::CompileInfo& info) const override
            { return mOperation->estimatedTimeForCompile(info); }
            bool compile(Operation::CompileInfo& info) override
            {
#ifdef OSG_GL_DISPLAYLISTS_AVAILABLE
                static const bool reuse = Misc::useGranularCompile() && Misc::enabledUnlessZero("OPENMW_FIRST_VIEW_REUSE");
                if (reuse && typeid(*mOperation) == typeid(Operation::CompileDrawableOp))
                {
                    const auto& draw = static_cast<const Operation::CompileDrawableOp&>(*mOperation);
                    const auto* geometry = draw._drawable->asGeometry();
                    if (geometry && typeid(*geometry) == typeid(osg::Geometry)
                        && info.getState()->getGraphicsContext() && alreadyDrawn(*geometry, *info.getState()))
                    {
                        Diagnostics::Scope reused("graphics", "preparation", "reuseDisplayList");
                        return true;
                    }
                }
#endif
                Diagnostics::Scope timing("graphics", "preparation", mStage);
                return mOperation->compile(info);
            }
        };
    }

    void ResourceCompileSet::splitCompileOperations()
    {
        for (auto& [context, list] : _compileMap)
        {
            // Insert prerequisites before the current std::list node. This
            // keeps the original node and skips the newly inserted operations.
            auto& ops = list._compileOps;
            if (mResources.empty() && !ops.empty())
                mResources.reserve(ops.size());
            std::unordered_set<osg::BufferObject*> buffers;
            std::unordered_set<osg::Shader*> shaders;
            for (auto it = ops.begin(); it != ops.end(); ++it)
            {
                auto* operation = it->get();
                const char* stage = "other";
                if (const auto* drawable = dynamic_cast<const Operation::CompileDrawableOp*>(operation))
                {
                    mResources.insert(drawable->_drawable.get());
                    stage = "drawable finalization";
                    auto* geometry = drawable->_drawable->asGeometry();
                    if (geometry && typeid(*geometry) == typeid(osg::Geometry)
                        && geometry->getUseVertexBufferObjects()
                        && geometry->getDataVariance() != osg::Object::DYNAMIC)
                    {
                        const auto add = [&](osg::BufferObject* buffer) {
                            if (buffer && buffers.insert(buffer).second)
                                ops.emplace(it, new CompileBuffer(buffer));
                        };
                        visitGeometryArrays(*geometry, [&](osg::Array* array) { add(array->getBufferObject()); });
                        for (const auto& primitive : geometry->getPrimitiveSetList())
                            if (primitive)
                                add(primitive->getBufferObject());
                    }
                }
                else if (const auto* program = dynamic_cast<const Operation::CompileProgramOp*>(operation))
                {
                    mResources.insert(program->_program.get());
                    stage = "program finalization";
                    const auto& value = *program->_program;
                    if (!value.getProgramBinary() && (typeid(value) == typeid(osg::Program)
                        || dynamic_cast<const SplitShaderCompilation*>(&value)))
                        for (unsigned i = 0; i < value.getNumShaders(); ++i)
                        {
                            auto* shader = program->_program->getShader(i);
                            if (shader && shaders.insert(shader).second)
                                ops.emplace(it, new CompileShader(shader));
                        }
                }
                else if (const auto* texture = dynamic_cast<const Operation::CompileTextureOp*>(operation))
                {
                    mResources.insert(texture->_texture.get());
                    stage = "texture";
                }
                // VAO setup, custom drawables, program reflection and texture
                // behavior remain owned by OSG, including on repeated requests.
                *it = new MeasuredCompile(operation, stage);
            }
        }
    }

    void ResourceCompileSet::captureResources()
    {
        using Operation = osgUtil::IncrementalCompileOperation;
        for (const auto& [context, list] : _compileMap)
            for (const auto& op : list._compileOps)
            {
                if (const auto* drawable = dynamic_cast<const Operation::CompileDrawableOp*>(op.get()))
                    mResources.insert(drawable->_drawable.get());
                else if (const auto* texture = dynamic_cast<const Operation::CompileTextureOp*>(op.get()))
                    mResources.insert(texture->_texture.get());
                else if (const auto* program = dynamic_cast<const Operation::CompileProgramOp*>(op.get()))
                    mResources.insert(program->_program.get());
            }
    }

    osg::ref_ptr<ResourceCompileSet> prepareCompileSet(osgUtil::IncrementalCompileOperation& operation,
        osg::Node* node, osgUtil::StateToCompile* state)
    {
        osg::ref_ptr<ResourceCompileSet> result = new ResourceCompileSet(node);
        result->_markerObject = operation.getMarkerObject();
        node->getBound();
        if (state)
            result->buildCompileMap(operation.getContextSet(), *state);
        else
            result->buildCompileMap(operation.getContextSet());
        if (Misc::useGranularCompile())
            result->splitCompileOperations();
        else
            result->captureResources();
        return result;
    }

    void enqueueCompile(osgUtil::IncrementalCompileOperation& operation, osg::Node* node)
    {
        operation.add(prepareCompileSet(operation, node), false);
    }

    CompileReadiness prepareCompileReadiness(
        osg::Node* node, osgUtil::IncrementalCompileOperation::ContextSet contexts)
    {
        if (!node || contexts.empty())
            throw std::invalid_argument("Compile readiness requires a node and graphics contexts");
        struct Complete final : osgUtil::IncrementalCompileOperation::CompileCompletedCallback
        {
            std::shared_ptr<std::atomic_bool> mReady;
            std::vector<osg::ref_ptr<osg::GraphicsContext>> mContexts;
            bool compileCompleted(osgUtil::IncrementalCompileOperation::CompileSet*) override
            {
                mReady->store(true, std::memory_order_release);
                return true;
            }
        };
        osg::ref_ptr<Complete> complete = new Complete;
        for (auto* context : contexts)
        {
            if (!context || !context->getState())
                throw std::invalid_argument("Compile readiness requires initialized graphics contexts");
            complete->mContexts.emplace_back(context);
        }
        CompileReadiness result;
        result.mReady = std::make_shared<std::atomic_bool>(false);
        complete->mReady = result.mReady;
        // A shared marker means queued, not completed. Enumerate all dependencies
        // without changing markers that another compile operation may be using.
        osgUtil::StateToCompile state(osgUtil::GLObjectsVisitor::COMPILE_DISPLAY_LISTS
            | osgUtil::GLObjectsVisitor::COMPILE_STATE_ATTRIBUTES, nullptr);
        state.setNodeMaskOverride(~0u);
        state._assignPBOToImages = false;
        node->accept(state);
        result.mSet = new ResourceCompileSet(node);
        result.mSet->buildCompileMap(contexts, state);
        if (Misc::useGranularCompile())
            result.mSet->splitCompileOperations();
        else
            result.mSet->captureResources();
        result.mSet->_compileCompletedCallback = complete;
        result.mEstimatedBytes = state._drawablesHandled.size() * 512 + state._statesetsHandled.size() * 512;
        std::unordered_set<const osg::BufferData*> counted;
        for (const auto* drawable : state._drawables)
            if (const auto* geometry = drawable->asGeometry())
                visitGeometryArrays(*geometry, [&](const osg::Array* array) {
                    if (counted.insert(array).second)
                        result.mEstimatedBytes += array->getTotalDataSize();
                });
        // Shared textures may already be applying on the graphics thread and
        // unref their images. Never inspect their mutable image slots here.
        // Use an admission estimate, not a claim of measured RAM/VRAM usage.
        result.mEstimatedBytes += state._textures.size() * 4ull * 1024 * 1024;
        return result;
    }

    bool CompileReadinessCache::contains(const osg::ref_ptr<osg::Node>& node)
    {
        const auto found = mEntries.find(node.get());
        if (found == mEntries.end())
            return false;
        osg::ref_ptr<osg::Node> observed;
        if (!found->second.mNode.lock(observed) || observed != node)
        {
            // A recycled address must not inherit the previous node's receipt.
            mEntries.erase(found);
            return false;
        }
        found->second.mLastUse = ++mUse;
        return true;
    }

    void CompileReadinessCache::remember(const osg::ref_ptr<osg::Node>& node)
    {
        if (!node || !mMaximumEntries)
            return;
        if (!mEntries.contains(node.get()) && mEntries.size() >= mMaximumEntries)
        {
            const auto oldest = std::min_element(mEntries.begin(), mEntries.end(),
                [](const auto& a, const auto& b) { return a.second.mLastUse < b.second.mLastUse; });
            // Evict only a weak receipt. Locking arbitrary old nodes here could
            // make their final heavy graph destruction run on the owner thread.
            mEntries.erase(oldest);
        }
        mEntries.insert_or_assign(node.get(), Entry{ osg::observer_ptr<osg::Node>(node), ++mUse });
    }

    CompilePriorityVisitor::CompilePriorityVisitor()
        : osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
    {
        setNodeMaskOverride(~0u);
    }

    void CompilePriorityVisitor::collect(const osg::StateSet* state)
    {
        if (!state || !mResources.insert(state).second)
            return;
        for (const auto& [key, value] : state->getAttributeList())
            mResources.insert(value.first.get());
        for (const auto& unit : state->getTextureAttributeList())
            for (const auto& [key, value] : unit)
                mResources.insert(value.first.get());
    }

    void CompilePriorityVisitor::apply(osg::Node& node)
    {
        if (!mResources.insert(&node).second)
            return;
        collect(node.getStateSet());
        traverse(node);
    }

    void CompilePriorityVisitor::apply(osg::Drawable& drawable)
    {
        apply(static_cast<osg::Node&>(drawable));
    }

    std::size_t CompilePriorityVisitor::promote(osgUtil::IncrementalCompileOperation& operation) const
    {
        osgUtil::IncrementalCompileOperation::CompileSets priority;
        const std::lock_guard lock(*operation.getToCompiledMutex());
        auto& pending = operation.getToCompile();
        for (auto it = pending.begin(); it != pending.end();)
        {
            const auto current = it++;
            bool needed = mResources.contains((*current)->_subgraphToCompile.get());
            if (!needed)
                if (const auto* set = dynamic_cast<const ResourceCompileSet*>(current->get()))
                {
                    // A small visible object may be waiting on a large queued
                    // cell. Bound probes under the queue lock by the smaller set.
                    const auto& resources = set->resources();
                    const bool scanQueued = resources.size() <= mResources.size();
                    const auto& scan = scanQueued ? resources : mResources;
                    const auto& lookup = scanQueued ? mResources : resources;
                    needed = std::any_of(scan.begin(), scan.end(),
                        [&](const auto* resource) { return lookup.contains(resource); });
                }
            if (needed)
                priority.splice(priority.end(), pending, current);
        }
        const auto count = priority.size();
        pending.splice(pending.begin(), priority);
        return count;
    }
}
