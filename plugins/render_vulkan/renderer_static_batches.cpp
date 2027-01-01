#include "vulkan_renderer.hpp"

#include <algorithm>
#include <stdexcept>
#include <SDL3/SDL_stdinc.h>

namespace nane {
#if NANE_EDITOR_ENABLED
void VulkanRenderer::create_static_batches(const bool material_table, const bool indexed_textures) {
    static_assert(batch_texture_slots == 256 && model_lod_count == 6);
    static_assert(sizeof(VkDrawIndexedIndirectCommand) == 5 * sizeof(unsigned));
    const auto device = context_->device();
    constexpr auto images = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr auto fragment = VK_SHADER_STAGE_FRAGMENT_BIT;
    constexpr auto compute = VK_SHADER_STAGE_COMPUTE_BIT;
    constexpr auto storage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    const std::array<VkDescriptorSetLayoutBinding, 4> work{{
        {6, storage, 1, compute}, {7, storage, 1, compute}, {8, storage, 1, compute}, {9, storage, 1, compute}}};
    const VkDescriptorSetLayoutCreateInfo work_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, static_cast<unsigned>(work.size()), work.data()};
    VK_CHECK(vkCreateDescriptorSetLayout(device, &work_info, nullptr,
        batch_compute_set_layout_.put(device, vkDestroyDescriptorSetLayout)));
    batch_texture_arrays_ = indexed_textures;
    if (material_table) {
        const std::array<VkDescriptorSetLayoutBinding, 6> bindings{{
            {5, storage, 1, fragment}, {6, storage, 1, VK_SHADER_STAGE_VERTEX_BIT},
            {0, images, batch_texture_slots, fragment}, {1, images, batch_texture_slots, fragment},
            {2, images, batch_texture_slots, fragment}, {4, images, batch_texture_slots, fragment}}};
        std::array<VkDescriptorBindingFlags, 6> flags{};
        std::fill(flags.begin() + 2, flags.end(), VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
        const VkDescriptorSetLayoutBindingFlagsCreateInfo indexing{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, 6, flags.data()};
        const VkDescriptorSetLayoutCreateInfo set_info{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, indexed_textures ? &indexing : nullptr, 0,
            indexed_textures ? 6U : 2U, bindings.data()};
        VK_CHECK(vkCreateDescriptorSetLayout(device, &set_info, nullptr,
            batch_layout_.put(device, vkDestroyDescriptorSetLayout)));
    }
    const auto layout = batch_compute_set_layout_.get();
    const VkPushConstantRange range{compute, 0, sizeof(glm::uvec4)};
    const VkPipelineLayoutCreateInfo info{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &layout, 1, &range};
    VK_CHECK(vkCreatePipelineLayout(device, &info, nullptr, batch_compute_layout_.put(device, vkDestroyPipelineLayout)));
    const auto shader = load_shader("static_draws.comp.spv");
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, compute, shader.get(), "main"};
    pipeline.layout = batch_compute_layout_.get();
    VK_CHECK(vkCreateComputePipelines(device, pipeline_cache_, 1, &pipeline, nullptr,
                                     batch_compute_.put(device, vkDestroyPipeline)));
    context_->set_debug_name(VK_OBJECT_TYPE_PIPELINE, handle_value(batch_compute_.get()), "Compact static draws");
}

