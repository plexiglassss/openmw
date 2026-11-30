#include "gpusceneinternal.hpp"

namespace MWRender
{
    GpuScene::RayId GpuScene::queueRay(const osg::Vec3d& from, const osg::Vec3d& to, bool ignorePlayer,
        std::span<SceneUtil::PositionAttitudeTransform* const> ignore)
    {
        if (!from.valid() || !to.valid())
            return sInvalidRay;
        RayRequest request;
        RayId id = sInvalidRay;
        bool complete = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!isEnabled() || !mSkinSupported.load(std::memory_order_relaxed)
                || !mRaySupported.load(std::memory_order_relaxed))
                return sInvalidRay;
            if (mNextRay == sInvalidRay)
                ++mNextRay;
            id = mNextRay++;
            request.mId = id;
            request.mFrom = from;
            request.mTo = to;
            request.mIgnorePlayer = ignorePlayer;
            request.mIgnore.reserve(ignore.size());
            for (SceneUtil::PositionAttitudeTransform* actor : ignore)
                request.mIgnore.emplace_back(actor);
            complete = mRigRegistry.empty();
            if (!complete)
                mPendingRays.push_back(std::move(request));
        }
        if (complete)
        {
            RayHit hit;
            hit.mId = id;
            hit.mValid = true;
            std::lock_guard<std::mutex> stateLock(mRayState->mMutex);
            if (mRayState->mAlive)
                mRayState->mCompleted.push_back(std::move(hit));
        }
        return id;
    }

    std::vector<GpuScene::RayHit> GpuScene::takeRayHits()
    {
        std::lock_guard<std::mutex> lock(mRayState->mMutex);
        std::vector<RayHit> result;
        result.swap(mRayState->mCompleted);
        return result;
    }

    std::shared_ptr<GpuScene::RayBatch> GpuScene::makeRayBatchLocked(
        std::vector<RayRequest>&& requests, PoseSource& poses)
    {
        std::shared_ptr<RayBatch> batch = std::make_shared<RayBatch>();
        batch->mRequests = std::move(requests);
        batch->mRays.reserve(batch->mRequests.size());
        for (const RayRequest& request : batch->mRequests)
        {
            const osg::Vec3d delta = request.mTo - request.mFrom;
            RayBatch::GpuRay ray{};
            for (int i = 0; i < 3; ++i)
            {
                ray.mDelta[i] = static_cast<float>(delta[i]);
            }
            batch->mRays.push_back(ray);
        }

        std::vector<bool> eligible(batch->mRequests.size());
        std::vector<osg::Matrixf> palette;
        std::vector<GpuSkinMatrix> packed;
        std::size_t first = 0;
        while (first < mRigRegistry.size())
        {
            SceneUtil::PositionAttitudeTransform& actor = *mRigRegistry[first].mActor;
            std::size_t last = first + 1;
            while (last < mRigRegistry.size() && mRigRegistry[last].mActor == &actor)
                ++last;
            const auto found = mActorSnapshots.find(&actor);
            if (found == mActorSnapshots.end() || (found->second.mMask & (Mask_Actor | Mask_Player)) == 0)
            {
                first = last;
                continue;
            }
            const ActorSnapshot& actorState = found->second;

            bool anyEligible = false;
            for (std::size_t ray = 0; ray < batch->mRequests.size(); ++ray)
            {
                const RayRequest& request = batch->mRequests[ray];
                const bool ignored = std::any_of(request.mIgnore.begin(), request.mIgnore.end(),
                    [&](const auto& item) { return item.get() == &actor; });
                eligible[ray] = !ignored && !(request.mIgnorePlayer && (actorState.mMask & Mask_Player));
                anyEligible = anyEligible || eligible[ray];
            }
            if (!anyEligible)
            {
                first = last;
                continue;
            }

            const osg::Matrixd& world = actorState.mWorld;
            for (std::size_t i = first; i < last; ++i)
            {
                const RigEntry& entry = mRigRegistry[i];
                if (entry.mRig->getNodeMask() != Mask_GpuProxy || entry.mMesh >= mMeshes.size())
                    continue;
                const Mesh& mesh = mMeshes[entry.mMesh];
                osg::ref_ptr<const osg::Geometry> geometry;
                if (!mesh.mGeometry.lock(geometry) || mesh.mFailed || mesh.mBaseVertex < 0 || mesh.mIndexCount < 3)
                {
                    batch->mValid = false;
                    return batch;
                }

                unsigned int snapshot = 0;
                osg::BoundingBox local;
                if (!entry.mRig->getLatestBound(snapshot, local))
                {
                    batch->mValid = false;
                    return batch;
                }
                const osg::BoundingBoxd bounds = worldBound(local, world);
                bool anyHit = false;
                for (std::size_t ray = 0; ray < batch->mRequests.size(); ++ray)
                {
                    const RayRequest& request = batch->mRequests[ray];
                    if (eligible[ray] && intersects(bounds, request.mFrom, request.mTo))
                    {
                        anyHit = true;
                        break;
                    }
                }
                if (!anyHit)
                    continue;

                if (!entry.mRig->getLatestPalette(snapshot, palette))
                {
                    batch->mValid = false;
                    return batch;
                }
                packed.resize(palette.size());
                for (std::size_t pose = 0; pose < palette.size(); ++pose)
                    for (int col = 0; col < 3; ++col)
                        for (int row = 0; row < 4; ++row)
                            packed[pose].mCols[col][row] = palette[pose](row, col);
                RaySkin skin;
                skin.mMesh = entry.mMesh;
                skin.mGeometry = geometry;
                skin.mFirst = appendLiteral(poses, packed);
                skin.mCount = static_cast<std::uint32_t>(palette.size());
                batch->mSkins.push_back(std::move(skin));

                for (std::size_t ray = 0; ray < batch->mRequests.size(); ++ray)
                {
                    const RayRequest& request = batch->mRequests[ray];
                    if (!eligible[ray] || !intersects(bounds, request.mFrom, request.mTo))
                        continue;
                    const osg::Matrixd relative = relativeMatrix(world, request.mFrom);
                    RayBatch::GpuTask task{};
                    task.mMeta[0] = static_cast<std::uint32_t>(ray);
                    task.mMeta[1] = mesh.mFirstIndex;
                    task.mMeta[2] = static_cast<std::uint32_t>(mesh.mBaseVertex);
                    task.mMeta[3] = mesh.mIndexCount / 3;
                    for (int row = 0; row < 3; ++row)
                        for (int col = 0; col < 4; ++col)
                            task.mRows[row][col] = static_cast<float>(relative(col, row));
                    batch->mMaxTriangles = std::max(batch->mMaxTriangles, task.mMeta[3]);
                    batch->mTasks.push_back(task);
                    batch->mActors.push_back(&actor);
                }
            }
            first = last;
        }
        return batch;
    }

    GpuScene::RayHit GpuScene::decodeRay(const RayBatch& batch, std::size_t ray, const void* data, bool valid)
    {
        constexpr std::uint32_t noHit = std::numeric_limits<std::uint32_t>::max();
        constexpr float ratioScale = 4294967040.f;
        const auto* hit = static_cast<const RayBatch::GpuHit*>(data);
        RayHit result;
        result.mId = batch.mRequests[ray].mId;
        result.mValid = valid;
        if (valid && hit != nullptr && hit->mRatio != noHit)
        {
            const std::uint32_t task = hit->mTask;
            if (task >= batch.mTasks.size() || task >= batch.mActors.size() || batch.mTasks[task].mMeta[0] != ray)
                result.mValid = false;
            else
            {
                const float baryX = std::bit_cast<float>(hit->mBaryX);
                const float baryY = std::bit_cast<float>(hit->mBaryY);
                result.mHit = true;
                result.mActor = batch.mActors[task];
                result.mRatio = static_cast<float>(hit->mRatio) / ratioScale;
                result.mNormal = { std::bit_cast<float>(hit->mNormalX), std::bit_cast<float>(hit->mNormalY),
                    std::bit_cast<float>(hit->mNormalZ) };
                if (hit->mTriangle >= batch.mTasks[task].mMeta[3] || !std::isfinite(result.mRatio)
                    || !std::isfinite(baryX) || !std::isfinite(baryY) || baryX < 0.f || baryY < 0.f
                    || baryX + baryY > 1.f || !result.mNormal.valid() || result.mNormal.length2() == 0.f)
                    result.mValid = false;
                else
                    result.mNormal.normalize();
            }
        }
        return result;
    }

    void GpuScene::finishRay(
        const std::shared_ptr<RayState>& state, const RayBatch& batch, const void* data, bool valid)
    {
        const auto* hits = static_cast<const RayBatch::GpuHit*>(data);
        std::vector<RayHit> completed;
        completed.reserve(batch.mRequests.size());
        for (std::size_t ray = 0; ray < batch.mRequests.size(); ++ray)
            completed.push_back(decodeRay(batch, ray, hits != nullptr ? hits + ray : nullptr, valid));
        std::lock_guard<std::mutex> lock(state->mMutex);
        if (state->mAlive)
            state->mCompleted.insert(state->mCompleted.end(), std::make_move_iterator(completed.begin()),
                std::make_move_iterator(completed.end()));
    }
}
