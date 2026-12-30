#include "vulkan_renderer.hpp"
#include "asset_vfs.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <iostream>
#include <limits>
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
    if (retry) invalidate_editor_scene();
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
            for (const auto& [binding,record]:material_bindings_) {
                for (unsigned map=0;map<binding.maps.size();++map) if (binding.maps[map]==*old) {
                    const auto replace=[&](VkDescriptorSet set) {
                        if (!set) return;
                        const VkWriteDescriptorSet write{.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                            .dstSet=set,.dstBinding=map,.descriptorCount=1,
                            .descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,.pImageInfo=&info};
                        vkUpdateDescriptorSets(context_->device(),1,&write,0,nullptr);
                    };
                    replace(record.set);
                    if (record.slot<detail_by_record_.size() && detail_by_record_[record.slot]!=UINT32_MAX)
                        for (auto set:material_views_[detail_by_record_[record.slot]].versions) replace(set);
                }
            }
            std::swap(editor_texture_assets_[*added],editor_texture_assets_[*old]);
            editor_texture_asset_lookup_.at(texture.path)=*old;
            editor_texture_assets_.pop_back();
            refreshed.insert(texture.path);
        }
        if (!valid) continue;
        auto key=editor_model_asset_lookup_.extract(path);
        const auto old_meshlets=editor_model_assets_[slot].meshlet_buffer.size();
        const auto old_bytes=editor_model_assets_[slot].gpu_bytes-old_meshlets;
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

