#include "gpuscenevk.hpp"

#include "../frame/preparation.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <osg/BlendFunc>
#include <osg/Depth>
#include <osg/Geometry>
#include <osg/StateSet>

#include <components/debug/debuglog.hpp>
#include <components/diagnostics/scope.hpp>
#include <components/sceneutil/geometrybatch.hpp>
#include <components/shader/shadermanager.hpp>
#include <components/shader/spirvcache.hpp>
#include <components/vulkan/bindings.hpp>
#include <components/vulkan/commands.hpp>
#include <components/vulkan/frame.hpp>

#include "../frame/blockrecord.hpp"
#include "../frame/pipelinetable.hpp"

namespace MWRender
{
    namespace
    {
        using TextureKey = std::pair<osg::ref_ptr<const osg::Texture>, osg::ref_ptr<const osg::Sampler>>;

        struct ViewBlock
        {
            float mModelView[16];
            float mProjection[16];
            float mModelViewProjection[16];
            float mModelViewInverse[16];
            float mNormal[12];
            float mClipPlane[4];
        };
        static_assert(sizeof(ViewBlock) == 320);

        struct CompositePass
        {
            osg::ref_ptr<const osg::StateSet> mState;
            std::array<osg::ref_ptr<const osg::Texture>, 2> mTextures;
            std::array<osg::ref_ptr<osg::Sampler>, 2> mSamplers;
            std::array<std::optional<TextureKey>, 2> mKeys;
            std::uint32_t mFirstIndex = 0;
            std::uint32_t mIndexCount = 0;
            std::int32_t mBaseVertex = 0;
            VkPipeline mPipeline = VK_NULL_HANDLE;
            bool mBlendMap = false;
            bool mValid = true;
        };

        struct CompositeDraw
        {
            TextureKey mOutput;
            std::size_t mFirst = 0;
            std::size_t mCount = 0;
        };

        VkDeviceSize alignUp(VkDeviceSize value, VkDeviceSize alignment)
        {
            if (alignment < 2)
                return value;
            return (value + alignment - 1) / alignment * alignment;
        }

        void identity(float* matrix)
        {
            matrix[0] = 1;
            matrix[5] = 1;
            matrix[10] = 1;
            matrix[15] = 1;
        }

        ViewBlock identityView()
        {
            ViewBlock view{};
            identity(view.mModelView);
            identity(view.mProjection);
            identity(view.mModelViewProjection);
            identity(view.mModelViewInverse);
            view.mNormal[0] = 1;
            view.mNormal[5] = 1;
            view.mNormal[10] = 1;
            return view;
        }

        std::shared_ptr<const Shader::SpirvProgram> compileProgram(
            Shader::ShaderManager& shaders, Shader::SpirvTarget target, bool blendMap)
        {
            Clockwork::CompileScope::require("terrain composite");
            Shader::ShaderManager::DefineMap defines{
                { "blendMap", blendMap ? "1" : "0" },
                { "blendMapUnit", "1" },
                { "diffuseMapUnit", "0" },
            };
            auto program = std::make_shared<Shader::SpirvProgram>();
            program->mTemplate = "compatibility/terrain_composite";
            program->mTarget = target;
            program->mDefines = defines;
            const auto begin = std::chrono::steady_clock::now();
            const std::string compiler = Shader::getSpirvCompilerVersion();
            const auto compile = [&](const char* path, osg::Shader::Type type, Shader::SpirvStage stage,
                                     std::vector<std::uint32_t>& code, std::uint64_t& hash) {
                const std::optional<std::string> source = shaders.getUnifiedSource(path, defines, type);
                if (!source.has_value())
                    return false;
                hash = Shader::makeSpirvKey(stage, target, *source, compiler).mHash;
                const std::optional<std::vector<std::uint32_t>> compiled
                    = shaders.compileSpirv(stage, target, *source, path);
                if (!compiled.has_value())
                    return false;
                code = *compiled;
                return true;
            };
            const bool built = compile("compatibility/terrain_composite.vert", osg::Shader::VERTEX,
                                   Shader::SpirvStage::Vertex, program->mVertex, program->mVertexHash)
                && compile("compatibility/terrain_composite.frag", osg::Shader::FRAGMENT, Shader::SpirvStage::Fragment,
                    program->mFragment, program->mFragmentHash);
            program->mMicroseconds
                = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - begin)
                      .count();
            if (!built)
            {
                Log(Debug::Error) << "No Vulkan terrain composite shader";
                return nullptr;
            }
            return program;
        }

