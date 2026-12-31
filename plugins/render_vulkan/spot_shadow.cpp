#include "vulkan_renderer.hpp"
#include "spot_shadow.hpp"
#include "packed_model_vertex.hpp"
#include <bit>
#include "image_barrier.hpp"
#include <SDL3/SDL_stdinc.h>
#include <algorithm>
#include <cstring>
#include <iostream>

namespace nane {

struct SpotProjection {
    glm::vec4 lamp_inv_slope, axis;
    std::array<float,4> morph_weights;
    explicit SpotProjection(const SpotShadowSet::Light& light, const std::array<float,4>& weights, bool indirect = false) noexcept
        : lamp_inv_slope(glm::vec3(light.position_range), 1.F / light.slope),
          axis(light.axis, indirect ? 1.F : 0.F), morph_weights(weights) {}

    void bind(VkCommandBuffer cmd, VkPipelineLayout layout) const noexcept {
        // A grazing receiver can span metres of axial depth in one texel.
        // Push sloping casters away in reverse Z across the PCF footprint.
        // Preserve the original vertical projection and its contact bias.
        vkCmdSetDepthBias(cmd, 0.F, 0.F, -1.65F * (1.F - std::abs(axis.y)));
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(*this), this);
    }
};

static VkImageMemoryBarrier2 make_depth_barrier(
    VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) noexcept {
    return VkImageMemoryBarrier2{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .oldLayout = old_layout,
        .newLayout = new_layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = {
            .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
            .baseMipLevel = 0U,
            .levelCount = 1U,
            .baseArrayLayer = 0U,
            .layerCount = 1U,
        },
    };
}

static void buffer_barrier(
    VkCommandBuffer cmd, VkBuffer buffer,
    VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) noexcept {
    const VkBufferMemoryBarrier2 b{
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = src_stage,
        .srcAccessMask = src_access,
        .dstStageMask = dst_stage,
        .dstAccessMask = dst_access,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer,
        .offset = 0U,
        .size = VK_WHOLE_SIZE,
    };
    const VkDependencyInfo dep{
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount = 1U,
        .pBufferMemoryBarriers = &b,
    };
    vkCmdPipelineBarrier2(cmd, &dep);
}

static SpotCullTile make_cull_tile(const SpotShadowSet::Light& light, const SpotReceiver& receiver) noexcept {
    return {light.position_range, glm::vec4(light.axis, light.slope),
            glm::vec4(light.right, 0.F), glm::vec4(light.up, receiver.restricted ? 1.F : 0.F), receiver.planes};
}

bool SpotShadowFrame::overlaps(const Bounds& bounds) const noexcept {
    for (const auto& light : std::span(spots.lights).first(spots.count))
        if (intersects_spot(light, bounds)) return true;
    return false;
}

