// SPDX-License-Identifier: GPL-3.0-or-later
#include "renderer.hpp"

#include <vsg/all.h>

#include <atomic>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace Preview
{
    namespace
    {
        struct ValidationCounts
        {
            std::atomic_uint errors{0}, warnings{0};
        };

        VKAPI_ATTR VkBool32 VKAPI_CALL validationMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
            VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* message, void* data)
        {
            auto& counts = *static_cast<ValidationCounts*>(data);
            if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
                ++counts.errors;
            else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
                ++counts.warnings;
            std::cerr << "Vulkan validation: " << message->pMessage << '\n';
            return VK_FALSE;
        }

        class Validation
        {
            vsg::ref_ptr<vsg::Instance> mInstance;
            VkDebugUtilsMessengerEXT mMessenger = VK_NULL_HANDLE;
            PFN_vkDestroyDebugUtilsMessengerEXT mDestroy = nullptr;

        public:
            void attach(vsg::ref_ptr<vsg::Instance> instance, ValidationCounts& counts)
            {
                mInstance = instance;
                PFN_vkCreateDebugUtilsMessengerEXT create = nullptr;
                if (!instance->getProcAddr(create, "vkCreateDebugUtilsMessengerEXT")
                    || !instance->getProcAddr(mDestroy, "vkDestroyDebugUtilsMessengerEXT"))
                    throw std::runtime_error("VK_EXT_debug_utils is unavailable");
                VkDebugUtilsMessengerCreateInfoEXT info{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
                info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
                    | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
                info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
                    | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
                info.pfnUserCallback = validationMessage;
                info.pUserData = &counts;
                if (create(instance->vk(), &info, nullptr, &mMessenger) != VK_SUCCESS)
                    throw std::runtime_error("Could not attach the Vulkan validation messenger");
            }
            ~Validation()
            {
                if (mMessenger)
                    mDestroy(mInstance->vk(), mMessenger, nullptr);
            }
        };

        vsg::Names requiredLayers(bool validation)
        {
            if (!validation)
                return {};
            vsg::Names names{"VK_LAYER_KHRONOS_validation"};
            if (vsg::validateInstanceLayerNames(names).size() != names.size())
                throw std::runtime_error("--validate requires VK_LAYER_KHRONOS_validation; validation was not run");
            return names;
        }

        vsg::ref_ptr<vsg::Node> scene(const Model& model, const std::filesystem::path& shaderPath)
        {
            const auto vertex = vsg::ShaderStage::read(VK_SHADER_STAGE_VERTEX_BIT, "main",
                (shaderPath / "preview.vert.spv").string());
            const auto fragment = vsg::ShaderStage::read(VK_SHADER_STAGE_FRAGMENT_BIT, "main",
                (shaderPath / "preview.frag.spv").string());
            if (!vertex || !fragment)
                throw std::runtime_error("Compiled preview shaders are missing in " + shaderPath.string());
            const auto descriptors = vsg::DescriptorSetLayout::create(vsg::DescriptorSetLayoutBindings{
                {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
            const auto layout = vsg::PipelineLayout::create(vsg::DescriptorSetLayouts{descriptors},
                vsg::PushConstantRanges{{VK_SHADER_STAGE_VERTEX_BIT, 0, 128}});
            const auto rasterization = vsg::RasterizationState::create();
            rasterization->cullMode = VK_CULL_MODE_NONE;
            const auto pipeline = vsg::GraphicsPipeline::create(layout, vsg::ShaderStages{vertex, fragment},
                vsg::GraphicsPipelineStates{
                    vsg::VertexInputState::create(
                        vsg::VertexInputState::Bindings{{0, sizeof(vsg::vec3), VK_VERTEX_INPUT_RATE_VERTEX},
                            {1, sizeof(vsg::vec4), VK_VERTEX_INPUT_RATE_VERTEX},
                            {2, sizeof(vsg::vec2), VK_VERTEX_INPUT_RATE_VERTEX}},
                        vsg::VertexInputState::Attributes{{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
                            {1, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0}, {2, 2, VK_FORMAT_R32G32_SFLOAT, 0}}),
                    vsg::InputAssemblyState::create(), rasterization, vsg::MultisampleState::create(),
                    vsg::ColorBlendState::create(), vsg::DepthStencilState::create()});
            const auto root = vsg::StateGroup::create();
            root->add(vsg::BindGraphicsPipeline::create(pipeline));

            std::vector<vsg::ref_ptr<vsg::Data>> images;
            for (const auto& texture : model.textures)
            {
                const auto pixels = vsg::ubvec4Array2D::create(texture.width, texture.height);
                pixels->properties.format = VK_FORMAT_R8G8B8A8_UNORM;
                std::memcpy(pixels->dataPointer(), texture.rgba.data(), texture.rgba.size());
                images.push_back(pixels);
            }
            for (const auto& mesh : model.meshes)
            {
                const auto vertices = vsg::vec3Array::create(mesh.vertices.size());
                const auto colors = vsg::vec4Array::create(mesh.vertices.size());
                const auto uvs = vsg::vec2Array::create(mesh.vertices.size());
                for (std::size_t i = 0; i < mesh.vertices.size(); ++i)
                {
                    const auto& value = mesh.vertices[i];
                    (*vertices)[i].set(value.position[0], value.position[1], value.position[2]);
                    (*colors)[i].set(value.color[0], value.color[1], value.color[2], value.color[3]);
                    (*uvs)[i].set(value.uv[0], value.uv[1]);
                }
                const auto indices = vsg::uintArray::create(mesh.indices.size());
                std::copy(mesh.indices.begin(), mesh.indices.end(), indices->begin());
                const auto sampler = vsg::Sampler::create();
                sampler->addressModeU = mesh.wrapS ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sampler->addressModeV = mesh.wrapT ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sampler->minFilter = sampler->magFilter = mesh.linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
                sampler->maxLod = 0.f;
                const auto texture = vsg::DescriptorImage::create(sampler, images.at(mesh.texture), 0, 0,
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
                const auto set = vsg::DescriptorSet::create(descriptors, vsg::Descriptors{texture});
                const auto group = vsg::StateGroup::create();
                group->add(vsg::BindDescriptorSet::create(VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, set));
                const auto draw = vsg::Commands::create();
                draw->addChild(vsg::BindVertexBuffers::create(0, vsg::DataList{vertices, colors, uvs}));
                draw->addChild(vsg::BindIndexBuffer::create(indices));
                draw->addChild(vsg::DrawIndexed::create(static_cast<std::uint32_t>(indices->size()), 1, 0, 0, 0));
                group->addChild(draw);
                root->addChild(group);
            }
            return root;
        }

        vsg::ref_ptr<vsg::Camera> camera(const Model& model, const RenderOptions& options)
        {
            vsg::dvec3 center, size;
            for (int c = 0; c < 3; ++c)
            {
                center[c] = (model.minimum[c] + model.maximum[c]) * 0.5;
                size[c] = model.maximum[c] - model.minimum[c];
            }
            const double radius = std::max(0.01, vsg::length(size) * 0.5);
            const double aspect = double(options.width) / options.height;
            const auto eye = center + vsg::dvec3(0, -radius * 3.5, options.front ? 0 : radius * 0.7);
            const auto view = vsg::LookAt::create(eye, center, vsg::dvec3(0, 0, 1));
            vsg::ref_ptr<vsg::ProjectionMatrix> projection;
            if (options.front)
            {
                const double halfHeight = std::max({size.z * 0.5, size.x * 0.5 / aspect, 0.01}) * 1.2;
                projection = vsg::Orthographic::create(-halfHeight * aspect, halfHeight * aspect,
                    -halfHeight, halfHeight, radius * 0.01, radius * 10.0);
            }
            else
                projection = vsg::Perspective::create(45.0, aspect, radius * 0.01, radius * 10.0);
            return vsg::Camera::create(projection, view, vsg::ViewportState::create(0, 0, options.width, options.height));
        }

        vsg::ref_ptr<vsg::ImageView> attachment(vsg::ref_ptr<vsg::Device> device, VkExtent2D extent,
            VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect)
        {
            auto image = vsg::Image::create();
            image->imageType = VK_IMAGE_TYPE_2D;
            image->extent = {extent.width, extent.height, 1};
            image->format = format;
            image->mipLevels = 1;
            image->arrayLayers = 1;
            image->samples = VK_SAMPLE_COUNT_1_BIT;
            image->tiling = VK_IMAGE_TILING_OPTIMAL;
            image->usage = usage;
            image->initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            return vsg::createImageView(device, image, aspect);
        }

        void offscreen(const Model& model, const RenderOptions& options, ValidationCounts& counts)
        {
            const vsg::Names extensions = options.validation ? vsg::Names{VK_EXT_DEBUG_UTILS_EXTENSION_NAME} : vsg::Names{};
            const auto instance = vsg::Instance::create(extensions, requiredLayers(options.validation), VK_API_VERSION_1_1);
            Validation validation;
            if (options.validation)
                validation.attach(instance, counts);
            const auto [physicalDevice, family] = instance->getPhysicalDeviceAndQueueFamily(VK_QUEUE_GRAPHICS_BIT);
            if (!physicalDevice || family < 0)
                throw std::runtime_error("No Vulkan device with a graphics queue is available");
            const auto& properties = physicalDevice->getProperties();
            if (std::max(options.width, options.height) > properties.limits.maxImageDimension2D)
                throw std::runtime_error("Requested capture exceeds the Vulkan device image limit");
            std::cout << "Vulkan device: " << properties.deviceName << '\n';
            const auto device = vsg::Device::create(physicalDevice,
                vsg::QueueSettings{vsg::QueueSetting{family, {1.0f}}}, vsg::Names{});
            const VkExtent2D extent{options.width, options.height};
            const VkFormat colorFormat = VK_FORMAT_R8G8B8A8_UNORM;
            const VkFormat depthFormat = VK_FORMAT_D32_SFLOAT;
            VkFormatProperties depthProperties{};
            vkGetPhysicalDeviceFormatProperties(physicalDevice->vk(), depthFormat, &depthProperties);
            if (!(depthProperties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
                throw std::runtime_error("Vulkan device does not support D32 depth attachments");
            auto colorDescription = vsg::defaultColorAttachment(colorFormat);
            colorDescription.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            auto depthDescription = vsg::defaultDepthAttachment(depthFormat);
            vsg::SubpassDescription subpass;
            subpass.colorAttachments.push_back({0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
            subpass.depthStencilAttachments.push_back({1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL});
            vsg::SubpassDependency begin{};
            begin.srcSubpass = VK_SUBPASS_EXTERNAL;
            begin.dstSubpass = 0;
            begin.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
            begin.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            begin.srcAccessMask = 0;
            begin.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            vsg::SubpassDependency end{};
            end.srcSubpass = 0;
            end.dstSubpass = VK_SUBPASS_EXTERNAL;
            end.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            end.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
            end.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            end.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            const auto pass = vsg::RenderPass::create(device,
                vsg::RenderPass::Attachments{colorDescription, depthDescription},
                vsg::RenderPass::Subpasses{subpass}, vsg::RenderPass::Dependencies{begin, end});
            const auto color = attachment(device, extent, colorFormat,
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            const auto depth = attachment(device, extent, depthFormat,
                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
            const auto framebuffer = vsg::Framebuffer::create(pass, vsg::ImageViews{color, depth}, extent.width, extent.height, 1);
            const auto graph = vsg::RenderGraph::create();
            graph->framebuffer = framebuffer;
            graph->renderArea = {{0, 0}, extent};
            graph->setClearValues({{0.04f, 0.04f, 0.04f, 1.f}}, {0.f, 0});
            graph->addChild(vsg::View::create(camera(model, options), scene(model, options.shaders)));
            const auto commands = vsg::CommandGraph::create(device, family);
            commands->addChild(graph);

            const VkDeviceSize bytes = VkDeviceSize(extent.width) * extent.height * 4;
            const auto buffer = vsg::createBufferAndMemory(device, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VK_SHARING_MODE_EXCLUSIVE, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            const auto copy = vsg::CopyImageToBuffer::create();
            copy->srcImage = color->image;
            copy->srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            copy->dstBuffer = buffer;
            VkBufferImageCopy region{};
            region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            region.imageExtent = {extent.width, extent.height, 1};
            copy->regions.push_back(region);
            commands->addChild(copy);
            const auto hostBarrier = vsg::BufferMemoryBarrier::create(VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_HOST_READ_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffer, 0, bytes);
            commands->addChild(vsg::PipelineBarrier::create(
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, hostBarrier));

            const auto viewer = vsg::Viewer::create();
            viewer->assignRecordAndSubmitTaskAndPresentation({commands});
            const auto compiled = viewer->compile();
            if (!compiled)
                throw std::runtime_error("Vulkan scene compilation failed: " + compiled.message);
            if (!viewer->advanceToNextFrame())
                throw std::runtime_error("Vulkan offscreen frame did not start");
            viewer->update();
            viewer->recordAndSubmit();
            if (vkDeviceWaitIdle(device->vk()) != VK_SUCCESS)
                throw std::runtime_error("Vulkan device failed while waiting for capture completion");
            auto* memory = buffer->getDeviceMemory(device->deviceID);
            void* mapped = nullptr;
            if (memory->map(buffer->getMemoryOffset(device->deviceID), bytes, 0, &mapped) != VK_SUCCESS)
                throw std::runtime_error("Could not map the Vulkan readback buffer");
            struct Unmap { vsg::DeviceMemory* memory; ~Unmap() { memory->unmap(); } } unmap{memory};
            std::ofstream output(options.output, std::ios::binary);
            output.exceptions(std::ios::failbit | std::ios::badbit);
            output << "P6\n" << extent.width << ' ' << extent.height << "\n255\n";
            const auto* rgba = static_cast<const char*>(mapped);
            for (VkDeviceSize offset = 0; offset < bytes; offset += 4)
                output.write(rgba + offset, 3);
            output.close();
            std::cout << "Rendered Vulkan pixels: " << extent.width << 'x' << extent.height
                << " -> " << options.output.string() << '\n';
        }

        void windowed(const Model& model, const RenderOptions& options, ValidationCounts& counts)
        {
            Validation validation;
            auto traits = vsg::WindowTraits::create(options.width, options.height, "OpenMW experimental Vulkan asset preview");
            traits->vulkanVersion = VK_API_VERSION_1_1;
            traits->requestedLayers = requiredLayers(options.validation);
            traits->debugUtils = options.validation;
            if (options.validation)
                traits->instanceExtensionNames.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
            const auto window = vsg::Window::create(traits);
            if (!window)
                throw std::runtime_error("Could not create a Vulkan window");
            if (options.validation)
                validation.attach(window->getOrCreateInstance(), counts);
            const auto viewer = vsg::Viewer::create();
            viewer->addWindow(window);
            const auto view = camera(model, options);
            viewer->addEventHandler(vsg::CloseHandler::create(viewer));
            viewer->addEventHandler(vsg::Trackball::create(view));
            const auto commands = vsg::createCommandGraphForView(window, view, scene(model, options.shaders),
                VK_SUBPASS_CONTENTS_INLINE, false);
            viewer->assignRecordAndSubmitTaskAndPresentation({commands});
            const auto compiled = viewer->compile();
            if (!compiled)
                throw std::runtime_error("Vulkan scene compilation failed: " + compiled.message);
            int frames = 0;
            while ((options.frames < 0 || frames < options.frames) && viewer->advanceToNextFrame())
            {
                viewer->handleEvents();
                viewer->update();
                viewer->recordAndSubmit();
                viewer->present();
                ++frames;
            }
            viewer->deviceWaitIdle();
            std::cout << "Rendered Vulkan window frames: " << frames << '\n';
        }
    }

    void render(const Model& model, const RenderOptions& options)
    {
        ValidationCounts counts;
        if (options.output.empty())
            windowed(model, options, counts);
        else
            offscreen(model, options, counts);
        // Includes object destruction: device resources are released before this check.
        if (options.validation)
        {
            std::cout << "Validation errors: " << counts.errors << "; warnings: " << counts.warnings << '\n';
            if (counts.errors != 0)
                throw std::runtime_error("Vulkan validation reported errors");
        }
    }
}
