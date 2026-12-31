#include "vulkan_renderer.hpp"
#include <algorithm>
#include <bit>

namespace nane {
bool VulkanRenderer::hlod_supported() const noexcept {
#if NANE_EDITOR_ENABLED
    return authored_scene_enabled_ && gpu_visibility_available() &&
           visibility_settings_.backend != VisibilitySettings::Backend::cpu &&
           hlod_pipeline_.get() && hlod_binned_pipeline_.get() && batch_compute_.get() &&
           batch_indexed_maps_ && hlod_materials_supported_;
#else
    return false;
#endif
}
#if NANE_EDITOR_ENABLED
void VulkanRenderer::create_hlod_pipeline() {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    for (unsigned i = 0; i < bindings.size(); ++i)
        bindings.at(i) = {.binding = i, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                       .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
    const VkDescriptorSetLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = static_cast<unsigned>(bindings.size()), .pBindings = bindings.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(context_->device(), &layout, nullptr,
        hlod_layout_.put(context_->device(), vkDestroyDescriptorSetLayout)));
    const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, 6*sizeof(unsigned)};
    const std::array sets{visibility_layout_.get(), hlod_layout_.get()};
    const VkPipelineLayoutCreateInfo pl{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 2, .pSetLayouts = sets.data(), .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    VK_CHECK(vkCreatePipelineLayout(context_->device(), &pl, nullptr,
        hlod_pipeline_layout_.put(context_->device(), vkDestroyPipelineLayout)));
    const auto create = [&](DeviceObject<VkPipeline>& target, const char* file) {
        const auto shader = load_shader(file);
        const VkComputePipelineCreateInfo pipeline{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                      .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader.get(), .pName = "main"},
            .layout = hlod_pipeline_layout_.get()};
        VK_CHECK(vkCreateComputePipelines(context_->device(), pipeline_cache_, 1, &pipeline, nullptr,
            target.put(context_->device(), vkDestroyPipeline)));
        context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, reinterpret_cast<std::uint64_t>(target.get()), file);
    };
    create(hlod_pipeline_, "hlod_scene_visibility.comp.spv");
    create(hlod_binned_pipeline_, "hlod_scene_visibility_binned.comp.spv");
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, max_frames_in_flight * 3};
    const VkDescriptorPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = max_frames_in_flight, .poolSizeCount = 1, .pPoolSizes = &size};
    VK_CHECK(vkCreateDescriptorPool(context_->device(), &pool, nullptr,
        hlod_pool_.put(context_->device(), vkDestroyDescriptorPool)));
    for (auto& frame : frames_) {
        const VkDescriptorSetAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = hlod_pool_.get(), .descriptorSetCount = 1, .pSetLayouts = &sets[1]};
        VK_CHECK(vkAllocateDescriptorSets(context_->device(), &allocation, &frame.visibility.hlod_set));
    }
}

