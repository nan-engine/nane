#include "vulkan_renderer.hpp"
#include "asset_vfs.hpp"
#include "job_system.hpp"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdio>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <SDL3/SDL.h>
#include <unordered_set>

namespace nane {
#if NANE_EDITOR_ENABLED
namespace {

[[nodiscard]] std::optional<std::size_t> align_upload_size(const std::size_t size) noexcept {
    if (size > std::numeric_limits<std::size_t>::max() - (UploadBatch::alignment - 1U)) {
        return std::nullopt;
    }
    return (size + UploadBatch::alignment - 1U) & ~(UploadBatch::alignment - 1U);
}

[[nodiscard]] bool checked_add_size(
    const std::size_t lhs, const std::size_t rhs, std::size_t& out) noexcept {
    if (rhs > std::numeric_limits<std::size_t>::max() - lhs) {
        return false;
    }
    out = lhs + rhs;
    return true;
}

} // namespace

std::size_t VulkanRenderer::refresh_editor_assets(const std::filesystem::path& root,
    std::span<const std::string> changed,std::string& error) {
    if (!authored_scene_enabled_ || assets_pending() || changed.empty()) return 0;
    std::unordered_set<std::string_view> dirty(changed.begin(),changed.end());
    std::vector<std::uint32_t> affected;
    for (std::uint32_t i=0;i<editor_model_assets_.size();++i) {
        const auto& model=editor_model_assets_[i];
        if (!model.ready || model.relative_path.empty()) continue;
        if (dirty.contains(model.relative_path) || std::ranges::any_of(model.submeshes,[&](const auto& part) {
                if (dirty.contains(part.material_relative_path)) return true;
                return std::ranges::any_of(part.sampled_maps,[&](auto index) {
                    return index<editor_texture_assets_.size() && dirty.contains(editor_texture_assets_[index].relative_path);
                });
            })) affected.push_back(i);
    }
    // A scene can reference a model one publication before its import completes.
    const auto retry=std::erase_if(asset_requests_,[&](const auto& request) {
        return request.done && dirty.contains(request.path);
    });
    if (retry) {
        // Refresh runs only after the final pending request has retired.
        queued_requests_ = asset_requests_.size();
        asset_request_lookup_.clear();
        indexed_requests_ = 0;
        invalidate_editor_scene();
    }
    if (affected.empty()) return 0;

    // This frame has not begun submission yet. Only the two previous submissions
    // and the background GI reader can still use these buffers or descriptors.
    wait_bg_gi_idle();
    for (const auto& frame:frames_) if (frame.fence!=VK_NULL_HANDLE)
        VK_CHECK(vkWaitForFences(context_->device(),1,&frame.fence,VK_TRUE,UINT64_MAX));

    std::unordered_set<std::string> refreshed;
    std::size_t count=0;
    for (const auto slot:affected) {
        const auto path=editor_model_assets_[slot].relative_path;
        auto resident=resident_editor_texture_paths();
        std::erase_if(resident,[&](const auto& key) {return dirty.contains(key) && !refreshed.contains(key);});
        auto prepared=prepare_model_asset(root,path,resident,cluster_lod_enabled_,mesh_shader_mode_);
        if (!prepared.model) {
            error=path+": "+prepared.error;
            continue;
        }
        bool valid=true;
        for (const auto& texture:prepared.textures) {
            if (!texture.texture) {
                error=texture.path+": "+texture.error;
                valid=false;
                break;
            }
            const auto old=find_editor_texture_asset_index(texture.path);
            if (!old || !dirty.contains(texture.path) || refreshed.contains(texture.path)) continue;
            if (texture.deferred.mount || editor_texture_assets_[*old].deferred.mount) {
                error="Cannot replace a streaming mip chain in an editing session: "+texture.path;
                valid=false;
                break;
            }
            // Reuse the index, including in cached bindings not currently drawn.
            auto key=editor_texture_asset_lookup_.extract(texture.path);
            const auto bytes=editor_texture_assets_[*old].gpu_bytes;
            editor_texture_gpu_bytes_-=bytes;
            asset_upload_.begin(*context_,prepared.upload_bytes);
            const auto added=find_or_load_editor_texture(texture,error);
            asset_upload_.submit();
            asset_upload_.wait();
            if (!added) {
                editor_texture_asset_lookup_.insert(std::move(key));
                editor_texture_gpu_bytes_+=bytes;
                valid=false;
                break;
            }
            auto& image=editor_texture_assets_[*added].texture;
            const VkDescriptorImageInfo info{image.sampler(),image.view(),VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            // Only descriptors referencing this texture need to change.
            // Both frame fences have retired, including the batch copies.
            for (const auto use : editor_texture_assets_[*old].consumers) {
                const auto& material = material_slots_[use.slot];
                const auto replace = [&](VkDescriptorSet set) {
                    if (!set) return;
                    for (unsigned mask = use.bindings; mask; mask &= mask - 1U) {
                        const auto binding = static_cast<unsigned>(std::countr_zero(mask));
                        const VkWriteDescriptorSet write{.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            .dstSet=set,.dstBinding=binding,.descriptorCount=1,
                            .descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,.pImageInfo=&info};
                        vkUpdateDescriptorSets(context_->device(),1,&write,0,nullptr);
                    }
                };
                replace(material.full);
                if (material.detail != UINT32_MAX)
                    for (auto set : material_views_[material.detail].versions) replace(set);
                mark_batch_textures(material);
            }
            editor_texture_assets_[*added].consumers = std::move(editor_texture_assets_[*old].consumers);
            std::swap(editor_texture_assets_[*added],editor_texture_assets_[*old]);
            editor_texture_asset_lookup_.at(texture.path)=*old;
            editor_texture_assets_.pop_back();
            refreshed.insert(texture.path);
        }
        if (!valid) continue;
        auto key=editor_model_asset_lookup_.extract(path);
        const auto& old = editor_model_assets_[slot];
        const auto old_meshlets = old.meshlet_buffer.size();
        // Replacing one range cannot reclaim a shared allocation. Credit the
        // entire page, including its unused tail, only when its final owner exits.
        const auto page_bytes = old.geometry && old.geometry.use_count() == 1
            ? old.geometry->vertices.size() + old.geometry->indices.size() : VkDeviceSize{};
        const auto old_bytes = old.gpu_bytes - old_meshlets - old.vertex_buffer.size() - old.index_buffer.size() + page_bytes;
        assert(old_bytes <= editor_model_gpu_bytes_);
        editor_model_gpu_bytes_-=old_bytes;
        meshlet_gpu_bytes_-=old_meshlets;
        const auto added=upload_editor_model_sync(prepared,error);
        if (!added) {
            editor_model_asset_lookup_.insert(std::move(key));
            editor_model_gpu_bytes_+=old_bytes;
            meshlet_gpu_bytes_+=old_meshlets;
            continue;
        }
        auto& previous=editor_model_assets_[slot];
        if (previous.skin_asset_set) {
            spare_skin_sets_.push_back(previous.skin_asset_set);
            clear_skinned_model_poses();
        }
        for (const auto& part:previous.submeshes) {
            if (part.tessellation.enabled() && spom_material_count_) --spom_material_count_;
            if (part.gi_count) {
                const auto end=part.gi_first+part.gi_count+part.gi_coarse_count;
                auto first=part.gi_first;
                auto next=retired_gi_ranges_.lower_bound(first);
                if (next!=retired_gi_ranges_.begin()) {
                    auto prior=std::prev(next);
                    if (prior->first+prior->second==first) {
                        first=prior->first;
                        retired_gi_ranges_.erase(prior);
                    }
                }
                auto length=end-first;
                if (next!=retired_gi_ranges_.end() && next->first==end) {
                    length+=next->second;
                    retired_gi_ranges_.erase(next);
                }
                retired_gi_ranges_.emplace(first,length);
            }
        }
        if (previous.depth_positions) {
            depth_stats_.bytes -= previous.index_buffer.bytes - previous.depth_offset;
            if (previous.depth_pose) depth_stats_.skin_bytes -= previous.index_buffer.bytes - previous.depth_offset;
            depth_stats_.positions -= previous.depth_positions;
            depth_stats_.referenced -= previous.depth_referenced;
            --depth_stats_.models;
            depth_stats_.narrow -= (previous.depth_type() == VK_INDEX_TYPE_UINT16);
        }
        std::swap(previous,editor_model_assets_[*added]);
        editor_model_asset_lookup_.at(path)=slot;
        editor_model_assets_.pop_back();
        ++count;
    }
    if (count || !refreshed.empty()) {
        invalidate_editor_scene();
        gpu_packet_revision_=0;
        packet_document_revision_=0;
        static_shadow_valid_=static_shadow_clean_live_mask_=0;
        point_shadow_valid_.fill(false);
        ++caster_revision_;
        sky_occluders_dirty_=true;
        gi_scene_revision_=0;
        voxel_scene_.clear();
        voxel_job_active_=voxel_job_start_=voxel_job_finishes_=false;
        voxel_cascades_={};
        for (auto& frame:frames_) frame.visibility.scene_revision=0;
    }
    return count;
}

std::optional<std::size_t> VulkanRenderer::find_asset_request(const std::string_view path) {
    for (; indexed_requests_ < asset_requests_.size(); ++indexed_requests_)
        asset_request_lookup_.insert_or_assign(asset_requests_[indexed_requests_].path, indexed_requests_);
    const auto found = asset_request_lookup_.find(path);
    if (found == asset_request_lookup_.end()) return std::nullopt;
    return found->second;
}

void VulkanRenderer::reserve_asset_requests() {
    cold_request_order_.reserve(cold_models_.size());
    const auto demand = asset_requests_.size() + cold_models_.size() + deferred_models_.size();
    asset_requests_.reserve(std::min<std::size_t>(maximum_editor_model_assets, demand));
}

void VulkanRenderer::enable_async_assets() {
    // Requests are moved into the work list from the visibility path.
    // Reserve their storage at scene publication, outside the frame loop.
    reserve_asset_requests();
    asset_preparation_.start();
    async_assets_ = true;
}
std::vector<std::string> VulkanRenderer::resident_editor_texture_paths() const {
    std::vector<std::string> paths;
    paths.reserve(editor_texture_assets_.size());
    for (const auto& texture : editor_texture_assets_) paths.push_back(texture.relative_path);
    return paths;
}
std::optional<std::uint32_t> VulkanRenderer::find_or_load_editor_model(const std::filesystem::path &root,
                                                                 std::string_view path,
                                                                 std::string &error, bool stream_models) {
    error.clear();
    if (const auto index = find_editor_model_asset_index(path); index.has_value()) {
        return editor_model_assets_[*index].ready ? index : std::nullopt;
    }
    if (stream_models) {
        if (const auto request = find_asset_request(path)) {
            error = asset_requests_[*request].error;
            return {};
        }
        if (asset_requests_.size() >= maximum_editor_model_assets) {
            error = "Asset requests exceed the scene record limit";
            return {};
        }
        asset_requests_.push_back({root, std::string(path)});
        ++asset_requests_pending_;
        return {};
    }
    // Startup and session reload share the synchronous upload path.
    // Initialization runs on the SDL/submission owner. Keep native window
    // messages moving between cold asset jobs without discarding queued events.
    SDL_PumpEvents();
    const auto resident_textures = resident_editor_texture_paths();
    auto prepared = prepare_model_asset(root, std::string(path), resident_textures, cluster_lod_enabled_, mesh_shader_mode_);
    SDL_PumpEvents();
    if (!prepared.model) {
        error = prepared.error;
        return {};
    }
    return upload_editor_model_sync(prepared, error);
}

bool VulkanRenderer::replace_editor_preview_model(const PreparedModel& prepared, std::string& error) {
    error.clear();
    if (!prepared.model || async_assets_ || !initialized() || !authored_scene_enabled_) {
        error = prepared.error.empty() ? "Prepared preview requires a synchronous authored scene." : prepared.error;
        return false;
    }
    for (const auto& texture : prepared.textures) {
        if (!texture.texture) {
            error = texture.path + ": " + texture.error;
            return false;
        }
    }
    reset_editor_asset_cache();
    if (upload_editor_model_sync(prepared, error)) return true;
    // Drop partial GPU resources before the caller resubmits its previous scene.
    reset_editor_asset_cache();
    return false;
}

std::optional<std::uint32_t> VulkanRenderer::upload_editor_model_sync(const PreparedModel& prepared,
    std::string& error) {
    const auto gi = gi_model_upload_size(prepared);
    if (prepared.upload_bytes > maximum_prepared_asset_bytes ||
        gi.bytes > maximum_prepared_asset_bytes - prepared.upload_bytes) {
        error = "Prepared model and GI exceed the upload arena";
        return {};
    }
    if (gi.triangles) ensure_gi_triangle_capacity(std::uint64_t{voxel_triangle_count_} + gi.triangles);
    PreparedDrawData draws;
    try {
        draws = prepare_model_draw_data(prepared, model_draw_options());
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
    const auto required = prepared.upload_bytes + gi.bytes;
    if (prepared.model) draws.fit_shadow_indices(*prepared.model,
        (maximum_prepared_asset_bytes - required) / sizeof(std::uint32_t));
    draws.depth.fit(maximum_prepared_asset_bytes - required - draws.shadow_bytes());
    asset_upload_.begin(*context_, required + draws.shadow_bytes() + draws.depth.bytes());
    auto available = context_->local_upload_headroom();
    auto index = publish_editor_model(prepared, draws, error, available);
    asset_upload_.submit();
    asset_upload_.wait();
    SDL_PumpEvents();
    return index;
}

void VulkanRenderer::upload_model_geometry(std::span<GeometryUpload> uploads,
                                           VkDeviceSize available, std::size_t stream_remaining) {
    if (uploads.empty()) return;
    const auto capacity = asset_upload_.high_water();
    const auto valid = [capacity](const VkBufferCopy& region) {
        return region.size && region.srcOffset <= capacity && region.size <= capacity - region.srcOffset;
    };
    const auto limit = context_->max_buffer_bytes();
    for (const auto& region : uploads) {
        if (region.asset >= editor_model_assets_.size() || !model_vertex_stride_ ||
            !valid(region.vertices) || region.vertices.size % model_vertex_stride_ ||
            !valid(region.indices) || region.indices.size % sizeof(std::uint32_t) ||
            region.vertices.size > limit || region.indices.size > limit)
            throw std::logic_error("Invalid staged model geometry range");
    }

    // Entries that fit a resident page already own their destination. New
    // ranges share a fresh allocation, split only at device buffer limits.
    for (std::size_t first = 0; first < uploads.size();) {
        if (editor_model_assets_[uploads[first].asset].geometry) {
            ++first;
            continue;
        }
        VkDeviceSize vertices{}, indices{};
        std::size_t end = first, count = 0;
        for (; end < uploads.size(); ++end) {
            auto& range = uploads[end];
            if (editor_model_assets_[range.asset].geometry) continue;
            if (range.vertices.size > limit - vertices || range.indices.size > limit - indices) break;
            range.vertices.dstOffset = vertices;
            range.indices.dstOffset = indices;
            vertices += range.vertices.size;
            indices += range.indices.size;
            ++count;
        }
        assert(count && end > first);
        VkDeviceSize extra_vertices{}, extra_indices{};
        if (stream_remaining && end == uploads.size()) {
            const auto required = vertices + indices;
            const auto packets = (scene_draw_capacity_ + batch_lanes - 1U) / batch_lanes;
            // Keep speculation within one subsequent upload and the share of
            // a single packet. This does not restrict the requested geometry.
            const VkDeviceSize share = std::min<VkDeviceSize>(maximum_prepared_asset_bytes, available / packets);
            const auto spare = share - std::min(share, required);
            static_assert(maximum_prepared_asset_bytes <= UINT64_MAX / maximum_editor_model_assets);
            static_assert(maximum_prepared_asset_bytes <= UINT64_MAX / maximum_prepared_asset_bytes);
            assert(stream_remaining <= maximum_editor_model_assets && required <= maximum_prepared_asset_bytes);
            const auto vertex_share = spare * vertices / required;
            extra_vertices = std::min({vertices * stream_remaining / count, vertex_share, limit - vertices});
            extra_indices = std::min({indices * stream_remaining / count, spare - vertex_share, limit - indices});
            extra_vertices -= extra_vertices % model_vertex_stride_;
            extra_indices -= extra_indices % sizeof(std::uint32_t);
            if (!extra_vertices || !extra_indices) extra_vertices = extra_indices = 0;
        }
        auto page = std::make_shared<ModelGeometry>();
        const bool addressable = model_draw_options().hlod;
        page->vertices.create(*context_, vertices + extra_vertices, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | (addressable ? VkBufferUsageFlags{VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT} : 0U),
            VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "model page vertices");
        if (addressable) page->address(*context_);
        page->indices.create(*context_, indices + extra_indices, VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, "model page indices");
        page->vertex_end = vertices;
        page->index_end = indices;
        for (; first < end; ++first) {
            auto& asset = editor_model_assets_[uploads[first].asset];
            if (!asset.geometry) asset.geometry = page;
        }
        editor_model_gpu_bytes_ += extra_vertices + extra_indices;
        if (extra_vertices && extra_indices) stream_geometry_ = page;
    }

    const auto command = asset_upload_.command_buffer();
    for (const auto& region : uploads) {
        auto& asset = editor_model_assets_[region.asset];
        const auto& page = *asset.geometry;
        assert(region.vertices.dstOffset <= page.vertex_end &&
               region.vertices.size <= page.vertex_end - region.vertices.dstOffset &&
               region.indices.dstOffset <= page.index_end &&
               region.indices.size <= page.index_end - region.indices.dstOffset);
        asset.vertex_buffer = {page.vertices.handle(), region.vertices.dstOffset, region.vertices.size};
        asset.index_buffer = {page.indices.handle(), region.indices.dstOffset, region.indices.size};
        vkCmdCopyBuffer(command, asset_upload_.buffer(), page.vertices.handle(), 1, &region.vertices);
        vkCmdCopyBuffer(command, asset_upload_.buffer(), page.indices.handle(), 1, &region.indices);
    }
    const VkMemoryBarrier2 ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
        VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1, .pMemoryBarriers = &ready};
    vkCmdPipelineBarrier2(command, &dependency);
}

void VulkanRenderer::preload_editor_models_batch(
    const std::filesystem::path &root,
    const std::span<const std::string> missing_paths,
    std::unordered_map<std::string, std::string> &out_errors) {
    if (missing_paths.empty() || !authored_scene_enabled_ || context_ == nullptr || assets_pending()) {
        return;
    }

    constexpr std::size_t max_chunk_models = 64U;
    constexpr std::size_t sub_batch_soft_limit = 256ULL * 1024ULL * 1024ULL;
    const std::uint64_t max_storage_range = context_->properties().limits.maxStorageBufferRange;

    for (std::size_t chunk_begin = 0U; chunk_begin < missing_paths.size();
         chunk_begin += max_chunk_models) {
        const std::size_t chunk_count =
            std::min<std::size_t>(max_chunk_models, missing_paths.size() - chunk_begin);
        const std::span<const std::string> chunk_paths =
            missing_paths.subspan(chunk_begin, chunk_count);

        SDL_PumpEvents();
        const std::vector<std::string> resident_textures = resident_editor_texture_paths();
        BatchPreparedAssets prepared = prepare_model_assets_batch(
            root, chunk_paths, resident_textures, cluster_lod_enabled_, mesh_shader_mode_);
        SDL_PumpEvents();

        std::unordered_map<std::string_view, std::size_t> shared_tex_by_key;
        shared_tex_by_key.reserve(prepared.shared_textures.size());
        std::vector<std::size_t> tex_staging_bytes(prepared.shared_textures.size(), 0U);
        for (std::size_t ti = 0U; ti < prepared.shared_textures.size(); ++ti) {
            const PreparedTexture &tex = prepared.shared_textures[ti];
            shared_tex_by_key.emplace(tex.path, ti);
            if (!tex.texture || find_editor_texture_asset_index(tex.path).has_value()) {
                continue;
            }
            const std::size_t raw_bytes = !tex.mip_chain_rgba.empty()
                ? tex.mip_chain_rgba.size()
                : tex.texture->pixels.size();
            const auto aligned = align_upload_size(raw_bytes);
            if (aligned.has_value() && *aligned <= maximum_prepared_asset_bytes) {
                tex_staging_bytes[ti] = *aligned;
            }
        }

        struct ValidatedModel {
            std::size_t model_idx = 0U;
            std::size_t staging_bytes = 0U, shadow_indices = 0U;
            std::uint64_t gi_tris = 0U;
            std::vector<std::size_t> tex_deps{};
        };

        std::vector<ValidatedModel> valid_models;
        valid_models.reserve(prepared.models.size());
        std::unordered_set<std::string_view> seen_model_paths;
        seen_model_paths.reserve(prepared.models.size());

        std::size_t projected_model_count = editor_model_assets_.size();
        std::uint64_t projected_gi_tris = voxel_triangle_count_;

        for (std::size_t mi = 0U; mi < prepared.models.size(); ++mi) {
            const PreparedModel &entry = prepared.models[mi];
            if (find_editor_model_asset_index(entry.path).has_value() ||
                !seen_model_paths.insert(entry.path).second) {
                continue;
            }
            const auto fail_model = [&](std::string message) {
                out_errors.try_emplace(entry.path, std::move(message));
            };
            if (!entry.model) {
                fail_model(entry.error.empty()
                    ? ("Unable to load model '" + entry.path + "'")
                    : ("Unable to load model '" + entry.path + "': " + entry.error));
                continue;
            }
            const CookedModelAsset &model = *entry.model;
            if (model.vertices.empty() || model.indices.empty() || model.submeshes.empty()) {
                fail_model("Model '" + entry.path + "' contains no renderable geometry.");
                continue;
            }
            bool bad_submesh_range = false;
            for (const CookedModelSubmesh &source : model.submeshes) {
                if (source.first_index > std::numeric_limits<std::uint32_t>::max() ||
                    source.index_count > std::numeric_limits<std::uint32_t>::max()) {
                    bad_submesh_range = true;
                    break;
                }
            }
            if (bad_submesh_range) {
                fail_model("Model '" + entry.path +
                           "' has a draw range outside Vulkan's 32-bit limits.");
                continue;
            }
            if (model.vertices.size() > std::numeric_limits<std::uint64_t>::max() / model_vertex_stride_ ||
                model.indices.size() > std::numeric_limits<std::uint64_t>::max() / sizeof(std::uint32_t)) {
                fail_model("Model '" + entry.path + "' exceeds the GPU buffer size range.");
                continue;
            }
            const std::uint64_t vertex_bytes =
                static_cast<std::uint64_t>(model.vertices.size()) * model_vertex_stride_;
            const std::uint64_t index_bytes =
                static_cast<std::uint64_t>(model.indices.size()) * sizeof(std::uint32_t);
            if (vertex_bytes > std::numeric_limits<VkDeviceSize>::max() - index_bytes) {
                fail_model("Model '" + entry.path + "' exceeds the GPU buffer size range.");
                continue;
            }
            const auto fiber_bytes=enable_tressfx_detail_?entry.fiber_indices.size()*sizeof(std::uint32_t):0U;
            const auto skin_bytes=model.skin_vertices.size()*sizeof(CookedSkinVertex)+
                model.tressfx.contact_bytes()+entry.morphs.size();
            const auto extra_bytes=fiber_bytes+skin_bytes;
            if (extra_bytes>std::numeric_limits<VkDeviceSize>::max()-vertex_bytes-index_bytes) {
                fail_model("Model '" + entry.path + "' exceeds the combined buffer size range.");
                continue;
            }
            const VkDeviceSize gpu_bytes = static_cast<VkDeviceSize>(vertex_bytes + index_bytes + extra_bytes);
            if (gpu_bytes > maximum_prepared_asset_bytes) {
                fail_model("Model '" + entry.path + "' exceeds a single geometry upload.");
                continue;
            }
            if (projected_model_count >= maximum_editor_model_assets) {
                fail_model("Resident models exceed the scene record limit.");
                continue;
            }
            // Resolve shared bindings only after the texture uploads and
            // fallbacks are known, in the common publication path.
            std::size_t model_staging = 0U;
            bool staging_ok = true;
            const auto add_aligned_stage = [&](const std::size_t raw_bytes) {
                if (!staging_ok || raw_bytes == 0U) {
                    return;
                }
                const auto aligned = align_upload_size(raw_bytes);
                if (!aligned.has_value() ||
                    !checked_add_size(model_staging, *aligned, model_staging)) {
                    staging_ok = false;
                }
            };
            add_aligned_stage(static_cast<std::size_t>(vertex_bytes));
            add_aligned_stage(static_cast<std::size_t>(index_bytes));
            add_aligned_stage(fiber_bytes);
            add_aligned_stage(entry.meshlets.words.size() * sizeof(std::uint32_t));
            // Weights, hair contacts and morph targets share one GPU buffer.
            add_aligned_stage(skin_bytes);

            std::uint64_t model_gi_tris = 0U;
            if (gi_provisioned_) {
                for (const CookedModelSubmesh &submesh : model.submeshes) {
                    const std::uint64_t tris = submesh.index_count / 3U + gi_coarse_range(model, submesh).count / 3U;
                    if (tris == 0U) {
                        continue;
                    }
                    if (tris > std::numeric_limits<std::uint64_t>::max() - model_gi_tris ||
                        tris > std::numeric_limits<std::size_t>::max() / sizeof(GiTriangle)) {
                        staging_ok = false;
                        break;
                    }
                    model_gi_tris += tris;
                    add_aligned_stage(static_cast<std::size_t>(tris) * sizeof(GiTriangle));
                }
            }

            if (!staging_ok || model_staging > maximum_prepared_asset_bytes) {
                fail_model("Model '" + entry.path + "' exceeds the 512 MiB upload budget.");
                continue;
            }
            if (gi_provisioned_ && model_gi_tris > 0U &&
                (model_gi_tris > std::numeric_limits<std::uint64_t>::max() - projected_gi_tris ||
                 gi_cache_capacity(
                     voxel_triangle_capacity_, projected_gi_tris + model_gi_tris, max_storage_range) ==
                     0U)) {
                fail_model("GI geometry exceeds the bounded cache or device storage-buffer range");
                continue;
            }
            ValidatedModel vm{};
            vm.model_idx = mi;
            vm.shadow_indices = std::min(model_draw_options().shadow_index_limit(entry),
                (maximum_prepared_asset_bytes - model_staging) / sizeof(std::uint32_t));
            add_aligned_stage(vm.shadow_indices * sizeof(std::uint32_t));
            assert(staging_ok && model_staging <= maximum_prepared_asset_bytes);
            vm.staging_bytes = model_staging;
            vm.gi_tris = model_gi_tris;
            std::unordered_set<std::size_t> local_tex_seen;
            const auto add_tex_ref = [&](const std::optional<std::filesystem::path> &ref) {
                if (!ref) {
                    return;
                }
                const std::string key = ref->lexically_normal().generic_string();
                const auto it = shared_tex_by_key.find(key);
                if (it != shared_tex_by_key.end() &&
                    tex_staging_bytes[it->second] > 0U &&
                    local_tex_seen.insert(it->second).second) {
                    vm.tex_deps.push_back(it->second);
                }
            };
            for (const CookedModelMaterial &material : model.materials) {
                add_tex_ref(material.base_color_texture);
                add_tex_ref(material.normal_texture);
                add_tex_ref(material.metallic_roughness_texture);
                add_tex_ref(material.displacement_texture);
                add_tex_ref(material.emissive_texture);
                add_tex_ref(material.landscape_detail_texture);
            }

            ++projected_model_count;
            projected_gi_tris += model_gi_tris;
            valid_models.push_back(std::move(vm));
        }

        if (valid_models.empty()) {
            continue;
        }

        std::vector<bool> tex_scheduled(prepared.shared_textures.size(), false);

        struct SubBatch {
            std::vector<std::size_t> textures{};
            struct Entry { std::size_t index{}, shadow_indices{}; };
            std::vector<Entry> models{};
            std::size_t bytes = 0U;
            std::uint64_t gi_tris = 0U;

            [[nodiscard]] bool empty() const noexcept {
                return textures.empty() && models.empty();
            }
            void add_model(const ValidatedModel &vm) {
                models.push_back({vm.model_idx, vm.shadow_indices});
                bytes += vm.staging_bytes;
                gi_tris += vm.gi_tris;
            }
            void clear() noexcept {
                textures.clear();
                models.clear();
                bytes = 0U;
                gi_tris = 0U;
            }
        } sub_batch;

        const auto flush_sub_batch = [&]() {
            if (sub_batch.empty()) {
                return;
            }
            assert(!asset_upload_.recording() && !asset_upload_.pending());
            if (sub_batch.bytes == 0U) {
                sub_batch.clear();
                return;
            }

            // Only this upload's packed data needs to coexist with the decoded
            // chunk. Workers own disjoint entries and never touch Vulkan state.
            std::vector<PreparedDrawData> draws(sub_batch.models.size());
            const auto options = model_draw_options();
            const auto build_draws = [&](std::size_t i) {
                const auto& entry = sub_batch.models[i];
                const auto& source = prepared.models[entry.index];
                draws[i] = prepare_model_draw_data(source, options);
                draws[i].fit_shadow_indices(*source.model, entry.shadow_indices);
            };
            if (draws.size() == 1) build_draws(0);
            else if (!draws.empty()) parallel_for_jobs(draws.size(), build_draws);

            // Grow device caches BEFORE opening the UploadBatch command buffer.
            if (gi_provisioned_ && sub_batch.gi_tris > 0U) {
                ensure_gi_triangle_capacity(
                    static_cast<std::uint64_t>(voxel_triangle_count_) + sub_batch.gi_tris);
            }
            // Replace each model's conservative reservation with its actual
            // combined index upload. The *next* transfer still starts aligned.
            auto staged_bytes = sub_batch.bytes;
            if (options.compact_depth) for (std::size_t i = 0; i < draws.size(); ++i) {
                auto& draw = draws[i];
                const auto& entry = sub_batch.models[i];
                const auto& model = *prepared.models[entry.index].model;
                const auto base = model.indices.size() * sizeof(std::uint32_t);
                const auto indices = align_upload_size(base);
                const auto shadows = align_upload_size(entry.shadow_indices * sizeof(std::uint32_t));
                if (!indices || !shadows || staged_bytes > maximum_prepared_asset_bytes ||
                    *indices > staged_bytes || *shadows > staged_bytes - *indices)
                    throw std::logic_error("Invalid index staging reservation");
                staged_bytes -= *indices + *shadows;
                const auto prefix = base + draw.shadow_bytes();
                const auto remaining = maximum_prepared_asset_bytes - staged_bytes;
                if (prefix > remaining) throw std::logic_error("Required indices exceed staging reservation");
                draw.depth.fit(remaining - prefix);
                const auto combined = align_upload_size(prefix + draw.depth.bytes());
                if (!combined || *combined > remaining)
                    throw std::logic_error("Invalid combined index upload size");
                staged_bytes += *combined;
            }
            asset_upload_.begin(*context_, staged_bytes);
            for (const std::size_t ti : sub_batch.textures) {
                const PreparedTexture &tex = prepared.shared_textures[ti];
                if (!tex.texture || find_editor_texture_asset_index(tex.path).has_value()) {
                    continue;
                }
                std::string tex_error;
                if (!find_or_load_editor_texture(tex, tex_error)) {
                    std::cerr << "warning: batch preload fallback for texture '" << tex.path
                              << "': " << tex_error << '\n';
                }
            }
            std::vector<GeometryUpload> geometry;
            geometry.reserve(sub_batch.models.size());
            auto available = context_->local_upload_headroom();
            for (std::size_t i = 0; i < sub_batch.models.size(); ++i) {
                const auto mi = sub_batch.models[i].index;
                std::string model_error;
                GeometryUpload staged{};
                const auto asset_index = publish_editor_model(prepared.models[mi], draws[i], model_error,
                                                             available, std::span{&staged, 1});
                if (asset_index && staged.vertices.size) geometry.push_back(staged);
                if (!asset_index.has_value()) {
                    out_errors.try_emplace(
                        prepared.models[mi].path,
                        model_error.empty()
                            ? ("Unable to publish model '" + prepared.models[mi].path + "'")
                            : std::move(model_error));
                }
            }

            upload_model_geometry(geometry, available);
            asset_upload_.submit();
            asset_upload_.wait();
            SDL_PumpEvents();

            sub_batch.clear();
        };

        for (const ValidatedModel &vm : valid_models) {
            std::vector<std::size_t> pending_tex;
            pending_tex.reserve(vm.tex_deps.size());
            std::size_t deps_bytes = 0U;
            for (const std::size_t ti : vm.tex_deps) {
                if (!tex_scheduled[ti]) {
                    pending_tex.push_back(ti);
                    deps_bytes += tex_staging_bytes[ti];
                }
            }
            const std::size_t combined_bytes = deps_bytes + vm.staging_bytes;
            if (!sub_batch.empty() && sub_batch.bytes + combined_bytes > sub_batch_soft_limit) {
                flush_sub_batch();
            }
            if (combined_bytes <= sub_batch_soft_limit) {
                for (const std::size_t ti : pending_tex) {
                    tex_scheduled[ti] = true;
                    sub_batch.textures.push_back(ti);
                    sub_batch.bytes += tex_staging_bytes[ti];
                }
                sub_batch.add_model(vm);
                continue;
            }

            // Dependencies + model together exceed 256 MiB: stream dependencies first
            // into <= 256 MiB sub-batches (allowing a single >256 MiB asset up to 512 MiB).
            for (const std::size_t ti : pending_tex) {
                const std::size_t tbytes = tex_staging_bytes[ti];
                if (!sub_batch.empty() && sub_batch.bytes + tbytes > sub_batch_soft_limit) {
                    flush_sub_batch();
                }
                tex_scheduled[ti] = true;
                sub_batch.textures.push_back(ti);
                sub_batch.bytes += tbytes;
                if (sub_batch.bytes > sub_batch_soft_limit) {
                    flush_sub_batch();
                }
            }
            if (!sub_batch.empty() && sub_batch.bytes + vm.staging_bytes > sub_batch_soft_limit) {
                flush_sub_batch();
            }
            sub_batch.add_model(vm);
            if (sub_batch.bytes > sub_batch_soft_limit) {
                flush_sub_batch();
            }
        }
        flush_sub_batch();
    }
}
void VulkanRenderer::select_cold_groups(const SceneDocument& scene,const SceneRenderView& view,
    const std::filesystem::path& root) {
    auto old=std::move(cold_instances_);
    auto previous=std::move(cold_models_);
    cold_instances_.clear();
    cold_models_.clear();
    if (mesh_shader_mode_!=MeshShaderMode::off ||
        (async_assets_ && old.empty()) || root.empty()) return;
    const auto mount=mounted_assets(root);
    if (!mount || !mount->trace_enabled()) return;
    // Preserve geometry that can contribute to a GI cascade for any recorded
    // entry. Include a full brick of margin for snapping and cone filtering.
    const auto& origins=mount->index().entry_eyes;
    if (gi_provisioned_ && origins.empty()) return;
    const auto extent=lighting_settings_.gi_extent*(1U<<(gi_cascade_count-1))*
        (.5F+float(gi_brick_size)/gi_resolution);
    std::unordered_map<std::uint64_t,const ColdInstance*> by_id;
    auto key=[](SceneNodeId id) { return (std::uint64_t(id.generation)<<32)|id.index; };
    for (const auto& item:old) by_id.emplace(key(item.id),&item);
    auto& sorted=editor_model_sort_scratch_;
    std::size_t output{};
    for (std::size_t i=0;i<sorted.size();) {
        const auto name=view.models[sorted[i]].asset_path;
        auto end=i+1;
        while (end<sorted.size() && view.models[sorted[end]].asset_path==name) ++end;
        const auto* entry=mount->lookup(name);
        // Visual deferral is never permission to postpone a collider or a rig.
        bool eligible=entry && entry->entry_bounds && !find_editor_model_asset_index(name);
        for (auto j=i;j<end && eligible;++j) {
            const auto& instance=view.models[sorted[j]];
            const auto shape=scene.collider(instance.id);
            eligible=instance.id && !instance.layer_id && !instance.placement && shape && !shape->get().enabled;
            if (eligible && gi_provisioned_) {
                const auto& box=*entry->entry_bounds;
                const auto b=transform_bounds({{box[0],box[1],box[2]},{box[3],box[4],box[5]}},
                    instance.model_row_0,instance.model_row_1,instance.model_row_2);
                for (const auto eye:origins)
                    if (glm::all(glm::lessThanEqual(glm::abs(glm::vec3(eye[0],eye[1],eye[2])-b.center),b.extent+extent))) eligible=false;
            }
            if (async_assets_ && eligible) {
                const auto prior=by_id.find(key(instance.id));
                eligible=prior!=by_id.end() && previous[prior->second->request].key==name;
            }
        }
        if (!eligible) {
            for (;i<end;++i) sorted[output++]=sorted[i];
            continue;
        }
        const auto& box=*entry->entry_bounds;
        const auto request=static_cast<unsigned>(cold_models_.size());
        cold_models_.push_back({{root,std::string(name)},std::string(name)});
        auto& model=cold_models_.back();
        // Visibility of a distant group is not a demand for its finest LOD.
        // Start with its available fallback, and let camera and shadow draws
        // request exactly the missing level through the normal promotion path.
        model.request.requested_lod=entry->entry_lod;
        model.queued=find_asset_request(name).has_value();
        for (;i<end;++i) {
            const auto& item=view.models[sorted[i]];
            auto& object=cold_instances_.emplace_back();
            if (const auto old_node=by_id.find(key(item.id));old_node!=by_id.end()) object=*old_node->second;
            object.id=item.id;
            object.initial={item.model_row_0,item.model_row_1,item.model_row_2};
            object.local={{box[0],box[1],box[2]},{box[3],box[4],box[5]}};
            object.request=request;
        }
    }
    sorted.resize(output);
}

void VulkanRenderer::request_visible_geometry() {
    if (!async_assets_ || !asset_preparation_.accepting() || asset_requests_.size() >= maximum_editor_model_assets) return;
    const auto& vp=previous_unjittered_view_projection_;
    const glm::vec3 direction=glm::normalize(glm::vec3(vp[0].w,vp[1].w,vp[2].w));
    const ViewFrustum camera(vp);
    std::array<std::optional<ViewFrustum>,4> shadows;
    if (visibility_settings_.dynamic_shadows && lighting_settings_.dynamic)
        for (unsigned i=0;i<shadows.size();++i) shadows[i].emplace(lighting_uniforms_.shadow_matrices[i]);
    cold_request_order_.clear();
    assert(cold_request_order_.capacity() >= cold_models_.size());
    for (auto& instance:cold_instances_) {
        auto& model=cold_models_[instance.request];
        if (model.queued || !runtime_transforms_.contains(instance.id)) continue;
        const auto rows=runtime_transforms_.current(instance.id);
        const auto bounds=transform_bounds(instance.local,rows.x,rows.y,rows.z);
        unsigned visible=camera.intersects(bounds) ? 1U : 0U;
        for (unsigned i=0;i<shadows.size();++i)
            if (shadows[i] && shadows[i]->intersects(bounds)) visible|=2U<<i;
        const auto coverage=lighting_settings_.gi_extent*(1U<<(gi_cascade_count-1))*
            (.5F+float(gi_brick_size)/gi_resolution);
        if (gi_provisioned_ && glm::all(glm::lessThanEqual(glm::abs(lod_camera_position_-bounds.center),bounds.extent+coverage)))
            visible|=32U;
        if (instance.initial_visibility==UINT32_MAX) {
            instance.initial_visibility=visible&31U;
            instance.initial_camera=lod_camera_position_;
            instance.initial_direction=direction;
            if (!(visible&32U)) continue;
        }
        if (!visible) continue;
        const auto delta=instance.initial_camera-lod_camera_position_;
        // A newly intersected cascade needs the original caster even when the
        // camera cannot see it. A turn may uncover previously occluded surfaces.
        if (!(visible&~instance.initial_visibility) && rows==instance.initial &&
            glm::dot(instance.initial_direction,direction)>=std::cos(.125F) &&
            glm::dot(delta,delta)<=glm::dot(bounds.extent,bounds.extent)*.015625F) continue;
        const auto eye=lod_camera_position_-bounds.center;
        const float priority=(visible&1U ? 1.F : 0.F)+
            glm::length(bounds.extent)/std::max(glm::length(eye)+glm::length(bounds.extent),1.e-6F);
        if (priority > model.priority) {
            if (model.priority < 0.F) cold_request_order_.push_back(instance.request);
            model.priority = priority;
        }
    }
    // Keep the nearest visible use of each asset ahead of shadow-only
    // requests, even when the asset has many instances in the new view.
    std::ranges::sort(cold_request_order_, [this](unsigned a, unsigned b) {
        const auto x = cold_models_[a].priority, y = cold_models_[b].priority;
        return x == y ? a < b : x > y;
    });
    for (const auto index : cold_request_order_) {
        auto& model = cold_models_[index];
        model.priority = -1.F;
        if (asset_requests_.size() >= maximum_editor_model_assets) continue;
        assert(asset_requests_.size() < asset_requests_.capacity());
        asset_requests_.push_back(std::move(model.request));
        model.queued = true;
        ++asset_requests_pending_;
    }
}

void VulkanRenderer::request_finer_model(unsigned index,unsigned level) noexcept {
    auto& asset=editor_model_assets_[index];
    if (level<asset.entry_lod && asset.ready && !asset.promoting) {
        asset.requested_lod=std::min(asset.requested_lod,level);
        asset.finer_requested=geometry_requested_=true;
    }
}

void VulkanRenderer::pump_geometry() {
    if (!async_assets_ || !asset_preparation_.accepting() || asset_requests_.size() >= maximum_editor_model_assets) return;
    geometry_requested_ = false;
    // Compact the deferred list once. Invisible assets retain their paths
    // without a speculative read or an allocation in the frame loop.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < deferred_models_.size(); ++i) {
        auto& request = deferred_models_[i];
        const auto current = find_editor_model_asset_index(request.path);
        const bool requested = current && editor_model_assets_[*current].finer_requested;
        if (!requested || asset_requests_.size() >= maximum_editor_model_assets) {
            geometry_requested_ |= requested;
            if (i != kept) deferred_models_[kept] = std::move(request);
            ++kept;
            continue;
        }
        auto& asset = editor_model_assets_[*current];
        request.requested_lod = asset.requested_lod;
        assert(asset_requests_.size() < asset_requests_.capacity());
        asset_requests_.push_back(std::move(request));
        asset.promoting = true;
        asset.finer_requested = false;
        ++asset_requests_pending_;
    }
    deferred_models_.resize(kept);
}

void VulkanRenderer::promote_model(unsigned completed) {
    auto& next=editor_model_assets_[completed];
    next.ready=true;
    const auto current=find_editor_model_asset_index(next.relative_path);
    if (!current || *current==completed) return;
    auto& resident=editor_model_assets_[*current];
    if (next.entry_lod>=resident.entry_lod || next.vertex_count<resident.vertex_count)
        throw std::runtime_error("Incompatible streaming model replacement");
    std::uint64_t needed=skinned_pool_vertex_cursor_;
    for (const auto& slot:skinned_node_slots_) if (slot.asset_index==*current)
        needed+=next.vertex_count-slot.vertex_count;
    if (needed>max_skinned_pool_vertices_)
        throw std::runtime_error("Streamed pose exceeds skinned vertex pool");
    // The old slot stays owned by the bounded residency group until retirement.
    // The previous frame may still reference its buffers, descriptors and palette.
    std::swap(resident,next);
    if (profile_content_) next.profile_source=std::move(next.relative_path);
    next.relative_path.clear();
    next.ready=false;
    if (resident.is_skinned()) {
        for (auto& slot:skinned_node_slots_) if (slot.asset_index==*current) {
            slot.vertex_count=resident.vertex_count;
            slot.initialized_prev_pool=false;
            slot.dirty_pools_remaining=2;
            slot.posed_bounds.reset();
        }
        compact_skinned_node_slots();
    }
}

void VulkanRenderer::clear_asset_requests() noexcept {
    asset_requests_.clear();
    asset_request_lookup_.clear();
    indexed_requests_ = 0;
    cold_request_order_.clear();
    deferred_models_.clear();
    cold_instances_.clear();
    cold_models_.clear();
    ready_models_.clear();
    uploading_models_.clear();
    uploading_geometry_.clear();
    stream_geometry_.reset();
    ready_begin_ = queued_requests_ = asset_requests_pending_ = 0;
}

void VulkanRenderer::retire_ready_models() {
    assert(!asset_upload_.pending() && uploading_models_.size() <= asset_requests_pending_);
    for (const auto& model : uploading_models_) {
        if (model) promote_model(*model);
        asset_requests_[asset_requests_.size() - asset_requests_pending_].done = true;
        --asset_requests_pending_;
    }
    uploading_models_.clear();
}

void VulkanRenderer::submit_ready_models() {
    assert(uploading_models_.empty() && !ready_models_.empty());
    // The renderer owns GI. Account for its ranges and alignment before
    // recording any copies. A suffix remains ready for the next retired arena.
    const auto first_request = asset_requests_.size() - asset_requests_pending_;
    assert(ready_models_.size() - ready_begin_ <= asset_requests_pending_);
    auto end = ready_begin_;
    std::size_t total = 0;
    std::uint64_t triangles = voxel_triangle_count_;
    for (; end < ready_models_.size(); ++end) {
        auto& model = ready_models_[end].source;
        if (!model.model) continue;
        const auto gi = gi_model_upload_size(model);
        if (model.upload_bytes > maximum_prepared_asset_bytes ||
            gi.bytes > maximum_prepared_asset_bytes - model.upload_bytes) {
            model.model.reset();
            model.error = "Prepared model and GI exceed the upload arena";
            continue;
        }
        const auto aligned = align_upload_size(total);
        const auto required = model.upload_bytes + gi.bytes;
        auto& draws = ready_models_[end].draws;
        draws.fit_shadow_indices(*model.model,
            (maximum_prepared_asset_bytes - required) / sizeof(std::uint32_t));
        draws.depth.fit(maximum_prepared_asset_bytes - required - draws.shadow_bytes());
        const auto bytes = required + draws.shadow_bytes() + draws.depth.bytes();
        if (!aligned || *aligned > maximum_prepared_asset_bytes - bytes) break;
        if (gi.triangles && !gi_cache_capacity(voxel_triangle_capacity_, triangles + gi.triangles,
                                              context_->properties().limits.maxStorageBufferRange)) {
            model.model.reset();
            model.error = "Model exceeds available GI storage";
            continue;
        }
        total = *aligned + bytes;
        triangles += gi.triangles;
    }
    assert(end > ready_begin_);
    if (triangles > voxel_triangle_count_) ensure_gi_triangle_capacity(triangles);
    uploading_models_.reserve(end - ready_begin_);
    uploading_geometry_.clear();
    uploading_geometry_.reserve(end - ready_begin_);
    if (total) asset_upload_.begin(*context_,total);
    auto available = total ? context_->local_upload_headroom() : VkDeviceSize{};
    for (auto i = ready_begin_; i < end; ++i) {
        auto& model = ready_models_[i].source;
        auto& request = asset_requests_[first_request + (i - ready_begin_)];
        if (request.path != model.path || request.done)
            throw std::logic_error("Model preparation returned out of order");
        auto& uploaded = uploading_models_.emplace_back();
        if (!model.model) {
            request.error = std::move(model.error);
            continue;
        }
        GeometryUpload staged{};
        const auto before = editor_model_assets_.size();
        const auto published = publish_editor_model(model, ready_models_[i].draws, request.error,
                                                   available, std::span{&staged, 1});
        // A shared request may have become resident while the worker ran.
        if (published && *published >= before) {
            uploaded = *published;
            editor_model_assets_[*published].ready = false;
            if (staged.vertices.size) uploading_geometry_.push_back(staged);
        }
    }
    if (total) {
        upload_model_geometry(uploading_geometry_, available, asset_requests_pending_ - uploading_models_.size());
        asset_upload_.submit();
    }
    // A streamed model can introduce a finer-level request before the next
    // scene publication. Keep the frame-end demand pass allocation free.
    if (!deferred_models_.empty()) reserve_asset_requests();
    // Vulkan consumes staged bytes only. Release the decoded prefix even
    // when a deferred suffix shares the same vector.
    if (end == ready_models_.size()) {
        ready_models_.clear();
        ready_begin_ = 0;
    } else {
        for (auto i = ready_begin_; i < end; ++i) ready_models_[i] = {};
        ready_begin_ = end;
    }
}

bool VulkanRenderer::poll_assets() {
    if (!async_assets_ || asset_requests_pending_ == 0) return false;
    bool changed = false;
    if (!uploading_models_.empty() && asset_upload_.complete()) {
        retire_ready_models();
        changed = true;
    }
    if (uploading_models_.empty()) {
        if (ready_models_.empty()) ready_models_ = asset_preparation_.poll();
        if (!ready_models_.empty()) {
            submit_ready_models();
            if (!asset_upload_.pending()) {
                retire_ready_models();
                changed = true;
            }
        }
    }
    if (queued_requests_ < asset_requests_.size() && asset_preparation_.accepting()) {
        std::vector<AssetPreparation::Source> sources;
        sources.reserve(asset_requests_.size() - queued_requests_);
        for (auto i = queued_requests_; i < asset_requests_.size(); ++i) {
            const auto& request = asset_requests_[i];
            sources.push_back({request.root,request.path,request.requested_lod});
        }
        if (asset_preparation_.request(std::move(sources),resident_editor_texture_paths(),
                                       cluster_lod_enabled_,mesh_shader_mode_,model_draw_options()))
            queued_requests_ = asset_requests_.size();
    }
    if (changed) {
        static_shadow_valid_ = static_shadow_clean_live_mask_ = 0;
        ++caster_revision_;
        editor_scene_revision_ = 0;
        packet_document_revision_ = 0;
        shadow_dirty_ = true;
        invalidate_temporal_history();
        exposure_reset_pending_ = true;
    }
    return changed;
}
#endif
} // namespace nane
