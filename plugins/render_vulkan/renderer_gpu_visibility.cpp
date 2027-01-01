#include "vulkan_renderer.hpp"
#include "shadow_coverage.hpp"
#include <SDL3/SDL_stdinc.h>
#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstring>
#include <limits>

namespace nane {
namespace {
constexpr VkDeviceSize metadata_offset = 0;
constexpr VkDeviceSize group_staging_offset(std::uint32_t source_capacity) {
    // Optional camera-only policy words follow the packed source array.
    return VkDeviceSize{source_capacity} * (sizeof(VisibilitySource) + sizeof(std::uint32_t));
}
constexpr VkDeviceSize group_buffer_bytes(std::uint32_t source_capacity, bool skin_ranges) {
    const auto group_bytes = sizeof(VisibilityGroup) + (skin_ranges ? sizeof(ShadowIndexRange) : 0U);
    const auto groups = VkDeviceSize{source_capacity} + builtin_visibility_groups;
    return groups * group_bytes + (groups + source_capacity) * sizeof(std::uint32_t);
}
constexpr VkDeviceSize shadow_bytes_per_group = 4ULL * model_lod_count * sizeof(VkDrawIndexedIndirectCommand);
constexpr VkDeviceSize cluster_feedback_bytes = cluster_counters * sizeof(std::uint32_t);
constexpr VkDeviceSize hlod_feedback_offset = visibility_header_bytes + cluster_feedback_bytes;
constexpr VkDeviceSize coverage_offset = hlod_feedback_offset + hlod_counters * sizeof(std::uint32_t);
constexpr VkDeviceSize initial_shadow_bytes = builtin_visibility_groups * shadow_bytes_per_group;
// One counter word per source and LOD. A short group packs its sixteen
// bins into this space. The scatter header carries a 21-bit command index.
static_assert((max_scene_draw_capacity + builtin_visibility_groups) * model_lod_count <= (1U << 21U));
constexpr std::size_t bin_counts_offset(std::size_t sources) {
    return 5ULL * model_lod_count * sources;
}
constexpr std::size_t scratch_offset(std::size_t sources) {
    return bin_counts_offset(sources) + model_lod_count * sources;
}

// Two disjoint tails in indices[] after classification scratch. One word
// per group for the camera and one for all four shadow cascades.
constexpr std::size_t feedback_words(std::size_t capacity, bool shadow) {
    return scratch_offset(capacity) + 4ULL * capacity +
        (shadow ? capacity + builtin_visibility_groups : 0U);
}
static_assert(feedback_words(max_scene_draw_capacity, true) <= (UINT32_MAX >> 4U));
static_assert(4 * model_lod_count + 4 <= 32);
constexpr VkDeviceSize feedback_offset(std::size_t capacity, bool shadow) {
    return visibility_header_bytes + feedback_words(capacity, shadow) * sizeof(std::uint32_t);
}
constexpr VkDeviceSize feedback_bytes(std::size_t groups) {
    return VkDeviceSize{groups} * sizeof(std::uint32_t);
}

// Enclose the old silhouette in the image that supplied the depth samples.
// Use homogeneous intervals so even a box straddling the eye plane is safe.
void invalidate_hiz_bounds(HizHistoryMask& rows, const glm::mat4& projection,
                           const Bounds& bounds, glm::vec2 guard) noexcept {
    const auto extent = bounds.extent + glm::vec3(.001F);
    const auto clip = projection * glm::vec4(bounds.center, 1.F);
    const auto radius = glm::abs(projection[0]) * extent.x + glm::abs(projection[1]) * extent.y +
                        glm::abs(projection[2]) * extent.z;
    const auto a = clip - radius, b = clip + radius;
    const auto finite = [](glm::vec4 v) noexcept {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::isfinite(v.w);
    };
    if (!finite(a) || !finite(b)) {
        rows.fill(UINT32_MAX);
        return;
    }
    if (b.w <= 0.F) return;
    // When w crosses zero, each side facing the eye can extend to the
    // corresponding image edge. Never divide by a non-positive w.
    const glm::vec2 lo = a.w > 0.F ? glm::min(glm::vec2(a) / a.w, glm::vec2(a) / b.w)
        : glm::mix(glm::vec2(a) / b.w, glm::vec2(-1), glm::lessThan(glm::vec2(a), glm::vec2(0)));
    const glm::vec2 hi = a.w > 0.F ? glm::max(glm::vec2(b) / a.w, glm::vec2(b) / b.w)
        : glm::mix(glm::vec2(b) / b.w, glm::vec2(1), glm::greaterThan(glm::vec2(b), glm::vec2(0)));
    const auto low = lo * .5F + .5F - guard, high = hi * .5F + .5F + guard;
    if (glm::any(glm::lessThan(high, glm::vec2(0))) || glm::any(glm::greaterThan(low, glm::vec2(1)))) return;
    const auto cell = [](glm::vec2 uv) { return glm::uvec2(glm::clamp(uv * 32.F, 0.F, 31.F)); };
    const auto first = cell(low), last = cell(high);
    assert(first.x < 32 && last.x < 32 && last.y < rows.size());
    const auto bits = (UINT32_MAX << first.x) & (UINT32_MAX >> (31U - last.x));
    for (unsigned y = first.y; y <= last.y; ++y) rows[y] |= bits;
}

VisibilityGroup model_visibility_group(
    const std::array<std::uint32_t, model_lod_count>& counts,
    const std::array<std::uint32_t, model_lod_count>& firsts,
    const std::array<float, model_lod_count>& errors, bool base_only) noexcept {
    VisibilityGroup group{};
    for (std::size_t i = 0; i < (base_only ? 1U : model_lod_count); ++i) {
        group.counts[i] = counts[i];
        group.firsts[i] = firsts[i];
        group.errors[i] = std::isfinite(errors[i]) ? errors[i] : (counts[i] ? 0.0F : -1.0F);
    }
    return group;
}

void barrier(VkCommandBuffer command, VkBuffer buffer, VkPipelineStageFlags2 src,
             VkAccessFlags2 src_access, VkPipelineStageFlags2 dst, VkAccessFlags2 dst_access,
             VkDeviceSize offset = 0, VkDeviceSize size = VK_WHOLE_SIZE) {
    const VkBufferMemoryBarrier2 b{.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
                                   .srcStageMask = src,
                                   .srcAccessMask = src_access,
                                   .dstStageMask = dst,
                                   .dstAccessMask = dst_access,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .buffer = buffer,
                                   .offset = offset,
                                   .size = size};
    const VkDependencyInfo info{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                .bufferMemoryBarrierCount = 1,
                                .pBufferMemoryBarriers = &b};
    vkCmdPipelineBarrier2(command, &info);
}

void image_barrier(VkCommandBuffer command, VkImage image, VkImageAspectFlags aspect,
                   VkImageLayout old_layout, VkImageLayout new_layout, VkPipelineStageFlags2 src,
                   VkAccessFlags2 src_access, VkPipelineStageFlags2 dst, VkAccessFlags2 dst_access,
                   std::uint32_t base_mip = 0U,
                   std::uint32_t level_count = VK_REMAINING_MIP_LEVELS) {
    const VkImageMemoryBarrier2 b{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                  .srcStageMask = src,
                                  .srcAccessMask = src_access,
                                  .dstStageMask = dst,
                                  .dstAccessMask = dst_access,
                                  .oldLayout = old_layout,
                                  .newLayout = new_layout,
                                  .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                  .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                  .image = image,
                                  .subresourceRange = {.aspectMask = aspect,
                                                       .baseMipLevel = base_mip,
                                                       .levelCount = level_count,
                                                       .baseArrayLayer = 0U,
                                                       .layerCount = 1U}};
    const VkDependencyInfo info{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                .imageMemoryBarrierCount = 1U,
                                .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(command, &info);
}

struct HizPushConstants {
    glm::uvec2 src_size{};
    glm::uvec2 dst_size{};
};
static_assert(sizeof(HizPushConstants) == 16);
} // namespace

void VulkanRenderer::draw_meshlets(VkCommandBuffer command, const GpuVisibilityFrame& frame,
                                  const EditorModelDraw& draw, std::size_t draw_index,
                                  bool single_lod, std::size_t lod_band) {
    const auto& asset = editor_model_assets_[draw.asset_index];
    const auto& part = asset.submeshes[draw.submesh_index];
    const auto tail = visibility_commands_.size() * sizeof(VkDrawIndexedIndirectCommand);
    struct MeshPush {
        VkDeviceAddress vertices, topology;
        std::array<std::uint32_t, model_lod_count> first_words;
        std::uint32_t first_instance, instance_stride, vertex_stride_words, first_lod;
        VkDeviceAddress frustum;
        std::array<std::uint32_t, model_lod_count> counts{};
        unsigned single_sided{};
    } push{asset.vertex_address, asset.meshlet_address, {}, draw.first_instance,
           static_cast<std::uint32_t>(scene_metadata_.size()), static_cast<std::uint32_t>(model_vertex_stride_ / 4U), 0U};
    static_assert(offsetof(MeshPush, counts) == 64 && sizeof(MeshPush) <= 112 && model_lod_count == 6);
    push.single_sided = !(draw.coverage & material_coverage_two_sided_bit);
    for (unsigned i = 0; i < model_lod_count; ++i) push.counts[i] = part.meshlet_lods[i].count;
    if (visibility_settings_.frustum && !part.morph.flags && !(draw.coverage & material_grass_wind_bit) &&
        part.material.model != MaterialModel::gpu_grass && part.material.model != MaterialModel::strand_hair)
        push.frustum = frame.mesh_view_address;
    for (std::size_t lod = 0; lod < model_lod_count; ++lod)
        push.first_words[lod] = part.meshlet_lods[lod].first_word;
    auto first = single_lod ? lod_band : 0U;
    auto end = single_lod ? first + 1U : model_lod_count;
    while (first < end && !part.meshlet_lods[first].count) ++first;
    while (end > first && !part.meshlet_lods[end-1].count) --end;
    while (first < end) {
        const auto count = context_->multi_draw_indirect() ? static_cast<unsigned>(end - first) : 1U;
        push.first_lod = static_cast<unsigned>(first);
        // The shadow matrix and mesh constants reuse offset 16 in the shared graphics layout.
        vkCmdPushConstants(command, pipeline_layout_, mesh_stages() | VK_SHADER_STAGE_VERTEX_BIT |
            VK_SHADER_STAGE_FRAGMENT_BIT, 16U, use_tasks_ ? static_cast<unsigned>(sizeof(push)) : 64U, &push);
        const auto slot = (draw_index + 2U) * model_lod_count + first;
        vkCmdDrawMeshTasksIndirectEXT(command, frame.indirect.handle(), tail + slot * sizeof(VkDrawMeshTasksIndirectCommandEXT),
                                      count, sizeof(VkDrawMeshTasksIndirectCommandEXT));
        ++mesh_draws_;
        if (asset.meshlet_terrain) ++mesh_terrain_draws_;
        first += count;
    }
}

void VulkanRenderer::create_gpu_visibility() {
    if (!authored_scene_enabled_) {
        return;
    }
    const auto source_capacity = scene_draw_capacity_;
    const auto group_capacity = static_cast<std::size_t>(source_capacity) + builtin_visibility_groups;
    const auto command_stride = sizeof(VkDrawIndexedIndirectCommand) +
        (mesh_shader_mode_ == MeshShaderMode::off ? 0U : sizeof(VkDrawMeshTasksIndirectCommandEXT));
    const VkDeviceSize command_capacity = group_capacity * model_lod_count * command_stride;
    const auto groups_offset = group_staging_offset(source_capacity);
    const auto group_bytes = group_buffer_bytes(source_capacity, enable_skin_shadow_lod_);
    const auto commands_offset = groups_offset + group_bytes;
    const auto feedback_capacity = (profile_content_ || detail_feedback_) ? feedback_bytes(group_capacity) : 0U;
    const VkDeviceSize visible_capacity = feedback_offset(source_capacity, false) + 2U * feedback_capacity;
    // CPU visibility uses the same vertex indirection without requiring the
    // optional compute/indirect-draw features below.
    for (auto &frame : frames_) {
        frame.visibility.visible.create(
            *context_, visible_capacity,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "frame visible instance indices");
    }
    const auto &limits = context_->properties().limits;
    if (!context_->indirect_first_instance() || limits.maxPerStageDescriptorStorageBuffers < 6 ||
        limits.maxDescriptorSetStorageBuffers < 6 || limits.maxComputeWorkGroupInvocations < 128 ||
        limits.maxComputeWorkGroupSize[0] < 128 ||
        limits.maxComputeWorkGroupCount[0] < (source_capacity + 127) / 128) {
        cluster_lod_enabled_ = false;
        return;
    }
    visibility_sources_.reserve(source_capacity);
    visibility_fades_.reserve(source_capacity);
    visibility_groups_.reserve(group_capacity);
    if (enable_skin_shadow_lod_) skin_shadow_ranges_.reserve(group_capacity);
    visibility_commands_.reserve(group_capacity * model_lod_count);
    record_copies_.reserve(source_capacity);
    node_record_heads_.resize(max_scene_nodes, UINT32_MAX);
    node_record_next_.reserve(source_capacity);
    const auto device_buffer = [this](GpuBuffer &buffer, VkDeviceSize size,
                                      VkBufferUsageFlags usage, const char *name) {
        buffer.create(*context_, size, usage, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, name);
    };
    const auto mapped_buffer = [this](GpuBuffer &buffer, VkDeviceSize size,
                                      VkBufferUsageFlags usage, const char *name,
                                      bool readback = false) {
        buffer.create(*context_, size, usage, VMA_MEMORY_USAGE_AUTO,
                      VMA_ALLOCATION_CREATE_MAPPED_BIT |
                          (readback ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT
                                    : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT),
                      name);
    };
    constexpr auto storage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    device_buffer(visibility_lod_history_, VkDeviceSize{source_capacity} * 16U, storage, "visibility LOD history");
    hiz_fallback_.create_sampled(*context_, 1U, 1U, VK_FORMAT_R32_SFLOAT, VK_FILTER_NEAREST,
                                 VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, "Hi-Z fallback pyramid");
    hiz_fallback_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;

    std::array<VkDescriptorSetLayoutBinding, 8> bindings{};
    for (unsigned i = 0; i < 7U; ++i) {
        bindings[i] = {.binding = i,
                       .descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                       .descriptorCount = 1,
                       .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    }
    bindings[7] = {.binding = 7U,
                   .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                   .descriptorCount = 1U,
                   .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    const VkDescriptorSetLayoutCreateInfo layout{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<std::uint32_t>(bindings.size()),
        .pBindings = bindings.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(), &layout, nullptr,
        visibility_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    const auto set_layout = visibility_layout_.get();
    const VkPipelineLayoutCreateInfo pipeline_layout{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1,
        .pSetLayouts = &set_layout};
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(), &pipeline_layout, nullptr,
        visibility_pipeline_layout_.put(context_->device(), vkDestroyPipelineLayout)));
    const auto shader = load_shader("scene_visibility.comp.spv");
    const auto binned_shader = load_shader("scene_visibility_binned.comp.spv");
    const auto prefix_shader = load_shader("scene_visibility_prefix.comp.spv");
    const auto scatter_shader = load_shader("scene_visibility_scatter.comp.spv");
    const VkComputePipelineCreateInfo pipeline{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = shader.get(),
                  .pName = "main"},
        .layout = visibility_pipeline_layout_.get()};
    const VkComputePipelineCreateInfo binned_pipeline{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = binned_shader.get(),
                  .pName = "main"},
        .layout = visibility_pipeline_layout_.get()};
    const VkComputePipelineCreateInfo prefix_pipeline{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = prefix_shader.get(),
                  .pName = "main"},
        .layout = visibility_pipeline_layout_.get()};
    const VkComputePipelineCreateInfo scatter_pipeline{
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = scatter_shader.get(),
                  .pName = "main"},
        .layout = visibility_pipeline_layout_.get()};
    VK_CHECK(
        vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &pipeline, nullptr,
                                 visibility_pipeline_.put(context_->device(), vkDestroyPipeline)));
    VK_CHECK(vkCreateComputePipelines(
        context_->device(), pipeline_cache_, 1, &binned_pipeline, nullptr,
        visibility_binned_pipeline_.put(context_->device(), vkDestroyPipeline)));
    VK_CHECK(vkCreateComputePipelines(
        context_->device(), pipeline_cache_, 1, &prefix_pipeline, nullptr,
        visibility_prefix_pipeline_.put(context_->device(), vkDestroyPipeline)));
    VK_CHECK(vkCreateComputePipelines(
        context_->device(), pipeline_cache_, 1, &scatter_pipeline, nullptr,
        visibility_scatter_pipeline_.put(context_->device(), vkDestroyPipeline)));

    if (mesh_shader_mode_ != MeshShaderMode::off && command_capacity <= limits.maxStorageBufferRange) {
        const auto shader_module = load_shader("mesh_visibility_commands.comp.spv");
        auto mesh_pipeline = pipeline;
        mesh_pipeline.stage.module = shader_module.get();
        VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &mesh_pipeline, nullptr,
            mesh_commands_pipeline_.put(context_->device(), vkDestroyPipeline)));
    }
    std::array<VkDescriptorSetLayoutBinding, 6> shadow_bindings{};
    for (unsigned i = 0; i < shadow_bindings.size(); ++i) {
        shadow_bindings[i] = {.binding = i,
                              .descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                                                       : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                              .descriptorCount = 1U,
                              .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    }
    const VkDescriptorSetLayoutCreateInfo shadow_layout_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<std::uint32_t>(shadow_bindings.size()),
        .pBindings = shadow_bindings.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(
        context_->device(), &shadow_layout_info, nullptr,
        shadow_visibility_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    const auto shadow_set_layout = shadow_visibility_layout_.get();
    const VkPipelineLayoutCreateInfo shadow_pipeline_layout_info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1U,
        .pSetLayouts = &shadow_set_layout};
    VK_CHECK(vkCreatePipelineLayout(
        context_->device(), &shadow_pipeline_layout_info, nullptr,
        shadow_visibility_pipeline_layout_.put(context_->device(), vkDestroyPipelineLayout)));
    const auto shadow_init_shader = load_shader("shadow_init.comp.spv");
    const auto shadow_vis_shader = load_shader("shadow_visibility.comp.spv");
    const std::array<VkComputePipelineCreateInfo, 2> shadow_pipelines{{
        {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = shadow_init_shader.get(),
                   .pName = "main"},
         .layout = shadow_visibility_pipeline_layout_.get()},
        {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = shadow_vis_shader.get(),
                   .pName = "main"},
         .layout = shadow_visibility_pipeline_layout_.get()},
    }};
    std::array<VkPipeline, 2> created_shadow_pipelines{};
    VK_CHECK(vkCreateComputePipelines(
        context_->device(), pipeline_cache_,
        static_cast<std::uint32_t>(shadow_pipelines.size()), shadow_pipelines.data(), nullptr,
        created_shadow_pipelines.data()));
    *shadow_init_pipeline_.put(context_->device(), vkDestroyPipeline) = created_shadow_pipelines[0];
    *shadow_visibility_pipeline_.put(context_->device(), vkDestroyPipeline) =
        created_shadow_pipelines[1];

    if (hiz_supported_) {
        const auto& hiz_limits = context_->properties().limits;
        const auto mode = SDL_getenv("NANE_HIZ_BATCH");
        hiz_batch_ = (!mode || std::string_view(mode) != "0") && hiz_limits.maxPerStageDescriptorStorageImages >= 6U &&
            hiz_limits.maxDescriptorSetStorageImages >= 6U && hiz_limits.maxComputeSharedMemorySize >= 1244U * sizeof(float) &&
            hiz_limits.maxComputeWorkGroupSize[0] >= 128 && hiz_limits.maxComputeWorkGroupInvocations >= 128 ? 6U : 1U;
        const std::array<VkDescriptorSetLayoutBinding, 2> hiz_bindings{{
            {.binding = 0U,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
             .descriptorCount = 1U,
             .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
            {.binding = 1U,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
             .descriptorCount = hiz_batch_,
             .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        }};
        const VkDescriptorSetLayoutCreateInfo hiz_layout_info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .bindingCount = static_cast<std::uint32_t>(hiz_bindings.size()),
            .pBindings = hiz_bindings.data()};
        VK_CHECK(vkCreateDescriptorSetLayout(
            context_->device(), &hiz_layout_info, nullptr,
            hiz_downsample_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
        const auto hiz_set_layout = hiz_downsample_layout_.get();
        const VkPushConstantRange hiz_push{
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0U,
            .size = sizeof(HizPushConstants),
        };
        const VkPipelineLayoutCreateInfo hiz_pipe_layout_info{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1U,
            .pSetLayouts = &hiz_set_layout,
            .pushConstantRangeCount = 1U,
            .pPushConstantRanges = &hiz_push};
        VK_CHECK(vkCreatePipelineLayout(
            context_->device(), &hiz_pipe_layout_info, nullptr,
            hiz_downsample_pipeline_layout_.put(context_->device(), vkDestroyPipelineLayout)));
        const auto hiz_shader = load_shader(hiz_batch_ > 1 ? "hiz_batch.comp.spv" : "hiz_downsample.comp.spv");
        const VkComputePipelineCreateInfo hiz_pipe_info{
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                      .module = hiz_shader.get(),
                      .pName = "main"},
            .layout = hiz_downsample_pipeline_layout_.get()};
        VK_CHECK(vkCreateComputePipelines(
            context_->device(), pipeline_cache_, 1U, &hiz_pipe_info, nullptr,
            hiz_downsample_pipeline_.put(context_->device(), vkDestroyPipeline)));
        if (hiz_batch_ == 6 && hiz_limits.maxComputeWorkGroupInvocations >= 256 && hiz_limits.maxComputeWorkGroupSize[1] >= 16) {
            const auto front_shader = load_shader("hiz_front.comp.spv");
            auto front = hiz_pipe_info;
            front.stage.module = front_shader.get();
            VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &front, nullptr,
                hiz_front_pipeline_.put(context_->device(), vkDestroyPipeline)));
            context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(hiz_front_pipeline_.get()), "Hi-Z initial levels");
        }
        context_->set_debug_name(
            VK_OBJECT_TYPE_PIPELINE,
            reinterpret_cast<std::uint64_t>(hiz_downsample_pipeline_.get()),
            "Hi-Z depth downsample");
        context_->set_debug_name(
            VK_OBJECT_TYPE_PIPELINE_LAYOUT,
            reinterpret_cast<std::uint64_t>(hiz_downsample_pipeline_layout_.get()),
            "Hi-Z downsample pipeline layout");
        context_->set_debug_name(
            VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
            reinterpret_cast<std::uint64_t>(hiz_downsample_layout_.get()),
            "Hi-Z downsample descriptor layout");
    }

    const std::array pools{
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, max_frames_in_flight * 2U},
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, max_frames_in_flight * 11U},
        VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, max_frames_in_flight}};
    const VkDescriptorPoolCreateInfo pool{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = max_frames_in_flight * 2U,
        .poolSizeCount = static_cast<std::uint32_t>(pools.size()),
        .pPoolSizes = pools.data()};
    VK_CHECK(
        vkCreateDescriptorPool(context_->device(), &pool, nullptr,
                               visibility_pool_.put(context_->device(), vkDestroyDescriptorPool)));
    for (auto &frame : frames_) {
        auto &f = frame.visibility;
        device_buffer(f.indirect, command_capacity, storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                      "GPU indirect draws");
        device_buffer(f.shadow_indirect, initial_shadow_bytes, storage | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                      "GPU shadow indirect draws");
        if (feedback_capacity) mapped_buffer(f.shadow_feedback, feedback_bytes(builtin_visibility_groups),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT, "Shadow LOD masks", true);
        device_buffer(f.metadata, groups_offset, storage, "GPU visibility source bounds");
        device_buffer(f.groups, group_bytes, storage,
                      "GPU visibility draw groups");
        const VkBufferUsageFlags address_usage = mesh_commands_pipeline_.get() ? VkBufferUsageFlags{VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT} : 0U;
        mapped_buffer(f.uniform, sizeof(VisibilityUniforms),
                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | address_usage,
                      "GPU visibility uniforms");
        if (address_usage) {
            const VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, f.uniform.handle()};
            f.mesh_view_address = vkGetBufferDeviceAddress(context_->device(), &address);
        }
        mapped_buffer(f.shadow_uniform, sizeof(ShadowVisibilityUniforms),
                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, "GPU shadow visibility uniforms");
        mapped_buffer(f.staging, commands_offset + command_capacity,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT, "GPU visibility static upload");
        mapped_buffer(f.readback, coverage_offset + feedback_capacity, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      "GPU visibility statistics", true);
        f.dirty_records.reserve(source_capacity);
        f.dirty_flags.resize(source_capacity, 0);

        const std::array<VkDescriptorSetLayout, 2> frame_layouts{set_layout, shadow_set_layout};
        std::array<VkDescriptorSet, 2> allocated_sets{};
        const VkDescriptorSetAllocateInfo allocate{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = visibility_pool_.get(),
            .descriptorSetCount = static_cast<std::uint32_t>(frame_layouts.size()),
            .pSetLayouts = frame_layouts.data()};
        VK_CHECK(vkAllocateDescriptorSets(context_->device(), &allocate, allocated_sets.data()));
        f.descriptor = allocated_sets[0];
        f.shadow_descriptor = allocated_sets[1];
        context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET,
                                 reinterpret_cast<std::uint64_t>(f.descriptor),
                                 "frame GPU visibility descriptors");
        context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET,
                                 reinterpret_cast<std::uint64_t>(f.shadow_descriptor),
                                 "frame GPU shadow visibility descriptors");

        std::array<VkDescriptorBufferInfo, 7> infos{};
        const std::array buffers{std::cref(f.uniform),
                                 std::cref(frame.scene_instance_buffer),
                                 std::cref(f.metadata),
                                 std::cref(f.groups),
                                 std::cref(f.visible),
                                 std::cref(f.indirect),
                                 std::cref(visibility_lod_history_)};
        const GpuTexture &initial_hiz = hiz_pyramid_ ? hiz_pyramid_ : hiz_fallback_;
        const VkDescriptorImageInfo hiz_image_info{
            .sampler = initial_hiz.sampler(),
            .imageView = initial_hiz.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        std::array<VkWriteDescriptorSet, 8> writes{};
        for (unsigned i = 0; i < infos.size(); ++i) {
            infos[i] = {buffers[i].get().handle(), 0, buffers[i].get().size()};
            writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                         .dstSet = f.descriptor,
                         .dstBinding = i,
                         .descriptorCount = 1,
                         .descriptorType = bindings[i].descriptorType,
                         .pBufferInfo = &infos[i]};
        }
        writes[7] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                     .dstSet = f.descriptor,
                     .dstBinding = 7U,
                     .descriptorCount = 1U,
                     .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                     .pImageInfo = &hiz_image_info};
        vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(writes.size()),
                               writes.data(), 0, nullptr);

        std::array<VkDescriptorBufferInfo, 6> shadow_infos{};
        const std::array shadow_buffers{std::cref(f.shadow_uniform),
                                        std::cref(frame.scene_instance_buffer),
                                        std::cref(f.metadata),
                                        std::cref(f.groups),
                                        std::cref(f.visible),
                                        std::cref(f.shadow_indirect)};
        std::array<VkWriteDescriptorSet, 6> shadow_writes{};
        for (unsigned i = 0; i < shadow_infos.size(); ++i) {
            shadow_infos[i] = {shadow_buffers[i].get().handle(), 0, shadow_buffers[i].get().size()};
            shadow_writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                .dstSet = f.shadow_descriptor,
                                .dstBinding = i,
                                .descriptorCount = 1U,
                                .descriptorType = shadow_bindings[i].descriptorType,
                                .pBufferInfo = &shadow_infos[i]};
        }
        vkUpdateDescriptorSets(context_->device(),
                               static_cast<std::uint32_t>(shadow_writes.size()),
                               shadow_writes.data(), 0, nullptr);
    }
    update_hiz_descriptors();

    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE,
                             reinterpret_cast<std::uint64_t>(visibility_pipeline_.get()),
                             "GPU visibility and LOD");
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE_LAYOUT,
                             reinterpret_cast<std::uint64_t>(visibility_pipeline_layout_.get()),
                             "GPU visibility pipeline layout");
    context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
                             reinterpret_cast<std::uint64_t>(visibility_layout_.get()),
                             "GPU visibility descriptor layout");
    context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_POOL,
                             reinterpret_cast<std::uint64_t>(visibility_pool_.get()),
                             "GPU visibility descriptor pool");
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE,
                             reinterpret_cast<std::uint64_t>(shadow_init_pipeline_.get()),
                             "GPU shadow command init");
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE,
                             reinterpret_cast<std::uint64_t>(shadow_visibility_pipeline_.get()),
                             "GPU shadow cascade visibility and LOD");
    context_->set_debug_name(
        VK_OBJECT_TYPE_PIPELINE_LAYOUT,
        reinterpret_cast<std::uint64_t>(shadow_visibility_pipeline_layout_.get()),
        "GPU shadow visibility pipeline layout");
    context_->set_debug_name(
        VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
        reinterpret_cast<std::uint64_t>(shadow_visibility_layout_.get()),
        "GPU shadow visibility descriptor layout");
    if (cluster_lod_enabled_ && !cluster_lod_supported()) cluster_lod_enabled_ = false;
    if (cluster_lod_enabled_) create_cluster_pipelines();
    if (context_->vertex_addresses() && context_->indirect_count() && context_->multi_draw_indirect() &&
        limits.maxPerStageDescriptorStorageBuffers >= 9 && limits.maxDescriptorSetStorageBuffers >= 9)
        create_hlod_pipeline();
}