void VulkanRenderer::build_static_batches() {
    hlod_.clear();
    hlod_packets_.clear();
    ++hlod_revision_;
    static_draw_plan_.clear();
    sun_batches_.clear();
    sun_depth_batches_.clear();
    sun_sources_.clear();
    draw_sun_batches_.clear();
    sun_command_capacity_ = 0;
    batch_sources_.clear();
    batch_ranges_.clear();
    batch_command_capacity_ = 0;
    for (auto& material : material_slots_) material.first_batch_texture = UINT32_MAX;
    for (auto& frame : frames_) {
        frame.visibility.changed_batch_textures.clear();
        frame.visibility.changed_batch_flags.clear();
    }
    batch_textures_.clear();
    batch_page_offsets_.assign(1, 0U);
    const auto& order = opaque_model_draw_order_;
    draw_batches_.clear();
    if (!batch_compute_.get() || order.size() < 2 || !model_vertex_stride_) return;
    draw_batches_.assign(editor_model_draws_.size(), UINT32_MAX);
    // The material table is followed by two arrays of 16-byte GPU records.
    if (scene_metadata_.size() > max_scene_draw_capacity || order.size() > max_scene_draw_capacity) return;
    batch_materials_.clear();
    const char* mode = SDL_getenv("NANE_STATIC_BATCHES");
    const bool force_batches = mode && (std::string_view(mode) == "1" || std::string_view(mode) == "shared");
    const bool custom_depth = project_shaders_.contains("editor_model_depth.vert.spv") ||
                              project_shaders_.contains("editor_model_depth_coverage.vert.spv");
    const auto compatible = [&](const EditorModelDraw& draw) {
        const auto& mesh = editor_model_assets_[draw.asset_index].submeshes[draw.submesh_index];
        // A first pose can switch vertex buffers after scene planning.
        return !editor_model_assets_[draw.asset_index].is_skinned() &&
               !draw.uses_skinned_pool && !draw.vertex_offset && !draw.tessellation.enabled() &&
               draw.material_slot < material_slots_.size() && mesh.impostor_type == ImpostorType::off &&
               mesh.material.model == MaterialModel::standard &&
               !(draw.coverage & (material_grass_wind_bit | material_impostor_lighting_bit));
    };
    // The workgroup size is independent of the number of packets in the scene.
    constexpr unsigned lanes = batch_lanes;
    const auto& limits = context_->properties().limits;
    const auto commands_for = [&](const EditorModelDraw& draw) -> unsigned {
        if (draw.cluster_task == UINT32_MAX) return static_cast<unsigned>(model_lod_count);
        const auto root = cluster_tasks_[draw.cluster_task].x;
        return cluster_nodes_[root].leaves + static_cast<unsigned>(model_lod_count) - 1U;
    };
    const auto material_count = (scene_metadata_.size() + 3U) & ~std::size_t{3};
    const auto lookup_bytes = material_count * sizeof(unsigned);
    const bool material_fit = (batch_shared_maps_ || batch_indexed_maps_) &&
        lookup_bytes + batch_material_offset <= limits.maxStorageBufferRange;
    const auto source_offset = batch_material_offset + (material_fit ? lookup_bytes : 0U);
    static_assert(lanes <= batch_texture_slots && lanes <= UINT8_MAX);
    static_assert(max_scene_draw_capacity / (batch_texture_slots - lanes + 1) <= UINT16_MAX);
    std::array<unsigned, batch_texture_slots> textures{};

    for (std::size_t i = 0; i < order.size();) {
        const unsigned first = order[i];
        const auto& head = editor_model_draws_[first];
        if (!compatible(head)) { ++i; continue; }
        const auto& page = editor_model_assets_[head.asset_index];
        const auto& head_part = page.submeshes[head.submesh_index];
        bool paired = head.final_positions && page.batch_depth() && !custom_depth;
        const auto start = i++;
        bool same_set = true, same_maps = true, one_asset = true;
        std::uint64_t instances = head.instance_count;
        unsigned commands = commands_for(head);
        if (commands > limits.maxDrawIndirectCount) continue;
        while (i < order.size() && i - start < lanes) {
            const auto& next = editor_model_draws_[order[i]];
            const auto& asset = editor_model_assets_[next.asset_index];
            if (asset.vertex_buffer.handle() != page.vertex_buffer.handle() ||
                asset.index_buffer.handle() != page.index_buffer.handle() ||
                next.coverage != head.coverage || next.final_positions != head.final_positions ||
                next.opaque_surface != head.opaque_surface ||
                next.local_lod_fade != head.local_lod_fade || !compatible(next)) break;
            const auto& part = asset.submeshes[next.submesh_index];
            if ((part.impostor_sphere.w != 0.F) != (head_part.impostor_sphere.w != 0.F)) break;
            // Set 1 is still read by the vertex shader. Per-material canopy
            // uniforms cannot be replaced by the head's profile, even in depth.
            if (next.material_slot != head.material_slot &&
                (custom_depth || asset.wind.canopy > 0.F || page.wind.canopy > 0.F)) break;
            const auto extra = commands_for(next);
            if (extra > limits.maxDrawIndirectCount - commands) break;
            commands += extra;
            paired &= asset.batch_depth() && asset.depth_type() == page.depth_type();
            one_asset &= next.asset_index == head.asset_index;
            same_set &= next.material_slot == head.material_slot;
            same_maps &= part.sampled_maps == head_part.sampled_maps;
            instances += next.instance_count;
            ++i;
        }
        const auto count = static_cast<unsigned>(i - start);
        if (count < 4) continue;
        const auto packets = static_draw_plan_.size() + 1;
        const auto fits = [&](std::size_t streams) {
            const auto entries = batch_sources_.size() + streams * count;
            const auto capacity = batch_command_capacity_ + streams * commands;
            return source_offset + (entries + packets) * sizeof(glm::uvec4) <= limits.maxStorageBufferRange &&
                packets * sizeof(unsigned) + capacity * sizeof(VkDrawIndexedIndirectCommand) <= limits.maxStorageBufferRange;
        };
        if (!fits(1)) continue;
        paired &= fits(2);

        // Keep direct material bindings when the texture lookup outweighs
        // the saved binds. Opaque depth uses no fragment material at all.
        auto binding = same_set ? BatchBinding::shared : !material_fit ? BatchBinding::depth_only :
            same_maps && batch_shared_maps_ ? BatchBinding::shared_maps :
            batch_indexed_maps_ ? BatchBinding::indexed : BatchBinding::depth_only;
        if (!force_batches && !same_set &&
            (one_asset || (!same_maps && order.size() <= 2ULL * lanes) || instances >= 16ULL * count))
            binding = BatchBinding::depth_only;

        // A texture slot is local to a descriptor page. The whole packet
        // selects one page, so only a new set bind is needed at a boundary.
        std::array<unsigned, lanes> slots{};
        std::uint16_t texture_page = 0;
        if (binding == BatchBinding::indexed) {
            const auto base = static_cast<unsigned>(batch_textures_.size());
            const auto assign_slots = [&]() {
                for (unsigned j = 0; j < count; ++j) {
                    const auto id = order[start + j];
                    const auto set = editor_model_draws_[id].material_slot;
                    const auto used = batch_textures_.size() - batch_page_offsets_.back();
                    assert(used <= batch_texture_slots);
                    const auto end = textures.begin() + static_cast<std::ptrdiff_t>(used);
                    const auto found = std::find(textures.begin(), end, set);
                    if (found == end) {
                        if (used == batch_texture_slots) return false;
                        *found = set;
                        batch_textures_.push_back({set, static_cast<unsigned>(batch_page_offsets_.size() - 1U)});
                    }
                    slots[j] = static_cast<unsigned>(found - textures.begin());
                }
                return true;
            };
            if (!assign_slots()) {
                batch_textures_.resize(base);
                batch_page_offsets_.push_back(base);
                if (!assign_slots()) throw std::logic_error("A draw packet exceeds an empty descriptor page");
            }
            texture_page = static_cast<std::uint16_t>(batch_page_offsets_.size() - 1);
        }

        const auto packet = static_cast<unsigned>(static_draw_plan_.size());
        static_draw_plan_.push_back({static_cast<unsigned>(start), count, first,
                                     binding, 0, texture_page, batch_command_capacity_, commands});
        batch_ranges_.push_back({static_cast<unsigned>(batch_sources_.size()), count, batch_command_capacity_, count});
        batch_command_capacity_ += commands;
        for (auto j = start; j < i; ++j) {
            const auto id = order[j];
            const auto& draw = editor_model_draws_[id];
            const auto& asset = editor_model_assets_[draw.asset_index];
            // All passes share the same cut, even when a material pass needs a
            // direct draw. The fourth word selects the cluster count slot.
            auto source = static_cast<unsigned>((id + builtin_visibility_groups) * model_lod_count);
            if (draw.cluster_task != UINT32_MAX) {
                const auto& task = cluster_tasks_[draw.cluster_task];
                source = static_cast<unsigned>(cluster_tasks_.size() + cluster_counters + 5ULL * task.w);
                batch_ranges_.back().w = std::min(batch_ranges_.back().w, static_cast<unsigned>(j - start));
            }
            batch_sources_.push_back({source, static_cast<unsigned>(asset.index_buffer.offset / sizeof(std::uint32_t)),
                static_cast<unsigned>(asset.vertex_buffer.offset / model_vertex_stride_), draw.cluster_task});
            if (binding == BatchBinding::indexed || binding == BatchBinding::shared_maps) {
                if (batch_materials_.empty()) batch_materials_.resize(material_count, 0U);
                const auto record = draw.material_slot * editor_material_emissive_stride_ / sizeof(glm::vec4);
                assert(record < (1U << 24U));
                const auto slot = slots[j - start] | (static_cast<unsigned>(record) << 8U);
                assert(draw.first_instance <= scene_metadata_.size() &&
                       draw.instance_count <= scene_metadata_.size() - draw.first_instance);
                std::fill_n(batch_materials_.begin() + draw.first_instance, draw.instance_count, slot);
            }
            if (draw.static_caster) ++static_draw_plan_.back().rigid_count;
            draw_batches_[id] = packet;
        }
        if (paired) {
            // Keep a single prefix scan, count and cluster cut. Only the two
            // base offsets differ between material and depth commands.
            batch_ranges_.back().y |= 0x80000000U; // static_draws.comp
            auto& batch = static_draw_plan_.back();
            batch.depth_command = batch_command_capacity_;
            batch_command_capacity_ += commands;
            for (auto j = start; j < i; ++j) {
                const auto& asset = editor_model_assets_[editor_model_draws_[order[j]].asset_index];
                batch_sources_.push_back({batch.depth_command, asset.depth_index_base(), asset.depth_vertex_base(), 0U});
            }
        }
    }
    build_hlod_scene();
    // Link only committed page entries. A packet may have rolled back
    // tentative texture assignments when it crossed a page boundary.
    for (unsigned i = 0; i < batch_textures_.size(); ++i) {
        auto& texture = batch_textures_[i];
        auto& material = material_slots_[texture.slot];
        texture.next = material.first_batch_texture;
        material.first_batch_texture = i;
    }
    build_sun_batches(batch_material_offset + sizeof(unsigned) * batch_materials_.size() +
        (batch_sources_.size() + static_draw_plan_.size()) * sizeof(glm::uvec4));
}