void VulkanRenderer::reserve_asset_requests() {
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
        const auto request =
            std::ranges::find_if(asset_requests_, [&](const auto &r) { return r.path == path; });
        if (request != asset_requests_.end()) {
            error = request->error;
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
    asset_upload_.begin(*context_, prepared.upload_bytes + gi_model_upload_bytes(prepared));
    auto index = publish_editor_model(prepared, error);
    asset_upload_.submit();
    asset_upload_.wait();
    SDL_PumpEvents();
    return index;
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
            std::size_t staging_bytes = 0U;
            std::uint64_t gi_tris = 0U;
            std::vector<std::size_t> tex_deps{};
        };

        std::vector<ValidatedModel> valid_models;
        valid_models.reserve(prepared.models.size());
        std::unordered_set<std::string_view> seen_model_paths;
        seen_model_paths.reserve(prepared.models.size());

        std::size_t projected_model_count = editor_model_assets_.size();
        VkDeviceSize projected_model_gpu_bytes = editor_model_gpu_bytes_;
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
            if (gpu_bytes > maximum_single_editor_model_gpu_bytes ||
                projected_model_gpu_bytes > maximum_editor_model_gpu_bytes - gpu_bytes) {
                fail_model("Model '" + entry.path + "' exceeds the bounded editor GPU mesh cache.");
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
            add_aligned_stage(static_cast<std::size_t>(index_bytes) +
                (has_shadow_spots_ || needs_skin_shadow_range(model)
                     ? sizeof(std::uint32_t) * shadow_index_budget(model) : 0));
            add_aligned_stage(fiber_bytes);
            add_aligned_stage(entry.meshlets.words.size() * sizeof(std::uint32_t));
            if (model.is_skinned()) {
                if (model.skin_vertices.size() >
                    std::numeric_limits<std::size_t>::max() / sizeof(CookedSkinVertex)) {
                    staging_ok = false;
                } else {
                    add_aligned_stage(model.skin_vertices.size() * sizeof(CookedSkinVertex));
                    add_aligned_stage(entry.morphs.size());
                }
            }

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
            projected_model_gpu_bytes += gpu_bytes;
            projected_gi_tris += model_gi_tris;
            valid_models.push_back(std::move(vm));
        }

        if (valid_models.empty()) {
            continue;
        }

        std::vector<bool> tex_scheduled(prepared.shared_textures.size(), false);

        struct SubBatch {
            std::vector<std::size_t> textures{};
            std::vector<std::size_t> models{};
            std::size_t bytes = 0U;
            std::uint64_t gi_tris = 0U;

            [[nodiscard]] bool empty() const noexcept {
                return textures.empty() && models.empty();
            }
            void add_model(const ValidatedModel &vm) {
                models.push_back(vm.model_idx);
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

            // Grow device caches BEFORE opening the UploadBatch command buffer.
            if (gi_provisioned_ && sub_batch.gi_tris > 0U) {
                ensure_gi_triangle_capacity(
                    static_cast<std::uint64_t>(voxel_triangle_count_) + sub_batch.gi_tris);
            }
            asset_upload_.begin(*context_, sub_batch.bytes);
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
            for (const std::size_t mi : sub_batch.models) {
                std::string model_error;
                const auto asset_index = publish_editor_model(prepared.models[mi], model_error);
                if (!asset_index.has_value()) {
                    out_errors.try_emplace(
                        prepared.models[mi].path,
                        model_error.empty()
                            ? ("Unable to publish model '" + prepared.models[mi].path + "'")
                            : std::move(model_error));
                }
            }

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
    if (cluster_lod_enabled_ || mesh_shader_mode_!=MeshShaderMode::off ||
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
        model.queued=std::ranges::any_of(asset_requests_,[&](const auto& job){return job.path==name;});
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
    if (!async_assets_ || asset_requests_pending_>=2 || asset_requests_.size() >= maximum_editor_model_assets) return;
    const auto& vp=previous_unjittered_view_projection_;
    const glm::vec3 direction=glm::normalize(glm::vec3(vp[0].w,vp[1].w,vp[2].w));
    const ViewFrustum camera(vp);
    std::array<std::optional<ViewFrustum>,4> shadows;
    if (visibility_settings_.dynamic_shadows && lighting_settings_.dynamic)
        for (unsigned i=0;i<shadows.size();++i) shadows[i].emplace(lighting_uniforms_.shadow_matrices[i]);
    unsigned best=UINT32_MAX;
    float rank=-1.F;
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
        if (priority>rank) {best=instance.request;rank=priority;}
    }
    if (best==UINT32_MAX) return;
    auto& model=cold_models_[best];
    model.queued=true;
    asset_requests_.push_back(std::move(model.request));
    ++asset_requests_pending_;
}

void VulkanRenderer::request_finer_model(unsigned index,unsigned level) noexcept {
    auto& asset=editor_model_assets_[index];
    if (level<asset.entry_lod && asset.ready && !asset.promoting) {
        asset.requested_lod=std::min(asset.requested_lod,level);
        asset.finer_requested=geometry_requested_=true;
    }
}

void VulkanRenderer::pump_geometry() {
    if (!async_assets_ || asset_requests_pending_>=2 || asset_requests_.size() >= maximum_editor_model_assets) return;
    for (auto it=deferred_models_.begin();it!=deferred_models_.end();++it) {
        const auto current=find_editor_model_asset_index(it->path);
        if (!current || !editor_model_assets_[*current].finer_requested) continue;
        // Requests own their path storage from initial preparation. Never issue
        // speculative reads for an invisible model merely because the queue is idle.
        it->requested_lod=editor_model_assets_[*current].requested_lod;
        asset_requests_.push_back(std::move(*it));
        deferred_models_.erase(it);
        editor_model_assets_[*current].promoting=true;
        editor_model_assets_[*current].finer_requested=false;
        ++asset_requests_pending_;
        return;
    }
    geometry_requested_=false;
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

bool VulkanRenderer::poll_assets() {
    if (!async_assets_ || asset_requests_pending_ == 0) {
        return false;
    }
    bool changed = false;
    if (uploading_request_) {
        if (!asset_upload_.complete()) {
            return false;
        }
        if (uploading_model_) {
            promote_model(*uploading_model_);
        }
        asset_requests_[*uploading_request_].done = true;
        --asset_requests_pending_;
        uploading_model_.reset();
        uploading_request_.reset();
        changed = true;
    }
    // Only this submission owner touches Vulkan. Worker results own all CPU
    // storage; stage() copies it before the result is retired at this boundary.
    if (auto completed = asset_preparation_.poll(); completed.has_value()) {
        auto &prepared = completed.value();
        const auto request = std::ranges::find_if(
            asset_requests_, [&](const auto &r) { return !r.done && r.path == prepared.path; });
        assert(request != asset_requests_.end());
        if (!prepared.model) {
            request->error = std::move(prepared.error);
            request->done = true;
            --asset_requests_pending_;
            changed = true;
        } else {
            asset_upload_.begin(*context_, prepared.upload_bytes + gi_model_upload_bytes(prepared));
            uploading_model_ = publish_editor_model(prepared, request->error);
            if (uploading_model_) {
                editor_model_assets_[*uploading_model_].ready = false;
            }
            asset_upload_.submit();
            uploading_request_ = static_cast<std::size_t>(request - asset_requests_.begin());
        }
    }
    for (auto &request : asset_requests_) {
        if (!request.done && !request.queued) {
            if (!asset_preparation_.request(request.root, request.path, resident_editor_texture_paths(), cluster_lod_enabled_, mesh_shader_mode_,request.requested_lod)) {
                break;
            }
            request.queued = true;
        }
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