void VulkanRenderer::destroy_gpu_visibility() noexcept {
    hlod_binned_pipeline_.reset();
    hlod_pipeline_.reset();
    hlod_pipeline_layout_.reset();
    hlod_pool_.reset();
    hlod_layout_.reset();
    hlod_geometry_.destroy();
    hlod_geometry_revision_ = 0;
    hlod_active_ = false;
    hlod_.clear();
    hlod_packets_.clear();
    cluster_pipeline_.reset();
    cluster_pipeline_layout_.reset();
    cluster_pool_.reset();
    cluster_layout_.reset();
    cluster_tasks_.clear();
    cluster_nodes_.clear();
    cluster_stride_words_ = 0;
    cluster_group_count_ = 0;
    cluster_fallbacks_ = 0;
    for (auto& frame : frames_) {
        frame.visibility.hlod_nodes.destroy();
        frame.visibility.hlod_draws.destroy();
        frame.visibility.hlod_staging.destroy();
        frame.visibility.hlod_retired.destroy();
        frame.visibility.hlod_set = VK_NULL_HANDLE;
        frame.visibility.hlod_revision = 0;
        frame.visibility.hlod_statistics = false;
        frame.visibility.cluster_nodes.destroy();
        frame.visibility.cluster_tasks.destroy();
        frame.visibility.cluster_staging.destroy();
        frame.visibility.cluster_draws.destroy();
        frame.visibility.cluster_set = VK_NULL_HANDLE;
    }
    hiz_front_pipeline_.reset();
    hiz_downsample_pipeline_.reset();
    hiz_downsample_pipeline_layout_.reset();
    hiz_downsample_pool_.reset();
    hiz_downsample_layout_.reset();
    hiz_first_pass_sets_.fill(VK_NULL_HANDLE);
    hiz_mip_sets_.fill(VK_NULL_HANDLE);

    shadow_visibility_pipeline_.reset();
    shadow_init_pipeline_.reset();
    shadow_visibility_pipeline_layout_.reset();
    shadow_visibility_layout_.reset();

    visibility_scatter_pipeline_.reset();
    mesh_commands_pipeline_.reset();
    mesh_commands_.clear();
    visibility_prefix_pipeline_.reset();
    visibility_binned_pipeline_.reset();
    visibility_pipeline_.reset();
    visibility_pipeline_layout_.reset();
    visibility_pool_.reset();
    visibility_layout_.reset();
    for (auto &frame : frames_) {
        auto &f = frame.visibility;
        f.visible.destroy();
        f.batch_commands.destroy();
        f.sun_batch_commands.destroy();
        f.sun_batch_mask = f.sun_batch_header = 0;
        f.shadow_work = {};
        f.shadow_work_revision = f.scene_revision = f.view_revision = 0;
        f.batch_lookup.destroy();
        f.batch_revision = 0;
        f.indirect.destroy();
        f.shadow_indirect.destroy();
        f.metadata.destroy();
        f.groups.destroy();
        f.uniform.destroy();
        f.shadow_uniform.destroy();
        f.staging.destroy();
        f.readback.destroy();
        f.mip_feedback.destroy();
        f.mip_feedback_bytes = 0;
        f.shadow_feedback.destroy();
        f.shadow_calls.clear();
        f.shadow_groups=0;
        f.mip_pending=false;
        f.descriptor = VK_NULL_HANDLE;
        f.shadow_descriptor = VK_NULL_HANDLE;
    }
    visibility_lod_history_.destroy();
    hiz_fallback_.destroy();
    hiz_fallback_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    hiz_valid_ = false;
    prev_committed_runtime_revision_ = 0U;
    packet_used_hiz_ = false;
    gpu_visibility_active_ = false;
}