void VulkanRenderer::build_sun_batches(const VkDeviceSize camera_bytes) {
    static_assert(sizeof(SunBatch) == sizeof(glm::uvec4) && offsetof(SunBatch, command) == 12);
    if (!model_shadow_pipeline_ || !model_shadow_pipeline_->opaque ||
        project_shaders_.contains("editor_model_shadow.vert.spv")) return;
    const auto& order = shadow_model_draw_order_;
    const auto& limits = context_->properties().limits;
    draw_sun_batches_.assign(editor_model_draws_.size(), UINT32_MAX);
    const auto eligible = [&](const EditorModelDraw& draw) {
        if (!draw.static_caster || !draw.final_positions || draw.tessellation.enabled() || draw.vertex_offset ||
            draw.material_slot >= material_slots_.size() || (draw.coverage & material_coverage_alpha_mask_bit)) return false;
        return model_geometry_pipeline(model_shadow_pipeline_, draw) == model_shadow_pipeline_->opaque;
    };
    for (std::size_t i = 0; i < order.size();) {
        const auto first = order[i];
        const auto& head = editor_model_draws_[first];
        if (!eligible(head)) { ++i; continue; }
        const auto& page = editor_model_assets_[head.asset_index];
        const bool closed = page.submeshes[head.submesh_index].closed_shadow_shell;
        const auto* pipeline = !closed && conservative_shadow_pipeline_
            ? conservative_shadow_pipeline_ : model_shadow_pipeline_->opaque;
        bool compact = page.batch_depth() && pipeline->positions && pipeline->positions->compact;
        const auto start = i;
        unsigned commands = 0;
        while (i < order.size() && i - start < batch_lanes) {
            const auto& draw = editor_model_draws_[order[i]];
            const auto& asset = editor_model_assets_[draw.asset_index];
            if (!eligible(draw) || asset.vertex_buffer.handle() != page.vertex_buffer.handle() ||
                asset.index_buffer.handle() != page.index_buffer.handle() ||
                asset.submeshes[draw.submesh_index].closed_shadow_shell != closed ||
                ((draw.coverage ^ head.coverage) & material_coverage_two_sided_bit)) break;
            compact &= asset.batch_depth() && asset.depth_type() == page.depth_type();
            // Each shadow instance contributes to at most one LOD per tile.
            const auto extra = std::min(draw.instance_count, static_cast<unsigned>(model_lod_count));
            if (extra > limits.maxDrawIndirectCount - commands) break;
            commands += extra;
            ++i;
        }
        const auto count = static_cast<unsigned>(i - start);
        if (count < 2) continue;
        const auto lookup = 1U + sun_sources_.size() + count + sun_batches_.size() + 1U;
        const auto words = sun_batches_.size() + 1U + 5ULL * (VkDeviceSize{sun_command_capacity_} + commands);
        if (camera_bytes + lookup * sizeof(glm::uvec4) > limits.maxStorageBufferRange ||
            4ULL * words * sizeof(unsigned) > limits.maxStorageBufferRange) break;
        const auto packet = static_cast<unsigned>(sun_batches_.size());
        sun_batches_.push_back({static_cast<unsigned>(sun_sources_.size()), count, first, sun_command_capacity_});
        sun_depth_batches_.push_back(static_cast<std::uint8_t>(compact));
        sun_command_capacity_ += commands;
        for (auto j = start; j < i; ++j) {
            const auto id = order[j];
            sun_sources_.push_back({static_cast<unsigned>((id + builtin_visibility_groups) * model_lod_count),
                                    0U, 0U, id});
            draw_sun_batches_[id] = packet;
        }
    }
    select_sun_geometry();
}