void SpotShadowFrame::prepare_depth(VulkanContext& context, VkDescriptorSet lighting, unsigned edge,
                                    VkFormat format, VkSampler cmp_sampler) {
    if (depth.image() != VK_NULL_HANDLE && depth.width() == edge && depth.format() == format) return;
    depth_cache.initialized = false;
    depth_initialized = false;
    static_caster_revision = 0;
    atlas_edge = edge;
    depth.create_render_target(context, edge, edge, format,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT, VK_FILTER_NEAREST, "Spot shadow 2D atlas");
    const VkDescriptorImageInfo sampled{depth.sampler(), depth.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo cmp{cmp_sampler, depth.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const std::array writes{
        VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, lighting, 9, 0, 1,
                             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sampled},
        VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, lighting, 11, 0, 1,
                             VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cmp},
    };
    vkUpdateDescriptorSets(context.device(), static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
}

bool SpotShadowPipeline::prepare_static_depth(VulkanContext& context, unsigned edge, VkFormat format) {
    const VkDeviceSize texel_bytes = format == VK_FORMAT_D16_UNORM ? 2ULL : 4ULL;
    const VkDeviceSize bytes = VkDeviceSize(edge) * VkDeviceSize(edge) * texel_bytes;
    const bool allowed = restore_pipeline.get() != VK_NULL_HANDLE &&
                         restore_descriptor_set != VK_NULL_HANDLE &&
                         edge >= spot_atlas_min_tile && format != VK_FORMAT_UNDEFINED &&
                         bytes <= max_allocation &&
                         (device_local_memory_bytes == 0 || bytes * 4ULL <= device_local_memory_bytes);
    if (!allowed) {
        if (static_depth.image() != VK_NULL_HANDLE) {
            VK_CHECK(vkDeviceWaitIdle(context.device()));
            static_depth.destroy();
            static_atlas_edge = 0U;
            static_depth_initialized = false;
            static_slot_valid.fill(0U);
            static_scene_revision = 0U;
            static_caster_revision = 0U;
        }
        static_cache_ready = false;
        return false;
    }
    if (static_depth.image() != VK_NULL_HANDLE && static_depth.width() == edge &&
        static_depth.format() == format) {
        static_cache_ready = true;
        return true;
    }
    if (static_depth.image() != VK_NULL_HANDLE) {
        VK_CHECK(vkDeviceWaitIdle(context.device()));
        static_depth.destroy();
    }
    static_atlas_edge = edge;
    static_depth.create_render_target(
        context, edge, edge, format,
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT, VK_FILTER_NEAREST, "Spot shadow static 2D atlas");
    const VkDescriptorImageInfo sampled{static_depth.sampler(), static_depth.view(),
                                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, restore_descriptor_set,
                                     0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sampled};
    vkUpdateDescriptorSets(context.device(), 1, &write, 0, nullptr);
    static_depth_initialized = false;
    static_slot_valid.fill(0U);
    static_scene_revision = 0U;
    static_caster_revision = 0U;
    static_cache_ready = true;
    return true;
}

void VulkanRenderer::create_spot_depth_pipeline() {
    auto& p = *spot_shadow_;
    for (const auto format : {VK_FORMAT_D32_SFLOAT, VK_FORMAT_D16_UNORM}) {
        VkFormatProperties caps{};
        vkGetPhysicalDeviceFormatProperties(context_->physical_device(), format, &caps);
        constexpr auto required = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        if ((caps.optimalTilingFeatures & required) == required) {
            p.depth_format = format;
            p.depth_linear = (caps.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0U;
            break;
        }
    }
    if (p.depth_format == VK_FORMAT_UNDEFINED) {
        std::clog << "No sampleable depth format for raster lamp shadows\n";
        return;
    }
    const auto device = context_->device();
    const VkFilter cmp_filter = p.depth_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    const VkSamplerCreateInfo cmp_info{
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = cmp_filter,
        .minFilter = cmp_filter,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .compareEnable = VK_TRUE,
        .compareOp = VK_COMPARE_OP_GREATER_OR_EQUAL,
        .minLod = 0.0F,
        .maxLod = 0.0F,
    };
    p.cmp_sampler = context_->sampler(cmp_info);

    // Keep the same morph slots for direct and GPU-compacted draws.
    const std::array depth_bindings{
        VkDescriptorSetLayoutBinding{0U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        VkDescriptorSetLayoutBinding{1U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
        VkDescriptorSetLayoutBinding{2U, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1U, VK_SHADER_STAGE_VERTEX_BIT, nullptr},
    };
    const VkDescriptorSetLayoutCreateInfo depth_set_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<std::uint32_t>(depth_bindings.size()),
        .pBindings = depth_bindings.data(),
    };
    VK_CHECK(vkCreateDescriptorSetLayout(device, &depth_set_info, nullptr,
        p.depth_set_layout.put(device, vkDestroyDescriptorSetLayout)));
    const VkDescriptorPoolSize depth_pool_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3U * max_frames_in_flight};
    const VkDescriptorPoolCreateInfo depth_pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = max_frames_in_flight,
        .poolSizeCount = 1U,
        .pPoolSizes = &depth_pool_size,
    };
    VK_CHECK(vkCreateDescriptorPool(device, &depth_pool_info, nullptr,
        p.depth_descriptor_pool.put(device, vkDestroyDescriptorPool)));

    const VkDescriptorSetLayout depth_set_layout_handle = p.depth_set_layout.get();
    const VkPushConstantRange push{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(SpotProjection)};
    const VkPipelineLayoutCreateInfo layout{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
        1U, &depth_set_layout_handle, 1U, &push};
    VK_CHECK(vkCreatePipelineLayout(device, &layout, nullptr, p.depth_layout.put(device, vkDestroyPipelineLayout)));
    const auto shader = load_shader("spot_shadow.vert.spv");
    const VkPipelineShaderStageCreateInfo stage{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr,
        0, VK_SHADER_STAGE_VERTEX_BIT, shader.get(), "main", nullptr};
    const VkVertexInputBindingDescription binding{0U, model_vertex_stride_, VK_VERTEX_INPUT_RATE_VERTEX};
    const bool packed = model_vertex_format_actual_ == ModelVertexFormat::packed;
    const VkVertexInputAttributeDescription attributes[]{
        {0U, 0U, VK_FORMAT_R32G32B32_SFLOAT, 0U},
        {2U, 0U, VK_FORMAT_R32G32_SFLOAT, static_cast<unsigned>(packed ?
            offsetof(PackedModelVertex, texcoord) : offsetof(CookedModelVertex, texcoord))},
        {3U, 0U, packed ? VK_FORMAT_A2B10G10R10_SNORM_PACK32 : VK_FORMAT_R32G32B32A32_SFLOAT,
            static_cast<unsigned>(packed ? offsetof(PackedModelVertex, tangent) : offsetof(CookedModelVertex, tangent))}};
    const VkPipelineVertexInputStateCreateInfo vertices{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        nullptr, 0, 1U, &binding, 3U, attributes};
    const VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    const VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        nullptr, 0, 1, nullptr, 1, nullptr};
    const VkDynamicState states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
                                  VK_DYNAMIC_STATE_DEPTH_BIAS};
    const VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        nullptr, 0, 4, states};
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.depthBiasEnable = VK_TRUE;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.F;
    const VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        nullptr, 0, VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    depth.depthTestEnable = depth.depthWriteEnable = VK_TRUE;
    depth.depthCompareOp = VK_COMPARE_OP_GREATER;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.depthAttachmentFormat = p.depth_format;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    info.stageCount = 1;
    info.pStages = &stage;
    info.pVertexInputState = &vertices;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &samples;
    info.pDepthStencilState = &depth;
    info.pDynamicState = &dynamic;
    info.layout = p.depth_layout.get();
    VK_CHECK(vkCreateGraphicsPipelines(device, pipeline_cache_, 1, &info, nullptr,
                                        p.depth_pipeline.put(device, vkDestroyPipeline)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(p.depth_pipeline.get()), "Raster lamp shadows");

    // Fullscreen shader restore copies static 2D atlas depth into dirty rectangles inside
    // the same DEPTH_ATTACHMENT pass, avoiding TRANSFER_* HTILE decompression.
    const VkDescriptorSetLayoutBinding restore_binding{
        .binding = 0,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo set_layout_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1,
        .pBindings = &restore_binding,
    };
    VK_CHECK(vkCreateDescriptorSetLayout(device, &set_layout_info, nullptr,
        p.restore_set_layout.put(device, vkDestroyDescriptorSetLayout)));
    const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1,
        .poolSizeCount = 1,
        .pPoolSizes = &pool_size,
    };
    VK_CHECK(vkCreateDescriptorPool(device, &pool_info, nullptr,
        p.restore_descriptor_pool.put(device, vkDestroyDescriptorPool)));
    const VkDescriptorSetLayout set_layout_handle = p.restore_set_layout.get();
    const VkDescriptorSetAllocateInfo alloc_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = p.restore_descriptor_pool.get(),
        .descriptorSetCount = 1,
        .pSetLayouts = &set_layout_handle,
    };
    VK_CHECK(vkAllocateDescriptorSets(device, &alloc_info, &p.restore_descriptor_set));

    const VkPipelineLayoutCreateInfo restore_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout_handle,
    };
    VK_CHECK(vkCreatePipelineLayout(device, &restore_layout_info, nullptr,
        p.restore_layout.put(device, vkDestroyPipelineLayout)));
    const auto restore_vert = load_shader("fullscreen.vert.spv");
    const auto restore_frag = load_shader("spot_depth_restore.frag.spv");
    const VkPipelineShaderStageCreateInfo restore_stages[]{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,
         restore_vert.get(), "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
         restore_frag.get(), "main", nullptr},
    };
    const VkPipelineVertexInputStateCreateInfo empty_vertices{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkDynamicState restore_dynamic_states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo restore_dynamic{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, restore_dynamic_states};
    VkPipelineDepthStencilStateCreateInfo restore_depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    restore_depth.depthTestEnable = restore_depth.depthWriteEnable = VK_TRUE;
    restore_depth.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkGraphicsPipelineCreateInfo restore_info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    restore_info.stageCount = 2;
    restore_info.pStages = restore_stages;
    restore_info.pVertexInputState = &empty_vertices;
    restore_info.pInputAssemblyState = &assembly;
    restore_info.pViewportState = &viewport;
    raster.depthBiasEnable = VK_FALSE;
    restore_info.pRasterizationState = &raster;
    restore_info.pMultisampleState = &samples;
    restore_info.pDepthStencilState = &restore_depth;
    restore_info.pDynamicState = &restore_dynamic;
    restore_info.layout = p.restore_layout.get();
    VK_CHECK(vkCreateGraphicsPipelines(device, pipeline_cache_, 1, &restore_info, nullptr,
                                        p.restore_pipeline.put(device, vkDestroyPipeline)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(p.restore_pipeline.get()),
                             "Raster lamp static depth restore");

    // Optional GPU culling compute pipeline for single-pass indirect spot atlas updates.
    const auto& limits = context_->properties().limits;
    const auto* cull_mode = SDL_getenv("NANE_SPOT_CULL");
    const bool cull_supported =
        (!cull_mode || std::strcmp(cull_mode, "cpu") != 0) &&
        limits.maxDrawIndirectCount >= SpotShadowFrame::max_cull_metas &&
        context_->indirect_count() && context_->indirect_first_instance() &&
        limits.maxPerStageDescriptorStorageBuffers >= 7U &&
        limits.maxDescriptorSetStorageBuffers >= 7U &&
        limits.maxComputeWorkGroupInvocations >= 64U &&
        limits.maxComputeWorkGroupSize[0] >= 64U &&
        limits.maxComputeWorkGroupCount[0] >= SpotShadowFrame::max_cull_metas &&
        limits.maxComputeWorkGroupCount[1] >= SpotShadowFrame::max_cull_tiles;
    if (cull_supported) {
        std::array<VkDescriptorSetLayoutBinding, 7> cull_bindings{};
        for (std::uint32_t i = 0U; i < cull_bindings.size(); ++i) {
            cull_bindings[i] = {
                .binding = i,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .descriptorCount = 1U,
                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            };
        }
        const VkDescriptorSetLayoutCreateInfo cull_set_info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<std::uint32_t>(cull_bindings.size()),
            .pBindings = cull_bindings.data(),
        };
        VK_CHECK(vkCreateDescriptorSetLayout(device, &cull_set_info, nullptr,
            p.cull_set_layout.put(device, vkDestroyDescriptorSetLayout)));
        const VkDescriptorPoolSize cull_pool_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 7U * max_frames_in_flight};
        const VkDescriptorPoolCreateInfo cull_pool_info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = max_frames_in_flight,
            .poolSizeCount = 1U,
            .pPoolSizes = &cull_pool_size,
        };
        VK_CHECK(vkCreateDescriptorPool(device, &cull_pool_info, nullptr,
            p.cull_descriptor_pool.put(device, vkDestroyDescriptorPool)));
        const VkDescriptorSetLayout cull_layout_handle = p.cull_set_layout.get();
        const VkPushConstantRange cull_push{VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(std::uint32_t) * 5U};
        const VkPipelineLayoutCreateInfo cull_layout_info{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1U,
            .pSetLayouts = &cull_layout_handle,
            .pushConstantRangeCount = 1U,
            .pPushConstantRanges = &cull_push,
        };
        VK_CHECK(vkCreatePipelineLayout(device, &cull_layout_info, nullptr,
            p.cull_layout.put(device, vkDestroyPipelineLayout)));
        const auto cull_shader = load_shader("spot_visibility.comp.spv");
        const VkComputePipelineCreateInfo cull_pipe_info{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0U,
                      VK_SHADER_STAGE_COMPUTE_BIT, cull_shader.get(), "main", nullptr},
            .layout = p.cull_layout.get(),
        };
        VK_CHECK(vkCreateComputePipelines(device, pipeline_cache_, 1U, &cull_pipe_info, nullptr,
            p.cull_pipeline.put(device, vkDestroyPipeline)));
        context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(p.cull_pipeline.get()),
                                 "Spot shadow GPU culling");
    }
}

