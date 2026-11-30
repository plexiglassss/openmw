#include "gpuscenevk.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <osg/AlphaFunc>
#include <osg/Geometry>
#include <osg/Image>
#include <osg/StateSet>
#include <osg/Texture2D>

#include <components/diagnostics/capturewriter.hpp>
#include <components/diagnostics/json.hpp>
#include <components/shader/shadermanager.hpp>

#include "../frame/pipelinetable.hpp"

namespace MWRender
{
    namespace
    {
        const char* compareName(std::uint32_t op)
        {
            constexpr std::array<const char*, 8> names
                = { "never", "less", "equal", "less_or_equal", "greater", "not_equal", "greater_or_equal", "always" };
            return op < names.size() ? names[op] : "unknown";
        }

        const char* alphaName(int function)
        {
            const int index = function - GL_NEVER;
            return index >= 0 && index < 8 ? compareName(static_cast<std::uint32_t>(index)) : "unknown";
        }

        /// The image a proxy or a scene texture came from.
        std::string textureName(const osg::Texture* texture)
        {
            const auto* const flat = dynamic_cast<const osg::Texture2D*>(texture);
            if (flat == nullptr)
                return {};
            if (const osg::Image* const image = flat->getImage(); image != nullptr && !image->getFileName().empty())
                return image->getFileName();
            return flat->getName();
        }
    }

    std::string GpuScene::drawTables() const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        // A key without a program still names the state.
        const Shader::SpirvProgram blank;
        const auto orderName = [](BinOrder order) {
            switch (order)
            {
                case BinOrder::State:
                    return "state";
                case BinOrder::Depth:
                    return "depth";
                case BinOrder::Traversal:
                    return "traversal";
            }
            return "unknown";
        };
        std::vector<Id> owners(mBuckets.size(), sInvalid);
        for (std::size_t index = 0; index < mDispatchers.size(); ++index)
            for (const Id bucket : mDispatchers[index].mBuckets)
                if (bucket < owners.size())
                    owners[bucket] = static_cast<Id>(index);

        Diagnostics::Json json;
        json.beginObject();
        json.key("dispatchers").beginArray();
        for (std::size_t index = 0; index < mDispatchers.size(); ++index)
        {
            const Dispatcher& dispatcher = mDispatchers[index];
            json.beginObject();
            json.key("dispatcher").value(static_cast<double>(index));
            json.pair("bin_name", dispatcher.mKey.mName);
            json.key("bin_number").value(static_cast<double>(dispatcher.mKey.mNumber));
            json.key("bin_hint").value(static_cast<double>(dispatcher.mKey.mHint));
            json.key("bin_mode").value(static_cast<double>(dispatcher.mKey.mMode));
            json.key("nested").value(dispatcher.mKey.mNested);
            json.pair("order", orderName(dispatcher.mOrder));
            json.key("separate").value(dispatcher.mSeparate);
            json.key("buckets").beginArray();
            for (const Id bucket : dispatcher.mBuckets)
                json.value(static_cast<double>(bucket));
            json.endArray();
            json.endObject();
        }
        json.endArray();