void VulkanRenderer::build_hlod_scene() {
    if (!hlod_supported() || visibility_settings_.hlod_pixels <= 0.F) return;
    const auto& limits = context_->properties().limits;
    const auto max_range = std::min<VkDeviceSize>(limits.maxStorageBufferRange, context_->max_buffer_bytes());
    const auto alignment = limits.minStorageBufferOffsetAlignment;
    const auto budget = context_->local_upload_headroom();
    const auto geometry_budget = std::min(budget, context_->max_buffer_bytes());
    if (geometry_budget < alignment) return;
    std::vector<unsigned> candidates;
    candidates.reserve(opaque_model_draw_order_.size());
    for (auto i : opaque_model_draw_order_) {
        const auto& draw = editor_model_draws_[i];
        // A repeated mesh is already one instanced draw. Keep one copy of its
        // geometry, even if there are thousands of placements in this cell.
        if (!draw.static_caster || !draw.final_positions || draw.local_lod_fade ||
            draw.opaque_surface != OpaqueSurface::standard || draw.instance_count != 1 ||
            draw.vertex_offset || draw.uses_skinned_pool || draw.material_slot >= material_slots_.size()) continue;
        const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        const auto& shape = part.hlod;
        const auto& asset = editor_model_assets_[draw.asset_index];
        if (shape.block_bases.empty() || !asset.geometry || !asset.geometry->vertex_address ||
            part.impostor_sphere.w != 0.F ||
            shape.far_level > scene_metadata_[draw.first_instance].lod.max_level ||
            draw.material_slot * editor_material_emissive_stride_ / sizeof(glm::vec4) >= (1U << 24U)) continue;
        candidates.push_back(i);
    }
    if (candidates.size() < 2) return;
    // Split descriptor pages in spatial order. Crossing the device's texture
    // array starts another independent tree, with its own compacted range.
    std::ranges::sort(candidates, [&](unsigned a, unsigned b) {
        const auto& x = editor_model_draws_[a];
        const auto& y = editor_model_draws_[b];
        if (x.coverage != y.coverage) return x.coverage < y.coverage;
        const auto left = world_bounds_[x.first_instance].center.x;
        const auto right = world_bounds_[y.first_instance].center.x;
        return left == right ? a < b : left < right;
    });
    hlod_.source_leaves.assign(scene_metadata_.size(), UINT32_MAX);
    std::vector<HlodMember> members;
    std::array<unsigned, batch_texture_slots> slots{};
    for (std::size_t i = 0; i < candidates.size();) {
        const auto head = candidates[i];
        unsigned used = 0;
        members.clear();
        while (i < candidates.size()) {
            const auto& draw = editor_model_draws_[candidates[i]];
            if (draw.coverage != editor_model_draws_[head].coverage) break;
            const auto end = slots.begin() + used;
            const auto found = std::find(slots.begin(), end, draw.material_slot);
            if (found == end) {
                if (used == batch_texture_slots) break;
                slots.at(used++) = draw.material_slot;
            }
            const auto record = draw.material_slot * editor_material_emissive_stride_ / sizeof(glm::vec4);
            const auto material = static_cast<unsigned>(found - slots.begin()) | (static_cast<unsigned>(record) << 8U);
            const auto source = draw.first_instance;
            const auto& rows = editor_scene_instances_[source];
            const auto scale = lod_transform_scale(rows.model_row_0, rows.model_row_1, rows.model_row_2) *
                               scene_metadata_[source].lod.effective_detail();
            const auto& part = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
            const auto& shape = part.hlod;
            const auto& asset = editor_model_assets_[draw.asset_index];
            const auto address = asset.geometry->vertex_address;
            const auto& range = asset.vertex_buffer;
            if (range.offset > UINT64_MAX-address || range.offset > asset.geometry->vertices.size() ||
                range.bytes > asset.geometry->vertices.size()-range.offset)
                fatal("Invalid HLOD vertex range.");
            members.push_back({world_bounds_[source], scale * shape.middle_error, scale * shape.far_error,
                               source, material, draw.cluster_task != UINT32_MAX, &shape,
                               address+range.offset, range.bytes});
            ++i;
        }
        if (members.size() < 2) continue;
        const auto packet = static_cast<unsigned>(hlod_packets_.size());
        const auto max_leaves = hlod_.sources + members.size();
        const auto max_nodes = hlod_.nodes.size() + 2U * members.size() - 1;
        const auto header = hlod_counters + 5ULL * (packet+1ULL) + (max_nodes+31U)/32U;
        auto blocks = std::uint64_t{hlod_.blocks.size()};
        auto source_indices = std::uint64_t{hlod_.indices.size()};
        auto compacted = std::uint64_t{hlod_.compacted_indices};
        for (const auto& m : members) {
            blocks += m.shape->block_bases.size();
            source_indices += m.shape->indices.size();
            compacted += std::max(m.shape->middle_count,m.shape->far_count);
        }
        // One word per loose source, two per member, and two per branch
        // of at least two members.
        const auto node_bytes = max_nodes*sizeof(HlodNode) +
            (hlod_.source_leaves.size() + 2ULL*max_leaves)*sizeof(unsigned);
        const auto output_bytes = (header+compacted)*sizeof(unsigned);
        const auto scratch = max_frames_in_flight * (node_bytes + output_bytes);
        if (node_bytes > max_range || output_bytes > max_range || source_indices*sizeof(unsigned) > max_range ||
            scratch + alignment >= budget || blocks*sizeof(HlodVertexBlock) + alignment-1 > max_range) continue;
        const auto available = std::min<VkDeviceSize>(geometry_budget - alignment, budget - scratch - alignment);
        hlod_.append(members, {.batch = packet, .vertex_stride = model_vertex_stride_,
                               .max_buffer_bytes = available});
        if (hlod_.sources != max_leaves) continue;
        if (!batch_textures_.empty()) batch_page_offsets_.push_back(static_cast<unsigned>(batch_textures_.size()));
        const auto page = static_cast<unsigned>(batch_page_offsets_.size() - 1);
        for (unsigned j = 0; j < used; ++j) batch_textures_.push_back({slots.at(j), page});
        hlod_packets_.push_back({head, page, packet});
    }
    static_assert(sizeof(VkDrawIndexedIndirectCommand) == 5*sizeof(unsigned));
    hlod_header_words_ = static_cast<unsigned>(hlod_counters + hlod_packets_.size()*5U + (hlod_.nodes.size()+31U)/32U);
    hlod_.plan_camera();
}