void VulkanRenderer::create_spot_shadows() {
    spot_shadow_ = std::make_unique<SpotShadowPipeline>();
    auto& p = *spot_shadow_;
    VkPhysicalDeviceMaintenance3Properties memory{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &memory};
    vkGetPhysicalDeviceProperties2(context_->physical_device(), &properties);
    p.max_allocation = memory.maxMemoryAllocationSize;
    VkPhysicalDeviceMemoryProperties memory_props{};
    vkGetPhysicalDeviceMemoryProperties(context_->physical_device(), &memory_props);
    p.device_local_memory_bytes = 0;
    for (std::uint32_t i = 0; i < memory_props.memoryHeapCount; ++i) {
        if ((memory_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0U) {
            p.device_local_memory_bytes += memory_props.memoryHeaps[i].size;
        }
    }
    p.dirty_rects.reserve(max_spot_atlas_slots);
    p.stale_layers.reserve(max_spot_atlas_slots);
    p.reserve_scene(editor_model_draws_.size(), editor_scene_instances_.size());
    p.draw_metas.reserve(SpotShadowFrame::max_cull_metas);
    p.asset_buckets.reserve(SpotShadowFrame::max_cull_buckets);
    p.cull_tile_scratch.reserve(max_spot_atlas_slots);
    p.cull_slot_scratch.reserve(max_spot_atlas_slots);
    create_spot_depth_pipeline();

    constexpr auto host =
        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    const auto dev = context_->device();
    for (auto& frame : frames_) {
        frame.spot_shadow = std::make_unique<SpotShadowFrame>();
        auto& sf = *frame.spot_shadow;
        if (p.depth_set_layout.get() != VK_NULL_HANDLE) {
            const VkDescriptorSetLayout dlayout = p.depth_set_layout.get();
            const VkDescriptorSetAllocateInfo dalloc{
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool = p.depth_descriptor_pool.get(),
                .descriptorSetCount = 1U,
                .pSetLayouts = &dlayout,
            };
            VK_CHECK(vkAllocateDescriptorSets(dev, &dalloc, &sf.depth_set));
        }
        sf.cull_visible.create(
            *context_,
            sizeof(std::uint32_t) * (1ULL + SpotShadowFrame::max_visible_indices),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0U, "Spot shadow visible indices");
        if (p.cull_pipeline.get() != VK_NULL_HANDLE) {
            sf.cull_tiles.create(
                *context_,
                VkDeviceSize{SpotShadowFrame::max_cull_tile_uploads} * sizeof(SpotCullTile),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO, host, "Spot shadow cull tiles");
            sf.draw_meta_buffer.create(
                *context_,
                VkDeviceSize{SpotShadowFrame::max_cull_metas} * sizeof(SpotDrawMeta),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO, host, "Spot shadow draw metadata");
            sf.cull_indirect.create(
                *context_,
                VkDeviceSize{SpotShadowFrame::max_cull_tiles} * SpotShadowFrame::max_cull_metas *
                    sizeof(VkDrawIndexedIndirectCommand),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0U, "Spot shadow indirect commands");
            sf.cull_counts.create(
                *context_,
                VkDeviceSize{SpotShadowFrame::max_cull_tiles} * SpotShadowFrame::max_cull_buckets *
                    sizeof(std::uint32_t),
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0U, "Spot shadow bucket counts");
            const VkDescriptorSetLayout clayout = p.cull_set_layout.get();
            const VkDescriptorSetAllocateInfo calloc_info{
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                .descriptorPool = p.cull_descriptor_pool.get(),
                .descriptorSetCount = 1U,
                .pSetLayouts = &clayout,
            };
            VK_CHECK(vkAllocateDescriptorSets(dev, &calloc_info, &sf.cull_set));
        }
    }
}

void VulkanRenderer::record_spot_shadow(VkCommandBuffer cmd, FrameContext& frame, unsigned timestamp) {
    auto& f = *frame.spot_shadow;
    auto& p = *spot_shadow_;
    const auto atlas_edge = f.depth.width();
    const unsigned tile_count = f.tile_count;
    auto stamp = [&](unsigned i) {
        if (frame.timestamp_queries)
            vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, frame.timestamp_queries, timestamp + i);
    };
    f.recorded = true;
    if (!tile_count || !atlas_edge || !f.depth.image()) {
        stamp(0);
        stamp(1);
        return;
    }

    // Bind per-frame instance buffer and compacted visible index buffer to spot depth descriptor set.
    if (f.depth_set != VK_NULL_HANDLE &&
        f.bound_instance_buffer != frame.scene_instance_buffer.handle()) {
        const VkDescriptorBufferInfo inst_info{
            frame.scene_instance_buffer.handle(), 0U, frame.scene_instance_buffer.size()};
        const VkDescriptorBufferInfo morph_info{frame.morph_factors.handle(), 0, frame.morph_factors.size()};
        const VkDescriptorBufferInfo vis_info{
            f.cull_visible.handle(), 0U, f.cull_visible.size()};
        const std::array writes{
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = f.depth_set,
                .dstBinding = 0U,
                .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &inst_info,
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = f.depth_set,
                .dstBinding = 1U,
                .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &vis_info,
            },
            VkWriteDescriptorSet{
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = f.depth_set,
                .dstBinding = 2U,
                .descriptorCount = 1U,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &morph_info,
            },
        };
        vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(writes.size()),
                               writes.data(), 0U, nullptr);
        f.bound_instance_buffer = frame.scene_instance_buffer.handle();
        f.bound_source_buffer = VK_NULL_HANDLE;
    }

    const std::array<std::uint64_t, 5> versions{
        caster_revision_, runtime_transforms_.revision(),
        skin_palette_revision_, skinned_draw_revision_, morph_revision_};
    const bool split = p.static_cache_ready && p.restore_pipeline.get() != VK_NULL_HANDLE &&
                       p.static_depth.image() != VK_NULL_HANDLE &&
                       p.static_depth.width() == atlas_edge && p.static_depth.format() == p.depth_format;

    const auto same_lights_and_rects = [&] {
        if (!f.spots.same_layers(f.depth_cache.previous) ||
            tile_count != f.depth_cache.previous_tile_count) return false;
        for (unsigned i = 0U; i < tile_count; ++i) {
            if (!f.spots.lights[i].same_projection(f.depth_cache.previous.lights[i]) ||
                !f.tiles[i].same_rect(f.depth_cache.previous_tiles[i]) ||
                f.tiles[i].moving || f.depth_cache.previous_tiles[i].moving) return false;
        }
        return true;
    };

    if (f.depth_initialized && f.depth_cache.initialized && f.depth_cache.revision == gpu_scene_revision_ &&
        f.static_caster_revision == caster_revision_ &&
        f.versions == versions && same_lights_and_rects()) {
        stamp(0);
        stamp(1);
        return;
    }

    const auto pose_revision_for = [&](const EditorModelDraw& draw) noexcept -> std::uint64_t {
        if (!draw.uses_skinned_pool) return 0U;
        if (const auto slot = find_skinned_slot_index(draw.node_id))
            return skinned_node_slots_[*slot].pose_revision;
        return skin_palette_revision_;
    };

    const auto select_lod_range = [&](const EditorModelDraw& draw, const EditorModelSubmesh& mesh,
                                      unsigned& first, unsigned& count) noexcept {
        // Do not let a city-sized terrain mesh consume the whole budget.
        first = mesh.shadow_range.count ? mesh.shadow_range.first : draw.first_index;
        count = mesh.shadow_range.count ? mesh.shadow_range.count : draw.index_count;
        for (unsigned i = 1; i < model_lod_count && count > 3 * 16384; ++i) {
            if (mesh.lod_count[i]) { first = mesh.lod_first[i]; count = mesh.lod_count[i]; }
        }
    };

    // Rebuild static/dynamic partition and GPU draw-metadata buckets on scene/caster changes.
    if (p.partition_scene_revision != gpu_scene_revision_ ||
        p.partition_caster_revision != caster_revision_ ||
        p.partition_skinned_draw_revision != skinned_draw_revision_) {
        p.static_draws.clear();
        p.dynamic_draws.clear();
        p.draw_metas.clear();
        p.asset_buckets.clear();
        p.meta_valid = (p.cull_pipeline.get() != VK_NULL_HANDLE);

        p.meta_instance_count = 0U;
        const auto range_bounds = [&](unsigned first, unsigned count) {
            auto lo = world_bounds_[first].center - world_bounds_[first].extent;
            auto hi = world_bounds_[first].center + world_bounds_[first].extent;
            for (unsigned i = 1; i < count; ++i) {
                const auto& b = world_bounds_[first + i];
                lo = glm::min(lo, b.center - b.extent);
                hi = glm::max(hi, b.center + b.extent);
            }
            return Bounds{(lo + hi) * .5F, (hi - lo) * .5F};
        };

        unsigned order = 0;
        for (const auto index : shadow_model_draw_order_) {
            ++order;
            const auto& draw = editor_model_draws_[index];
            const auto& asset = editor_model_assets_[draw.asset_index];
            const auto& mesh = asset.submeshes[draw.submesh_index];
            if (!asset.ready || !asset.vertex_count || draw.vertex_offset < 0 || !asset.index_buffer ||
                mesh.material.model == MaterialModel::strand_hair || mesh.material.model == MaterialModel::gpu_grass ||
                mesh.impostor_sphere.w < 0 || (draw.coverage & material_coverage_alpha_mask_bit)) continue;
            const bool is_static = draw.static_caster && !draw.uses_skinned_pool;
            if (!is_static) {
                p.dynamic_draws.push_back({order, index});
                continue;
            }
            const auto& vertices = asset.vertex_buffer;
            if (!vertices || (VkDeviceSize(draw.vertex_offset) + asset.vertex_count) * model_vertex_stride_ > vertices.size())
                continue;
            unsigned first = 0, count = 0;
            select_lod_range(draw, mesh, first, count);
            if (!count || (VkDeviceSize(first) + count) * 4ULL > asset.index_buffer.size()) continue;

            // CPU and GPU use the same ranges. Keep all static geometry, including when
            // a moving light is the only tile being redrawn in this frame.
            for (unsigned offset = 0U; offset < draw.instance_count; offset += 64U) {
                const unsigned n = std::min(64U, draw.instance_count - offset);
                const unsigned src = draw.first_instance + offset;
                p.static_draws.push_back({range_bounds(src, n), index, src, n, first, count});
                if (p.draw_metas.size() == SpotShadowFrame::max_cull_metas) p.meta_valid = false;
                if (!p.meta_valid) continue;
                p.meta_instance_count += n;
                p.draw_metas.push_back({
                    .first_instance = src, .instance_count = n,
                    .first_index = first, .index_count = count, .vertex_offset = draw.vertex_offset,
                    .bucket_index = draw.asset_index,
                    .bucket_cmd_base = static_cast<unsigned>(p.static_draws.size() - 1U),
                });
            }
        }
        if (p.meta_valid) {
            // Temporarily use the two bucket fields as the asset and range indices.
            // Only static ranges go through compaction. Dynamic bounds are already
            // needed on the CPU for dirty rectangles, including the old footprint.
            std::sort(p.draw_metas.begin(), p.draw_metas.end(), [](const auto& a, const auto& b) {
                return a.bucket_index < b.bucket_index ||
                    (a.bucket_index == b.bucket_index && a.first_instance < b.first_instance);
            });
            unsigned key = 0U;
            for (unsigned i = 0; i < p.draw_metas.size(); ++i) {
                auto& m = p.draw_metas[i];
                const auto& bounds = p.static_draws[m.bucket_cmd_base].bounds;
                if (!i || key != m.bucket_index) {
                    key = m.bucket_index;
                    const auto& asset = editor_model_assets_[key];
                    p.asset_buckets.push_back({asset.vertex_buffer.handle(), asset.index_buffer.handle(), i, 0U,
                                               bounds, asset.vertex_buffer.offset, asset.index_buffer.offset});
                } else {
                    auto& old = p.asset_buckets.back().static_bounds;
                    const auto lo = glm::min(bounds.center - bounds.extent, old.center - old.extent);
                    const auto hi = glm::max(bounds.center + bounds.extent, old.center + old.extent);
                    old = {(lo + hi) * .5F, (hi - lo) * .5F};
                }
                auto& bucket = p.asset_buckets.back();
                m.bucket_index = static_cast<unsigned>(p.asset_buckets.size() - 1U);
                m.bucket_cmd_base = bucket.cmd_base;
                ++bucket.max_cmds;
            }
        }
        p.partition_scene_revision = gpu_scene_revision_;
        p.partition_caster_revision = caster_revision_;
        p.partition_skinned_draw_revision = skinned_draw_revision_;
        ++p.meta_scene_revision;
    }

    const bool use_gpu_cull =
        p.meta_valid && !p.draw_metas.empty() && !p.asset_buckets.empty() &&
        gpu_visibility_active() && !gpu_visibility_bypassed_ &&
        frame.visibility.metadata.handle() != VK_NULL_HANDLE &&
        f.cull_set != VK_NULL_HANDLE &&
        context_->indirect_count() && context_->indirect_first_instance() &&
        p.cull_pipeline.get() != VK_NULL_HANDLE;

    // All instances may intersect every tile. Bound the dispatch before compaction
    // so no visible indices or indirect commands can disappear under heavy overlap.
    const unsigned batch_limit = use_gpu_cull
        ? std::min(SpotShadowFrame::max_cull_tiles, SpotShadowFrame::max_visible_indices / p.meta_instance_count)
        : max_spot_atlas_slots;
    unsigned cull_tile_cursor = 0U;
    bool cull_dispatched_before = false;
    const auto dispatch_gpu_cull = [&](std::span<const SpotCullTile> tiles_span) {
        const auto batch_tiles = static_cast<std::uint32_t>(tiles_span.size());
        const auto meta_count = static_cast<std::uint32_t>(p.draw_metas.size());
        const auto bucket_count = static_cast<std::uint32_t>(p.asset_buckets.size());
        if (f.uploaded_meta_revision != p.meta_scene_revision) {
            f.draw_meta_buffer.write(std::as_bytes(std::span{p.draw_metas}));
            f.uploaded_meta_revision = p.meta_scene_revision;
        }
        if (f.bound_source_buffer != frame.visibility.metadata.handle()) {
            const std::array buffers{
                VkDescriptorBufferInfo{frame.scene_instance_buffer.handle(), 0U, frame.scene_instance_buffer.size()},
                VkDescriptorBufferInfo{frame.visibility.metadata.handle(), 0U, frame.visibility.metadata.size()},
                VkDescriptorBufferInfo{f.cull_tiles.handle(), 0U, f.cull_tiles.size()},
                VkDescriptorBufferInfo{f.draw_meta_buffer.handle(), 0U, f.draw_meta_buffer.size()},
                VkDescriptorBufferInfo{f.cull_visible.handle(), 0U, f.cull_visible.size()},
                VkDescriptorBufferInfo{f.cull_indirect.handle(), 0U, f.cull_indirect.size()},
                VkDescriptorBufferInfo{f.cull_counts.handle(), 0U, f.cull_counts.size()},
            };
            std::array<VkWriteDescriptorSet, 7> writes{};
            for (std::uint32_t i = 0U; i < writes.size(); ++i) {
                writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, f.cull_set, i, 0U, 1U,
                             VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &buffers[i], nullptr};
            }
            vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(writes.size()),
                                   writes.data(), 0U, nullptr);
            f.bound_source_buffer = frame.visibility.metadata.handle();
        }
        const unsigned tile_base = cull_tile_cursor;
        f.cull_tiles.write(std::as_bytes(tiles_span),
                           VkDeviceSize{tile_base} * sizeof(SpotCullTile));
        cull_tile_cursor += batch_tiles;
        if (cull_dispatched_before) {
            constexpr auto compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            constexpr auto written = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            buffer_barrier(cmd, f.cull_visible.handle(),
                           compute | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, written | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT | compute, VK_ACCESS_2_TRANSFER_WRITE_BIT | written);
            buffer_barrier(cmd, f.cull_counts.handle(),
                           compute | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, written | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                           VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            buffer_barrier(cmd, f.cull_indirect.handle(),
                           compute | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, written | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT,
                           compute, written);
        }
        cull_dispatched_before = true;
        vkCmdFillBuffer(cmd, f.cull_visible.handle(), 0U, sizeof(std::uint32_t), 0U);
        vkCmdFillBuffer(cmd, f.cull_counts.handle(), 0U,
                        VkDeviceSize{batch_tiles} * bucket_count * sizeof(std::uint32_t), 0U);
        buffer_barrier(cmd, f.cull_visible.handle(),
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        buffer_barrier(cmd, f.cull_counts.handle(),
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                       VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.cull_pipeline.get());
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.cull_layout.get(),
                                0U, 1U, &f.cull_set, 0U, nullptr);
        const std::array<std::uint32_t, 5> push_counts{
            meta_count, batch_tiles, bucket_count, SpotShadowFrame::max_visible_indices, tile_base};
        vkCmdPushConstants(cmd, p.cull_layout.get(), VK_SHADER_STAGE_COMPUTE_BIT,
                           0U, sizeof(push_counts), push_counts.data());
        vkCmdDispatch(cmd, meta_count, batch_tiles, 1U);
        buffer_barrier(cmd, f.cull_visible.handle(),
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        buffer_barrier(cmd, f.cull_indirect.handle(),
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        buffer_barrier(cmd, f.cull_counts.handle(),
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    };

    const auto draw_indirect_for_tile = [&](const SpotShadowSet::Light& lamp, const SpotReceiver& receiver,
                                            std::uint32_t batch_tile_idx) {
        const auto meta_count = static_cast<std::uint32_t>(p.draw_metas.size());
        const auto bucket_count = static_cast<std::uint32_t>(p.asset_buckets.size());
        const VkDeviceSize cmd_base_tile =
            VkDeviceSize{batch_tile_idx} * meta_count * sizeof(VkDrawIndexedIndirectCommand);
        const VkDeviceSize count_base_tile =
            VkDeviceSize{batch_tile_idx} * bucket_count * sizeof(std::uint32_t);
        for (std::uint32_t b = 0U; b < bucket_count; ++b) {
            const auto& bucket = p.asset_buckets[b];
            if (!intersects_spot(lamp, bucket.static_bounds) ||
                !receiver.accepts(bucket.static_bounds, glm::vec3(lamp.position_range))) continue;
            // Adjacent buckets may share a buffer but address distinct ranges.
            vkCmdBindVertexBuffers(cmd, 0U, 1U, &bucket.vertex, &bucket.vertex_base);
            vkCmdBindIndexBuffer(cmd, bucket.index, bucket.index_base, VK_INDEX_TYPE_UINT32);
            vkCmdDrawIndexedIndirectCount(
                cmd,
                f.cull_indirect.handle(),
                cmd_base_tile + VkDeviceSize{bucket.cmd_base} * sizeof(VkDrawIndexedIndirectCommand),
                f.cull_counts.handle(),
                count_base_tile + VkDeviceSize{b} * sizeof(std::uint32_t),
                bucket.max_cmds,
                sizeof(VkDrawIndexedIndirectCommand));
        }
    };

    constexpr auto tests =
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;

    const bool static_scene_changed =
        !p.static_depth_initialized || p.static_scene_revision != gpu_scene_revision_ ||
        p.static_caster_revision != caster_revision_;
    if (split && static_scene_changed) {
        p.static_slot_valid.fill(0U);
    }

    // Track which stationary tiles need a static bake. Moving tiles bypass static_depth completely.
    p.stale_layers.assign(tile_count, 0U);
    bool any_static_bake = false;
    if (split) {
        std::fill(p.static_slot_valid.begin() + tile_count, p.static_slot_valid.end(), std::uint8_t{0});
        for (unsigned i = 0U; i < tile_count; ++i) {
            const auto& tile = f.tiles[i];
            if (tile.moving) {
                p.static_slot_valid[i] = 0U;
                continue;
            }
            const bool stale = !p.static_slot_valid[i] ||
                               !f.spots.lights[i].same_projection(p.static_lights[i]) ||
                               !tile.same_rect(p.static_tiles[i]);
            if (stale) {
                p.stale_layers[i] = 1U;
                any_static_bake = true;
            }
        }
    }

    // Reuse the dynamic caster list for dirty rectangles and direct instanced draws.
    p.raster_draws.clear();
    p.casters.clear();
    for (const auto& entry : p.dynamic_draws) {
        const auto& draw = editor_model_draws_[entry.draw_index];
        const auto& asset = editor_model_assets_[draw.asset_index];
        const auto& mesh = asset.submeshes[draw.submesh_index];
        const auto& skinned = skinned_vertex_pool_[skinning_pool_parity_];
        const auto vertices = draw.uses_skinned_pool
            ? ModelBufferRange{skinned.handle(), 0, skinned.size()} : asset.vertex_buffer;
        if (!vertices || (VkDeviceSize(draw.vertex_offset) + asset.vertex_count) * model_vertex_stride_ > vertices.size())
            continue;
        unsigned first = 0, count = 0;
        select_lod_range(draw, mesh, first, count);
        if (!count || (VkDeviceSize(first) + count) * 4 > asset.index_buffer.size()) continue;
        const auto draw_pose = mesh.morph.flags ? 0U : pose_revision_for(draw);
        for (auto src = draw.first_instance; src < draw.first_instance + draw.instance_count; ++src) {
            const auto& inst = editor_scene_instances_[src];
            const auto id = scene_metadata_[src].id;
            const auto m = id && runtime_transforms_.contains(id) ? runtime_transforms_.current(id)
                : TransformRows{inst.model_row_0, inst.model_row_1, inst.model_row_2};
            const auto bounds = src < visibility_sources_.size()
                ? Bounds{glm::vec3(visibility_sources_[src].center), glm::vec3(visibility_sources_[src].extent)}
                : scene_metadata_[src].local_bounds;
            const Bounds caster = transform_bounds(bounds, m.x, m.y, m.z);
            if (!f.overlaps(caster)) continue;
            const auto slot = scene_metadata_[src].morph_slot;
            const auto pose = mesh.morph.flags
                ? std::bit_cast<std::uint32_t>(std::clamp(morph_weights_[mesh.morph.channel()-1U] *
                    (slot ? morph_factors_[slot-1U].x : 1.F), 0.F, 1.F))
                : draw_pose;
            p.casters.push_back({entry.order, src, entry.draw_index, first, count, draw.vertex_offset,
                                 pose, caster, {m.x, m.y, m.z}});
            p.raster_draws.push_back({vertices.handle(), asset.index_buffer.handle(), first, count,
                                      caster, draw.vertex_offset, src, vertices.offset, asset.index_buffer.offset});
        }
    }

    const auto dyn_parts = static_cast<unsigned>(p.casters.size());
    const bool force_full_reset = !f.depth_initialized || f.static_caster_revision != caster_revision_;
    p.dirty_rects.resize(tile_count);
    f.depth_cache.update_atlas(
        f.spots, std::span(f.tiles).first(tile_count), gpu_scene_revision_,
        std::span(p.casters).first(dyn_parts), std::span(p.dirty_rects).first(tile_count),
        force_full_reset);
    f.static_caster_revision = caster_revision_;
    f.versions = versions;

    // Stationary tiles whose static snapshot just baked must also restore + apply dynamic casters.
    bool any_live_dirty = false;
    for (unsigned i = 0U; i < tile_count; ++i) {
        if (split && p.stale_layers[i]) {
            p.dirty_rects[i].set_full(f.tiles[i].size);
        }
        auto& receiver = p.receivers[i];
        receiver = {};
        if (f.tiles[i].moving && f.depth_initialized) {
            receiver = spot_receiver(f.spots.lights[i], f.tiles[i].size, lighting_uniforms_.camera_view,
                                     glm::vec2(lighting_uniforms_.cluster_projection),
                                     {lighting_uniforms_.cluster_viewport.z, lighting_uniforms_.cluster_viewport.w});
            p.dirty_rects[i].clear();
            p.dirty_rects[i].include(receiver.region);
        } else if (!split && !p.dirty_rects[i].empty()) {
            p.dirty_rects[i].set_full(f.tiles[i].size);
        }
        if (!p.dirty_rects[i].empty()) any_live_dirty = true;
    }

    if (!any_static_bake && !any_live_dirty) {
        stamp(0);
        stamp(1);
        return;
    }

    stamp(0);

    const auto draw_static = [&](const SpotShadowSet::Light& lamp, const SpotReceiver& receiver) {
        unsigned last_asset = UINT32_MAX;
        for (const auto& range : p.static_draws) {
            if (!intersects_spot(lamp, range.bounds) ||
                !receiver.accepts(range.bounds, glm::vec3(lamp.position_range))) continue;
            const auto& draw = editor_model_draws_[range.draw_index];
            const auto& asset = editor_model_assets_[draw.asset_index];
            unsigned instances = 0U;
            const auto flush = [&](unsigned end) {
                if (!instances) return;
                if (draw.asset_index != last_asset) {
                    last_asset = draw.asset_index;
                    const auto vb = asset.vertex_buffer.handle();
                    vkCmdBindVertexBuffers(cmd, 0, 1, &vb, &asset.vertex_buffer.offset);
                    vkCmdBindIndexBuffer(cmd, asset.index_buffer.handle(), asset.index_buffer.offset, VK_INDEX_TYPE_UINT32);
                }
                vkCmdDrawIndexed(cmd, range.index_count, instances, range.first_index, draw.vertex_offset, end - instances);
                instances = 0;
            };
            const unsigned end = range.first_instance + range.instance_count;
            for (unsigned src = range.first_instance; src < end; ++src) {
                if (range.instance_count == 1U || (intersects_spot(lamp, world_bounds_[src]) &&
                    receiver.accepts(world_bounds_[src], glm::vec3(lamp.position_range)))) ++instances;
                else flush(src);
            }
            flush(end);
        }
    };

    // 1. Single-pass Static 2D Atlas Bake for newly stale stationary tiles only.
    if (split && any_static_bake) {
        p.cull_tile_scratch.clear();
        p.cull_slot_scratch.clear();
        for (unsigned i = 0U; i < tile_count; ++i) {
            if (!p.stale_layers[i]) continue;
            p.cull_slot_scratch.push_back(i);
            p.cull_tile_scratch.push_back(make_cull_tile(f.spots.lights[i], p.receivers[i]));
        }
        const auto total_static = static_cast<unsigned>(p.cull_slot_scratch.size());
        bool first_static = !p.static_depth_initialized;
        for (unsigned batch_start = 0U; batch_start < total_static; batch_start += batch_limit) {
            const unsigned batch_count = std::min(batch_limit, total_static - batch_start);
            if (use_gpu_cull) {
                dispatch_gpu_cull(std::span(p.cull_tile_scratch).subspan(batch_start, batch_count));
            }
            const auto static_barrier_in = make_depth_barrier(
                p.static_depth.image(),
                first_static ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                first_static ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                first_static ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                tests,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            const VkDependencyInfo dep_in{
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .imageMemoryBarrierCount = 1U,
                .pImageMemoryBarriers = &static_barrier_in,
            };
            vkCmdPipelineBarrier2(cmd, &dep_in);

            VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            attachment.imageView = p.static_depth.view();
            attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            attachment.loadOp = first_static ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.clearValue.depthStencil = {0.F, 0};
            VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
            rendering.renderArea = {{0, 0}, {atlas_edge, atlas_edge}};
            rendering.layerCount = 1;
            rendering.pDepthAttachment = &attachment;

            vkCmdBeginRendering(cmd, &rendering);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.depth_pipeline.get());
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.depth_layout.get(),
                                    0U, 1U, &f.depth_set, 0U, nullptr);
            vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);

            for (unsigned b = 0U; b < batch_count; ++b) {
                const unsigned slot = p.cull_slot_scratch[batch_start + b];
                const auto& tile = f.tiles[slot];
                const auto& lamp = f.spots.lights[slot];
                const VkRect2D tile_rect{{tile.x, tile.y}, {tile.size, tile.size}};
                if (!first_static) {
                    const VkClearAttachment clear{
                        .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
                        .colorAttachment = 0U,
                        .clearValue = {.depthStencil = {0.F, 0U}},
                    };
                    const VkClearRect clear_rect{tile_rect, 0U, 1U};
                    vkCmdClearAttachments(cmd, 1U, &clear, 1U, &clear_rect);
                }
                const VkViewport vp{float(tile.x), float(tile.y), float(tile.size), float(tile.size), 0.F, 1.F};
                vkCmdSetViewport(cmd, 0U, 1U, &vp);
                vkCmdSetScissor(cmd, 0U, 1U, &tile_rect);
                SpotProjection(lamp, morph_weights_, use_gpu_cull).bind(cmd, p.depth_layout.get());
                if (use_gpu_cull) {
                    draw_indirect_for_tile(lamp, p.receivers[slot], b);
                } else {
                    draw_static(lamp, p.receivers[slot]);
                }
            }
            vkCmdEndRendering(cmd);

            const auto static_barrier_out = make_depth_barrier(
                p.static_depth.image(),
                VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            const VkDependencyInfo dep_out{
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                .imageMemoryBarrierCount = 1U,
                .pImageMemoryBarriers = &static_barrier_out,
            };
            vkCmdPipelineBarrier2(cmd, &dep_out);
            first_static = false;
        }
        p.static_depth_initialized = true;
        p.static_scene_revision = gpu_scene_revision_;
        p.static_caster_revision = caster_revision_;
        for (unsigned i = 0U; i < tile_count; ++i) {
            if (!p.stale_layers[i]) continue;
            p.static_lights[i] = f.spots.lights[i];
            p.static_tiles[i] = f.tiles[i];
            p.static_slot_valid[i] = 1U;
        }
    }

    if (p.reported_size != atlas_edge || p.reported_gpu != use_gpu_cull) {
        std::clog << "Spot 2D atlas " << atlas_edge << "x" << atlas_edge << " tiles " << tile_count
                  << " cull " << (use_gpu_cull ? "hybrid" : "cpu")
                  << " static " << (split ? "split" : "unified")
                  << " ranges " << p.static_draws.size() << " buckets " << p.asset_buckets.size()
                  << " metas " << p.draw_metas.size() << " batch " << batch_limit << '\n';
        p.reported_gpu = use_gpu_cull;
        p.reported_size = atlas_edge;
    }

    // 2. Single-pass Live 2D Atlas Update (stationary dirty rects + moving tiles).
    p.cull_tile_scratch.clear();
    p.cull_slot_scratch.clear();
    for (unsigned i = 0U; i < tile_count; ++i) {
        if (p.dirty_rects[i].empty() || (split && !f.tiles[i].moving)) continue;
        p.cull_slot_scratch.push_back(i);
        p.cull_tile_scratch.push_back(make_cull_tile(f.spots.lights[i], p.receivers[i]));
    }
    // Keep full updates first. Cached lights only need direct draws into dirty
    // rectangles, so they do not consume GPU workgroups or indirect commands.
    const auto direct_count = static_cast<unsigned>(p.cull_slot_scratch.size());
    if (split) {
        for (unsigned i = 0U; i < tile_count; ++i) {
            if (!f.tiles[i].moving && !p.dirty_rects[i].empty()) p.cull_slot_scratch.push_back(i);
        }
    }
    const auto total_live = static_cast<unsigned>(p.cull_slot_scratch.size());
    bool first_live = !f.depth_initialized;
    for (unsigned batch_start = 0U; batch_start < total_live;) {
        // The final batch also handles every cached tile, even for a CPU-only update.
        const unsigned remaining = direct_count - std::min(batch_start, direct_count);
        const unsigned batch_count = remaining > batch_limit ? batch_limit : total_live - batch_start;
        if (use_gpu_cull && remaining) {
            dispatch_gpu_cull(std::span(p.cull_tile_scratch).subspan(batch_start, std::min(remaining, batch_limit)));
        }

        const auto live_barrier_in = make_depth_barrier(
            f.depth.image(),
            first_live ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            first_live ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            first_live ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            tests,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        const VkDependencyInfo dep_in{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1U,
            .pImageMemoryBarriers = &live_barrier_in,
        };
        vkCmdPipelineBarrier2(cmd, &dep_in);

        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageView = f.depth.view();
        attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        attachment.loadOp = first_live ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        attachment.clearValue.depthStencil = {0.F, 0};
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea = {{0, 0}, {atlas_edge, atlas_edge}};
        rendering.layerCount = 1;
        rendering.pDepthAttachment = &attachment;

        vkCmdBeginRendering(cmd, &rendering);

        // Pass A: Restore static depth into dirty rectangles of stationary tiles.
        if (split) {
            bool restore_bound = false;
            for (unsigned b = 0U; b < batch_count; ++b) {
                const unsigned slot = p.cull_slot_scratch[batch_start + b];
                const auto& tile = f.tiles[slot];
                if (tile.moving) continue;
                const auto& dirty = p.dirty_rects[slot];
                if (!restore_bound) {
                    const VkViewport full_vp{0.F, 0.F, float(atlas_edge), float(atlas_edge), 0.F, 1.F};
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.restore_pipeline.get());
                    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.restore_layout.get(),
                                            0U, 1U, &p.restore_descriptor_set, 0U, nullptr);
                    vkCmdSetViewport(cmd, 0U, 1U, &full_vp);
                    restore_bound = true;
                }
                for (unsigned r = 0U; r < dirty.count; ++r) {
                    const auto rect = dirty.rects[r];
                    if (rect.empty()) continue;
                    const VkRect2D scissor{
                        {tile.x + static_cast<int>(rect.left), tile.y + static_cast<int>(rect.top)},
                        {rect.right - rect.left, rect.bottom - rect.top}};
                    vkCmdSetScissor(cmd, 0U, 1U, &scissor);
                    vkCmdDraw(cmd, 3U, 1U, 0U, 0U);
                }
            }
        }

        // Pass B: Render dynamic casters into stationary dirty rects, and all casters into moving tiles.
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.depth_pipeline.get());
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.depth_layout.get(),
                                0U, 1U, &f.depth_set, 0U, nullptr);
        vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);

        for (unsigned b = 0U; b < batch_count; ++b) {
            const unsigned slot = p.cull_slot_scratch[batch_start + b];
            const auto& tile = f.tiles[slot];
            const auto& lamp = f.spots.lights[slot];
            const auto& dirty = p.dirty_rects[slot];
            const bool full_direct = tile.moving || !split;
            const VkViewport vp{float(tile.x), float(tile.y), float(tile.size), float(tile.size), 0.F, 1.F};
            vkCmdSetViewport(cmd, 0U, 1U, &vp);
            if (full_direct) {
                const auto rect = dirty.rects[0];
                const VkRect2D tile_rect{
                    {tile.x + static_cast<int>(rect.left), tile.y + static_cast<int>(rect.top)},
                    {rect.right - rect.left, rect.bottom - rect.top}};
                if (!first_live) {
                    const VkClearAttachment clear{
                        .aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
                        .colorAttachment = 0U,
                        .clearValue = {.depthStencil = {0.F, 0U}},
                    };
                    const VkClearRect clear_rect{tile_rect, 0U, 1U};
                    vkCmdClearAttachments(cmd, 1U, &clear, 1U, &clear_rect);
                }
                vkCmdSetScissor(cmd, 0U, 1U, &tile_rect);
                SpotProjection(lamp, morph_weights_, use_gpu_cull).bind(cmd, p.depth_layout.get());
                if (use_gpu_cull) draw_indirect_for_tile(lamp, p.receivers[slot], b);
                else draw_static(lamp, p.receivers[slot]);
            }

            p.layer_dynamic_draws.clear();
            for (unsigned d = 0U; d < dyn_parts; ++d) {
                const auto& bounds = p.raster_draws[d].bounds;
                if (!intersects_spot(lamp, bounds) ||
                    !p.receivers[slot].accepts(bounds, glm::vec3(lamp.position_range))) continue;
                const auto region = spot_region(lamp, bounds, tile.size);
                if (dirty.intersects(region)) p.layer_dynamic_draws.push_back({d, region});
            }
            if (!p.layer_dynamic_draws.empty()) {
                SpotProjection(lamp, morph_weights_).bind(cmd, p.depth_layout.get());
                VkBuffer last_v{}, last_i{};
                VkDeviceSize last_vertex_base{}, last_index_base{};
                for (unsigned r = 0U; r < dirty.count; ++r) {
                    const auto rect = dirty.rects[r];
                    if (rect.empty()) continue;
                    const VkRect2D scissor{
                        {tile.x + static_cast<int>(rect.left), tile.y + static_cast<int>(rect.top)},
                        {rect.right - rect.left, rect.bottom - rect.top}};
                    vkCmdSetScissor(cmd, 0U, 1U, &scissor);
                    unsigned first = 0, count = 0, source = 0, instances = 0;
                    int vertex_offset = 0;
                    const auto flush = [&] {
                        if (instances) vkCmdDrawIndexed(cmd, count, instances, first, vertex_offset, source);
                        instances = 0;
                    };
                    for (const auto& item : p.layer_dynamic_draws) {
                        if (!rect.intersects(item.region)) continue;
                        const auto& draw = p.raster_draws[item.draw_pos];
                        if (instances && last_v == draw.vertex && last_i == draw.index &&
                            last_vertex_base == draw.vertex_base && last_index_base == draw.index_base &&
                            first == draw.first && count == draw.count && vertex_offset == draw.offset &&
                            source + instances == draw.source) {
                            ++instances;
                            continue;
                        }
                        flush();
                        if (draw.vertex != last_v || last_vertex_base != draw.vertex_base) {
                            last_v = draw.vertex;
                            last_vertex_base = draw.vertex_base;
                            vkCmdBindVertexBuffers(cmd, 0U, 1U, &last_v, &last_vertex_base);
                        }
                        if (draw.index != last_i || last_index_base != draw.index_base) {
                            last_i = draw.index;
                            last_index_base = draw.index_base;
                            vkCmdBindIndexBuffer(cmd, last_i, last_index_base, VK_INDEX_TYPE_UINT32);
                        }
                        first = draw.first;
                        count = draw.count;
                        vertex_offset = draw.offset;
                        source = draw.source;
                        instances = 1;
                    }
                    flush();
                }
            }
        }
        vkCmdEndRendering(cmd);

        const auto live_barrier_out = make_depth_barrier(
            f.depth.image(),
            VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            tests, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        const VkDependencyInfo dep_out{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .imageMemoryBarrierCount = 1U,
            .pImageMemoryBarriers = &live_barrier_out,
        };
        vkCmdPipelineBarrier2(cmd, &dep_out);
        batch_start += batch_count;
        first_live = false;
    }

    f.depth_initialized = true;
    // Restore set 2 (lighting) on the main graphics pipeline layout since
    // spot depth / restore layouts are incompatible with pipeline_layout_.
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                            2U, 1U, &frame.lighting_descriptor_set, 0U, nullptr);
    stamp(1);
}

} // namespace nane