void VulkanRenderer::create_hiz_targets() {
    destroy_hiz_targets();
    if (!hiz_supported_ || !authored_scene_enabled_) {
        return;
    }
    const VkExtent2D extent = scene_output_extent();
    if (extent.width == 0U || extent.height == 0U) {
        return;
    }
    const std::uint32_t mip0_width = std::max(1U, extent.width / 2U);
    const std::uint32_t mip0_height = std::max(1U, extent.height / 2U);
    std::uint32_t mips = 1U;
    for (std::uint32_t s = std::max(mip0_width, mip0_height); s > 1U; s >>= 1U) {
        ++mips;
    }
    mips = std::min<std::uint32_t>(mips, static_cast<std::uint32_t>(max_hiz_mips));
    const auto allocate = [&](GpuTexture& target, auto& views) {
        target.create_storage_pyramid(*context_, mip0_width, mip0_height, mips,
                                            VK_FORMAT_R32_SFLOAT, "Hi-Z occlusion pyramid");
        for (std::uint32_t mip = 0U; mip < mips; ++mip) {
            const VkImageViewCreateInfo view_info{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = target.image(),
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = VK_FORMAT_R32_SFLOAT,
                .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                                     .baseMipLevel = mip,
                                     .levelCount = 1U,
                                     .baseArrayLayer = 0U,
                                     .layerCount = 1U}};
            VK_CHECK(vkCreateImageView(
                context_->device(), &view_info, nullptr,
                views[mip].put(context_->device(), vkDestroyImageView)));
            context_->set_debug_name(
                VK_OBJECT_TYPE_IMAGE_VIEW,
                reinterpret_cast<std::uint64_t>(views[mip].get()),
                "Hi-Z mip view");
        }
    };
    allocate(hiz_pyramid_, hiz_mip_views_);
    allocate(hiz_next_, hiz_next_views_);
    hiz_mip_count_ = mips;
    hiz_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    hiz_valid_ = false;
    packet_used_hiz_ = false;
    update_hiz_descriptors();
}

void VulkanRenderer::destroy_hiz_targets() noexcept {
    hiz_downsample_pool_.reset();
    hiz_first_pass_sets_.fill(VK_NULL_HANDLE);
    hiz_mip_sets_.fill(VK_NULL_HANDLE);
    for (auto &view : hiz_mip_views_) {
        view.reset();
    }
    hiz_mip_count_ = 0U;
    for (auto& view : hiz_next_views_) view.reset();
    hiz_next_.destroy();
    hiz_next_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    hiz_bound_.fill(VK_NULL_HANDLE);
    for (auto& frame : frames_) frame.task_pyramid = VK_NULL_HANDLE;
    hiz_pyramid_.destroy();
    hiz_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    hiz_valid_ = false;
    packet_used_hiz_ = false;
    if (context_ != nullptr && visibility_pipeline_.get() != VK_NULL_HANDLE && hiz_fallback_) {
        const VkDescriptorImageInfo fallback_info{
            .sampler = hiz_fallback_.sampler(),
            .imageView = hiz_fallback_.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        for (auto &frame : frames_) {
            if (frame.visibility.descriptor != VK_NULL_HANDLE) {
                const VkWriteDescriptorSet write{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = frame.visibility.descriptor,
                    .dstBinding = 7U,
                    .descriptorCount = 1U,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    .pImageInfo = &fallback_info};
                vkUpdateDescriptorSets(context_->device(), 1U, &write, 0U, nullptr);
            }
        }
    }
}

void VulkanRenderer::update_hiz_descriptors() {
    if (visibility_pipeline_.get() == VK_NULL_HANDLE) {
        return;
    }
    const GpuTexture &bound_hiz = hiz_pyramid_ ? hiz_pyramid_ : hiz_fallback_;
    if (bound_hiz) {
        const VkDescriptorImageInfo image_info{
            .sampler = bound_hiz.sampler(),
            .imageView = bound_hiz.view(),
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        for (auto &frame : frames_) {
            if (frame.visibility.descriptor != VK_NULL_HANDLE) {
                const VkWriteDescriptorSet write{
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstSet = frame.visibility.descriptor,
                    .dstBinding = 7U,
                    .descriptorCount = 1U,
                    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                    .pImageInfo = &image_info};
                vkUpdateDescriptorSets(context_->device(), 1U, &write, 0U, nullptr);
            }
        }
    }

    hiz_downsample_pool_.reset();
    hiz_first_pass_sets_.fill(VK_NULL_HANDLE);
    hiz_mip_sets_.fill(VK_NULL_HANDLE);
    if (!hiz_pyramid_ || hiz_mip_count_ == 0U ||
        hiz_downsample_layout_.get() == VK_NULL_HANDLE ||
        !anti_aliasing_frames_[0].depth_attachment) {
        return;
    }
    const std::uint32_t chain_sets = hiz_mip_count_ > 1U ? (hiz_mip_count_ - 1U) : 0U;
    const std::uint32_t per_target = max_frames_in_flight + chain_sets;
    const std::uint32_t total_sets = per_target * 2U;
    const std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, total_sets},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, total_sets * hiz_batch_},
    }};
    const VkDescriptorPoolCreateInfo pool_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = total_sets,
        .poolSizeCount = static_cast<std::uint32_t>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data()};
    VK_CHECK(vkCreateDescriptorPool(
        context_->device(), &pool_info, nullptr,
        hiz_downsample_pool_.put(context_->device(), vkDestroyDescriptorPool)));
    context_->set_debug_name(
        VK_OBJECT_TYPE_DESCRIPTOR_POOL,
        reinterpret_cast<std::uint64_t>(hiz_downsample_pool_.get()),
        "Hi-Z downsample descriptor pool");

    std::array<VkDescriptorSetLayout, 2 * (max_frames_in_flight + max_hiz_mips)> layouts{};
    layouts.fill(hiz_downsample_layout_.get());
    std::array<VkDescriptorSet, 2 * (max_frames_in_flight + max_hiz_mips)> sets{};
    const VkDescriptorSetAllocateInfo alloc_info{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = hiz_downsample_pool_.get(),
        .descriptorSetCount = total_sets,
        .pSetLayouts = layouts.data()};
    VK_CHECK(vkAllocateDescriptorSets(context_->device(), &alloc_info, sets.data()));

    const auto write_pair = [this](VkDescriptorSet set, VkSampler src_sampler,
                                   VkImageView src_view, const auto& views, unsigned first) {
        const VkDescriptorImageInfo src_info{
            .sampler = src_sampler,
            .imageView = src_view,
            .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        };
        std::array<VkDescriptorImageInfo, 6> dst{};
        for (unsigned i = 0; i < hiz_batch_; ++i)
            dst[i] = {VK_NULL_HANDLE, views[std::min(first + i, hiz_mip_count_ - 1U)].get(), VK_IMAGE_LAYOUT_GENERAL};
        const std::array<VkWriteDescriptorSet, 2> writes{{
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
             .dstSet = set,
             .dstBinding = 0U,
             .descriptorCount = 1U,
             .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
             .pImageInfo = &src_info},
            {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
             .dstSet = set,
             .dstBinding = 1U,
             .descriptorCount = hiz_batch_,
             .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
             .pImageInfo = dst.data()},
        }};
        vkUpdateDescriptorSets(context_->device(), static_cast<std::uint32_t>(writes.size()),
                               writes.data(), 0U, nullptr);
    };

    const auto bind = [&](const auto& views, auto& first, auto& chain, std::size_t offset) {
        for (unsigned i = 0; i < max_frames_in_flight; ++i) {
            first[i] = sets[offset + i];
            const auto &depth = anti_aliasing_frames_[i].depth_attachment;
            write_pair(first[i], depth.sampler(), depth.view(), views, 0);
        }
        for (unsigned mip = 1; mip < hiz_mip_count_; ++mip) {
            chain[mip-1] = sets[offset + max_frames_in_flight + mip-1];
            write_pair(chain[mip-1], hiz_pyramid_.sampler(), views[mip-1].get(), views, mip);
        }
    };
    bind(hiz_mip_views_, hiz_first_pass_sets_, hiz_mip_sets_, 0);
    bind(hiz_next_views_, hiz_next_first_, hiz_next_sets_, per_target);
    hiz_bound_.fill(VK_NULL_HANDLE);
    for (auto& frame : frames_) frame.task_pyramid = VK_NULL_HANDLE;
}

