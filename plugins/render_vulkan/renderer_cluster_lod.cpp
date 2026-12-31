#include "vulkan_renderer.hpp"
#include <algorithm>

namespace nane {
#if NANE_EDITOR_ENABLED
void VulkanRenderer::create_cluster_pipelines() {
    assert(cluster_lod_supported());
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    for (unsigned i = 0; i < bindings.size(); ++i)
        bindings[i] = {.binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                       .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    const VkDescriptorSetLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<unsigned>(bindings.size()), .pBindings = bindings.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(context_->device(), &layout, nullptr,
        cluster_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    const std::array sets{visibility_layout_.get(), cluster_layout_.get()};
    const VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 2, .pSetLayouts = sets.data(), .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    VK_CHECK(vkCreatePipelineLayout(context_->device(), &pl, nullptr,
        cluster_pipeline_layout_.put(context_->device(), vkDestroyPipelineLayout)));
    const auto shader = load_shader("cluster_select.comp.spv");
    const VkComputePipelineCreateInfo pipeline{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader.get(), .pName = "main"},
        .layout = cluster_pipeline_layout_.get()};
    VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &pipeline, nullptr,
        cluster_pipeline_.put(context_->device(), vkDestroyPipeline)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<std::uint64_t>(cluster_pipeline_.get()),
                             "Hybrid camera cluster selection");
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, max_frames_in_flight * 3};
    const VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = max_frames_in_flight, .poolSizeCount = 1, .pPoolSizes = &size};
    VK_CHECK(vkCreateDescriptorPool(context_->device(), &pool, nullptr,
        cluster_pool_.put(context_->device(), vkDestroyDescriptorPool)));
    for (auto& frame : frames_) {
        const VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = cluster_pool_.get(), .descriptorSetCount = 1, .pSetLayouts = &sets[1]};
        VK_CHECK(vkAllocateDescriptorSets(context_->device(), &allocation, &frame.visibility.cluster_set));
    }
}

void VulkanRenderer::build_cluster_scene() {
    cluster_nodes_.clear();
    cluster_tasks_.clear();
    cluster_group_count_ = cluster_fallbacks_ = 0;
    const auto& limits = context_->properties().limits;
    const auto max_range = std::min<VkDeviceSize>(limits.maxStorageBufferRange, context_->max_buffer_bytes());
    static_assert(sizeof(VkDrawIndexedIndirectCommand) == 5 * sizeof(unsigned));
    std::uint64_t commands = 0;
    for (std::size_t i = 0; i < editor_model_draws_.size(); ++i) {
        auto& draw = editor_model_draws_[i];
        draw.cluster_task = UINT32_MAX;
        const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        const auto& tree = part.clusters;
        if (tree.size() < 2 || !draw.instance_count || draw.tessellation.enabled() || draw.uses_skinned_pool ||
            (draw.coverage & material_coverage_transparent_mask) || part.impostor_type != ImpostorType::off) continue;

        // A group shares a single cut across its surviving fine instances.
        // Each node can emit once. Coarser levels keep their own instanced draws.
        const auto count = std::uint64_t{tree.front().leaves} + model_lod_count - 1;
        const auto tasks = (tree.size() + cluster_task_lanes - 1) / cluster_task_lanes;
        const auto headers = cluster_tasks_.size() + tasks + cluster_counters;
        const auto node_bytes = (cluster_nodes_.size() + tree.size()) * sizeof(ClusterLodNode);
        const auto task_bytes = (cluster_tasks_.size() + tasks) * sizeof(glm::uvec4);
        if (node_bytes > max_range || task_bytes > max_range || node_bytes + task_bytes > context_->max_buffer_bytes() ||
            count > limits.maxDrawIndirectCount || headers + 5 * (commands + count) > max_range / sizeof(unsigned)) {
            // Retain the complete mesh ladder for this group, including fades.
            ++cluster_fallbacks_;
            continue;
        }

        const auto base = static_cast<unsigned>(cluster_nodes_.size());
        draw.cluster_task = static_cast<unsigned>(cluster_tasks_.size());
        cluster_tasks_.insert(cluster_tasks_.end(), tasks, glm::uvec4{
            base, static_cast<unsigned>(i + builtin_visibility_groups), draw.cluster_task,
            static_cast<unsigned>(commands)});
        commands += count;
        ++cluster_group_count_;
        cluster_nodes_.insert(cluster_nodes_.end(), tree.begin(), tree.end());
        // The root stores the exclusive end. On all other nodes reuse the
        // escape field for the nearest ancestor that actually has a proxy.
        // Each lane can now decide membership without retracing the root.
        cluster_nodes_[base].end = base + static_cast<unsigned>(tree.size());
        for (std::size_t j = 0; j < tree.size(); ++j) {
            if (tree[j].leaves == 1) continue;
            const auto parent = !j || tree[j].index_count ? base + static_cast<unsigned>(j) : cluster_nodes_[base+j].end;
            const auto right = tree[j+1].end;
            assert(right < tree.size() && tree[right].end == tree[j].end);
            cluster_nodes_[base+j+1].end = parent;
            cluster_nodes_[std::size_t{base} + right].end = parent;
        }
    }
    cluster_stride_words_ = cluster_tasks_.empty() ? 0U :
        static_cast<unsigned>(cluster_tasks_.size() + cluster_counters + 5 * commands);
}