void VulkanRenderer::select_sun_geometry() noexcept {
    // Readdress only the live casters. Changing the vertex stream is not a
    // scene reload: preserve transforms, dynamic snow, HLOD and caster promotion.
    sun_compact_bindings_ = visibility_settings_.compact_depth;
    assert(sun_depth_batches_.size() == sun_batches_.size());
    for (std::size_t i = 0; i < sun_batches_.size(); ++i) {
        const auto& batch = sun_batches_[i];
        const bool compact = sun_compact_bindings_ && sun_depth_batches_[i];
        for (auto& entry : std::span{sun_sources_}.subspan(batch.first, batch.count)) {
            const auto& asset = editor_model_assets_[editor_model_draws_[entry.w].asset_index];
            entry.y = compact ? asset.depth_index_base() : static_cast<unsigned>(asset.index_buffer.offset / sizeof(std::uint32_t));
            entry.z = compact ? asset.depth_vertex_base() : static_cast<unsigned>(asset.vertex_buffer.offset / model_vertex_stride_);
        }
    }
    ++sun_membership_revision_;
}

void VulkanRenderer::prepare_static_batches(GpuVisibilityFrame& frame) {
    const auto device = context_->device();
    const auto ids = std::as_bytes(std::span{batch_materials_});
    const auto entries = std::as_bytes(std::span{batch_sources_});
    const auto packets = std::as_bytes(std::span{batch_ranges_});
    const auto source_offset = batch_material_offset + ids.size();
    const auto packet_offset = source_offset + entries.size();
    const auto camera_bytes = packet_offset + packets.size();
    const auto sun_entries = std::as_bytes(std::span{sun_sources_});
    const auto sun_packets = std::as_bytes(std::span{sun_batches_});
    const auto bytes = camera_bytes + (sun_batches_.empty() ? 0U :
        sizeof(glm::uvec4) + sun_entries.size() + sun_packets.size());
    const glm::uvec4 header{static_cast<unsigned>(source_offset / sizeof(glm::uvec4)),
        static_cast<unsigned>(packet_offset / sizeof(glm::uvec4)),
        static_cast<unsigned>(static_draw_plan_.size()), 0U};
    if (frame.batch_lookup.size() < bytes)
        frame.batch_lookup.create(*context_, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO,
            VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT, "Static draw lookup");
    frame.batch_lookup.write(std::as_bytes(std::span{&header, 1}));
    if (!ids.empty()) frame.batch_lookup.write(ids, batch_material_offset);
    if (!entries.empty()) frame.batch_lookup.write(entries, source_offset);
    if (!packets.empty()) frame.batch_lookup.write(packets, packet_offset);
    frame.sun_batch_header = static_cast<unsigned>(camera_bytes / sizeof(glm::uvec4));
    if (!sun_batches_.empty()) {
        const glm::uvec4 sun_header{frame.sun_batch_header + 1U,
            frame.sun_batch_header + 1U + static_cast<unsigned>(sun_sources_.size()),
            static_cast<unsigned>(sun_batches_.size()), 0U};
        frame.batch_lookup.write(std::as_bytes(std::span{&sun_header, 1}), camera_bytes);
        frame.batch_lookup.write(sun_entries, camera_bytes + sizeof(glm::uvec4));
        frame.batch_lookup.write(sun_packets, camera_bytes + sizeof(glm::uvec4) + sun_entries.size());
        const VkDeviceSize sun_bytes = 4ULL * sun_batch_words() * sizeof(unsigned);
        if (frame.sun_batch_commands.size() < sun_bytes)
            frame.sun_batch_commands.create(*context_, sun_bytes,
                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "Packed sun shadow draws");
    }
    frame.sun_membership_revision = sun_membership_revision_;
    const auto command_bytes = std::max<std::size_t>(sizeof(unsigned), static_draw_plan_.size() * sizeof(unsigned) +
        VkDeviceSize{batch_command_capacity_} * sizeof(VkDrawIndexedIndirectCommand));
    if (frame.batch_commands.size() < command_bytes)
        frame.batch_commands.create(*context_, command_bytes,
            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "Packed static draws");
    // Compute sets are independent of texture residency. They never allocate
    // a sampler, even on devices capable of nonuniform texture indexing.
    const unsigned pages = ids.empty() && hlod_packets_.empty() ? 0U : static_cast<unsigned>(batch_page_offsets_.size());
    if (!frame.batch_pool.get() || frame.batch_sets.size() < pages) {
        // The frame fence has retired all consumers of the previous pool.
        constexpr unsigned compute_sets = 2;
        const std::array<VkDescriptorPoolSize, 2> sizes{{
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, compute_sets * 4U + pages * 2U},
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, pages * batch_texture_slots * 4U}}};
        const VkDescriptorPoolCreateInfo pool{
            VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, compute_sets + pages,
            batch_texture_arrays_ && pages ? 2U : 1U, sizes.data()};
        DeviceObject<VkDescriptorPool> new_pool;
        VK_CHECK(vkCreateDescriptorPool(device, &pool, nullptr, new_pool.put(device, vkDestroyDescriptorPool)));
        context_->set_debug_name(VK_OBJECT_TYPE_DESCRIPTOR_POOL, handle_value(new_pool.get()), "Static draw descriptors");
        const auto allocate = [&](const VkDescriptorSetLayout layout, VkDescriptorSet& set) {
            const VkDescriptorSetAllocateInfo allocation{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr,
                                                          new_pool.get(), 1, &layout};
            VK_CHECK(vkAllocateDescriptorSets(device, &allocation, &set));
        };
        std::array<VkDescriptorSet, compute_sets> work{};
        for (auto& set : work) allocate(batch_compute_set_layout_.get(), set);
        std::vector<VkDescriptorSet> sets(pages);
        for (auto& set : sets) allocate(batch_layout_.get(), set);
        frame.batch_pool = std::move(new_pool);
        frame.batch_compute_sets = work;
        frame.batch_sets = std::move(sets);
    }
    const auto update = [&]<std::size_t N>(VkDescriptorSet set, unsigned binding,
                                             const std::array<VkDescriptorBufferInfo, N>& infos) {
        std::array<VkWriteDescriptorSet, N> writes{};
        for (unsigned i = 0; i < writes.size(); ++i)
            writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
                .dstBinding = binding+i, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .pBufferInfo = &infos[i]};
        vkUpdateDescriptorSets(device, static_cast<unsigned>(writes.size()), writes.data(), 0, nullptr);
    };
    const VkDescriptorBufferInfo lookup{frame.batch_lookup.handle(), 0, VK_WHOLE_SIZE};
    if (!entries.empty())
        update(frame.batch_compute_sets[0], 6, std::array<VkDescriptorBufferInfo, 4>{{
            lookup, {frame.indirect.handle(), 0, VK_WHOLE_SIZE}, {frame.batch_commands.handle(), 0, VK_WHOLE_SIZE},
            cluster_stride_words_ ? VkDescriptorBufferInfo{frame.cluster_draws.handle(), 0, VK_WHOLE_SIZE} : lookup}});
    if (!sun_batches_.empty())
        update(frame.batch_compute_sets[1], 6, std::array<VkDescriptorBufferInfo, 4>{{
            lookup, {frame.shadow_indirect.handle(), 0, VK_WHOLE_SIZE},
            {frame.sun_batch_commands.handle(), 0, VK_WHOLE_SIZE}, lookup}});
    for (unsigned page = 0; page < pages; ++page) {
        // Group pages follow all ordinary pages. Their vertex shaders read
        // one address and material record per referenced model block.
        const bool grouped = !hlod_packets_.empty() && page >= hlod_packets_.front().texture_page;
        const VkDescriptorBufferInfo keys = grouped
            ? VkDescriptorBufferInfo{hlod_geometry_.handle(), 0, hlod_index_offset_} : lookup;
        update(frame.batch_sets[page], 5, std::array<VkDescriptorBufferInfo, 2>{{
            {material_pages_.back().records.handle(), 0, VK_WHOLE_SIZE}, keys}});
    }
    frame.changed_batch_textures.clear();
    frame.changed_batch_textures.reserve(batch_textures_.size());
    frame.changed_batch_flags.assign(batch_textures_.size(), 0);
    copy_batch_textures(frame, true);
    frame.batch_revision = gpu_scene_revision_;
}

