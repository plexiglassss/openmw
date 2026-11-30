#include "gpusceneinternal.hpp"

#include <cassert>

namespace MWRender
{
    namespace
    {
        std::uint32_t positionCount(const osg::Geometry& geometry)
        {
            const osg::Array* vertices = geometry.getVertexArray();
            return vertices != nullptr ? vertices->getNumElements() : 0;
        }
    }

    bool GpuScene::packMesh(const osg::Geometry& geometry, PendingMesh& pending, bool wide)
    {
        if (!packGeometry(geometry, pending.mVertices, pending.mIndices, nullptr, wide))
            return false;
        pending.mWide = SceneUtil::isWidePack(geometry, pending.mVertices.size());
        // Shared sets packed wide key a variant.
        pending.mVariant = wide && SceneUtil::sharesFirstUv(geometry);
        return true;
    }

    GpuScene::Id GpuScene::getMesh(const osg::Geometry& geometry, Id bucket)
    {
        bool reordered = false;
        bool wide = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            reordered = bucket != sInvalid && reordersLocked(bucket, GpuProducer::Paged);
            wide = bucket != sInvalid && mBuckets[bucket].mWide;
            const Id existing = findMeshLocked(geometry, reordered, wide);
            if (existing != sInvalid)
                return existing;
            // A full pool refuses before the packing.
            if (!meshFitsLocked(positionCount(geometry), false))
                return refuseMeshLocked();
        }
        // Packing runs outside the scene lock.
        PendingMesh pending;
        if (!packMesh(geometry, pending, wide))
            return sInvalid;
        if (reordered)
            SceneUtil::optimizeVertexReuse(pending.mVertices, pending.mIndices, pending.mWide);
        std::lock_guard<std::mutex> lock(mMutex);
        return adoptPackedMeshLocked(geometry, std::move(pending), reordered);
    }

    GpuScene::Id GpuScene::findMeshLocked(const osg::Geometry& geometry, bool reordered, bool wide)
    {
        auto& ids = reordered ? mReorderedIds : mMeshIds;
        const auto found = ids.find(&geometry);
        if (found != ids.end())
        {
            if (mMeshes[found->second].mGeometry.get() != &geometry)
                // A dead geometry left its key behind.
                ids.erase(found);
            else if (!wide || mMeshes[found->second].mWide)
            {
                mMeshes[found->second].mLast = mLifetimeFrame;
                return found->second;
            }
        }
        if (!wide)
            return sInvalid;
        const auto variant = mWideIds.find({ &geometry, reordered });
        if (variant == mWideIds.end())
            return sInvalid;
        if (mMeshes[variant->second].mGeometry.get() != &geometry)
        {
            mWideIds.erase(variant);
            return sInvalid;
        }
        mMeshes[variant->second].mLast = mLifetimeFrame;
        return variant->second;
    }

    GpuScene::Id GpuScene::chunkMeshLocked(const osg::Geometry& geometry, bool reordered, bool wide)
    {
        if (!reordered)
            return getMeshLocked(geometry, nullptr, wide);
        const Id existing = findMeshLocked(geometry, true, wide);
        if (existing != sInvalid)
            return existing;
        if (!meshFitsLocked(positionCount(geometry), false))
            return refuseMeshLocked();
        PendingMesh pending;
        if (!packMesh(geometry, pending, wide))
            return sInvalid;
        SceneUtil::optimizeVertexReuse(pending.mVertices, pending.mIndices, pending.mWide);
        return insertMeshLocked(geometry, std::move(pending), false, true);
    }

    GpuScene::Id GpuScene::getMeshLocked(const osg::Geometry& geometry, const osg::Geometry* source, bool wide)
    {
        const Id existing = findMeshLocked(geometry, false, wide);
        if (existing != sInvalid)
            return existing;

        const osg::Geometry& data = source != nullptr ? *source : geometry;
        if (!meshFitsLocked(positionCount(data), source != nullptr))
            return refuseMeshLocked();
        PendingMesh pending;
        if (!packMesh(data, pending, wide))
            return sInvalid;
        return insertMeshLocked(geometry, std::move(pending), source != nullptr);
    }

    std::uint32_t GpuScene::meshLimitLocked() const
    {
        // Update evicts toward the budget; inserts fail past twice that.
        // Budgets count vertices; UV records come free.
        std::size_t records = mMeshBudgetBytes != 0
            ? mMeshBudgetBytes * 2 / SceneUtil::sBudgetVertexBytes + mWideRecords.load(std::memory_order_relaxed)
            : sInvalid;
        // The arena's failed grow caps its records.
        if (const std::size_t cap = mMeshCapBytes.load(std::memory_order_relaxed); cap != 0)
            records = std::min(records, cap / sizeof(GpuVertex));
        return static_cast<std::uint32_t>(std::min<std::size_t>(records, sInvalid));
    }

    bool GpuScene::meshFitsLocked(std::uint32_t vertexCount, bool skinSource)
    {
        const std::uint32_t limit = meshLimitLocked();
        // A full pool evicts all eligible meshes once a frame.
        if (!mVertices.fits(vertexCount, limit) && mEvictSweepFrame != mLifetimeFrame)
        {
            mEvictSweepFrame = mLifetimeFrame;
            evictMeshesLocked(mLifetimeFrame, std::numeric_limits<std::size_t>::max());
        }
        return mVertices.fits(vertexCount, limit) && (!skinSource || mSkinVertices.fits(vertexCount, limit));
    }

    GpuScene::Id GpuScene::refuseMeshLocked()
    {
        ++mMeshRefusals;
        if (!mMeshBudgetWarned)
            Log(Debug::Warning) << "GPU mesh pool full; some meshes are not drawn.";
        mMeshBudgetWarned = true;
        return sInvalid;
    }

    GpuScene::Id GpuScene::insertMeshLocked(
        const osg::Geometry& geometry, PendingMesh&& pending, bool skinSource, bool reordered)
    {
        Id id = sInvalid;
        {
            const std::uint32_t vertexCount = static_cast<std::uint32_t>(pending.mVertices.size() / sizeof(GpuVertex));
            const std::uint32_t indexCount = static_cast<std::uint32_t>(pending.mIndices.size());
            if (!meshFitsLocked(vertexCount, skinSource))
                return refuseMeshLocked();
            const std::uint32_t limit = meshLimitLocked();
            pending.mVertexOffset = mVertices.allocate(vertexCount, limit);
            if (skinSource)
                pending.mSourceOffset = mSkinVertices.allocate(vertexCount, limit);
            pending.mIndexOffset = mIndices.allocate(indexCount);
            Mesh mesh{ &geometry, &geometry, pending.mIndexOffset, indexCount,
                static_cast<std::int32_t>(pending.mVertexOffset), vertexCount, 0, mLifetimeFrame };
            mesh.mSourceOffset = pending.mSourceOffset;
            mesh.mReordered = reordered;
            mesh.mWide = pending.mWide;
            mesh.mVariant = pending.mVariant;
            mWideRecords.fetch_add(pending.mWide ? vertexCount / 2 : 0, std::memory_order_relaxed);
            if (!mFreeMeshes.empty())
            {
                id = mFreeMeshes.back();
                mFreeMeshes.pop_back();
                mesh.mGeneration = mMeshes[id].mGeneration + 1;
                mMeshes[id] = std::move(mesh);
            }
            else
            {
                id = static_cast<Id>(mMeshes.size());
                mMeshes.push_back(std::move(mesh));
            }
            pending.mMesh = id;
            const bool variant = pending.mVariant;
            mPendingMeshes.push_back(std::move(pending));
            if (variant)
                mWideIds.emplace(std::make_pair(&geometry, reordered), id);
            else
                (reordered ? mReorderedIds : mMeshIds).emplace(&geometry, id);
        }
        return id;
    }

    GpuScene::Id GpuScene::adoptPackedMeshLocked(const osg::Geometry& geometry, PendingMesh&& pending, bool reordered)
    {
        // Another thread may have packed it meanwhile.
        const Id existing = findMeshLocked(geometry, reordered, pending.mWide);
        if (existing != sInvalid)
            return existing;
        return insertMeshLocked(geometry, std::move(pending), false, reordered);
    }

    void GpuScene::releaseMeshLocked(Id meshId)
    {
        Mesh& mesh = mMeshes[meshId];
        // A zero count is a stale release.
        if (mesh.mUsers == 0 || --mesh.mUsers > 0)
            return;
        dropMeshLocked(meshId);
    }

    void GpuScene::queueMeshRelease(Id mesh)
    {
        std::lock_guard<std::mutex> lock(mReleaseMutex);
        mPendingReleases.push_back(mesh);
    }

    void GpuScene::queueMaterialRelease(Surface surface)
    {
        std::lock_guard<std::mutex> lock(mReleaseMutex);
        mPendingMaterialReleases.push_back(surface);
    }

    void GpuScene::drainMeshReleasesLocked()
    {
        std::erase_if(mRetiredBatches, [&](const auto& batch) {
            // Queued views still own their batches.
            if (batch.use_count() != 1)
                return false;
            releaseMeshLocked(batch->mMesh);
            for (const ActorPart& part : batch->mParts)
            {
                if (part.mMesh != sInvalid)
                    releaseMeshLocked(part.mMesh);
                dropMaterialLocked(part.mMaterial);
            }
            // The template's last batch frees its topology.
            const std::shared_ptr<ActorTopology>& topology = batch->mTopology;
            if (topology != nullptr && topology.use_count() == 1 && topology->mFirst != sInvalid)
                mTopologyWords.free(
                    topology->mFirst, std::max<std::uint32_t>(static_cast<std::uint32_t>(topology->mWords.size()), 1));
            return true;
        });
        std::erase_if(mCaptureBatches, [&](const auto& batch) {
            if (batch.use_count() != 1)
                return false;
            for (const CaptureBatch::Entry& entry : batch->mEntries)
                releaseMeshLocked(entry.mMesh);
            for (const CaptureBatch::ChunkRef& reference : batch->mChunks)
                if (reference.mSlot < mChunks.size() && mChunks[reference.mSlot].mGeneration == reference.mGeneration)
                {
                    assert(mChunks[reference.mSlot].mCaptures != 0);
                    --mChunks[reference.mSlot].mCaptures;
                }
            return true;
        });
        std::vector<Id> releases;
        std::vector<Surface> materialReleases;
        {
            std::lock_guard<std::mutex> lock(mReleaseMutex);
            releases.swap(mPendingReleases);
            materialReleases.swap(mPendingMaterialReleases);
        }
        for (const Id mesh : releases)
            releaseMeshLocked(mesh);
        for (const Surface& surface : materialReleases)
            if (liveMaterialLocked(surface.mMaterial, surface.mGeneration))
                dropMaterialLocked(surface.mMaterial);
    }

    void GpuScene::dropMeshLocked(Id meshId)
    {
        Mesh& mesh = mMeshes[meshId];
        const std::uint32_t vertex = static_cast<std::uint32_t>(mesh.mBaseVertex);
        std::erase_if(mPendingMeshes, [&](const PendingMesh& pending) { return pending.mMesh == meshId; });
        std::erase_if(mFailedMeshes, [&](const PendingMesh& pending) { return pending.mMesh == meshId; });
        std::erase_if(mPendingSkins, [&](const PendingSkin& pending) { return pending.mMesh == meshId; });
        std::erase_if(mPendingRigs, [&](const PendingRig& pending) { return pending.mMesh == meshId; });
        mVertices.free(vertex, mesh.mVertexCount);
        if (mesh.mSourceOffset != sInvalid)
            mSkinVertices.free(mesh.mSourceOffset, mesh.mVertexCount);
        mIndices.free(mesh.mFirstIndex, mesh.mIndexCount);
        dropSkinLocked(meshId);
        auto& ids = mesh.mReordered ? mReorderedIds : mMeshIds;
        const auto found = ids.find(mesh.mKey);
        // A newer mesh may hold the key.
        if (mesh.mVariant)
        {
            const auto variant = mWideIds.find({ mesh.mKey, mesh.mReordered });
            if (variant != mWideIds.end() && variant->second == meshId)
                mWideIds.erase(variant);
        }
        else if (found != ids.end() && found->second == meshId)
        {
            if (!mesh.mReordered)
                mUpdatedMeshes.erase(mesh.mKey);
            ids.erase(found);
        }
        mesh.mGeometry = nullptr;
        mesh.mKey = nullptr;
        mesh.mFailed = false;
        mesh.mReordered = false;
        mWideRecords.fetch_sub(mesh.mWide ? mesh.mVertexCount / 2 : 0, std::memory_order_relaxed);
        mesh.mWide = false;
        mesh.mVariant = false;
        mFreeMeshes.push_back(meshId);
    }

    void GpuScene::dropSkinLocked(Id meshId)
    {
        const auto skin = mSkinMeshes.find(meshId);
        if (skin == mSkinMeshes.end())
            return;
        mSkinGroups.free(skin->second.mGroupFirst, skin->second.mGroupCount);
        mSkinInfluences.free(skin->second.mInfluenceFirst, skin->second.mInfluenceCount);
        if (skin->second.mRecord != sInvalid)
        {
            mRigRecords.free(skin->second.mRecord, 1);
            mRigBones.free(skin->second.mBoneFirst, skin->second.mBoneCount);
        }
        mSkinMeshes.erase(skin);
    }

    /// Stops draws for a chunk without data.
    void GpuScene::dropChunkDrawsLocked(Id slot, Id generation)
    {
        if (slot >= mChunks.size())
            return;
        Chunk& chunk = mChunks[slot];
        if (chunk.mGeneration != generation)
            return;
        dropResidentsLocked(chunk.mBatchCounts);
        chunk.mBatchCounts.clear();
    }

    void GpuScene::dropResidentsLocked(const std::vector<std::pair<Id, std::uint32_t>>& counts)
    {
        for (const auto& [id, count] : counts)
        {
            Batch& batch = mBatches[id];
            batch.mResident -= count;
            if (batch.mResident != 0)
                continue;
            batch.mIdle = mLifetimeFrame;
            mIdleBatches.push_back(id);
        }
        mBatchesDirty = true;
    }

    void GpuScene::drainBatchReleasesLocked(unsigned int frame)
    {
        std::vector<Id> buckets;
        std::erase_if(mIdleBatches, [&](Id id) {
            Batch& batch = mBatches[id];
            // A chunk took it back, or its bucket freed it.
            if (batch.mResident != 0 || batch.mBucket == sInvalid)
                return true;
            // Frames in flight may still read its counts.
            if (frame < batch.mIdle + 2)
                return false;
            mBatchIds.erase({ batch.mBucket, batch.mMesh });
            buckets.push_back(batch.mBucket);
            batch = Batch{ sInvalid, sInvalid, 0, sInvalid };
            mFreeBatches.push_back(id);
            return true;
        });
        // The table dropped these rows at zero residents.
        std::sort(buckets.begin(), buckets.end());
        buckets.erase(std::unique(buckets.begin(), buckets.end()), buckets.end());
        for (const Id bucket : buckets)
            std::erase_if(mBuckets[bucket].mBatches, [&](Id batch) { return mBatches[batch].mBucket != bucket; });
    }

    /// Frees unreferenced meshes, oldest first.
    std::size_t GpuScene::evictMeshesLocked(unsigned int frame, std::size_t wanted)
    {
        // In-flight draws may still read them.
        constexpr unsigned int grace = 4;
        std::vector<Id> candidates;
        for (Id id = 0; id < mMeshes.size(); ++id)
        {
            const Mesh& mesh = mMeshes[id];
            // Skinned meshes keep rig data resident.
            if (mesh.mKey != nullptr && mesh.mUsers == 0 && frame > mesh.mLast + grace
                && mSkinMeshes.find(id) == mSkinMeshes.end())
                candidates.push_back(id);
        }
        std::sort(candidates.begin(), candidates.end(),
            [&](Id left, Id right) { return mMeshes[left].mLast < mMeshes[right].mLast; });
        std::size_t freed = 0;
        for (const Id id : candidates)
        {
            if (freed >= wanted)
                break;
            freed += (mMeshes[id].mVertexCount >> (mMeshes[id].mWide ? 1 : 0)) * SceneUtil::sBudgetVertexBytes;
            dropMeshLocked(id);
            ++mMeshEvictions;
        }
        return freed;
    }

    std::uint32_t GpuScene::RangeAllocator::allocate(std::uint32_t count, std::uint32_t limit)
    {
        for (auto it = mFree.begin(); it != mFree.end(); ++it)
        {
            if (it->second < count)
                continue;
            const std::uint32_t first = it->first;
            if (first > limit || count > limit - first)
                continue;
            const std::uint32_t remaining = it->second - count;
            mFree.erase(it);
            if (remaining > 0)
                mFree.emplace(first + count, remaining);
            mUsed += count;
            return first;
        }
        if (mExtent > limit || count > limit - mExtent)
            return sInvalid;
        const std::uint32_t first = mExtent;
        mExtent += count;
        mUsed += count;
        return first;
    }

    bool GpuScene::RangeAllocator::fits(std::uint32_t count, std::uint32_t limit) const
    {
        for (const auto& [first, size] : mFree)
            if (size >= count && first <= limit && count <= limit - first)
                return true;
        return mExtent <= limit && count <= limit - mExtent;
    }

    void GpuScene::RangeAllocator::free(std::uint32_t first, std::uint32_t count)
    {
        mUsed -= count;
        auto inserted = mFree.emplace(first, count).first;
        auto next = std::next(inserted);
        if (next != mFree.end() && inserted->first + inserted->second == next->first)
        {
            inserted->second += next->second;
            mFree.erase(next);
        }
        if (inserted != mFree.begin())
        {
            auto prev = std::prev(inserted);
            if (prev->first + prev->second == inserted->first)
            {
                prev->second += inserted->second;
                mFree.erase(inserted);
            }
        }
    }
}