        json.key("buckets").beginArray();
        for (std::size_t index = 0; index < mBuckets.size(); ++index)
        {
            const Bucket& bucket = mBuckets[index];
            if (bucket.mFree)
                continue;
            json.beginObject();
            json.key("bucket").value(static_cast<double>(index));
            json.pair("order", orderName(bucket.mOrder));
            json.key("ordered").value(bucket.mOrder != BinOrder::State);
            json.key("bin").value(static_cast<double>(bucket.mBin));
            json.key("nested").value(bucket.mNested);
            json.key("delta").value(bucket.mDelta);
            json.key("capture_order").value(bucket.mCaptureOrder);
            json.key("terrain_extra_only").value(bucket.mTerrainExtraOnly);
            if (owners[index] != sInvalid)
                json.key("dispatcher").value(static_cast<double>(owners[index]));
            json.key("command_offset").value(static_cast<double>(bucket.mCommandOffset));
            json.key("command_count").value(static_cast<double>(bucket.mCommandCount));
            json.key("batches").value(static_cast<double>(bucket.mBatches.size()));
            if (bucket.mStateSet != nullptr)
            {
                const Clockwork::PipelineKey key
                    = Clockwork::pipelineKey(*bucket.mStateSet, blank, VK_FORMAT_UNDEFINED, VK_FORMAT_D32_SFLOAT);
                json.key("blend").value(key.mBlend);
                json.key("blend_source").value(static_cast<double>(key.mSourceFactor));
                json.key("blend_destination").value(static_cast<double>(key.mDestinationFactor));
                json.key("blend_op").value(static_cast<double>(key.mBlendOp));
                json.key("depth_test").value(key.mDepthTest);
                json.key("depth_write").value(key.mDepthWrite);
                json.pair("depth_compare", compareName(key.mDepthCompare));
                json.key("cull_mode").value(static_cast<double>(key.mCullMode));
                json.key("colour_mask").value(static_cast<double>(key.mColourMask));
                json.key("stencil").value(key.mStencil);
                json.key("polygon_offset").value(key.mOffset);
                if (key.mOffset)
                {
                    json.key("offset_factor").value(key.mOffsetFactor);
                    json.key("offset_units").value(key.mOffsetUnits);
                }
                const auto* const alpha = dynamic_cast<const osg::AlphaFunc*>(
                    bucket.mStateSet->getAttribute(osg::StateAttribute::ALPHAFUNC));
                json.pair("alpha_test", alpha == nullptr ? "always" : alphaName(alpha->getFunction()));
                json.key("alpha_reference").value(alpha == nullptr ? 0.f : alpha->getReferenceValue());
                json.key("alpha_to_coverage").value(key.mAlphaToCoverage);
            }
            json.endObject();
        }
        json.endArray();

        json.key("batches").beginArray();
        for (std::size_t index = 0; index < mBatches.size(); ++index)
        {
            const Batch& batch = mBatches[index];
            if (batch.mBucket == sInvalid)
                continue;
            json.beginObject();
            json.key("batch").value(static_cast<double>(index));
            json.key("bucket").value(static_cast<double>(batch.mBucket));
            json.key("mesh").value(static_cast<double>(batch.mMesh));
            json.key("resident").value(static_cast<double>(batch.mResident));
            if (batch.mCommand != sInvalid)
                json.key("command").value(static_cast<double>(batch.mCommand));
            json.endObject();
        }
        json.endArray();