bool VulkanRenderer::should_use_hiz_occlusion() const noexcept {
    if (!hiz_supported_ || !hiz_pyramid_ || hiz_downsample_pipeline_.get() == VK_NULL_HANDLE ||
        hiz_first_pass_sets_[0] == VK_NULL_HANDLE || !gpu_visibility_active() ||
        gpu_visibility_bypassed_ || !visibility_settings_.occlusion ||
        scene_metadata_.size() < visibility_settings_.occlusion_threshold) {
        return false;
    }
    const bool sampled_effect_depth = (fog_supported_ && lighting_uniforms_.local_light_counts.x != 0U &&
        (compact_volume_count_ != 0U || scene_volumes_active())) ||
        clouds_active() || rain_active() || snow_active() || fog_active() || has_scene_effects() || (lens_supported_ &&
        (bloom_enabled_ || camera_focus_state_.active || ocean_reflections_active() || (authored_scene_enabled_ && editor_ocean_visible_ &&
            frames_[frame_index_].rendered_camera_position.y < editor_ocean_height_)));
    if (is_msaa(anti_aliasing_.method) && (!hiz_msaa_min_resolve_ || sampled_effect_depth)) {
        return false;
    }
    return anti_aliasing_.method != AntiAliasingMethod::off ||
           (lighting_settings_.dynamic && mode_ != RunMode::instancing) ||
           subsurface_mode_actual() == SubsurfaceMode::full_resolution ||
           motion_blur_mode_actual() != MotionBlurMode::off ||
           sampled_effect_depth;
}

void VulkanRenderer::record_hiz_pyramid(VkCommandBuffer command, FrameContext &frame,
                                  AntiAliasingFrameResources &aa_resources,
                                  VkExtent2D source_extent, bool rigid_only) {
    if (!should_use_hiz_occlusion() || source_extent.width == 0U || source_extent.height == 0U) {
        return;
    }
    image_barrier(
        command, aa_resources.depth_attachment.image(), VK_IMAGE_ASPECT_DEPTH_BIT,
        aa_resources.depth_attachment_layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT |
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    aa_resources.depth_attachment_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    // The previous pyramid may still be sampled by this frame's culling.
    // Keep its descriptors intact, and only recycle the other allocation.
    std::swap(hiz_pyramid_, hiz_next_);
    std::swap(hiz_layout_, hiz_next_layout_);
    std::swap(hiz_mip_views_, hiz_next_views_);
    std::swap(hiz_first_pass_sets_, hiz_next_first_);
    std::swap(hiz_mip_sets_, hiz_next_sets_);
    image_barrier(
        command, hiz_pyramid_.image(), VK_IMAGE_ASPECT_COLOR_BIT, hiz_layout_,
        VK_IMAGE_LAYOUT_GENERAL,
        hiz_layout_ == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_2_NONE
                                                 : hiz_readers(),
        hiz_layout_ == VK_IMAGE_LAYOUT_UNDEFINED
            ? VK_ACCESS_2_NONE
            : (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT),
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 0U,
        hiz_mip_count_);

    glm::uvec2 src_size{source_extent.width, source_extent.height};
    for (unsigned mip = 0; mip < hiz_mip_count_;) {
        ++hiz_dispatches_;
        const unsigned remaining = hiz_mip_count_ - mip;
        const bool front = hiz_front_pipeline_.get() && remaining > 6;
        const unsigned axes = src_size.x | src_size.y;
        const bool aligned = (axes & 3U) == 0;
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE,
                          front ? hiz_front_pipeline_.get() : hiz_downsample_pipeline_.get());
        // In partial tiles bit 3 of either input dimension means the fourth
        // reduction would add four high-resolution halo texels on that axis.
        // Start another tile at the smaller mip instead of repeating those reads.
        const unsigned tile_levels = aligned ? (remaining > 10 ? 5U : 4U)
                                             : ((axes & 8U) ? 3U : 4U);
        const unsigned levels = front ? tile_levels : std::min(hiz_batch_, remaining);
        const glm::uvec2 dst_size = glm::max(glm::uvec2(1U), src_size / 2U);
        const HizPushConstants push{src_size, hiz_batch_ == 1 ? dst_size : glm::uvec2{levels, 0}};
        const auto set = mip == 0 ? hiz_first_pass_sets_[frame_index_] : hiz_mip_sets_[mip - 1];
        vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE,
            hiz_downsample_pipeline_layout_.get(), 0U, 1U, &set, 0U, nullptr);
        vkCmdPushConstants(command, hiz_downsample_pipeline_layout_.get(),
                           VK_SHADER_STAGE_COMPUTE_BIT, 0U, sizeof(push), &push);
        const unsigned span = hiz_batch_ == 1 ? 8U : front && !aligned ? 16U : 32U;
        vkCmdDispatch(command, (dst_size.x + span - 1U) / span, (dst_size.y + span - 1U) / span, 1U);
        image_barrier(command, hiz_pyramid_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                      hiz_readers(), VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                      mip, levels);
        src_size = glm::max(glm::uvec2(1U), src_size >> levels);
        mip += levels;
    }

    hiz_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    hiz_valid_ = true;
    hiz_rigid_only_ = rigid_only;
    hiz_view_projection_ = frame.rendered_view_projection;
    hiz_camera_ = frame.rendered_camera_position;
    hiz_source_extent_ = source_extent;
    hiz_runtime_revision_ = runtime_transforms_.revision();
    hiz_skin_revision_ = skin_palette_revision_;
    hiz_document_revision_ = editor_scene_revision_;
    hiz_surface_revision_ = snow_surface_.depth_revision();
    hiz_surface_topology_ = snow_surface_.streamed()?snow_surface_.stream().topology():0;
    hiz_stream_revision_ = snow_surface_.stream().revision();
    hiz_surface_slot_ = frame_index_;
    ++hiz_generation_;
}

void VulkanRenderer::prepare_moving_shadow_draws() {
    if (moving_shadow_revision_ == caster_revision_) return;
    moving_shadow_draws_.clear();
    for (const auto index : shadow_model_draw_order_)
        if (!editor_model_draws_[index].static_caster) moving_shadow_draws_.push_back(index);

    // Builtins always draw over the cache. Preserve original IDs and one
    // contiguous source run per group for the workgroup reservation fast path.
    // Skin dispatch reads every skinned group, including transparent sections.
    moving_shadow_work_.clear();
    unpaged_shadow_words_ = 0;
    ++shadow_work_revision_;
    moving_shadow_groups_ = 0;
    if (editor_scene_instances_.empty()) {
        moving_shadow_revision_ = caster_revision_;
        return;
    }
    assert(moving_shadow_work_.capacity() >= builtin_visibility_groups +
           editor_model_draws_.size() + editor_scene_instances_.size());
    for (unsigned i = 0; i < builtin_visibility_groups; ++i) moving_shadow_work_.push_back(i);
    for (unsigned i = 0; i < editor_model_draws_.size(); ++i)
        if (!editor_model_draws_[i].static_caster)
            moving_shadow_work_.push_back(i + static_cast<unsigned>(builtin_visibility_groups));
    moving_shadow_groups_ = static_cast<unsigned>(moving_shadow_work_.size());
    for (unsigned i = 0; i < editor_ground_count_ + editor_cube_count_; ++i) moving_shadow_work_.push_back(i);
    for (const auto& draw : editor_model_draws_) {
        if (draw.static_caster || shadow_source_pages_.contains(draw.first_instance)) continue;
        assert(draw.first_instance <= editor_scene_instances_.size() &&
               draw.instance_count <= editor_scene_instances_.size() - draw.first_instance);
        for (unsigned i = 0; i < draw.instance_count; ++i)
            moving_shadow_work_.push_back(draw.first_instance + i);
    }
    unpaged_shadow_words_ = moving_shadow_work_.size();
    shadow_source_pages_.append(moving_shadow_work_);
    moving_shadow_revision_ = caster_revision_;
}

void VulkanRenderer::record_shadow_work(VkCommandBuffer command, GpuVisibilityFrame& f) {
    prepare_moving_shadow_draws();
    if (shadow_source_pages_.select(shadow_volumes_)) {
        moving_shadow_work_.resize(unpaged_shadow_words_);
        shadow_source_pages_.append(moving_shadow_work_);
        ++shadow_work_revision_;
    }
    if (f.shadow_work_revision == shadow_work_revision_) return;
    f.shadow_work_revision = shadow_work_revision_;
    if (!moving_shadow_groups_ || (moving_shadow_groups_ == visibility_groups_.size() &&
            moving_shadow_work_.size() - moving_shadow_groups_ == scene_metadata_.size())) {
        f.shadow_work = {};
        return;
    }

    // Camera motion can only change the spatial suffix. The group table,
    // unpaged sources and skin partitions survive in each retired frame
    // until a caster changes groups or the scene is replaced.
    const auto skip = f.shadow_work.x && f.shadow_prefix_revision == caster_revision_ ? unpaged_shadow_words_ : 0U;
    f.shadow_prefix_revision = caster_revision_;
    const VkDeviceSize base = visibility_groups_.size() * sizeof(VisibilityGroup) +
                              skin_shadow_ranges_.size() * sizeof(ShadowIndexRange);
    const auto first = static_cast<unsigned>(base / sizeof(std::uint32_t));
    f.shadow_work = {first, moving_shadow_groups_, first + moving_shadow_groups_,
                     static_cast<unsigned>(moving_shadow_work_.size()) - moving_shadow_groups_};
    const auto ids = std::as_bytes(std::span{moving_shadow_work_}.subspan(skip));
    if (ids.empty()) return;
    const auto offset = base + skip * sizeof(std::uint32_t);
    assert(base && offset + ids.size() <= f.groups.size());
    const auto staging = group_staging_offset(scene_draw_capacity_) + offset;
    f.staging.write(ids, staging);
    const VkBufferCopy copy{staging, offset, ids.size()};
    vkCmdCopyBuffer(command, f.staging.handle(), f.groups.handle(), 1, &copy);
    barrier(command, f.groups.handle(), VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT, offset, ids.size());
}

// Start with the two builtin slots. Allocate for the actual scene only
// after this frame's fence, before refreshing the skin and batch bindings.
void VulkanRenderer::prepare_shadow_capacity(FrameContext& frame) {
    auto& f = frame.visibility;
    const auto count = visibility_groups_.size();
    if (!f.shadow_indirect || count <= f.shadow_indirect.size() / shadow_bytes_per_group ||
        count > scene_draw_capacity_ + builtin_visibility_groups) return;
    const auto& limits = context_->properties().limits;
    const auto maximum = std::min<VkDeviceSize>(
        limits.maxStorageBufferRange / shadow_bytes_per_group,
        limits.maxComputeWorkGroupCount[0] * 64ULL / model_lod_count);
    if (count > maximum) return;
    const auto capacity = std::min<VkDeviceSize>(maximum, std::bit_ceil(count));
    f.shadow_indirect.create(*context_, capacity * shadow_bytes_per_group,
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "GPU shadow indirect draws");
    if (profile_content_ || detail_feedback_) f.shadow_feedback.create(*context_,feedback_bytes(capacity),
        VK_BUFFER_USAGE_TRANSFER_DST_BIT,VMA_MEMORY_USAGE_AUTO,
        VMA_ALLOCATION_CREATE_MAPPED_BIT|VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT,
        "Shadow LOD masks");
    const VkDescriptorBufferInfo buffer{f.shadow_indirect.handle(), 0, f.shadow_indirect.size()};
    const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = f.shadow_descriptor, .dstBinding = 5U, .descriptorCount = 1U,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer};
    vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
    f.batch_revision = 0; // The sun compactor also reads the new buffer.
    frame.skin_bound_palette = VK_NULL_HANDLE; // Refresh the skin planner's shadow binding as well.
}

bool VulkanRenderer::shadow_gpu_visibility_active() const noexcept {
    return authored_scene_enabled_ && visibility_settings_.dynamic_shadows &&
           gpu_visibility_active() && !gpu_visibility_bypassed_ &&
           shadow_visibility_pipeline_.get() != VK_NULL_HANDLE &&
           shadow_init_pipeline_.get() != VK_NULL_HANDLE && !scene_metadata_.empty() &&
           visibility_groups_.size() <= frames_[frame_index_].visibility.shadow_indirect.size() / shadow_bytes_per_group;
}

