#include "gpusceneinternal.hpp"

namespace MWRender
{
    void GpuScene::removeActor(SceneUtil::PositionAttitudeTransform& actor)
    {
        std::vector<RayRequest> failed;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            removeActorLocked(actor);
            if (mRigRegistry.empty())
            {
                failed.swap(mPendingRays);
                mRayInvalidate = false;
            }
        }
        if (!failed.empty())
        {
            RayBatch batch;
            batch.mRequests = std::move(failed);
            finishRay(mRayState, batch, nullptr, false);
        }
    }

    void GpuScene::setActorFade(const SceneUtil::PositionAttitudeTransform& actor, float fade)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        const auto found = std::find_if(
            mActorFades.begin(), mActorFades.end(), [&](const auto& entry) { return entry.first == &actor; });
        if (fade >= 1.f)
        {
            if (found != mActorFades.end())
                mActorFades.erase(found);
        }
        else if (found != mActorFades.end())
            found->second = fade;
        else
            mActorFades.emplace_back(&actor, fade);
    }

    void GpuScene::fadeIn(const SceneUtil::PositionAttitudeTransform& object)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mBirths.push_back(Birth{ &object, &object, fadeClock() });
    }

    void GpuScene::finishBirths()
    {
        const float before = fadeClock();
        const float after = std::nextafter(before + sFadeInSeconds, std::numeric_limits<float>::infinity());
        // Keep the current night/day transition at the same point.
        mNightDaySwitched.fetch_add(after - before, std::memory_order_relaxed);
        mFadeClock.store(after, std::memory_order_relaxed);
        advanceFades(0.f);
    }

    void GpuScene::advanceFades(float dt)
    {
        const float clock = fadeClock() + std::min(dt, sMaxFadeStep);
        mFadeClock.store(clock, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mMutex);
        std::erase_if(mBirths, [&](const Birth& birth) {
            const float fade = (clock - birth.mStart) / sFadeInSeconds;
            const auto found = std::find_if(
                mActorFades.begin(), mActorFades.end(), [&](const auto& entry) { return entry.first == birth.mKey; });
            const bool done = fade >= 1.f || birth.mNode.get() == nullptr;
            if (done && found != mActorFades.end())
                mActorFades.erase(found);
            else if (!done && found != mActorFades.end())
                found->second = fade;
            else if (!done)
                mActorFades.emplace_back(birth.mKey, fade);
            return done;
        });
    }

    void GpuScene::removeActorLocked(SceneUtil::PositionAttitudeTransform& actor, std::vector<Id>* retired)
    {
        const auto batches = mActorBatches.find(&actor);
        if (batches != mActorBatches.end())
        {
            for (const auto& batch : batches->second)
            {
                for (const ActorPart& part : batch->mParts)
                    part.mDrawable->setNodeMask(~0u);
                mRetiredBatches.push_back(batch);
            }
            mActorBatches.erase(batches);
        }
        const auto found = std::find_if(
            mRigRegistry.begin(), mRigRegistry.end(), [&](const RigEntry& entry) { return entry.mActor == &actor; });
        if (found == mRigRegistry.end())
            return;
        for (const RigEntry& entry : mRigRegistry)
            if (entry.mActor == &actor)
            {
                entry.mRig->setCpuSkinning(true);
                if (retired != nullptr)
                    retired->push_back(entry.mMesh);
                else
                    releaseMeshLocked(entry.mMesh);
                dropMaterialLocked(entry.mSurface.mMaterial);
            }
        restoreProxy(actor);
        mRigRegistry.erase(std::remove_if(mRigRegistry.begin(), mRigRegistry.end(),
                               [&](const RigEntry& entry) { return entry.mActor == &actor; }),
            mRigRegistry.end());
        if (!mPendingRays.empty())
            mRayInvalidate = true;
        updateRigCullLocked();
    }

    void GpuScene::restoreRigsLocked()
    {
        SceneUtil::PositionAttitudeTransform* actor = nullptr;
        for (const RigEntry& entry : mRigRegistry)
        {
            entry.mRig->setCpuSkinning(true);
            if (entry.mActor == actor)
                continue;
            actor = entry.mActor;
            restoreProxy(*actor);
        }
    }

    void GpuScene::updateRigCullLocked()
    {
        if (mNode != nullptr)
            mNode->setCullingActive(!isEnabled() || mRigRegistry.empty());
    }

    bool GpuScene::registerSkinLocked(Id mesh, const SceneUtil::RigGeometry& rig)
    {
        const std::vector<std::uint32_t>& groups = rig.getSkinGroups();
        if (groups.size() != mMeshes[mesh].mVertexCount >> (mMeshes[mesh].mWide ? 1 : 0))
            return false;
        const auto found = mSkinMeshes.find(mesh);
        if (found != mSkinMeshes.end())
            return true;

        std::vector<SceneUtil::RigGeometry::SkinRange> ranges;
        std::vector<SceneUtil::RigGeometry::SkinWeight> influences;
        const std::size_t boneCount = rig.getSkinData(ranges, influences);
        if (boneCount == 0 || boneCount > std::numeric_limits<std::uint32_t>::max()
            || influences.size() > std::numeric_limits<std::uint32_t>::max())
            return false;
        std::uint32_t count = 0;
        for (const std::uint32_t group : groups)
        {
            if (group == std::numeric_limits<std::uint32_t>::max())
                continue;
            count = std::max(count, group + 1);
        }
        if (count == 0 || count != ranges.size())
            return false;
        for (const SceneUtil::RigGeometry::SkinRange& range : ranges)
            if (static_cast<std::uint64_t>(range.mFirst) + range.mCount > influences.size())
                return false;
        for (const SceneUtil::RigGeometry::SkinWeight& influence : influences)
            if (influence.mBone >= boneCount)
                return false;

        const osg::ref_ptr<osg::Geometry> vertexSource = rig.getSourceGeometry();
        if (vertexSource == nullptr || !queueSkinSource(mesh, *vertexSource))
            return false;

        PendingSkin pending;
        pending.mMesh = mesh;
        pending.mFirst = mMeshes[mesh].mSourceOffset;
        pending.mGroups = groups;
        pending.mGroupFirst = mSkinGroups.allocate(count);
        pending.mInfluenceFirst = mSkinInfluences.allocate(static_cast<std::uint32_t>(influences.size()));
        for (std::uint32_t& group : pending.mGroups)
            if (group != std::numeric_limits<std::uint32_t>::max())
                group += pending.mGroupFirst;
        pending.mGroupRanges.reserve(ranges.size());
        for (const SceneUtil::RigGeometry::SkinRange& range : ranges)
            pending.mGroupRanges.push_back({ pending.mInfluenceFirst + range.mFirst, range.mCount });
        pending.mInfluences.reserve(influences.size());
        for (const SceneUtil::RigGeometry::SkinWeight& influence : influences)
            pending.mInfluences.push_back({ influence.mBone, influence.mWeight });

        const SkinMesh skin{ pending.mGroupFirst, count, pending.mInfluenceFirst,
            static_cast<std::uint32_t>(pending.mInfluences.size()), static_cast<std::uint32_t>(boneCount) };
        mSkinMeshes.emplace(mesh, skin);
        mPendingSkins.push_back(std::move(pending));
        return true;
    }

    /// Copies bind pose vertices for skinning.
    bool GpuScene::queueSkinSource(Id meshId, const osg::Geometry& source)
    {
        Mesh& mesh = mMeshes[meshId];
        if (mesh.mBaseVertex < 0)
            return false;
        const auto queued = std::find_if(mPendingMeshes.begin(), mPendingMeshes.end(),
            [&](const PendingMesh& item) { return item.mMesh == meshId; });
        PendingMesh pending;
        if (queued == mPendingMeshes.end())
        {
            std::vector<std::uint32_t> indices;
            if (!packGeometry(source, pending.mVertices, indices, nullptr, mesh.mWide)
                || pending.mVertices.size() != mesh.mVertexCount * sizeof(GpuVertex))
                return false;
        }
        if (mesh.mSourceOffset == sInvalid)
        {
            mesh.mSourceOffset = mSkinVertices.allocate(mesh.mVertexCount);
            if (mesh.mSourceOffset == sInvalid)
                return false;
        }
        if (queued != mPendingMeshes.end())
        {
            queued->mSourceOffset = mesh.mSourceOffset;
            return true;
        }
        pending.mMesh = meshId;
        pending.mVertexOffset = static_cast<std::uint32_t>(mesh.mBaseVertex);
        pending.mIndexOffset = mesh.mFirstIndex;
        pending.mSourceOffset = mesh.mSourceOffset;
        // The first dispatch needs this copy.
        mPendingMeshes.push_front(std::move(pending));
        return true;
    }

    GpuScene::SkinPoseFrame& GpuScene::poseFrameLocked(unsigned int frame)
    {
        SkinPoseFrame& slot = mSkinPoseFrames[frame % mSkinPoseFrames.size()];
        if (!slot.mValid || slot.mFrame != frame)
        {
            slot.mFrame = frame;
            slot.mValid = true;
            std::erase_if(
                slot.mPoses, [&](const auto& entry) { return frame - entry.second.mFrame > mSkinPoseFrames.size(); });
            slot.mSkeletons.clear();
            slot.mSource.mMatrices.clear();
            slot.mSource.mTasks.clear();
            slot.mSource.mCount = 0;
            slot.mSource.mWidest = 0;
        }
        return slot;
    }

    void GpuScene::packMatrix(const osg::Matrixf& matrix, float (&cols)[3][4])
    {
        for (int col = 0; col < 3; ++col)
            for (int row = 0; row < 4; ++row)
                cols[col][row] = matrix(row, col);
    }

    GpuScene::GpuSkinMatrix GpuScene::packMatrix(const osg::Matrixf& matrix)
    {
        GpuSkinMatrix packed;
        packMatrix(matrix, packed.mCols);
        return packed;
    }

    std::uint32_t GpuScene::skeletonPoseLocked(SkinPoseFrame& slot, const SceneUtil::Skeleton& skeleton)
    {
        const auto [found, inserted] = slot.mSkeletons.try_emplace(&skeleton, 0u);
        if (!inserted)
            return found->second;
        std::vector<GpuSkinMatrix>& matrices = slot.mSource.mMatrices;
        const auto first = static_cast<std::uint32_t>(matrices.size());
        found->second = first;
        matrices.resize(first + skeleton.getBoneCount());
        skeleton.forEachBone([&](unsigned int index, const osg::Matrixf& matrix) {
            if (first + index < matrices.size())
                matrices[first + index] = packMatrix(matrix);
        });
        return first;
    }

    bool GpuScene::ensureRigLocked(SceneUtil::RigGeometry& rig, Id mesh)
    {
        const auto found = mSkinMeshes.find(mesh);
        if (found == mSkinMeshes.end())
            return false;
        SkinMesh& skin = found->second;
        const std::size_t bones = rig.getBoneCount();
        if (bones == 0 || bones != skin.mBoneCount)
            return false;
        unsigned int frame = 0;
        unsigned int generation = 0;
        PendingRig pending;
        osg::Matrixf transform;
        if (!rig.getSkinTransform(frame, transform, generation))
            return false;
        if (skin.mRecord != sInvalid && skin.mTransformGeneration == generation)
            return true;
        if (skin.mRecord == sInvalid)
        {
            skin.mRecord = mRigRecords.allocate(1);
            skin.mBoneFirst = mRigBones.allocate(skin.mBoneCount);
            if (skin.mRecord == sInvalid || skin.mBoneFirst == sInvalid)
            {
                if (skin.mRecord != sInvalid)
                    mRigRecords.free(skin.mRecord, 1);
                if (skin.mBoneFirst != sInvalid)
                    mRigBones.free(skin.mBoneFirst, skin.mBoneCount);
                skin.mRecord = sInvalid;
                skin.mBoneFirst = sInvalid;
                return false;
            }
            pending.mBoneFirst = skin.mBoneFirst;
            pending.mBones.reserve(bones);
            const std::vector<SceneUtil::RigGeometry::BoneInfo>& info = rig.getBoneInfo();
            for (std::size_t i = 0; i < bones; ++i)
            {
                GpuBoneRecord record{};
                packMatrix(info[i].mInvBindMatrix, record.mCols);
                record.mSkeleton = rig.getBoneIndex(i);
                pending.mBones.push_back(record);
            }
        }
        pending.mMesh = mesh;
        pending.mRecord = skin.mRecord;
        pending.mData = GpuRigRecord{ skin.mBoneFirst, skin.mBoneCount, {}, {} };
        packMatrix(transform, pending.mData.mCols);
        skin.mTransformGeneration = generation;
        mPendingRigs.push_back(std::move(pending));
        return true;
    }

    bool GpuScene::rigPoseLocked(SkinPoseFrame& slot, SceneUtil::RigGeometry& rig, Id mesh)
    {
        const SceneUtil::Skeleton* const skeleton = rig.getSkeleton();
        if (skeleton == nullptr || !ensureRigLocked(rig, mesh))
            return false;
        const auto bones = static_cast<std::uint32_t>(rig.getBoneCount());
        PoseSource& source = slot.mSource;
        source.mTasks.push_back(
            GpuPoseTask{ bones, source.mCount, mSkinMeshes.at(mesh).mRecord, skeletonPoseLocked(slot, *skeleton) });
        source.mCount += bones + 1;
        source.mWidest = std::max(source.mWidest, bones + 1);
        return true;
    }

    std::uint32_t GpuScene::appendLiteral(PoseSource& source, std::span<const GpuSkinMatrix> matrices)
    {
        const std::uint32_t first = source.mCount;
        const auto count = static_cast<std::uint32_t>(matrices.size());
        source.mTasks.push_back(
            GpuPoseTask{ count | sPoseLiteral, first, static_cast<std::uint32_t>(source.mMatrices.size()), 0 });
        source.mMatrices.insert(source.mMatrices.end(), matrices.begin(), matrices.end());
        source.mCount += count;
        source.mWidest = std::max(source.mWidest, count);
        return first;
    }

    bool GpuScene::getSkinPose(unsigned int frame, SceneUtil::RigGeometry& rig, Id mesh, SkinPose& out)
    {
        osg::Geometry* geometry = rig.getGpuGeometry();
        if (geometry == nullptr)
            return false;
        SkinPoseFrame& slot = poseFrameLocked(frame);
        std::lock_guard<std::mutex> lock(slot.mMutex);
        const auto found = slot.mPoses.find(geometry);
        if (found != slot.mPoses.end() && found->second.mFrame == frame)
        {
            out = found->second;
            return true;
        }
        const std::uint32_t first = slot.mSource.mCount;
        if (!rigPoseLocked(slot, rig, mesh))
            return false;
        out = { frame, frame, first, slot.mSource.mCount - first };
        slot.mPoses.insert_or_assign(geometry, out);
        return true;
    }

    bool GpuScene::getBatchPose(unsigned int frame, const ActorBatch& batch, SkinPose& out)
    {
        SkinPoseFrame& slot = poseFrameLocked(frame);
        std::lock_guard<std::mutex> lock(slot.mMutex);
        const auto found = slot.mPoses.find(&batch);
        if (found != slot.mPoses.end() && found->second.mFrame == frame)
        {
            out = found->second;
            return true;
        }
        PoseSource& source = slot.mSource;
        const std::uint32_t first = source.mCount;
        const std::size_t tasks = source.mTasks.size();
        const std::size_t matrices = source.mMatrices.size();
        for (const ActorPart& part : batch.mParts)
        {
            if (part.mRig == nullptr)
                continue;
            if (!rigPoseLocked(slot, *part.mRig, part.mMesh))
            {
                source.mTasks.resize(tasks);
                source.mMatrices.resize(matrices);
                source.mCount = first;
                // Skeleton copies past the cut are gone.
                std::erase_if(slot.mSkeletons, [&](const auto& entry) { return entry.second >= matrices; });
                return false;
            }
        }
        thread_local std::vector<osg::Matrix> worlds;
        thread_local std::vector<GpuSkinMatrix> rigid;
        worlds.resize(batch.mTransforms.size());
        rigid.clear();
        for (std::size_t i = 0; i < batch.mTransforms.size(); ++i)
        {
            const ActorBatch::Transform& transform = batch.mTransforms[i];
            worlds[i] = transform.mParent != sInvalid ? worlds[transform.mParent] : osg::Matrix::identity();
            transform.mNode->computeLocalToWorldMatrix(worlds[i], nullptr);
            rigid.push_back(packMatrix(osg::Matrixf(worlds[i])));
        }
        rigid.push_back(packMatrix(osg::Matrixf::identity()));
        appendLiteral(source, rigid);
        out = { frame, frame, first, batch.mMatrixCount };
        slot.mPoses.insert_or_assign(&batch, out);
        return true;
    }

    void GpuScene::foldLimbPose(
        unsigned int frame, ActorBatch& batch, const osg::Node& limb, const osg::Matrixf& world, SkinPose& pose)
    {
        // A recapture rebuilds the batch, so the plan holds.
        if (batch.mFoldLimb != &limb)
        {
            batch.mFoldLimb = &limb;
            batch.mFolds.clear();
            for (const ActorPart& part : batch.mParts)
            {
                if (part.mRig == nullptr)
                    continue;
                const std::uint32_t base = part.mPalette & 0xffffffu;
                if (SceneUtil::withinLimb(static_cast<const osg::Node*>(part.mRig), limb))
                {
                    batch.mFolds.push_back({ base, sInvalid });
                    continue;
                }
                for (std::uint32_t bone = 0; bone + 1 < part.mMatrixCount; ++bone)
                    if (SceneUtil::withinLimb(part.mRig->getBoneNode(bone), limb))
                        batch.mFolds.push_back({ base + 1 + bone, base });
            }
            const auto rigid = static_cast<std::uint32_t>(batch.mMatrixCount - batch.mTransforms.size() - 1);
            for (std::uint32_t i = 0; i < batch.mTransforms.size(); ++i)
                if (SceneUtil::withinLimb(batch.mTransforms[i].mNode.get(), limb))
                    batch.mFolds.push_back({ rigid + i, sInvalid });
        }
        // The folded block forms on the CPU from the bones.
        thread_local std::vector<GpuSkinMatrix> matrices;
        thread_local std::vector<osg::Matrixf> palette;
        matrices.clear();
        for (const ActorPart& part : batch.mParts)
        {
            if (part.mRig == nullptr)
                continue;
            unsigned int captured = 0;
            if (!part.mRig->getLatestPalette(captured, palette) || palette.size() != part.mMatrixCount)
                return;
            for (const osg::Matrixf& matrix : palette)
                matrices.push_back(packMatrix(matrix));
        }
        thread_local std::vector<osg::Matrix> worlds;
        worlds.resize(batch.mTransforms.size());
        for (std::size_t i = 0; i < batch.mTransforms.size(); ++i)
        {
            const ActorBatch::Transform& transform = batch.mTransforms[i];
            worlds[i] = transform.mParent != sInvalid ? worlds[transform.mParent] : osg::Matrix::identity();
            transform.mNode->computeLocalToWorldMatrix(worlds[i], nullptr);
            matrices.push_back(packMatrix(osg::Matrixf(worlds[i])));
        }
        matrices.push_back(packMatrix(osg::Matrixf::identity()));
        if (matrices.size() != pose.mCount)
            return;
        // Records sit relative to the slot's light.
        const osg::Vec3d eye = osg::Matrixd::inverse(osg::Matrixd(world)).getTrans();
        // A point at the eye projects to no area.
        const auto fold = [](const osg::Vec3d& point) {
            GpuSkinMatrix matrix{};
            for (int col = 0; col < 3; ++col)
                matrix.mCols[col][3] = static_cast<float>(point[col]);
            return matrix;
        };
        Id rig = sInvalid;
        osg::Vec3d local;
        for (const ActorBatch::Fold& entry : batch.mFolds)
        {
            if (entry.mRig == sInvalid)
            {
                matrices[entry.mEntry] = fold(eye);
                continue;
            }
            if (entry.mRig != rig)
            {
                rig = entry.mRig;
                osg::Matrixd transform;
                for (int col = 0; col < 3; ++col)
                    for (int row = 0; row < 4; ++row)
                        transform(row, col) = matrices[rig].mCols[col][row];
                // Bones fold where the rig maps the eye.
                local = eye * osg::Matrixd::inverse(transform);
            }
            matrices[entry.mEntry] = fold(local);
        }
        SkinPoseFrame& slot = poseFrameLocked(frame);
        std::lock_guard<std::mutex> lock(slot.mMutex);
        pose.mFirst = appendLiteral(slot.mSource, matrices);
    }

    bool GpuScene::applySkin(const std::vector<SkinUpdate>& skins, std::uint32_t poses, unsigned int frame)
    {
        if (skins.empty())
            return true;

        thread_local std::vector<GpuSkinTask> tasks;
        tasks.clear();
        std::uint32_t maxVertices = 0;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (const SkinUpdate& skin : skins)
            {
                if (skin.mMesh >= mMeshes.size())
                    continue;
                const Mesh& mesh = mMeshes[skin.mMesh];
                const auto registered = mSkinMeshes.find(skin.mMesh);
                const std::uint64_t last = static_cast<std::uint64_t>(mesh.mBaseVertex) + mesh.mVertexCount;
                osg::ref_ptr<const osg::Geometry> geometry;
                if (mesh.mBaseVertex < 0 || mesh.mFailed || mesh.mGeneration != skin.mGeneration
                    || last > mVertices.mExtent || !mesh.mGeometry.lock(geometry))
                    continue;
                const std::uint64_t poseLast = static_cast<std::uint64_t>(skin.mPose.mFirst) + skin.mPose.mCount;
                if (skin.mPose.mFrame != frame || skin.mPose.mCount == 0 || poseLast > poses
                    || registered == mSkinMeshes.end() || registered->second.mBoneCount + 1 != skin.mPose.mCount
                    || !mUpdatedMeshes.insert(geometry.get()).second)
                    continue;
                unsigned int flags = 0;
                if (geometry->getNormalArray() != nullptr)
                    flags |= 1;
                if (dynamic_cast<const osg::Vec4Array*>(geometry->getTexCoordArray(7)) != nullptr)
                    flags |= 2;
                if (mesh.mWide)
                    flags |= 4;
                const std::uint32_t vertices = mesh.mVertexCount >> (mesh.mWide ? 1 : 0);
                tasks.push_back(GpuSkinTask{ mesh.mSourceOffset, static_cast<std::uint32_t>(mesh.mBaseVertex), vertices,
                    skin.mPose.mFirst, flags });
                maxVertices = std::max(maxVertices, vertices);
            }
        }
        if (tasks.empty())
            return true;
        return runSkin(tasks, maxVertices);
    }
}