        Clockwork::PipelineKey compositeKey(
            const osg::StateSet& state, const Shader::SpirvProgram& program, VkFormat format)
        {
            Clockwork::PipelineKey key = Clockwork::pipelineKey(state, program, format, VK_FORMAT_UNDEFINED);
            key.mCullMode = VK_CULL_MODE_NONE;
            key.mDepthTest = false;
            key.mDepthWrite = false;
            key.mColourMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
            return key;
        }

        VkDescriptorPool makePool(
            const Vulkan::Device& device, const Vulkan::Layouts& layouts, std::size_t passes, bool pushed)
        {
            const std::uint32_t count = static_cast<std::uint32_t>(passes);
            // One frame set, then a pass set each.
            std::vector<VkDescriptorPoolSize> sizes;
            Vulkan::addPoolSizes(sizes, layouts.frameSizes(), 1);
            if (!pushed)
                Vulkan::addPoolSizes(sizes, layouts.passSizes(), count);

            VkDescriptorPoolCreateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            info.maxSets = 1 + (pushed ? 0 : count);
            info.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
            info.pPoolSizes = sizes.data();
            VkDescriptorPool pool = VK_NULL_HANDLE;
            Vulkan::check(vkCreateDescriptorPool(device.handle(), &info, nullptr, &pool), "vkCreateDescriptorPool");
            device.setName(Vulkan::objectHandle(pool), VK_OBJECT_TYPE_DESCRIPTOR_POOL, "terrain composite pool");
            return pool;
        }

        VkImageView makeAttachment(const Vulkan::Device& device, const Vulkan::ImageHandle& target)
        {
            const VkImageView view = Vulkan::createView(device, target.mImage, VK_IMAGE_VIEW_TYPE_2D, target.mFormat,
                { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 });
            device.setName(Vulkan::objectHandle(view), VK_OBJECT_TYPE_IMAGE_VIEW, "terrain composite attachment");
            return view;
        }