void VulkanRenderer::record_shadow_visibility(VkCommandBuffer command, FrameContext &frame,
                                        ShadowCascadeUpdate update, std::uint32_t cascades,
                                        std::uint32_t tile_resolution) {
    const auto update_mask = update.mask;
    if (!shadow_gpu_visibility_active() || update_mask == 0U) {
        return;
    }
    auto &f = frame.visibility;
    const auto source_count = static_cast<std::uint32_t>(scene_metadata_.size());
    const auto group_count = static_cast<std::uint32_t>(visibility_groups_.size());

    ShadowVisibilityUniforms shadow_uniforms{};
    // Only already resident tiles can use the sparse mover list and
    // receiver volume. Rigid population tests the whole cached rectangle
    // along the light axis, including off-camera casters.
    const auto cropped = update.reuse & static_shadow_valid_;
    for (std::uint32_t c = 0U; c < cascades; ++c) {
        if ((update_mask & (1U << c)) == 0U) {
            continue;
        }
        auto matrix =
            cascades == 4U ? lighting_uniforms_.shadow_matrices[c] : light_view_projection_;
        const float scale_x = glm::length(glm::vec3(matrix[0][0], matrix[1][0], matrix[2][0]));
        const float scale_y = glm::length(glm::vec3(matrix[0][1], matrix[1][1], matrix[2][1]));
        shadow_uniforms.cascade_pixels_per_meter[static_cast<glm::length_t>(c)] =
            0.5F * static_cast<float>(tile_resolution) * std::max(scale_x, scale_y);
        const auto region = (cropped & (1U << c)) ? shadow_receivers_.at(c) :
            (update.reuse & (1U << c)) ? static_shadow_regions_.at(c) : ShadowRegion{};
        if (cropped & (1U << c)) shadow_uniforms.receivers.at(c) = shadow_volumes_.at(c);
        const ViewFrustum frustum(shadow_caster_projection(matrix, tile_resolution, region));
        const auto &planes = frustum.planes();
        for (std::size_t p = 0U; p < planes.size(); ++p) {
            shadow_uniforms.cascade_planes[std::size_t{c} * 6U + p] = planes[p];
        }
    }
    const bool feedback = (profile_content_ && frame_serial_ < profile_cutoff_) ||
        (detail_feedback_ && !deferred_models_.empty());
    const auto first_mask = feedback ? static_cast<unsigned>(feedback_words(scene_draw_capacity_, true)) : 0U;
    shadow_uniforms.config = {source_count, group_count, update_mask,
                              (visibility_settings_.lod ? 1U : 0U) | (first_mask << 1U)};
    // Index the optional tail in units of ShadowIndexRange. Even the largest
    // supported scene has an exactly representable offset in the existing UBO.
    constexpr auto stride = sizeof(VisibilityGroup) / sizeof(ShadowIndexRange);
    static_assert(sizeof(VisibilityGroup) % sizeof(ShadowIndexRange) == 0 &&
                  (max_scene_draw_capacity + builtin_visibility_groups) * stride < (1ULL << 24));
    shadow_uniforms.params = {visibility_settings_.lod_pixel_error * 1.25F,
        visibility_settings_.impostor_type != ImpostorType::off && visibility_settings_.lod
            ? visibility_settings_.impostor_diameter_pixels : 0.F,
        skin_shadow_ranges_.empty() ? 0.F : static_cast<float>(group_count * stride), 0.F};
    // Only a completely warm update omits static casters. A new matrix,
    // material or first runtime motion invalidates those texels first.
    const auto work = cropped == update_mask && f.shadow_work.x
        ? f.shadow_work : glm::uvec4{0U, group_count, 0U, source_count};
    lighting_statistics_.shadow_scene_groups = group_count;
    lighting_statistics_.shadow_scene_sources = source_count;
    lighting_statistics_.shadow_work_groups = work.y;
    lighting_statistics_.shadow_work_sources = work.w;
    lighting_statistics_.shadow_compact_updates += work.x != 0U;
    shadow_uniforms.work = work;
    f.shadow_uniform.write(std::as_bytes(std::span{&shadow_uniforms, 1}));

    const VkDeviceSize cmd_bytes =
        VkDeviceSize{group_count} * 4ULL * model_lod_count * sizeof(VkDrawIndexedIndirectCommand);
    const VkDeviceSize shadow_visible_offset =
        visibility_header_bytes + model_lod_count * VkDeviceSize{source_count} * sizeof(std::uint32_t);
    const VkDeviceSize shadow_visible_bytes =
        4ULL * model_lod_count * VkDeviceSize{source_count} * sizeof(std::uint32_t);

    const auto mask_offset = feedback_offset(scene_draw_capacity_, true);
    const auto mask_bytes = feedback_bytes(group_count);
    if (feedback) {
        assert(mask_bytes <= f.shadow_feedback.size() && mask_offset + mask_bytes <= f.visible.size());
        vkCmdFillBuffer(command, f.visible.handle(), mask_offset, mask_bytes, 0);
        barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                mask_offset, mask_bytes);
    }
    // This slot's commands and shadow index range are retired by its fence.
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, shadow_init_pipeline_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE,
                            shadow_visibility_pipeline_layout_.get(), 0U, 1U,
                            &f.shadow_descriptor, 0U, nullptr);
    vkCmdDispatch(command, (work.y * static_cast<unsigned>(model_lod_count) + 63U) / 64U, cascades, 1U);

    barrier(command, f.shadow_indirect.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 0U,
            cmd_bytes);

    if (work.w) {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, shadow_visibility_pipeline_.get());
        vkCmdDispatch(command, (work.w + 127U) / 128U, 1U, 1U);
    }

    barrier(command, f.shadow_indirect.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, 0U, cmd_bytes);
    // A restored tile draws only movers. Only compact the cascades that
    // actually draw the full set or repopulate their static cache.
    f.sun_batch_mask = sun_batches_.empty() ? 0U : update_mask & ~cropped;
    if (f.sun_batch_mask) compact_static_draws(command, f, f.sun_batch_mask);
    if (feedback) {
        barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, mask_offset, mask_bytes);
        const VkBufferCopy copy{mask_offset, 0, mask_bytes};
        vkCmdCopyBuffer(command, f.visible.handle(), f.shadow_feedback.handle(), 1, &copy);
        barrier(command, f.shadow_feedback.handle(), VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        f.shadow_groups = group_count;
    }
    barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, model_shader_stages(),
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT, shadow_visible_offset, shadow_visible_bytes);
}

void VulkanRenderer::build_gpu_visibility_scene(std::uint32_t plane_count, std::uint32_t plane_first,
                                          std::int32_t plane_vertex, std::uint32_t cube_count) {
    if (visibility_pipeline_.get() == VK_NULL_HANDLE) {
        return;
    }
    visibility_sources_.resize(scene_metadata_.size());
    visibility_fades_.clear();
    if (std::ranges::any_of(scene_metadata_, [](const auto& source) {
            return source.lod.fade || source.lod.fade_seconds;
        })) {
        for (const auto& source : scene_metadata_) {
            const auto& policy = source.lod;
            // Seconds / 4 is zero or a normal float below one. Its two
            // high bits are free for the pattern (3 inherits the scene).
            const auto pattern = policy.fade ? unsigned(*policy.fade) : 3U;
            const auto time = std::bit_cast<std::uint32_t>(policy.fade_seconds.value_or(0.F) * .25F);
            visibility_fades_.push_back((pattern << 30U) | time);
        }
    }
    visibility_groups_.clear();
    visibility_commands_.clear();
    const auto count = static_cast<std::uint32_t>(scene_metadata_.size());
    const auto group = [&](std::uint32_t first, std::uint32_t instances,
                           std::int32_t vertex_offset, bool force_lod0, VisibilityGroup data, glm::vec4 lod_sphere = {}, glm::vec4 impostor_sphere = {}, float diameter_scale = 1.F) {
        const auto g = static_cast<std::uint32_t>(visibility_groups_.size());
        data.range = {first, instances, static_cast<std::uint32_t>(vertex_offset), force_lod0 ? 1U : 0U};
        data.lod_sphere = lod_sphere;
        data.impostor_sphere = impostor_sphere;
        visibility_groups_.push_back(data);
        for (auto i = first; i < first + instances; ++i) {
            const auto &bounds = scene_metadata_[i].local_bounds;
            static_assert(max_scene_draw_capacity + 2U <= VisibilitySource::group_mask && model_lod_count <= 8);
            const auto& policy = scene_metadata_[i].lod;
            const auto packed = g | (policy.detail_units() << 19U) | (policy.max_level << 29U);
            visibility_sources_[i] = {bounds.center, packed, {bounds.extent, diameter_scale * policy.impostor_scale}};
        }
        for (std::size_t lod = 0; lod < model_lod_count; ++lod) {
            visibility_commands_.push_back({data.counts[lod], 0U, data.firsts[lod], vertex_offset,
                                            first + static_cast<unsigned>(lod) * count});
        }
    };
    group(0, editor_ground_count_, plane_vertex, false, {.counts = {plane_count}, .firsts = {plane_first}});
    group(editor_ground_count_, editor_cube_count_, 0, false, {.counts = {cube_count}});
    for (const auto &draw : editor_model_draws_) {
        const auto &mesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        const bool base_only = force_indirect_lod0(draw);
        group(draw.first_instance, draw.instance_count, draw.vertex_offset, base_only,
              model_visibility_group(mesh.lod_count, mesh.lod_first, mesh.lod_error, base_only), mesh.lod_sphere, mesh.impostor_sphere,
              // Negative scales route spherical shadows through the original mesh.
              editor_model_assets_[draw.asset_index].active_card ? mesh.impostor_diameter_scale : -mesh.impostor_diameter_scale);
        visibility_groups_.back().weather_cells = weather_eligible(draw, mesh) ? mesh.weather_cells : 0;
    }
    mesh_commands_.clear();
    if (cluster_lod_enabled_) build_cluster_scene();
    if (mesh_commands_pipeline_.get()) {
        const auto& limits = context_->mesh_limits();
        for (std::size_t i = 0; i < editor_model_draws_.size(); ++i) {
            auto& draw = editor_model_draws_[i];
            const auto& asset = editor_model_assets_[draw.asset_index];
            const auto& part = asset.submeshes[draw.submesh_index];
            const bool dynamic_shell = (draw.coverage & material_impostor_lighting_bit) &&
                ((draw.coverage & material_grass_wind_bit) || part.material.model == MaterialModel::gpu_grass ||
                 part.material.model == MaterialModel::strand_hair);
            draw.mesh_shader_eligible = draw.cluster_task == UINT32_MAX && !is_card(part.impostor_type) && asset.meshlet_address && !dynamic_shell && !draw.uses_skinned_pool && !draw.vertex_offset &&
                draw.instance_count <= (use_tasks_ ? limits.maxTaskWorkGroupCount[1] : limits.maxMeshWorkGroupCount[1]) &&
                std::ranges::all_of(part.meshlet_lods, [&](auto range) {
                    if (use_tasks_) {
                        const auto groups = (range.count + 31U) / 32U;
                        return groups <= limits.maxTaskWorkGroupCount[0] &&
                               std::uint64_t{groups} * draw.instance_count <= limits.maxTaskWorkGroupTotalCount;
                    }
                    return range.count <= limits.maxMeshWorkGroupCount[0] &&
                           std::uint64_t{range.count} * draw.instance_count <= limits.maxMeshWorkGroupTotalCount;
                });
            if (!draw.mesh_shader_eligible) continue;
            if (mesh_commands_.empty()) mesh_commands_.resize(visibility_commands_.size());
            for (std::size_t lod = 0; lod < model_lod_count; ++lod)
                mesh_commands_[(i+2U)*model_lod_count+lod] = {use_tasks_ ? (part.meshlet_lods[lod].count + 31U) / 32U : part.meshlet_lods[lod].count, 0U, 1U};
        }
    }
    build_static_batches();
    std::fill(node_record_heads_.begin(), node_record_heads_.end(), UINT32_MAX);
    node_record_next_.assign(count, UINT32_MAX);
    std::array<std::pair<float, std::uint32_t>, 64> candidates{};
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto id = scene_metadata_[i].id;
        if (id && id.index < max_scene_nodes) {
            node_record_next_[i] = node_record_heads_[id.index];
            node_record_heads_[id.index] = i;
        }
        if (scene_metadata_[i].occluder) {
            const auto &instance = editor_scene_instances_[i];
            const auto bounds =
                transform_bounds(scene_metadata_[i].local_bounds, instance.model_row_0,
                                 instance.model_row_1, instance.model_row_2);
            const float score = glm::length(bounds.extent);
            const auto lowest = std::min_element(candidates.begin(), candidates.end());
            if (score > lowest->first) {
                *lowest = {score, i};
            }
        }
    }
    occluder_candidate_count_ = 0;
    for (const auto &[score, index] : candidates) {
        if (score > 0) {
            occluder_candidates_[occluder_candidate_count_++] = index;
        }
    }
    // Group positions stay fixed across pose updates. Only a scene rebuild
    // can change the size or the membership of the skinned subset.
    skin_shadow_ranges_.assign(enable_skin_shadow_lod_ && !skinned_bounds_draws_.empty()
        ? visibility_groups_.size() : 0U, ShadowIndexRange{});
    refresh_skin_shadow_ranges();
    ++gpu_scene_revision_;
    gpu_packet_revision_ = 0;
    reset_lod_history_ = true;
    hiz_valid_ = false;
    prev_committed_runtime_revision_ = 0U;
    packet_used_hiz_ = false;
}

void VulkanRenderer::refresh_skin_shadow_ranges() noexcept {
    if (skin_shadow_ranges_.empty()) return;
    assert(skin_shadow_ranges_.size() == visibility_groups_.size());
    for (const auto index : skinned_bounds_draws_) {
        auto& range = skin_shadow_ranges_[index + builtin_visibility_groups];
        range = {};
        const auto& draw = editor_model_draws_[index];
        if (!draw.uses_skinned_pool || draw.instance_count != 1U || draw.tessellation.enabled()) continue;
        const auto& asset = editor_model_assets_[draw.asset_index];
        const auto& part = asset.submeshes[draw.submesh_index];
        // Deferred assets need the original command ranges for LOD feedback.
        if (!part.shadow_range.levels || asset.entry_lod || part.impostor_sphere.w != 0.F || part.morph.flags ||
            (draw.coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask |
                              material_grass_wind_bit))) continue;
        range = part.shadow_range;
    }
}

void VulkanRenderer::sync_gpu_visibility_skinned_draws() noexcept {
    if (visibility_pipeline_.get() == VK_NULL_HANDLE ||
        visibility_groups_.size() != 2U + editor_model_draws_.size() ||
        visibility_commands_.size() != visibility_groups_.size() * model_lod_count) {
        return;
    }
    const auto count = static_cast<std::uint32_t>(scene_metadata_.size());
    for (std::size_t d = 0U; d < editor_model_draws_.size(); ++d) {
        const auto &draw = editor_model_draws_[d];
        const auto &mesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        const bool base_only = force_indirect_lod0(draw);
        VisibilityGroup &grp = visibility_groups_[2U + d];
        grp = model_visibility_group(mesh.lod_count, mesh.lod_first, mesh.lod_error, base_only);
        grp.weather_cells = weather_eligible(draw, mesh) ? mesh.weather_cells : 0;
        grp.lod_sphere = mesh.lod_sphere;
        grp.impostor_sphere = mesh.impostor_sphere;
        grp.range = {draw.first_instance, draw.instance_count,
                     static_cast<std::uint32_t>(draw.vertex_offset),
                     base_only ? 1U : 0U};
        const std::size_t cmd_base = (2U + d) * model_lod_count;
        for (std::size_t lod = 0; lod < model_lod_count; ++lod) {
            visibility_commands_[cmd_base + static_cast<std::size_t>(lod)] = {
                grp.counts[lod], 0U, grp.firsts[lod], draw.vertex_offset,
                draw.first_instance + static_cast<unsigned>(lod) * count};
        }
    }
    refresh_skin_shadow_ranges();
    ++gpu_scene_revision_;
    reset_lod_history_ = true;
    hiz_valid_ = false;
    prev_committed_runtime_revision_ = 0U;
    packet_used_hiz_ = false;
}