void VulkanRenderer::upload_cluster_scene(VkCommandBuffer command, GpuVisibilityFrame& f) {
    // This slot has retired. Immutable inputs change only with the scene.
    const auto nodes = std::as_bytes(std::span{cluster_nodes_});
    const auto tasks = std::as_bytes(std::span{cluster_tasks_});
    const auto bytes = VkDeviceSize{cluster_stride_words_} * sizeof(unsigned);
    if (f.cluster_staging.size() < nodes.size() + tasks.size())
        f.cluster_staging.create(*context_, nodes.size() + tasks.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            VMA_MEMORY_USAGE_AUTO, VMA_ALLOCATION_CREATE_MAPPED_BIT |
            VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT, "Cluster scene staging");
    const auto upload = [&](GpuBuffer& buffer, std::span<const std::byte> data, VkDeviceSize offset, const char* name) {
        if (buffer.size() < data.size())
            buffer.create(*context_, data.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, name);
        f.cluster_staging.write(data, offset);
        const VkBufferCopy copy{offset, 0, data.size()};
        vkCmdCopyBuffer(command, f.cluster_staging.handle(), buffer.handle(), 1, &copy);
    };
    upload(f.cluster_nodes, nodes, 0, "Cluster hierarchy");
    upload(f.cluster_tasks, tasks, nodes.size(), "Cluster visibility tasks");
    if (f.cluster_draws.size() < bytes)
        f.cluster_draws.create(*context_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            0, "Cluster camera commands");
    const std::array<VkDescriptorBufferInfo, 3> infos{{{f.cluster_nodes.handle(), 0, nodes.size()},
        {f.cluster_tasks.handle(), 0, tasks.size()}, {f.cluster_draws.handle(), 0, bytes}}};
    std::array<VkWriteDescriptorSet, 3> writes{};
    for (unsigned i = 0; i < writes.size(); ++i)
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = f.cluster_set, .dstBinding = i,
                     .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i]};
    vkUpdateDescriptorSets(context_->device(), static_cast<unsigned>(writes.size()), writes.data(), 0, nullptr);
}

void VulkanRenderer::select_clusters(VkCommandBuffer command, GpuVisibilityFrame& f) {
    const auto layout = cluster_pipeline_layout_.get();
    const std::array sets{f.descriptor, f.cluster_set};
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, cluster_pipeline_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 2, sets.data(), 0, nullptr);
    struct Parameters { unsigned first, tasks, header; float error_pixels; };
    static_assert(sizeof(Parameters) == 16);
    const auto total = static_cast<unsigned>(cluster_tasks_.size());
    for (unsigned first = 0; first < total;) {
        const auto count = std::min(total - first, context_->properties().limits.maxComputeWorkGroupCount[0]);
        const Parameters push{first, total, total + cluster_counters,
            visibility_settings_.lod ? visibility_settings_.cluster_error_pixels : 0.F};
        vkCmdPushConstants(command, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        vkCmdDispatch(command, count, 1, 1);
        first += count;
    }
}

void VulkanRenderer::draw_clusters(VkCommandBuffer command, const GpuVisibilityFrame& f, unsigned task) const {
    const auto& group = cluster_tasks_[task];
    const auto buffer = f.cluster_draws.handle();
    const auto offset = (cluster_tasks_.size() + cluster_counters) * sizeof(unsigned) +
                        VkDeviceSize{group.w} * sizeof(VkDrawIndexedIndirectCommand);
    const auto count = cluster_nodes_[group.x].leaves + static_cast<unsigned>(model_lod_count) - 1U;
    vkCmdDrawIndexedIndirectCount(command, buffer, offset, buffer, task * sizeof(unsigned), count,
                                  sizeof(VkDrawIndexedIndirectCommand));
}
#endif
} // namespace nane