void VulkanRenderer::mark_batch_textures(const MaterialSlot& material) {
    // Publication can happen with earlier submissions still in flight.
    // Defer each destination write to the frame that owns the descriptor.
    for (auto& owner : frames_) {
        auto& frame = owner.visibility;
        if (frame.batch_revision != gpu_scene_revision_ || frame.changed_batch_flags.empty()) continue;
        for (auto i = material.first_batch_texture; i != UINT32_MAX; i = batch_textures_[i].next) {
            assert(i < frame.changed_batch_flags.size());
            if (frame.changed_batch_flags[i]) continue;
            frame.changed_batch_flags[i] = 1;
            frame.changed_batch_textures.push_back(i);
        }
    }
}

void VulkanRenderer::copy_batch_textures(GpuVisibilityFrame& frame, const bool all) {
    std::array<VkCopyDescriptorSet, std::size_t{4} * batch_lanes> copies{};
    const auto size = all ? batch_textures_.size() : frame.changed_batch_textures.size();
    unsigned count = 0;
    for (std::size_t j = 0; j < size; ++j) {
        const auto i = all ? static_cast<unsigned>(j) : frame.changed_batch_textures[j];
        const auto& entry = batch_textures_[i];
        const auto source = material_slots_[entry.slot].active;
        const auto set = frame.batch_sets[entry.page];
        const auto offset = i - batch_page_offsets_[entry.page];
        for (const auto binding : {0U,1U,2U,4U})
            copies[count++] = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr, source, binding, 0,
                               set, binding, offset, 1};
        if (count == copies.size() || j + 1U == size) {
            vkUpdateDescriptorSets(context_->device(), 0, nullptr, count, copies.data());
            count = 0;
        }
        frame.changed_batch_flags[i] = 0;
    }
    frame.changed_batch_textures.clear();
}