void VulkanRenderer::prepare_gpu_scene_packet(const glm::mat4 &vp, glm::vec3 camera, VkExtent2D extent,
                                               bool weather_changed) {
    const bool fade_enabled = !editor_model_draws_.empty() && visibility_settings_.lod &&
                              (local_lod_fades_ || lod_fade_actual() != LodFadePattern::off);
    const bool use_hlod = !hlod_packets_.empty() && visibility_settings_.hlod && visibility_settings_.lod &&
        visibility_settings_.hlod_pixels > 0.F && !wireframe_ && lod_fade_actual() == LodFadePattern::off;
    const bool hlod_changed = use_hlod != hlod_active_;
    hlod_active_ = use_hlod;
    if (hlod_changed) hiz_valid_ = false;
    const float camera_step = hiz_valid_ ? glm::length(camera - hiz_camera_) : 0.0F;
    const bool runtime_changed = hiz_runtime_revision_ != runtime_transforms_.revision();
    const bool hiz_ready = should_use_hiz_occlusion() && hiz_valid_ && hiz_mip_count_ > 0U &&
        hiz_document_revision_ == editor_scene_revision_ && gpu_packet_revision_ == gpu_scene_revision_ &&
        hiz_source_extent_.width == extent.width && hiz_source_extent_.height == extent.height &&
        std::isfinite(camera_step) && camera_step <= 5.F &&
        (hiz_rigid_only_ ||
         ((!runtime_changed || hiz_runtime_revision_ == prev_committed_runtime_revision_) &&
          (hiz_skin_revision_ == skin_palette_revision_ || hiz_skin_revision_ == packet_skin_palette_revision_)));
    // Only full-scene history can contain old actor and terrain footprints.
    const bool dynamic_history = hiz_ready && !hiz_rigid_only_;
    const auto guard = glm::vec2(2) / glm::vec2(extent.width, extent.height);
    scene_hiz_mask_.fill(0);
    // Before editing either array, both still describe the last submitted
    // frame. In dynamic history a moved instance bypasses Hi-Z at its
    // destination. Its old pixels must not occlude another object either.
    const auto invalidate_record = [&](std::uint32_t i) {
        assert(i < visibility_sources_.size() && i < scene_packet_.size());
        const auto& source = visibility_sources_[i];
        const auto group = source.group_lod & VisibilitySource::group_mask;
        // Blended draws do not write depth. Alpha-tested foliage does.
        if (group >= 2U && group - 2U < editor_model_draws_.size() &&
            (editor_model_draws_[group - 2U].coverage & material_coverage_transparent_mask)) return;
        const auto& old = scene_packet_[i].current;
        const auto bounds = transform_bounds({source.center, glm::vec3(source.extent)},
            old.model_row_0, old.model_row_1, old.model_row_2);
        invalidate_hiz_bounds(scene_hiz_mask_, hiz_view_projection_, bounds, guard);
    };
    if (dynamic_history && runtime_changed) {
        for (const auto node : runtime_transforms_.dirty_indices()) {
            assert(node < node_record_heads_.size());
            for (auto i = node_record_heads_[node]; i != UINT32_MAX; i = node_record_next_[i]) {
                const auto id = scene_metadata_[i].id;
                // commit() also dirties settled motion vectors for one frame.
                if (runtime_transforms_.current(id) != runtime_transforms_.previous(id))
                    invalidate_record(i);
            }
        }
    }
    // Both frame slots reclassify after an input change. Their existing
    // fence-delayed counters keep a stationary transition advancing.
    const bool scene_reset = gpu_packet_revision_ != gpu_scene_revision_;
    const bool skin_draws_changed = packet_skinned_draw_revision_ != skinned_draw_revision_;
    const bool skin_changed = packet_skin_palette_revision_ != skin_palette_revision_;
    const bool full_skin_refresh = scene_reset || skin_draws_changed;
    if (skin_changed || full_skin_refresh) {
        for (auto& slot : skinned_node_slots_) {
            if (full_skin_refresh || slot.bounds_pose_revision != slot.pose_revision) {
                slot.posed_bounds.reset();
            }
        }
        for (const auto draw_index : skinned_bounds_draws_) {
            const auto& draw = editor_model_draws_[draw_index];
            if (!full_skin_refresh) {
                if (!draw.uses_skinned_pool) continue;
                const auto slot_index = find_skinned_slot_index(draw.node_id);
                if (slot_index &&
                    skinned_node_slots_[*slot_index].bounds_pose_revision ==
                        skinned_node_slots_[*slot_index].pose_revision) {
                    continue;
                }
            }
            const Bounds local = posed_submesh_bounds(draw);
            for (auto i = draw.first_instance; i < draw.first_instance + draw.instance_count; ++i) {
                if (dynamic_history && skin_changed) invalidate_record(i);
                auto& source = visibility_sources_[i];
                source.center = local.center;
                source.extent = glm::vec4(local.extent, source.extent.w);
            }
        }
        for (auto& slot : skinned_node_slots_) {
            slot.bounds_pose_revision = slot.pose_revision;
        }
        packet_skin_palette_revision_ = skin_palette_revision_;
        packet_skinned_draw_revision_ = skinned_draw_revision_;
    }
    const auto depth_revision = snow_surface_.depth_revision();
    const bool surface_changed = dynamic_history && hiz_surface_revision_ != depth_revision;
    // Rigid groups keep the same bounds until their first runtime motion.
    // set_runtime_transform removes a promoted group from CPU rejection.
    const bool frustum_changed = scene_reset || packet_document_revision_ != editor_scene_revision_ ||
                                 packet_extent_.width != extent.width || packet_extent_.height != extent.height ||
                                 vp != packet_view_projection_;
    const bool changed = hlod_changed || frustum_changed || packet_runtime_revision_ != runtime_transforms_.revision() ||
                         weather_changed || skin_changed || skin_draws_changed ||
                         reset_lod_history_ || (fade_enabled && lod_fades_active_) ||
                         surface_changed || (hiz_ready && packet_hiz_generation_ != hiz_generation_) ||
                         (hiz_ready != packet_used_hiz_);
    if (changed) {
        ++gpu_visibility_revision_;
    }
    if (!changed && frames_[frame_index_].visibility.view_revision == gpu_visibility_revision_) {
        return;
    }
    const auto update_record = [&](std::uint32_t i) {
        auto current = editor_scene_instances_[i];
        const auto id = scene_metadata_[i].id;
        TransformRows previous{current.model_row_0, current.model_row_1, current.model_row_2};
        if (runtime_transforms_.contains(id)) {
            const auto transform = runtime_transforms_.current(id);
            previous = runtime_transforms_.previous(id);
            current.model_row_0 = transform.x;
            current.model_row_1 = transform.y;
            current.model_row_2 = transform.z;
        }
        scene_metadata_[i].pack_material(current.material, i);
        scene_packet_[i] = {current, previous};
        for (auto &frame : frames_) {
            auto &f = frame.visibility;
            if (!f.dirty_flags[i]) {
                f.dirty_flags[i] = 1;
                f.dirty_records.push_back(i);
            }
        }
    };
    if (scene_reset) {
        scene_packet_.resize(scene_metadata_.size());
        for (auto &frame : frames_) {
            frame.scene_revision = 0;
        }
        for (std::uint32_t i = 0; i < scene_metadata_.size(); ++i) {
            update_record(i);
        }
        gpu_packet_revision_ = gpu_scene_revision_;
        ++packet_revision_;
    } else if (!runtime_transforms_.dirty_indices().empty()) {
        for (auto node : runtime_transforms_.dirty_indices()) {
            for (auto i = node_record_heads_[node]; i != UINT32_MAX; i = node_record_next_[i]) {
                update_record(i);
            }
        }
        ++packet_revision_;
    }
    auto padded = vp;
    for (int c = 0; c < 4; ++c) {
        padded[c][0] *= 1 - guard.x;
        padded[c][1] *= 1 - guard.y;
    }
    const auto frustum = camera_visibility_frustum(padded, camera);
    // Empty indirect draws still cost pipeline, material and command processing in
    // both camera passes. Only reject whole rigid groups using the same padded
    // planes as the GPU. A batch head can also draw other groups.
    if (frustum_changed) {
        // Bound CPU work per saved draw. On the RX 6800 test system recording
        // both passes cost ~150 ns per group, testing a bound cost ~4 ns.
        constexpr std::uint32_t max_group_tests = 32;
        assert(static_draw_plan_.empty() || draw_batches_.size() == editor_model_draws_.size());
        for (std::size_t i = 0; i < editor_model_draws_.size(); ++i) {
            auto& draw = editor_model_draws_[i];
            draw.outside_camera_frustum = false;
            if (!visibility_settings_.frustum || !draw.static_caster ||
                draw.instance_count > max_group_tests) continue;
            assert(draw.first_instance <= world_bounds_.size() &&
                   draw.instance_count <= world_bounds_.size() - draw.first_instance);
            const auto bounds = std::span{world_bounds_}.subspan(draw.first_instance, draw.instance_count);
            draw.outside_camera_frustum = std::ranges::none_of(bounds, [&](Bounds b) {
                // Leave borderline decisions to the GPU despite differences in FMA rounding.
                b.extent += 16.F * std::numeric_limits<float>::epsilon() *
                            (glm::abs(b.center) + b.extent + 1.F);
                return frustum.intersects(b);
            });
        }
        // Packet submission happens at the first member, even if that member
        // was culled. GPU visibility still filters each instance independently.
        for (const auto& batch : static_draw_plan_) {
            auto& head = editor_model_draws_[batch.head];
            if (!head.outside_camera_frustum) continue;
            for (unsigned j = 1; j < batch.count; ++j) {
                const auto member = opaque_model_draw_order_[std::size_t{batch.first} + j];
                if (!editor_model_draws_[member].outside_camera_frustum) {
                    head.outside_camera_frustum = false;
                    break;
                }
            }
        }
    }
    prepare_spom_lods(vp, extent, frustum);
    OcclusionGrid grid;
    grid.clear();
    if (visibility_settings_.occlusion && occluder_candidate_count_ > 0U) {
        std::array<std::pair<float, std::uint32_t>, 16> best{};
        for (unsigned c = 0; c < occluder_candidate_count_; ++c) {
            const auto i = occluder_candidates_[c];
            const auto &instance = scene_packet_[i].current;
            const auto bounds =
                transform_bounds(scene_metadata_[i].local_bounds, instance.model_row_0,
                                 instance.model_row_1, instance.model_row_2);
            if (!frustum.intersects(bounds)) {
                continue;
            }
            const float score =
                glm::length(bounds.extent) / std::max(glm::length(bounds.center - camera), .01F);
            const auto lowest = std::min_element(best.begin(), best.end());
            if (score > .05F && score > lowest->first) {
                *lowest = {score, i};
            }
        }
        for (const auto &[score, i] : best) {
            if (score == 0) {
                continue;
            }
            const auto &instance = scene_packet_[i].current;
            auto corners = bounds_corners(scene_metadata_[i].local_bounds);
            for (auto &p : corners) {
                const glm::vec4 point(p, 1);
                p = {glm::dot(instance.model_row_0, point), glm::dot(instance.model_row_1, point),
                     glm::dot(instance.model_row_2, point)};
            }
            grid.add_box(corners, padded, guard);
        }
    }
    const float pixels = .5F * std::max(
        glm::length(glm::vec3(vp[0][0], vp[1][0], vp[2][0])) * extent.width,
        glm::length(glm::vec3(vp[0][1], vp[1][1], vp[2][1])) * extent.height);
    const bool grid_occlusion_enabled = visibility_settings_.occlusion && grid.has_coverage();
    const bool automatic_cubes =
        visibility_settings_.backend == VisibilitySettings::Backend::automatic &&
        editor_model_draws_.empty();
    if (!automatic_cubes) {
        gpu_visibility_bypassed_ = false;
    }
    if (automatic_cubes) {
        // For cheap cubes, indirect indexing costs more than modest rejection.
        // A bounded sample only chooses to DRAW EXTRA instances; it never
        // decides visibility. Unsuitable predictions cannot create holes.
        constexpr std::uint32_t samples = 64;
        std::uint32_t retained = 0;
        for (std::uint32_t sample = 0; sample < samples; ++sample) {
            const auto i = static_cast<std::size_t>((std::uint64_t(sample) * 2654435761ULL) %
                                                    scene_packet_.size());
            const auto &instance = scene_packet_[i].current;
            const auto bounds =
                transform_bounds(scene_metadata_[i].local_bounds, instance.model_row_0,
                                 instance.model_row_1, instance.model_row_2);
            if ((!visibility_settings_.frustum || frustum.intersects(bounds)) &&
                (!grid_occlusion_enabled || !grid.occluded(bounds, padded, guard))) {
                ++retained;
            }
        }
        gpu_visibility_bypassed_ = retained > samples / 2;
    }
    if (automatic_cubes && gpu_visibility_bypassed_) {
        auto &stats = visibility_statistics_;
        stats = {};
        weather_rejected_ = 0;
        stats.submitted = static_cast<std::uint32_t>(scene_metadata_.size());
        stats.visible = stats.submitted;
        stats.lod_instances[0] = stats.submitted;
        stats.triangles =
            std::uint64_t(editor_ground_count_) * 2 + std::uint64_t(editor_cube_count_) * 12;
        stats.packet_revision = packet_revision_;
    }

    const bool use_hiz = hiz_ready && !gpu_visibility_bypassed_;
    const std::uint32_t active_mip0_w =
        use_hiz ? std::max(1U, hiz_source_extent_.width / 2U) : 1U;
    const std::uint32_t active_mip0_h =
        use_hiz ? std::max(1U, hiz_source_extent_.height / 2U) : 1U;
    std::uint32_t active_max_mip = 0U;
    if (use_hiz) {
        for (std::uint32_t s = std::max(active_mip0_w, active_mip0_h);
             s > 1U && active_max_mip + 1U < hiz_mip_count_; s >>= 1U) {
            ++active_max_mip;
        }
    }
    // Removed surfaces and replaced layouts may have no usable list of old
    // bounds. Start fully protected until the surface pass supplies that list.
    bool surface_guard = false;
    if (surface_changed) {
        for (std::size_t i = 0; i < depth_revision.size(); ++i)
            surface_guard |= hiz_surface_revision_[i] && hiz_surface_revision_[i] != depth_revision[i];
    }
    const bool masked = surface_guard || scene_hiz_mask_ != HizHistoryMask{};
    // Mip sampling already reports exact texture demand. In that mode only
    // a deferred mesh or an explicit content profile needs geometry masks.
    auto& visibility = frames_[frame_index_].visibility;
    visibility.content_feedback = profile_content_ || (detail_feedback_ &&
        (!deferred_models_.empty() || (!profile_mips_ && !pending_detail_.empty())));
    const auto first_mask = visibility.content_feedback
        ? static_cast<unsigned>(feedback_words(scene_draw_capacity_, false)) : 0U;
    // With the same eye and stationary-only depth, no previous footprint
    // of a mover can occlude its destination. A first motion invalidates
    // the rigid pyramid before this packet is prepared.
    const bool test_movers = use_hiz && hiz_rigid_only_ && camera == hiz_camera_;
    const std::uint32_t occlusion_flags =
        (grid_occlusion_enabled ? 1U : 0U) | (use_hiz ? 2U : 0U) | (masked ? 4U : 0U) |
        (test_movers ? 8U : 0U) | (first_mask << 4U);
    const bool binned = coarse_depth_order_active();
    const auto command_count = static_cast<unsigned>(visibility_commands_.size());
    const auto covered = frustum.covered_region();
    VisibilityUniforms uniform{
        padded,
        use_hiz ? hiz_view_projection_ : glm::mat4{1.0F},
        frustum.planes(),
        {camera, pixels},
        {guard, visibility_settings_.lod_pixel_error,
         fade_enabled ? std::clamp(fsr_frame_time_ms_ * 0.001F / lod_fade_seconds_, 0.0F, 1.0F)
                      : 0.0F},
        {static_cast<float>(active_mip0_w), static_cast<float>(active_mip0_h),
         static_cast<float>(active_max_mip), use_hiz ? camera_step : 0.0F},
        {static_cast<unsigned>(scene_metadata_.size()), visibility_settings_.frustum ? 1U : 0U,
         occlusion_flags,
         unsigned(visibility_settings_.lod) |
             (fade_enabled ? (unsigned(lod_fade_pattern_) << 1U) : 0U) |
             (binned ? 8U : 0U) | (command_count << 4U)},
        grid.depths(),
        covered ? glm::vec4(covered->center, 1.F) : glm::vec4(0),
        {covered ? covered->extent : glm::vec3(0),
         scene_impostors_fit_ && visibility_settings_.impostor_type != ImpostorType::off && visibility_settings_.lod
             ? (lod_fade_pattern_ == LodFadePattern::off ? -visibility_settings_.impostor_diameter_pixels : visibility_settings_.impostor_diameter_pixels)
             : 0.F}, packet_weather_, scene_hiz_mask_};
    uniform.frame_seconds = fsr_frame_time_ms_ * .001F;
    uniform.object_fades = fade_enabled && !visibility_fades_.empty();
    if (surface_guard) uniform.invalid_history.fill(UINT32_MAX);
    surface_occlusion_={uniform.hiz_view_projection,uniform.hiz_params,uniform.guard_error};
    if (!gpu_visibility_bypassed_) {
        frames_[frame_index_].visibility.uniform.write(std::as_bytes(std::span{&uniform, 1}));
    }
    const auto terrain_projection =
        lod_projection(terrain_bounds_, vp, {extent.width, extent.height});
    terrain_lod_ = visibility_settings_.lod
                       ? select_lod(terrain_lod_error_, 1, terrain_projection.nearest_depth,
                                    terrain_projection.pixels, terrain_lod_,
                                    visibility_settings_.lod_pixel_error)
                       : 0;
    packet_view_projection_ = vp;
    packet_extent_ = extent;
    packet_runtime_revision_ = runtime_transforms_.revision();
    packet_document_revision_ = editor_scene_revision_;
    packet_used_hiz_ = use_hiz;
    packet_hiz_generation_ = hiz_generation_;
}