void VulkanRenderer::prepare_hlod_scene(VkCommandBuffer command, GpuVisibilityFrame& f) {
    // This slot's fence also retires geometry replaced on its last use. All
    // readers and the replacement upload use the same graphics queue.
    f.hlod_retired.destroy();
    f.hlod_staging.destroy();
    if (hlod_geometry_revision_ != hlod_revision_) {
        f.hlod_retired = std::move(hlod_geometry_);
        hlod_geometry_revision_ = hlod_revision_;
        const auto align = context_->properties().limits.minStorageBufferOffsetAlignment;
        const auto keys = std::as_bytes(std::span{hlod_.blocks});
        hlod_index_offset_ = (keys.size()+align-1) & ~(align-1);
        if (hlod_packets_.empty()) return;
        const auto indices = std::as_bytes(std::span{hlod_.indices});
        const VkDeviceSize bytes = hlod_index_offset_ + indices.size();
        hlod_geometry_.create(*context_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "HLOD geometry");
        f.hlod_staging.create(*context_, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT, "HLOD upload");
        f.hlod_staging.write(keys);
        f.hlod_staging.write(indices, hlod_index_offset_);
        const VkBufferCopy copy{0, 0, bytes};
        vkCmdCopyBuffer(command, f.hlod_staging.handle(), hlod_geometry_.handle(), 1, &copy);
        const VkBufferMemoryBarrier2 ready{
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = hlod_geometry_.handle(), .size = VK_WHOLE_SIZE};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &ready};
        vkCmdPipelineBarrier2(command, &dependency);
        // A second frame needs the nodes, never another copy of the mesh.
        hlod_.blocks = decltype(hlod_.blocks){};
        hlod_.indices = decltype(hlod_.indices){};
    }
    if (hlod_packets_.empty()) {
        f.hlod_revision = hlod_revision_;
        f.hlod_dirty = 0;
        return;
    }
    if (f.hlod_revision == hlod_revision_) {
        while (f.hlod_dirty < hlod_.changes().size()) {
            const auto id = hlod_.changes()[f.hlod_dirty++];
            f.hlod_nodes.write(std::as_bytes(std::span{hlod_.nodes}.subspan(id, 1)), VkDeviceSize{id} * sizeof(HlodNode));
        }
        return;
    }
    const auto nodes = std::as_bytes(std::span{hlod_.nodes});
    const auto bytes = (VkDeviceSize{hlod_header_words_} + hlod_.compacted_indices) * sizeof(unsigned);
    const auto leaves = std::as_bytes(std::span{hlod_.camera_order});
    const auto input = nodes.size() + leaves.size();
    if (f.hlod_nodes.size() < input)
        f.hlod_nodes.create(*context_, input, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT, "HLOD tree");
    f.hlod_nodes.write(nodes);
    f.hlod_nodes.write(leaves, nodes.size());
    if (f.hlod_draws.size() < bytes)
        f.hlod_draws.create(*context_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
            0, "HLOD camera commands");
    const std::array<VkDescriptorBufferInfo, 3> infos{{{f.hlod_nodes.handle(), 0, input},
        {f.hlod_draws.handle(), 0, bytes}, {hlod_geometry_.handle(), hlod_index_offset_, VK_WHOLE_SIZE}}};
    std::array<VkWriteDescriptorSet, 3> writes{};
    for (unsigned i = 0; i < writes.size(); ++i)
        writes.at(i) = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = f.hlod_set, .dstBinding = i,
                     .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos.at(i)};
    vkUpdateDescriptorSets(context_->device(), static_cast<unsigned>(writes.size()), writes.data(), 0, nullptr);
    f.hlod_revision = hlod_revision_;
    f.hlod_dirty = hlod_.changes().size();
}

void VulkanRenderer::bind_hlod_visibility(VkCommandBuffer command, const GpuVisibilityFrame& f, bool binned) const {
    const std::array sets{f.descriptor, f.hlod_set};
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE,
        binned ? hlod_binned_pipeline_.get() : hlod_pipeline_.get());
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, hlod_pipeline_layout_.get(), 0, 2, sets.data(), 0, nullptr);
    const std::array push{static_cast<unsigned>(hlod_.nodes.size()*sizeof(HlodNode)/sizeof(unsigned)),
                          std::bit_cast<std::uint32_t>(visibility_settings_.hlod_pixels),
                          static_cast<unsigned>(hlod_counters + 5U*hlod_packets_.size()), hlod_header_words_,
                          hlod_.loose, hlod_.branches};
    vkCmdPushConstants(command, hlod_pipeline_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push.data());
}
#endif
} // namespace nane