void VulkanRenderer::compact_static_draws(VkCommandBuffer command, GpuVisibilityFrame& frame,
                                          const std::uint32_t sun_mask) {
    const auto synchronize = [&](VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
        const VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, stage, access};
        const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
        vkCmdPipelineBarrier2(command, &dependency);
    };
    synchronize(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, batch_compute_.get());
    const auto page = sun_mask ? 1U : 0U;
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, batch_compute_layout_.get(),
                            0, 1, &frame.batch_compute_sets[page], 0, nullptr);
    const auto groups = static_cast<unsigned>(sun_mask ? sun_batches_.size() : static_draw_plan_.size());
    const glm::uvec4 dispatch = sun_mask
        ? glm::uvec4{frame.sun_batch_header, static_cast<unsigned>(visibility_groups_.size() * model_lod_count),
                     sun_batch_words(), sun_mask}
        : glm::uvec4{0U, 0U, 0U, 1U};
    vkCmdPushConstants(command, batch_compute_layout_.get(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dispatch), &dispatch);
    const auto width = std::min(groups, context_->properties().limits.maxComputeWorkGroupCount[0]);
    vkCmdDispatch(command, width, (groups + width - 1) / width, sun_mask ? 4U : 1U);
    synchronize(VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
}
#endif
} // namespace nane