void VulkanRenderer::upload_gpu_scene_records(VkCommandBuffer command, FrameContext &frame) {
    auto &f = frame.visibility;
    record_copies_.clear();
    if (frame.scene_revision == 0) {
        const auto bytes = std::as_bytes(std::span{scene_packet_});
        if (!bytes.empty()) {
            frame.scene_upload_buffer.write(bytes);
            record_copies_.push_back({0, 0, bytes.size()});
        }
    } else {
        for (auto i : f.dirty_records) {
            const auto offset = VkDeviceSize(i) * sizeof(RuntimeGpuInstance);
            if (!record_copies_.empty() && record_copies_.back().srcOffset + record_copies_.back().size == offset)
                record_copies_.back().size += sizeof(RuntimeGpuInstance);
            else
                record_copies_.push_back({offset, offset, sizeof(RuntimeGpuInstance)});
        }
        frame.scene_upload_buffer.write_ranges(std::as_bytes(std::span{scene_packet_}), record_copies_);
    }
    if (!record_copies_.empty()) {
        vkCmdCopyBuffer(command, frame.scene_upload_buffer.handle(),
                        frame.scene_instance_buffer.handle(),
                        static_cast<unsigned>(record_copies_.size()), record_copies_.data());
        barrier(command, frame.scene_instance_buffer.handle(), VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | instance_shader_stages() | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT);
    }
    for (auto i : f.dirty_records) {
        f.dirty_flags[i] = 0;
    }
    f.dirty_records.clear();
    frame.scene_revision = packet_revision_;
    frame.scene_source_revision = 0; // GPU dirty-record uploads own this version.
}