        void targetBarrier(const Vulkan::Commands& dispatch, VkCommandBuffer commands, VkImage image)
        {
            dispatch.barrier(commands,
                Vulkan::imageBarrier(image, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 }, VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT));
        }

        VkDescriptorSet allocateSet(const Vulkan::Device& device, VkDescriptorPool pool, VkDescriptorSetLayout layout)
        {
            VkDescriptorSetAllocateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            info.descriptorPool = pool;
            info.descriptorSetCount = 1;
            info.pSetLayouts = &layout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            Vulkan::check(vkAllocateDescriptorSets(device.handle(), &info, &set), "vkAllocateDescriptorSets");
            return set;
        }
    }

    void GpuScene::prepareComposites()
    {
        if (mVk == nullptr)
            return;
        Vk& vk = *mVk;
        if (!std::exchange(vk.mCompositePrepared, true))
        {
            for (std::size_t variant = 0; variant < vk.mCompositePrograms.size(); ++variant)
                if (vk.mCompositePrograms[variant] == nullptr)
                    vk.mCompositePrograms[variant] = compileProgram(mShaderManager, vk.mDevice.mTarget, variant != 0);
            // Terrain uses plain, first blended, and later blended passes.
            for (unsigned int layer = 0; layer < 3; ++layer)
            {
                const auto& program = vk.mCompositePrograms[layer != 0];
                if (program == nullptr)
                    throw Clockwork::PreparationError{};
                osg::ref_ptr<osg::StateSet> state = new osg::StateSet;
                if (layer != 0)
                {
                    state->setMode(GL_BLEND, osg::StateAttribute::ON);
                    state->setAttributeAndModes(
                        new osg::BlendFunc(GL_SRC_ALPHA, layer == 1 ? GL_ZERO : GL_ONE), osg::StateAttribute::ON);
                    state->setAttributeAndModes(
                        new osg::Depth(layer == 1 ? osg::Depth::LEQUAL : osg::Depth::EQUAL), osg::StateAttribute::ON);
                }
                vk.mGraphics->request(compositeKey(*state, *program, VK_FORMAT_R8G8B8A8_UNORM), program);
            }
        }
        // A resize can bring layers back.
        if (vk.layersPossible())
            vk.prepareLayers(*this);
        // Post chains may turn distortion on in play.
        vk.prepareHeat(*this);
    }

    void GpuScene::Vk::renderComposites(GpuScene& scene)
    {
        if (mComposites.empty())
            return;
        CLOCKWORK_SCOPE("clockwork.scene.composite");

        std::vector<PendingComposite> queued;
        queued.swap(mComposites);
        std::vector<CompositeDraw> draws;
        std::vector<CompositePass> passes;
        std::vector<std::uint8_t> vertices;
        std::vector<std::uint32_t> indices;
        draws.reserve(queued.size());
        for (const PendingComposite& composite : queued)
        {
            const auto output = mSlots.find(composite.mOutput);
            if (output == mSlots.end() || output->second.mHandle.mImage != composite.mImage)
                continue;
            CompositeDraw draw;
            draw.mOutput = composite.mOutput;
            draw.mFirst = passes.size();
            for (const osg::ref_ptr<osg::Drawable>& drawable : composite.mMap->mDrawables)
            {
                const osg::Geometry& geometry = *drawable->asGeometry();
                const osg::StateSet& state = *drawable->getStateSet();
                std::vector<std::uint8_t> packed;
                std::vector<std::uint32_t> localIndices;
                if (!SceneUtil::packGeometry(geometry, packed, localIndices))
                    continue;

                CompositePass pass;
                pass.mState = &state;
                pass.mBaseVertex = static_cast<std::int32_t>(vertices.size() / sizeof(SceneUtil::PackedVertex));
                pass.mFirstIndex = static_cast<std::uint32_t>(indices.size());
                pass.mIndexCount = static_cast<std::uint32_t>(localIndices.size());
                for (unsigned int unit = 0; unit < pass.mTextures.size(); ++unit)
                    pass.mTextures[unit] = dynamic_cast<const osg::Texture*>(
                        state.getTextureAttribute(unit, osg::StateAttribute::TEXTURE));
                pass.mBlendMap = pass.mTextures[1] != nullptr;
                vertices.insert(vertices.end(), packed.begin(), packed.end());
                indices.insert(indices.end(), localIndices.begin(), localIndices.end());
                passes.push_back(std::move(pass));
            }
            draw.mCount = passes.size() - draw.mFirst;
            draws.push_back(std::move(draw));
        }
        if (draws.empty())
        {
            mDevice.mSet->update();
            return;
        }

        {
            std::lock_guard<std::mutex> lock(scene.mMutex);
            for (CompositePass& pass : passes)
                for (unsigned int unit = 0; unit < pass.mTextures.size(); ++unit)
                    if (pass.mTextures[unit] != nullptr)
                        pass.mSamplers[unit] = scene.mTextures->sampler(*pass.mTextures[unit]);
        }

        std::vector<SlotKey> retained;
        for (CompositePass& pass : passes)
        {
            const unsigned int count = pass.mBlendMap ? 2 : 1;
            for (unsigned int unit = 0; unit < count; ++unit)
            {
                if (pass.mTextures[unit] == nullptr || pass.mSamplers[unit] == nullptr)
                {
                    pass.mValid = false;
                    continue;
                }
                pass.mKeys[unit] = slotKey(*pass.mTextures[unit], *pass.mSamplers[unit]);
                Slot& slot = acquire(*pass.mKeys[unit]);
                if (slot.mHandle.mImage == VK_NULL_HANDLE)
                    pass.mValid = false;
                ++slot.mUsers;
                retained.push_back(*pass.mKeys[unit]);
            }
        }
        mDevice.mSet->update();

        for (unsigned int variant = 0; variant < mCompositePrograms.size(); ++variant)
        {
            const bool used = std::any_of(passes.begin(), passes.end(),
                [&](const CompositePass& pass) { return pass.mValid && pass.mBlendMap == (variant != 0); });
            if (used && mCompositePrograms[variant] == nullptr)
                mCompositePrograms[variant] = compileProgram(scene.mShaderManager, mDevice.mTarget, variant != 0);
        }

        std::vector<std::array<std::byte, Clockwork::sBlockStride>> records(passes.size());
        for (std::size_t i = 0; i < passes.size(); ++i)
        {
            CompositePass& pass = passes[i];
            const std::shared_ptr<const Shader::SpirvProgram>& program = mCompositePrograms[pass.mBlendMap ? 1 : 0];
            if (!pass.mValid || program == nullptr)
            {
                if (pass.mValid)
                    ++mCompositeSkipped;
                pass.mValid = false;
                continue;
            }
            std::array<std::byte, Clockwork::sRecordBytes> record{};
            Clockwork::writeBlocks(blocks(*program), *pass.mState, nullptr, record);
            std::copy_n(record.begin() + Clockwork::sBlockStride, Clockwork::sBlockStride, records[i].begin());
        }

        for (const CompositeDraw& draw : draws)
        {
            const VkFormat format = mSlots.at(draw.mOutput).mHandle.mFormat;
            for (std::size_t index = draw.mFirst; index < draw.mFirst + draw.mCount; ++index)
            {
                CompositePass& pass = passes[index];
                if (!pass.mValid)
                    continue;
                const std::shared_ptr<const Shader::SpirvProgram>& program = mCompositePrograms[pass.mBlendMap ? 1 : 0];
                const Clockwork::PipelineKey key = compositeKey(*pass.mState, *program, format);
                pass.mPipeline = mGraphics->get(key, program);
                if (pass.mPipeline == VK_NULL_HANDLE)
                {
                    pass.mValid = false;
                    ++mCompositeSkipped;
                }
            }
        }

        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(mDevice.mDevice->physical(), &properties);
        const VkDeviceSize uniformAlignment = properties.limits.minUniformBufferOffsetAlignment;
        const VkDeviceSize vertexOffset = 0;
        const VkDeviceSize indexOffset = alignUp(vertices.size(), alignof(std::uint32_t));
        const VkDeviceSize slotOffset
            = alignUp(indexOffset + indices.size() * sizeof(std::uint32_t), alignof(std::uint32_t));
        const VkDeviceSize viewOffset = alignUp(slotOffset + sizeof(std::uint32_t), uniformAlignment);
        const VkDeviceSize recordOffset = alignUp(viewOffset + sizeof(ViewBlock), uniformAlignment);
        const VkDeviceSize recordStride = alignUp(Clockwork::sBlockStride, uniformAlignment);
        const VkDeviceSize bytes
            = std::max<VkDeviceSize>(1, recordOffset + recordStride * static_cast<VkDeviceSize>(records.size()));

        const Vulkan::Device& device = *mDevice.mDevice;
        Vulkan::FrameRing& ring = *mDevice.mRing;
        const VkCommandBuffer commands = ring.commands();
        Vulkan::BufferHandle buffer;
        Vulkan::requireBuffer(device,
            { .mBytes = bytes,
                .mUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
                    | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                .mHost = Vulkan::HostAccess::Write },
            "terrain composite batch", buffer);
        const VkDevice deviceHandle = device.handle();
        const VmaAllocator allocator = device.allocator();
        Vulkan::retireBuffer(ring, allocator, buffer, pending());
        // Host access guarantees mapped memory.
        // NOLINTBEGIN(clang-analyzer-nullability.NullableDereferenced)
        if (!vertices.empty())
            std::memcpy(static_cast<std::byte*>(buffer.mMapped) + vertexOffset, vertices.data(), vertices.size());
        if (!indices.empty())
            std::memcpy(static_cast<std::byte*>(buffer.mMapped) + indexOffset, indices.data(),
                indices.size() * sizeof(std::uint32_t));
        const std::uint32_t slot = 0;
        std::memcpy(static_cast<std::byte*>(buffer.mMapped) + slotOffset, &slot, sizeof(slot));
        const ViewBlock view = identityView();
        std::memcpy(static_cast<std::byte*>(buffer.mMapped) + viewOffset, &view, sizeof(view));
        for (std::size_t i = 0; i < records.size(); ++i)
            std::memcpy(static_cast<std::byte*>(buffer.mMapped) + recordOffset + recordStride * i, records[i].data(),
                records[i].size());
        // NOLINTEND(clang-analyzer-nullability.NullableDereferenced)
        Vulkan::check(vmaFlushAllocation(allocator, buffer.mMemory, 0, VK_WHOLE_SIZE), "vmaFlushAllocation");

        const bool pushed = mDevice.mLayouts->pushed();
        const VkDescriptorPool pool = makePool(device, *mDevice.mLayouts, passes.size(), pushed);
        ring.retire([deviceHandle, pool] { vkDestroyDescriptorPool(deviceHandle, pool, nullptr); }, pending());

        const VkDescriptorSet frame = allocateSet(device, pool, mDevice.mLayouts->frame());
        VkDescriptorBufferInfo viewInfo{ buffer.mBuffer, viewOffset, sizeof(ViewBlock) };
        VkWriteDescriptorSet viewWrite
            = Vulkan::bufferWrite(frame, Vulkan::Bindings::sView, &viewInfo, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        vkUpdateDescriptorSets(deviceHandle, 1, &viewWrite, 0, nullptr);

        std::vector<VkDescriptorSet> passSets(passes.size(), VK_NULL_HANDLE);
        if (!pushed)
            for (VkDescriptorSet& set : passSets)
                set = allocateSet(device, pool, mDevice.mLayouts->pass());

        const std::array<VkBuffer, 2> streams{ buffer.mBuffer, buffer.mBuffer };
        const std::array<VkDeviceSize, 2> offsets{ vertexOffset, slotOffset };
        vkCmdBindVertexBuffers(commands, 0, static_cast<std::uint32_t>(streams.size()), streams.data(), offsets.data());
        vkCmdBindIndexBuffer(commands, buffer.mBuffer, indexOffset, VK_INDEX_TYPE_UINT32);
        vkCmdBindDescriptorSets(
            commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mDevice.mLayouts->pipeline(), 0, 1, &frame, 0, nullptr);

        ring.beginTimestamp("gpu.composite");
        for (const CompositeDraw& draw : draws)
        {
            const Vulkan::ImageHandle& target = mSlots.at(draw.mOutput).mHandle;
            const VkImageView attachment = makeAttachment(device, target);
            ring.retire(
                [device = &device, attachment] { device->commands().destroyView(attachment, nullptr); }, pending());
            targetBarrier(device.commands(), commands, target.mImage);

            const VkRenderingAttachmentInfo colour = Vulkan::colourAttachment(
                attachment, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, { { 0.f, 0.f, 0.f, 1.f } });
            const VkExtent2D size{ target.mWidth, target.mHeight };
            const VkRenderingInfo rendering = Vulkan::renderingInfo(size, &colour, 1);
            device.commands().beginRendering(commands, &rendering);
            Vulkan::setViewport(commands, size);

            for (std::size_t index = draw.mFirst; index < draw.mFirst + draw.mCount; ++index)
            {
                CompositePass& pass = passes[index];
                if (!pass.mValid)
                    continue;

                std::array<VkDescriptorImageInfo, 2> imageInfos{};
                std::array<VkWriteDescriptorSet, 3> writes{};
                unsigned int writeCount = 0;
                const unsigned int imageCount = pass.mBlendMap ? 2 : 1;
                for (unsigned int unit = 0; unit < imageCount; ++unit)
                {
                    const Slot& source = mSlots.at(*pass.mKeys[unit]);
                    imageInfos[unit].sampler = source.mHandle.mSampler;
                    imageInfos[unit].imageView = source.mHandle.mView;
                    imageInfos[unit].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    writes[writeCount++] = Vulkan::imageWrite(VK_NULL_HANDLE, unit, &imageInfos[unit]);
                }
                VkDescriptorBufferInfo params{ buffer.mBuffer, recordOffset + recordStride * index,
                    Clockwork::sBlockStride };
                writes[writeCount++] = Vulkan::bufferWrite(
                    VK_NULL_HANDLE, Vulkan::Bindings::sBlockFragment, &params, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
                if (pushed)
                    mDevice.mLayouts->push(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, 2, writeCount, writes.data());
                else
                {
                    for (unsigned int i = 0; i < writeCount; ++i)
                        writes[i].dstSet = passSets[index];
                    vkUpdateDescriptorSets(deviceHandle, writeCount, writes.data(), 0, nullptr);
                    vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mDevice.mLayouts->pipeline(), 2,
                        1, &passSets[index], 0, nullptr);
                }
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pass.mPipeline);
                vkCmdDrawIndexed(commands, pass.mIndexCount, 1, pass.mFirstIndex, pass.mBaseVertex, 0);
            }
            device.commands().endRendering(commands);
            mDevice.mImages->finishTarget(target);
        }
        ring.endTimestamp();

        for (const SlotKey& key : retained)
            dropSlot(key);
    }
}