        json.key("meshes").beginArray();
        for (std::size_t index = 0; index < mMeshes.size(); ++index)
        {
            const Mesh& mesh = mMeshes[index];
            if (mesh.mUsers == 0 && mesh.mGeneration == 0)
                continue;
            json.beginObject();
            json.key("mesh").value(static_cast<double>(index));
            osg::ref_ptr<const osg::Geometry> geometry;
            if (mesh.mGeometry.lock(geometry))
                json.pair("name", geometry->getName());
            json.key("first_index").value(static_cast<double>(mesh.mFirstIndex));
            json.key("index_count").value(static_cast<double>(mesh.mIndexCount));
            json.key("base_vertex").value(static_cast<double>(mesh.mBaseVertex));
            json.key("vertex_count").value(static_cast<double>(mesh.mVertexCount));
            json.key("users").value(static_cast<double>(mesh.mUsers));
            json.key("generation").value(static_cast<double>(mesh.mGeneration));
            json.key("failed").value(mesh.mFailed);
            json.endObject();
        }
        json.endArray();
        json.endObject();
        return json.text();
    }

    std::shared_ptr<GpuScene::CaptureTables> GpuScene::copyTableRegistries() const
    {
        auto tables = std::make_shared<CaptureTables>();
        const std::lock_guard<std::mutex> lock(mMutex);
        tables->mChunks.reserve(mChunks.size());
        for (const Chunk& chunk : mChunks)
            tables->mChunks.push_back({ chunk.mAnchor, chunk.mGeneration, chunk.mProducer });
        tables->mBuckets.reserve(mBuckets.size());
        for (const Bucket& bucket : mBuckets)
            tables->mBuckets.push_back({ bucket.mCommandOffset, bucket.mCommandCount });
        tables->mBatches = mBatches;
        tables->mInstances = mInstances;
        return tables;
    }

    void GpuScene::takeTableRows(CaptureTables& tables)
    {
        const std::lock_guard<std::mutex> guard(mTableMutex);
        tables.mTableInstances = std::exchange(mTableInstances, 0);
        tables.mTableViews = std::exchange(mTableViews, 0);
        tables.mTableRows = std::move(mTableRows);
        tables.mTableReasons = std::move(mTableReasons);
        mTableRows.clear();
        mTableReasons.clear();
        if (mVk == nullptr)
            return;
        tables.mDrawTable = std::exchange(mVk->mDrawTable, {});
        tables.mCullTable = std::exchange(mVk->mCullTable, {});
    }

    std::string GpuScene::CaptureTables::instanceTable(
        const osg::Vec3d& player, std::span<const std::uint32_t> keep) const
    {
        // Beyond this the table keeps a selection.
        constexpr std::size_t deflatedLimit = std::size_t{ 4 } * 1024 * 1024;
        constexpr double nearCells = 4 * 8192.0;
        constexpr std::uint32_t sample = 16;

        const std::uint32_t instances = mTableInstances;
        const std::uint32_t views = mTableViews;
        // A free slot keeps the record of whatever left it.
        std::vector<bool> free(instances, false);
        for (const auto& [first, count] : mInstances.mFree)
            for (std::uint32_t id = first; id < first + count && id < instances; ++id)
                free[id] = true;
        const auto traced = [&](std::uint32_t id) { return std::binary_search(keep.begin(), keep.end(), id); };
        const auto build = [&](bool whole) {
            Diagnostics::Json json;
            json.beginObject();
            json.pair("selection", whole ? "every instance" : "visible, four cells, traced, then one in sixteen");
            json.key("views").value(static_cast<double>(views));
            json.key("instance_extent").value(static_cast<double>(instances));
            json.key("allocated").value(static_cast<double>(mInstances.mUsed));
            json.key("reasons").beginArray();
            for (const char* name : sCullReasonNames)
                json.value(name);
            json.endArray();
            json.key("instances").beginArray();
            std::size_t kept = 0;
            for (std::uint32_t id = 0; id < instances; ++id)
            {
                if (free[id])
                    continue;
                const std::uint32_t* const row = &mTableRows[std::size_t{ id } * 12];
                const std::uint32_t generation = row[2];
                const std::uint32_t chunk = row[1];
                const bool live = chunk < mChunks.size();
                const osg::Vec3d anchor = live ? mChunks[chunk].mAnchor : osg::Vec3d();
                const osg::Vec3d centre = anchor
                    + osg::Vec3d(
                        std::bit_cast<float>(row[8]), std::bit_cast<float>(row[9]), std::bit_cast<float>(row[10]));
                if (!whole && generation == 0 && !traced(id))
                    continue;
                bool visible = false;
                for (std::uint32_t view = 0; view < views; ++view)
                    visible = visible || mTableReasons[std::size_t{ view } * instances + id] == 0;
                if (!whole && !visible && (centre - player).length() > nearCells && id % sample != 0 && !traced(id))
                    continue;
                ++kept;
                json.beginObject();
                json.key("instance").value(static_cast<double>(id));
                json.key("batch").value(static_cast<double>(row[0] & 0xffffffu));
                json.key("flags").value(static_cast<double>(row[0] >> 24u));
                json.key("chunk").value(static_cast<double>(chunk));
                json.key("generation").value(static_cast<double>(generation));
                json.key("material").value(static_cast<double>(row[4]));
                if (live)
                    json.pair("producer", sProducerNames[static_cast<std::size_t>(mChunks[chunk].mProducer)]);
                // A retired slot's batch id may be another chunk's.
                const Id batch = row[0] & 0xffffffu;
                if (live && mChunks[chunk].mGeneration == generation && batch < mBatches.size())
                {
                    json.key("bucket").value(static_cast<double>(mBatches[batch].mBucket));
                    json.key("mesh").value(static_cast<double>(mBatches[batch].mMesh));
                }
                json.key("centre").beginArray();
                json.value(centre.x()).value(centre.y()).value(centre.z());
                json.endArray();
                json.key("radius").value(std::bit_cast<float>(row[11]));
                json.key("reasons").beginArray();
                for (std::uint32_t view = 0; view < views; ++view)
                {
                    const std::uint32_t code = mTableReasons[std::size_t{ view } * instances + id];
                    json.value(code < sCullReasonNames.size() ? sCullReasonNames[code] : "unknown");
                }
                json.endArray();
                json.endObject();
            }
            json.endArray();
            json.key("rows").value(static_cast<double>(kept));
            json.endObject();
            return json.text();
        };

        if (instances == 0 || mTableRows.size() < std::size_t{ instances } * 12
            || mTableReasons.size() < std::size_t{ instances } * views)
        {
            Diagnostics::Json json;
            json.beginObject();
            json.pair("selection", "none: the cull wrote no rows");
            json.endObject();
            return json.text();
        }
        std::string whole = build(true);
        if (Diagnostics::deflatedSize(whole) <= deflatedLimit)
            return whole;
        return build(false);
    }

    std::string GpuScene::CaptureTables::cullTable(std::span<const Clockwork::PyramidLevel> pyramid) const
    {
        if (mCullTable.mParams.empty())
            return {};
        const Vk::CullInputs& cull = mCullTable;
        std::string out = "OMWC";
        const auto words = [&](std::initializer_list<std::size_t> values) {
            for (const std::size_t value : values)
            {
                const auto word = static_cast<std::uint32_t>(value);
                out.append(reinterpret_cast<const char*>(&word), sizeof(word));
            }
        };
        const auto bytes = [&](const auto& records) {
            out.append(reinterpret_cast<const char*>(records.data()), records.size() * sizeof(records[0]));
        };
        // Version, then counts, then this build's record sizes.
        words({ 1, cull.mParams.size(), mTableInstances, cull.mViews.size(),
            cull.mPlacements.size() / cull.mViews.size(), cull.mBatches.size() / sizeof(GpuBatch), pyramid.size(),
            sizeof(GpuView), sizeof(GpuPlacement), sizeof(GpuInstance), sizeof(GpuOcclusion), sizeof(GpuBatch) });
        bytes(cull.mParams);
        bytes(cull.mViews);
        bytes(cull.mPlacements);
        bytes(cull.mInstances);
        bytes(cull.mOcclusion);
        bytes(cull.mBatches);
        bytes(mTableReasons);
        for (const Clockwork::PyramidLevel& level : pyramid)
        {
            words({ level.mWidth, level.mHeight });
            bytes(level.mDepth);
        }
        return out;
    }

    std::string GpuScene::CaptureTables::commandTables() const
    {
        constexpr std::array<const char*, 4> kinds = { "static", "dynamic_transform", "skinned", "dynamic_mesh" };
        constexpr std::array<const char*, 3> sources = { "static", "dynamic", "mutable" };
        // The words of a GL draw-indirect command.
        const auto writeCommand = [](Diagnostics::Json& json, const Vk::DrawCapture::CommandWords& command) {
            json.key("index_count").value(static_cast<double>(command[0]));
            json.key("instance_count").value(static_cast<double>(command[1]));
            json.key("first_index").value(static_cast<double>(command[2]));
            json.key("vertex_offset").value(static_cast<double>(std::bit_cast<std::int32_t>(command[3])));
            json.key("first_instance").value(static_cast<double>(command[4]));
        };

        Diagnostics::Json json;
        json.beginObject();
        if (mDrawTable.mStatic.empty())
        {
            json.pair("absent", "the cull wrote no rows");
            json.endObject();
            return json.text();
        }
        const Vk::DrawCapture& table = mDrawTable;
        json.key("stream_ranges").value(static_cast<double>(table.mStreamRanges));
        json.key("stream_records").value(static_cast<double>(table.mStreamRecords));
        json.key("stream_bytes").value(static_cast<double>(table.mStreamBytes));
        std::vector<Id> batches(table.mStride, sInvalid);
        for (std::size_t index = 0; index < mBatches.size(); ++index)
            if (mBatches[index].mCommand < batches.size())
                batches[mBatches[index].mCommand] = static_cast<Id>(index);
        // Buckets hold command ranges; zero counts are left out.
        const auto writeRegion = [&](std::string_view name, std::uint32_t base) {
            json.key(name).beginArray();
            for (std::size_t bucket = 0; bucket < mBuckets.size(); ++bucket)
                for (std::uint32_t at = 0; at < mBuckets[bucket].mCommandCount; ++at)
                {
                    const std::uint32_t command = mBuckets[bucket].mCommandOffset + at;
                    if (base + command >= table.mStatic.size() || table.mStatic[base + command][1] == 0)
                        continue;
                    json.beginObject();
                    json.key("bucket").value(static_cast<double>(bucket));
                    json.key("command").value(static_cast<double>(command));
                    if (command < batches.size() && batches[command] != sInvalid)
                        json.key("batch").value(static_cast<double>(batches[command]));
                    writeCommand(json, table.mStatic[base + command]);
                    json.endObject();
                }
            json.endArray();
        };

        json.pair("frame", "the reason rows' frame");
        json.key("command_stride").value(static_cast<double>(table.mStride));
        json.key("seeded").value(table.mSeeded);
        json.key("seed_view").value(static_cast<double>(table.mSeedView));
        json.key("views").beginArray();
        for (std::uint32_t view = 0; view < mTableViews; ++view)
        {
            json.beginObject();
            json.key("view").value(static_cast<double>(view));
            writeRegion("static", view * table.mStride);
            json.key("dynamic_inputs").beginArray();
            if (view < table.mInputs.size())
                for (const Vk::DrawCapture::Input& input : table.mInputs[view])
                {
                    json.beginObject();
                    json.pair("name", input.mName);
                    json.key("mesh").value(static_cast<double>(input.mMesh));
                    json.key("bucket").value(static_cast<double>(input.mBucket));
                    json.key("material").value(static_cast<double>(input.mMaterial));
                    json.key("generation").value(static_cast<double>(input.mGeneration));
                    json.pair("kind", kinds[static_cast<std::size_t>(input.mKind)]);
                    json.pair("producer", sProducerNames[static_cast<std::size_t>(input.mProducer)]);
                    json.key("centre").beginArray();
                    json.value(input.mCentre.x()).value(input.mCentre.y()).value(input.mCentre.z());
                    json.endArray();
                    json.key("radius").value(input.mRadius);
                    json.key("fade").value(input.mFade);
                    json.key("fade_group").value(static_cast<double>(input.mFadeGroup));
                    json.key("pose_bones").value(static_cast<double>(input.mPoseCount));
                    json.endObject();
                }
            json.endArray();
            json.key("dynamic_commands").beginArray();
            if (view < table.mCommands.size())
                for (const Vk::DrawCapture::Command& command : table.mCommands[view])
                {
                    json.beginObject();
                    json.key("bucket").value(static_cast<double>(command.mBucket));
                    json.pair("source", sources[static_cast<std::size_t>(command.mSource)]);
                    json.key("ordered").value(command.mOrdered);
                    writeCommand(json, command.mCommand);
                    json.endObject();
                }
            json.endArray();
            json.endObject();
        }
        json.endArray();
        if (table.mSeeded)
        {
            writeRegion("seed", table.mSeedCommand);
            writeRegion("split", table.mSplitCommand);
        }
        // Dynamic commands index these by first_instance.
        json.key("dynamic_instances").beginArray();
        for (const GpuInstance& instance : table.mInstances)
        {
            json.beginObject();
            json.key("material").value(static_cast<double>(instance.mMaterial[0]));
            json.key("translation").beginArray();
            json.value(instance.mRows[0][3]).value(instance.mRows[1][3]).value(instance.mRows[2][3]);
            json.endArray();
            json.key("fade").value(std::bit_cast<float>(instance.mMaterial[1]));
            json.key("pose").value(static_cast<double>(instance.mMaterial[2]));
            json.key("actor").value(((instance.mMeta[0] >> 24) & sFlagActor) != 0);
            json.endObject();
        }
        json.endArray();
        json.endObject();
        return json.text();
    }

    std::string GpuScene::materialTables() const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        std::vector<Id> buckets(mMaterials.size(), sInvalid);
        for (const auto& [path, surface] : mSurfaces)
            if (surface.mMaterial < buckets.size() && surface.mGeneration == mMaterialGenerations[surface.mMaterial])
                buckets[surface.mMaterial] = surface.mBucket;
        Diagnostics::Json json;
        json.beginObject();
        json.pair("material_state", "capture-time CPU records");
        json.key("materials").beginArray();
        for (const Id id : mActiveMaterials)
        {
            if (id >= mMaterials.size() || id >= mMaterialStates.size())
                continue;
            const PendingMaterial& material = mMaterials[id];
            json.beginObject();
            json.key("material").value(static_cast<double>(id));
            if (buckets[id] != sInvalid)
                json.key("bucket").value(static_cast<double>(buckets[id]));
            json.key("users").value(static_cast<double>(mMaterialUsers[id]));
            json.key("last_frame").value(static_cast<double>(mMaterialLast[id]));
            json.key("live").value(mMaterialStates[id] == MaterialState::Active);
            json.key("composite").value(material.mComposite != nullptr);
            json.key("alpha").value(material.mRecord.mAlpha);
            json.key("uv_rows").beginArray();
            for (const auto& row : material.mRecord.mTexMatRows)
                for (const float value : row)
                    json.value(value);
            json.endArray();
            json.key("vertex_colour_mode").value(static_cast<double>(material.mRecord.mModes[0]));
            json.key("units_low").value(static_cast<double>(material.mRecord.mModes[1]));
            json.key("units_high").value(static_cast<double>(material.mRecord.mModes[2]));
            json.key("slots").beginArray();
            for (std::size_t slot = 0; slot < sSlotCount; ++slot)
            {
                if (material.mTextures[slot] == nullptr && material.mSources[slot] == nullptr)
                    continue;
                json.beginObject();
                json.pair("slot", slotName(slot));
                json.key("set_slot").value(static_cast<double>(material.mRecord.mMaps[slot]));
                const osg::Texture* const source
                    = material.mTextures[slot] != nullptr ? material.mTextures[slot].get() : material.mSources[slot];
                json.pair("texture", textureName(source));
                if (material.mProxies[slot] != sInvalid)
                    json.key("proxy").value(static_cast<double>(material.mProxies[slot]));
                json.endObject();
            }
            json.endArray();
            json.endObject();
        }
        json.endArray();

        json.key("textures").beginArray();
        for (std::size_t index = 0; index < mTextures->mProxies.size(); ++index)
        {
            const Textures::Proxy& proxy = mTextures->mProxies[index];
            if (proxy.mImage == nullptr && proxy.mSource == nullptr)
                continue;
            json.beginObject();
            json.key("proxy").value(static_cast<double>(index));
            json.pair("texture", textureName(proxy.mSource.get()));
            json.key("width").value(static_cast<double>(proxy.mKey.mWidth));
            json.key("height").value(static_cast<double>(proxy.mKey.mHeight));
            json.key("internal_format").value(static_cast<double>(proxy.mKey.mInternal));
            json.key("levels").value(static_cast<double>(proxy.mKey.mLevels));
            json.key("bytes").value(static_cast<double>(proxy.mBytes));
            json.key("tier").value(static_cast<double>(proxy.mCurrent));
            json.key("desired_tier").value(static_cast<double>(proxy.mDesired));
            json.key("tiers_resident").value(static_cast<double>(proxy.mTiers.size()));
            json.key("users").value(static_cast<double>(proxy.mUsers));
            json.key("retiring").value(proxy.mRetiring);
            json.key("materials").value(static_cast<double>(proxy.mMaterials.size()));
            json.endObject();
        }
        json.endArray();
        json.endObject();
        return json.text();
    }

    std::string GpuScene::lightTables() const
    {
        // The record thread keeps the main view's cluster.
        const std::lock_guard<std::mutex> lock(mTableMutex);
        const ClusterState& cluster = mLightTable;
        Diagnostics::Json json;
        json.beginObject();
        if (cluster.mMaskFrame == 0)
        {
            json.pair("absent", "no main view");
            json.endObject();
            return json.text();
        }
        json.key("frame").value(static_cast<double>(cluster.mMaskFrame));
        json.key("mask_frame").value(static_cast<double>(cluster.mMaskFrame));
        json.pair("mask_reason", cluster.mMaskReason);
        json.key("light_count").value(static_cast<double>(cluster.mLights.size()));
        json.key("grid").beginArray();
        json.value(static_cast<double>(cluster.mGrid.x()));
        json.value(static_cast<double>(cluster.mGrid.y()));
        json.value(static_cast<double>(cluster.mGrid.z()));
        json.endArray();
        json.key("cluster_far").value(cluster.mFar);
        json.key("cap_depth").value(cluster.mCapDepth);
        json.key("screen").beginArray();
        json.value(cluster.mScreenRes.x()).value(cluster.mScreenRes.y());
        json.endArray();
        json.key("view_inverse").beginArray();
        for (int row = 0; row < 4; ++row)
            for (int column = 0; column < 4; ++column)
                json.value(cluster.mViewInverse(row, column));
        json.endArray();
        json.key("slot_bits").value(static_cast<double>(Vulkan::Bindings::sShadowSlots));
        json.key("fixtures").value(static_cast<double>(cluster.mMasks.empty() ? 0 : cluster.mMasks[0]));
        // Masks hold a head, then one word per light.
        const std::size_t head
            = cluster.mMasks.size() > cluster.mLightIds.size() ? cluster.mMasks.size() - cluster.mLightIds.size() : 0;
        json.key("mask_head").value(static_cast<double>(head));
        json.key("lights").beginArray();
        // Without masks the uploaded lights still list.
        const std::size_t listed = std::max(cluster.mLightIds.size(), cluster.mLights.size());
        for (std::size_t index = 0; index < listed; ++index)
        {
            const std::uint32_t word = head + index < cluster.mMasks.size() ? cluster.mMasks[head + index] : 0;
            json.beginObject();
            json.key("light").value(static_cast<double>(index));
            json.key("id").value(index < cluster.mLightIds.size() ? cluster.mLightIds[index] : -1.0);
            json.key("mask").value(static_cast<double>(word));
            json.key("slots").beginArray();
            for (std::uint32_t slot = 0; slot < Vulkan::Bindings::sShadowSlots; ++slot)
                if ((word >> slot) & 1u)
                    json.value(static_cast<double>(slot));
            json.endArray();
            json.key("world_record").value(static_cast<double>((word >> Vulkan::Bindings::sShadowSlots) & 0x3fu) - 1);
            if (index < cluster.mLights.size())
            {
                const SceneUtil::PointLight& light = cluster.mLights[index];
                const osg::Vec3f view(light.mPosition.x(), light.mPosition.y(), light.mPosition.z());
                const osg::Vec3f world = view * osg::Matrixf(cluster.mViewInverse);
                json.key("position").beginArray();
                json.value(world.x()).value(world.y()).value(world.z());
                json.endArray();
                json.key("view_position").beginArray();
                json.value(view.x()).value(view.y()).value(view.z());
                json.endArray();
                json.key("radius").value(light.mRadius);
                json.key("diffuse").beginArray();
                json.value(light.mDiffuse.x()).value(light.mDiffuse.y()).value(light.mDiffuse.z());
                json.endArray();
                json.key("attenuation").beginArray();
                json.value(light.mConstant).value(light.mLinear).value(light.mQuadratic);
                json.endArray();
            }
            json.endObject();
        }
        json.endArray();
        json.endObject();
        return json.text();
    }

    std::string GpuScene::sceneTables() const
    {
        const std::lock_guard<std::mutex> lock(mMutex);
        Diagnostics::Json json;
        json.beginObject();
        json.key("chunks").beginArray();
        for (std::size_t index = 0; index < mChunks.size(); ++index)
        {
            const Chunk& chunk = mChunks[index];
            if (chunk.mGeneration == 0)
                continue;
            json.beginObject();
            json.key("chunk").value(static_cast<double>(index));
            json.key("generation").value(static_cast<double>(chunk.mGeneration));
            json.pair("producer", sProducerNames[static_cast<std::size_t>(chunk.mProducer)]);
            json.key("first_instance").value(static_cast<double>(chunk.mFirstInstance));
            json.key("instances").value(static_cast<double>(chunk.mInstanceCount));
            json.key("ordered").value(static_cast<double>(chunk.mOrdered.size()));
            json.key("captures").value(static_cast<double>(chunk.mCaptures));
            json.key("mask").value(static_cast<double>(chunk.mMask));
            json.key("fixture").value(chunk.mFixture);
            json.key("anchor").beginArray();
            json.value(chunk.mAnchor.x()).value(chunk.mAnchor.y()).value(chunk.mAnchor.z());
            json.endArray();
            json.key("bounds").beginArray();
            json.value(chunk.mBounds.center().x()).value(chunk.mBounds.center().y());
            json.value(chunk.mBounds.center().z()).value(chunk.mBounds.radius());
            json.endArray();
            json.key("batch_counts").beginArray();
            for (const auto& [batch, count] : chunk.mBatchCounts)
            {
                json.beginObject();
                json.key("batch").value(static_cast<double>(batch));
                json.key("instances").value(static_cast<double>(count));
                json.endObject();
            }
            json.endArray();
            json.key("materials").beginArray();
            for (const Id material : chunk.mMaterials)
                json.value(static_cast<double>(material));
            json.endArray();
            json.endObject();
        }
        json.endArray();

        json.key("skins").beginArray();
        for (const auto& [mesh, skin] : mSkinMeshes)
        {
            json.beginObject();
            json.key("mesh").value(static_cast<double>(mesh));
            json.key("bones").value(static_cast<double>(skin.mBoneCount));
            json.key("first_group").value(static_cast<double>(skin.mGroupFirst));
            json.key("groups").value(static_cast<double>(skin.mGroupCount));
            json.key("first_influence").value(static_cast<double>(skin.mInfluenceFirst));
            json.key("influences").value(static_cast<double>(skin.mInfluenceCount));
            json.endObject();
        }
        json.endArray();

        json.key("rigs").beginArray();
        for (std::size_t index = 0; index < mRigRegistry.size(); ++index)
        {
            const RigEntry& rig = mRigRegistry[index];
            if (rig.mRig == nullptr)
                continue;
            json.beginObject();
            json.key("rig").value(static_cast<double>(index));
            json.key("mesh").value(static_cast<double>(rig.mMesh));
            json.key("bucket").value(static_cast<double>(rig.mSurface.mBucket));
            json.key("material").value(static_cast<double>(rig.mSurface.mMaterial));
            json.key("batched").value(rig.mBatched);
            json.endObject();
        }
        json.endArray();
        json.endObject();
        return json.text();
    }
}