void VulkanRenderer::record_gpu_visibility(VkCommandBuffer command, FrameContext &frame, ShadowCascadeUpdate shadows) {
    if (!gpu_visibility_active_ || mode_ == RunMode::instancing) {
        return;
    }
    auto &f = frame.visibility;
    if (gpu_visibility_bypassed_) {
        f.view_revision = gpu_visibility_revision_;
        f.statistics_valid = false;
        return;
    }
    const bool upload_commands = f.scene_revision != gpu_scene_revision_;
    // Allocate the cut buffer before writing the batch descriptor for this slot.
    if (upload_commands && cluster_stride_words_) upload_cluster_scene(command, f);
    if (f.hlod_revision != hlod_revision_ || f.hlod_dirty != hlod_.changes().size() || f.hlod_staging.size() || f.hlod_retired.size())
        prepare_hlod_scene(command, f);
    if ((!static_draw_plan_.empty() || !sun_batches_.empty() || !hlod_packets_.empty()) && f.batch_revision != gpu_scene_revision_) {
        prepare_static_batches(f);
        f.view_revision = 0;
    } else if (!f.changed_batch_textures.empty()) {
        copy_batch_textures(f, false);
    }
    if (!sun_batches_.empty() && sun_compact_bindings_ != visibility_settings_.compact_depth)
        select_sun_geometry();
    if (!sun_batches_.empty() && f.sun_membership_revision != sun_membership_revision_) {
        const auto offset = (VkDeviceSize{f.sun_batch_header} + 1U) * sizeof(glm::uvec4);
        const auto entries = std::as_bytes(std::span{sun_sources_});
        f.batch_lookup.write(entries, offset);
        f.batch_lookup.write(std::as_bytes(std::span{sun_batches_}), offset + entries.size());
        f.sun_membership_revision = sun_membership_revision_;
    }
    const auto groups_offset = group_staging_offset(scene_draw_capacity_);
    const auto commands_offset = groups_offset + group_buffer_bytes(scene_draw_capacity_, enable_skin_shadow_lod_);
    if (upload_commands) {
        f.shadow_work = {};
        f.shadow_work_revision = 0;
    }
    // Only restored tiles consume the sparse list. Upload before any shader
    // reads the group buffer, even when the camera has no new work.
    if (frame.shadow_gpu_visibility && shadows.mask && (shadows.reuse & static_shadow_valid_) == shadows.mask)
        record_shadow_work(command, f);
    if (upload_commands) {
        const auto sources = std::as_bytes(std::span{visibility_sources_});
        const auto fades = std::as_bytes(std::span{visibility_fades_});
        f.staging.write(sources, metadata_offset);
        if (!fades.empty()) f.staging.write(fades, metadata_offset + sources.size());
        const auto group_data = std::as_bytes(std::span{visibility_groups_});
        const auto ranges = std::as_bytes(std::span{skin_shadow_ranges_});
        f.staging.write(group_data, groups_offset);
        if (!ranges.empty()) f.staging.write(ranges, groups_offset + group_data.size());
        const auto indexed = std::as_bytes(std::span{visibility_commands_});
        f.staging.write(indexed, commands_offset);
        if (!mesh_commands_.empty())
            f.staging.write(std::as_bytes(std::span(mesh_commands_)), commands_offset + indexed.size());
        const VkBufferCopy metadata{metadata_offset, 0, sources.size() + fades.size()};
        const VkBufferCopy groups{groups_offset, 0, group_data.size() + ranges.size()};
        if (metadata.size) {
            vkCmdCopyBuffer(command, f.staging.handle(), f.metadata.handle(), 1, &metadata);
        }
        vkCmdCopyBuffer(command, f.staging.handle(), f.groups.handle(), 1, &groups);
        for (auto buffer : {f.metadata.handle(), f.groups.handle()}) {
            barrier(command, buffer, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        }
        f.scene_revision = gpu_scene_revision_;
        f.view_revision = 0;
    } else if (f.skin_palette_revision != skin_palette_revision_ && !skinned_source_ranges_.empty()) {
        record_copies_.clear();
        for (const auto& [first, count] : skinned_source_ranges_) {
            const auto bytes = std::as_bytes(std::span{visibility_sources_}.subspan(first, count));
            const VkDeviceSize offset = first * sizeof(VisibilitySource);
            record_copies_.push_back({metadata_offset + offset, offset, bytes.size()});
        }
        static_assert(metadata_offset == 0);
        f.staging.write_ranges(std::as_bytes(std::span{visibility_sources_}), record_copies_);
        vkCmdCopyBuffer(command, f.staging.handle(), f.metadata.handle(),
                        static_cast<std::uint32_t>(record_copies_.size()), record_copies_.data());
        barrier(command, f.metadata.handle(), VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        f.view_revision = 0;
    }
    f.skin_palette_revision = skin_palette_revision_;
    const bool task_read = use_tasks_ && !mesh_commands_.empty();
    if (!task_read && f.view_revision == gpu_visibility_revision_) return;
    if (hiz_pyramid_) {
        if (hiz_bound_[frame_index_] != hiz_pyramid_.view()) {
            const VkDescriptorImageInfo input{hiz_pyramid_.sampler(), hiz_pyramid_.view(),
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = f.descriptor, .dstBinding = 7, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &input};
            vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
            hiz_bound_[frame_index_] = input.imageView;
        }
        if (hiz_layout_ == VK_IMAGE_LAYOUT_UNDEFINED) {
            image_barrier(command, hiz_pyramid_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                          hiz_readers(),
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 0U, hiz_mip_count_);
            hiz_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
    } else if (hiz_fallback_ && hiz_fallback_layout_ == VK_IMAGE_LAYOUT_UNDEFINED) {
        image_barrier(command, hiz_fallback_.image(), VK_IMAGE_ASPECT_COLOR_BIT,
                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE,
                      hiz_readers(),
                      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        hiz_fallback_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    if (task_read) {
        const auto& tex = hiz_pyramid_ ? hiz_pyramid_ : hiz_fallback_;
        if (frame.task_pyramid != tex.view()) {
            const VkDescriptorImageInfo image{tex.sampler(), tex.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr,
                frame.scene_descriptor_set, 9, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &image};
            vkUpdateDescriptorSets(context_->device(), 1, &write, 0, nullptr);
            frame.task_pyramid = tex.view();
        }
    }
    if (f.view_revision == gpu_visibility_revision_) return;

    const auto commands_bytes = visibility_commands_.size() * sizeof(VkDrawIndexedIndirectCommand);
    const VkDeviceSize main_visible_bytes =
        visibility_header_bytes + model_lod_count * VkDeviceSize{scene_metadata_.size()} * sizeof(std::uint32_t);
    const bool binned = coarse_depth_order_active();
    const VkDeviceSize bin_counts_byte_offset =
        visibility_header_bytes + bin_counts_offset(scene_metadata_.size()) * sizeof(std::uint32_t);
    const VkDeviceSize bin_counts_bytes =
        VkDeviceSize{scene_metadata_.size()} * model_lod_count * sizeof(std::uint32_t);
    const VkDeviceSize scratch_byte_offset =
        visibility_header_bytes + scratch_offset(scene_metadata_.size()) * sizeof(std::uint32_t);
    const VkDeviceSize scratch_bytes =
        4ULL * VkDeviceSize{scene_metadata_.size()} * sizeof(std::uint32_t);
    const auto mesh_bytes = mesh_drawing_enabled_ ? mesh_commands_.size() * sizeof(VkDrawMeshTasksIndirectCommandEXT) : 0U;
    const auto all_commands_bytes = commands_bytes + mesh_bytes;
    // The frame fence protects the persistent draw ranges and firstInstance.
    // Only instanceCount changes with the view.
    if (upload_commands) {
        const VkBufferCopy commands{commands_offset, 0, all_commands_bytes};
        vkCmdCopyBuffer(command, f.staging.handle(), f.indirect.handle(), 1, &commands);
    }
    vkCmdFillBuffer(command, f.visible.handle(), 0, visibility_header_bytes, 0);
    f.hlod_statistics = hlod_active_;
    if (hlod_active_)
        vkCmdFillBuffer(command, f.hlod_draws.handle(), 0,
                        VkDeviceSize{hlod_header_words_} * sizeof(unsigned), 0);
    if (cluster_stride_words_)
        vkCmdFillBuffer(command, f.cluster_draws.handle(), 0,
                        (cluster_tasks_.size() + cluster_counters) * sizeof(unsigned), 0);
    const auto mask_offset = feedback_offset(scene_draw_capacity_, false);
    const auto mask_bytes = feedback_bytes(visibility_groups_.size());
    if (f.content_feedback) {
        assert(coverage_offset + mask_bytes <= f.readback.size() && mask_offset + mask_bytes <= f.visible.size());
        vkCmdFillBuffer(command, f.visible.handle(), mask_offset, mask_bytes, 0);
    }
    if (binned) {
        vkCmdFillBuffer(command, f.visible.handle(), bin_counts_byte_offset, bin_counts_bytes, 0);
    }
    // Draws, counters, masks and optional bins above are the only producers
    // in this frame. The scratch range is fully overwritten by compute.
    const VkMemoryBarrier2 uploaded{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &uploaded};
    vkCmdPipelineBarrier2(command, &dependency);
    barrier(command, visibility_lod_history_.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            reset_lod_history_ ? VK_PIPELINE_STAGE_2_TRANSFER_BIT
                               : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            reset_lod_history_
                ? VK_ACCESS_2_TRANSFER_WRITE_BIT
                : VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    if (reset_lod_history_) {
        vkCmdFillBuffer(command, visibility_lod_history_.handle(), 0, VK_WHOLE_SIZE, 0);
        barrier(command, visibility_lod_history_.handle(), VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        reset_lod_history_ = false;
    }
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE,
                            visibility_pipeline_layout_.get(), 0, 1, &f.descriptor, 0, nullptr);
    const auto dispatch_prefix = [&] {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, visibility_prefix_pipeline_.get());
        vkCmdDispatch(command, (static_cast<unsigned>(visibility_commands_.size()) + 63U) / 64U, 1, 1);
    };
    if (!binned && !upload_commands) {
        dispatch_prefix();
        barrier(command, f.indirect.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, 0U, commands_bytes);
    }
    if (hlod_active_) bind_hlod_visibility(command, f, binned);
    else vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE,
        binned ? visibility_binned_pipeline_.get() : visibility_pipeline_.get());
    const auto groups = hlod_active_ ? hlod_.camera_groups() :
        (static_cast<unsigned>(scene_metadata_.size()) + 127U) / 128U;
    vkCmdDispatch(command, groups, 1, 1);
    // The HLOD variant uses an extra set and push constants. Restore the
    // original layout for prefix/scatter, mesh commands and cluster selection.
    if (hlod_active_) vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE,
        visibility_pipeline_layout_.get(), 0, 1, &f.descriptor, 0, nullptr);
    if (binned) {
        barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                bin_counts_byte_offset, bin_counts_bytes);
        dispatch_prefix();
        barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                bin_counts_byte_offset, bin_counts_bytes);
        barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT, scratch_byte_offset, scratch_bytes);
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE,
                          visibility_scatter_pipeline_.get());
        vkCmdDispatch(command, (static_cast<unsigned>(scene_metadata_.size()) + 127U) / 128U, 1, 1);
    }
    barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            model_shader_stages() | VK_PIPELINE_STAGE_2_TRANSFER_BIT |
                (cluster_stride_words_ ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : 0),
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT, 0U,
            main_visible_bytes);
    if (hlod_active_) {
        barrier(command, f.hlod_draws.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT,
                VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT);
    }
    if (mesh_bytes || cluster_stride_words_) {
        barrier(command, f.indirect.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, 0U, commands_bytes);
    }
    if (mesh_bytes) {
        vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, mesh_commands_pipeline_.get());
        vkCmdDispatch(command, (static_cast<unsigned>(mesh_commands_.size()) + 63U) / 64U, 1, 1);
    }
    barrier(command, f.indirect.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT, 0U, all_commands_bytes);
    if (cluster_stride_words_) {
        select_clusters(command, f);
        barrier(command, f.cluster_draws.handle(),
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT |
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT |
                    VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }
    if (!static_draw_plan_.empty()) compact_static_draws(command, f);
    if (f.content_feedback) {
        barrier(command, f.visible.handle(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, mask_offset, mask_bytes);
        const VkBufferCopy copy{mask_offset, coverage_offset, mask_bytes};
        vkCmdCopyBuffer(command, f.visible.handle(), f.readback.handle(), 1, &copy);
    }
    if (hlod_active_) {
        const VkBufferCopy counts{0, hlod_feedback_offset, hlod_counters * sizeof(unsigned)};
        vkCmdCopyBuffer(command, f.hlod_draws.handle(), f.readback.handle(), 1, &counts);
    }
    const VkBufferCopy counters{0, 0, visibility_header_bytes};
    vkCmdCopyBuffer(command, f.visible.handle(), f.readback.handle(), 1, &counters);
    if (cluster_stride_words_) {
        const VkBufferCopy cluster_counts{cluster_tasks_.size() * sizeof(std::uint32_t),
                                          visibility_header_bytes, cluster_feedback_bytes};
        vkCmdCopyBuffer(command, f.cluster_draws.handle(), f.readback.handle(), 1, &cluster_counts);
    }
    barrier(command, f.readback.handle(), VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
            VK_ACCESS_2_HOST_READ_BIT);
    f.statistics_valid = true;
    f.statistics_sources = static_cast<unsigned>(scene_metadata_.size());
    f.statistics_groups = static_cast<unsigned>(visibility_groups_.size());
    f.view_revision = gpu_visibility_revision_;
}

void VulkanRenderer::read_gpu_visibility(FrameContext &frame) {
    auto &f = frame.visibility;
    const bool coverage = profile_content_ && frame.submitted_serial > profile_after_ &&
                          frame.submitted_serial <= profile_cutoff_;
    const auto group_mask = [](std::span<const std::byte> data, std::size_t draw) {
        const auto offset = (draw + builtin_visibility_groups) * sizeof(std::uint32_t);
        assert(offset + sizeof(std::uint32_t) <= data.size());
        std::uint32_t mask{};
        std::memcpy(&mask, data.data() + offset, sizeof(mask));
        return mask;
    };
    constexpr auto levels = (1U << model_lod_count) - 1U;
    constexpr auto cascades = 4U;
    constexpr auto shadow_bits = cascades * model_lod_count;
    static_assert(shadow_bits + model_lod_count <= 32);
    const auto record_levels = [&](const EditorModelDraw& draw, EditorModelSubmesh& part, unsigned mask) {
        // Camera and all views contribute to one minimum LOD per asset.
        // A proof records every level, including both sides of a fade.
        if (!mask) return;
        request_finer_model(draw.asset_index, static_cast<unsigned>(std::countr_zero(mask)));
        if (!coverage) return;
        const auto first = editor_model_assets_[draw.asset_index].entry_lod;
        assert(first < model_lod_count);
        const auto missing = (1U << first) - 1U;
        const auto actual = (mask & ~missing) | ((mask & missing) ? 1U << first : 0U);
        part.completed_lods |= actual;
        if (draw.uses_skinned_pool) part.skinned_levels |= actual;
    };
    if ((coverage || (f.shadow_groups && !deferred_models_.empty())) &&
        f.shadow_calls.size() == editor_model_draws_.size() &&
        (!f.shadow_groups || f.scene_revision == gpu_scene_revision_)) {
        const auto masks = f.shadow_groups && f.shadow_groups == editor_model_draws_.size() + builtin_visibility_groups
            ? f.shadow_feedback.read_completed_bytes(feedback_bytes(f.shadow_groups))
            : std::span<const std::byte>{};
        for (std::size_t i = 0; i < f.shadow_calls.size(); ++i) {
            const auto calls = f.shadow_calls[i];
            if (!calls) continue;
            const auto direct = coverage ? calls >> shadow_bits : 0U;
            const auto mask = masks.empty() ? 0U : group_mask(masks, i);
            if (!(direct | mask)) continue;
            const auto& draw = editor_model_draws_[i];
            auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
            part.completed_lods |= direct;
            if (draw.uses_skinned_pool) part.skinned_levels |= direct;
            // Only commands actually issued by the CPU count. A rejected
            // tile or a skin proxy must not promote the ordinary mesh.
            unsigned ordinary = 0U;
            for (unsigned c = 0; c < cascades; ++c) {
                const auto issued = (calls >> (c * model_lod_count)) & levels;
                ordinary |= issued & (mask >> (c * model_lod_count));
                if (coverage && draw.uses_skinned_pool && (issued & part.shadow_range.levels) &&
                    (mask & (1U << (shadow_bits + c)))) part.profiled_shadow_range = true;
            }
            record_levels(draw, part, ordinary);
        }
    }
    if (!f.statistics_valid) return;
    f.statistics_valid = false;
    if (!gpu_visibility_active_ || f.scene_revision != gpu_scene_revision_) return;
    // The frame fence has already completed. No GPU wait or allocation here.
    const auto bytes = f.readback.read_completed_bytes(f.content_feedback
        ? coverage_offset + feedback_bytes(f.statistics_groups)
        : coverage_offset);
    if (f.content_feedback && f.statistics_groups == editor_model_draws_.size() + builtin_visibility_groups) {
        // An unchanged camera reuses the previous command buffer indefinitely.
        // Demand lasts for that visibility revision, not a fixed number of frames.
        ++detail_revision_;
        const auto masks = bytes.subspan(coverage_offset);
        for (std::size_t i = 0; i < editor_model_draws_.size(); ++i) {
            const auto mask = group_mask(masks, i) & levels;
            if (!mask) continue;
            const auto& draw = editor_model_draws_[i];
            auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
            if (!profile_mips_ && !pending_detail_.empty()) demand_material(part, draw, false);
            // Cluster cuts and mesh dispatches need separate proof. Their
            // candidates can still request finer geometry.
            if (!coverage || (draw.cluster_task == UINT32_MAX && !draw.mesh_shader_eligible &&
                              part.impostor_type == ImpostorType::off))
                record_levels(draw, part, mask);
            else
                request_finer_model(draw.asset_index, static_cast<unsigned>(std::countr_zero(mask)));
        }
    }
    std::array<std::uint32_t, 7U + model_lod_count> counters{};
    std::memcpy(counters.data(), bytes.data(), sizeof(counters));
    auto &stats = visibility_statistics_;
    stats = {};
    stats.submitted = f.statistics_sources - counters[5 + model_lod_count];
    stats.impostors = counters[4 + model_lod_count];
    stats.impostor_triangles = counters[6 + model_lod_count];
    stats.impostor_atlas_bytes = impostor_atlas_bytes_;
    stats.visible = counters[0];
    weather_rejected_ = counters[1];
    stats.occlusion_rejected = counters[2] + weather_rejected_;
    assert(stats.visible + stats.occlusion_rejected <= stats.submitted);
    stats.frustum_rejected = stats.submitted - stats.visible - stats.occlusion_rejected;
    std::copy_n(counters.begin() + 4, model_lod_count, stats.lod_instances.begin());
    // Visible counts sources once, while the histogram counts both roles,
    // including an authored empty section. No extra readback or GPU wait.
    std::uint32_t emitted = 0;
    for (const auto count : stats.lod_instances) emitted += count;
    lod_fades_active_ = emitted > stats.visible;
    stats.triangles = counters[3];
    stats.model_groups = f.statistics_groups - 2;
    stats.cluster_groups = cluster_group_count_;
    stats.cluster_fallbacks = cluster_fallbacks_;
    stats.cluster_command_bytes = cluster_stride_words_ * sizeof(std::uint32_t);
    if (cluster_stride_words_) {
        std::array<std::uint32_t, cluster_counters> cut{};
        std::memcpy(cut.data(), bytes.data() + visibility_header_bytes, sizeof(cut));
        stats.clusters = cut[0];
        stats.cluster_leaves = cut[1];
        stats.cluster_input_triangles = cut[2];
        stats.cluster_triangles = cut[3];
        stats.cluster_instances = cut[4];
        stats.cluster_coarse_draws = cut[5];
        stats.triangles = std::uint64_t{counters[3] - cut[2]} + cut[3];
    }
    stats.hlod_candidates = hlod_.sources;
    stats.hlod_nodes = static_cast<unsigned>(hlod_.nodes.size());
    stats.hlod_geometry_bytes = hlod_geometry_.size();
    stats.hlod_active = f.hlod_statistics;
    for (const auto& slot : frames_)
        stats.hlod_frame_bytes += slot.visibility.hlod_nodes.size() + slot.visibility.hlod_draws.size();
    if (f.hlod_statistics) {
        std::array<std::uint32_t, hlod_counters> cut{};
        std::memcpy(cut.data(), bytes.data() + hlod_feedback_offset, sizeof(cut));
        stats.hlod_draws = cut[0];
        stats.hlod_sources = cut[1];
        stats.hlod_triangles = cut[2];
        stats.hlod_parents = cut[3];
        stats.hlod_input_triangles = cut[4];
        stats.hlod_culled_sources = cut[5];
        assert(cut[2] <= cut[4] && cut[4] <= stats.triangles);
        stats.triangles = stats.triangles - cut[4] + cut[2];
    }
    stats.packet_revision = packet_revision_;
    assert(stats.visible + stats.frustum_rejected + stats.occlusion_rejected == stats.submitted);
}
} // namespace nane
