#include "vulkan_renderer.hpp"
#include "light_emitter.hpp"
#include "coarse_depth_order.hpp"
#include "spom_lod.hpp"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <limits>
#include <utility>
#include <glm/gtc/matrix_access.hpp>
#include <glm/gtc/bitfield.hpp>

namespace nane {
namespace {
using std::exp;
using std::max;
using std::min;
using std::sqrt;
#include "../../shaders/fog_density.glsl"
#include "../../shaders/weather_visibility.glsl"

bool snow_hides_footprint(std::uint64_t cells, const Bounds& local, const glm::vec4& x,
                          const glm::vec4& y, const glm::vec4& z, glm::vec3 camera, float snow) noexcept {
    const glm::vec3 extent = local.extent * glm::vec3(.125F, 1.F, .125F);
    while (cells) {
        const unsigned bit = static_cast<unsigned>(std::countr_zero(cells));
        cells &= cells - 1;
        const glm::vec3 offset{2.F * float(bit % 8) - 7.F, 0.F, 2.F * float(bit / 8) - 7.F};
        const Bounds b = transform_bounds({local.center + extent * offset, extent + .01F}, x, y, z);
        const auto delta = b.center - camera;
        const auto gap = glm::max(glm::abs(delta) - b.extent, glm::vec3(0));
        if (!distantSnowHidden(glm::length(gap), std::abs(delta.y) + b.extent.y,
                               gap.x * gap.x + gap.z * gap.z, snow)) return false;
    }
    return true;
}
} // namespace

bool VulkanRenderer::set_snow_tile(SnowTile tile) noexcept {
    const auto previous = snow_surface_.revision();
    const bool had_patches = snow_surface_.patch_count() != 0;
    if (!snow_surface_.set_tile(tile)) return false;
    shadow_dirty_ |= previous != snow_surface_.revision();
    if (tile.first_row == SnowTile::topology_update)
        shadow_dirty_ |= tile.topology->grid.update_fixed || tile.topology->grid.update_moving;
    else if (tile.first_row == SnowTile::geometry_update)
        shadow_dirty_ |= tile.geometry->update_fixed || tile.geometry->update_moving;
    else if (tile.first_row == SnowTile::cluster_update)
        shadow_dirty_ |= tile.clusters.grid->update_fixed || tile.clusters.grid->update_moving;
    else if (tile.first_row == SnowTile::uniform_update)
        shadow_dirty_ |= tile.uniform->update_fixed || tile.uniform->update_moving;
    else if (tile.first_row != SnowTile::surface_update)
        // Clearing an active grid changes its revision. Only companion
        // patches can disappear without changing that revision.
        shadow_dirty_ |= tile.first_row < 0 || (had_patches && tile.samples.empty());
    return true;
}

bool VulkanRenderer::set_entity_materials(EntityMaterialBatch batch) {
    const auto clear = [&] {
        auto& words = entity_material_words_;
        if (words.size() > 1) {
            words.resize(1);
            words.front() = 0;
            ++entity_material_revision_;
        }
        submitted_material_revision_ = 0;
    };
    if (batch.entries.empty()) {
        clear();
        return true;
    }
#if !NANE_EDITOR_ENABLED
    return false;
#else
    if (batch.revision && batch.revision == submitted_material_revision_) return true;
    const auto reject = [&] { clear(); return false; };
    if (!context_ || batch.entries.size() > max_scene_nodes) return reject();
    // The table is indexed by stable node handles, never by visibility order.
    // Word offsets keep the project payload independent of C++ vector alignment.
    constexpr std::size_t record_words = 9;
    const auto limit = context_->properties().limits.maxStorageBufferRange / sizeof(std::uint32_t);
    std::size_t size = 1;
    std::uint32_t extent = 0;
    for (const auto& entry : batch.entries) {
        if (!entry.entity || entry.entity.index >= max_scene_nodes) return reject();
        // Streaming can retire a node before its producer updates. A stale
        // generation must neither affect the new occupant nor hide its peers.
        if (!runtime_transforms_.contains(entry.entity)) continue;
        if (size + record_words > limit || entry.values.size() > limit - size - record_words) return reject();
        extent = std::max(extent, entry.entity.index + 1U);
        size += record_words + entry.values.size();
    }
    if (extent > limit - size) return reject();
    auto& words = entity_material_scratch_;
    words.resize(size + extent);
    words[0] = extent;
    std::fill_n(words.begin() + 1, extent, 0U);
    std::size_t cursor = 1U + extent;
    for (const auto& entry : batch.entries) {
        if (!runtime_transforms_.contains(entry.entity)) continue;
        auto& offset = words[entry.entity.index + 1U];
        if (offset) return reject(); // duplicate entity in one snapshot
        offset = static_cast<std::uint32_t>(cursor);
        for (const float factor : {entry.base_color.r, entry.base_color.g, entry.base_color.b, entry.roughness,
                                   entry.emission.r, entry.emission.g, entry.emission.b, entry.metallic}) {
            if (!std::isfinite(factor) || factor < 0.F || factor > 65504.F) return reject();
            words[cursor++] = std::bit_cast<std::uint32_t>(factor);
        }
        words[cursor++] = static_cast<std::uint32_t>(entry.values.size());
        for (const float value : entry.values) {
            if (!std::isfinite(value)) return reject();
            words[cursor++] = std::bit_cast<std::uint32_t>(value);
        }
    }
    assert(cursor == words.size());
    if (words != entity_material_words_) {
        words.swap(entity_material_words_);
        ++entity_material_revision_;
    }
    submitted_material_revision_ = batch.revision;
    return true;
#endif
}

void VulkanRenderer::invalidate_morph_geometry() noexcept {
    ++morph_revision_;
#if NANE_EDITOR_ENABLED
    selection_.dirty = true;
    ++pick_generation_;
#endif
    shadow_dirty_ = true;
    hiz_valid_ = false;
}

#if NANE_EDITOR_ENABLED
void VulkanRenderer::prepare_morph_factors(FrameContext& frame) {
    if (morph_bindings_.empty()) return;
    // Resolve once for the rendered snapshot, even if the producer submitted
    // several replacements since the previous frame. Settle velocity once.
    if (morph_material_revision_ != entity_material_revision_ || settle_morph_history_) {
        const auto& words = entity_material_words_;
        bool changed = false, geometry_changed = false;
        settle_morph_history_ = false;
        for (std::size_t i = 0; i < morph_bindings_.size(); ++i) {
            auto& binding = morph_bindings_[i];
            const std::size_t node = binding.node;
            const std::size_t offset = node < words.front() ? words[node + 1] : 0;
            assert(!offset || offset + 9 <= words.size());
            const float factor = offset && binding.index < words[offset + 8]
                ? std::bit_cast<float>(words[offset + 9 + binding.index]) : 1.F;
            auto& pair = morph_factors_[i];
            const glm::vec2 next{factor, temporal_history_valid_ ? pair.x : factor};
            if (pair == next) continue;
            geometry_changed |= pair.x != factor;
            settle_morph_history_ |= next.x != next.y;
            pair = next;
            binding.revision = morph_factor_revision_ + 1;
            changed = true;
        }
        if (changed) ++morph_factor_revision_;
        if (geometry_changed) invalidate_morph_geometry();
        morph_material_revision_ = entity_material_revision_;
    }
    if (frame.morph_factor_revision == morph_factor_revision_) return;
    // The frame fence has retired this slot. Coalesce only changed rows,
    // including changes made while this frame was in flight.
    static_assert(sizeof(glm::vec2) == 2 * sizeof(float));
    record_copies_.clear();
    for (std::size_t i = 0; i < morph_bindings_.size(); ++i) {
        if (morph_bindings_[i].revision <= frame.morph_factor_revision) continue;
        const auto offset = static_cast<VkDeviceSize>(i) * sizeof(glm::vec2);
        if (!record_copies_.empty() && record_copies_.back().srcOffset + record_copies_.back().size == offset)
            record_copies_.back().size += sizeof(glm::vec2);
        else
            record_copies_.push_back({offset, offset, sizeof(glm::vec2)});
    }
    frame.morph_factors.write_ranges(std::as_bytes(std::span{morph_factors_}), record_copies_);
    frame.morph_factor_revision = morph_factor_revision_;
}
#endif

bool VulkanRenderer::set_surface_data(SurfaceData data) noexcept {
    if (!data.valid() || data.header.size() + data.tail.size() > surface_data_.size()) return false;
    if (!data.header.empty() && data.tail.empty() && surface_header_size_ &&
        data.header.size() != surface_header_size_) return false;
    unsigned changed = 0;
    for (unsigned i = 0; i < morph_weights_.size(); ++i)
        if (morph_weights_[i] != data.morph_weights[i]) changed |= 1U << i;
    morph_weights_ = data.morph_weights;
    if (changed & active_morph_channels_) invalidate_morph_geometry();
    if (data.header.empty()) {
        (void)set_snow_tile({});
        if (!surface_header_size_) return true;
        std::ranges::fill(surface_data_, std::byte{});
        surface_header_size_ = 0;
        ++surface_tail_revision_;
    } else {
        surface_header_size_ = data.header.size();
        std::memcpy(surface_data_.data(), data.header.data(), data.header.size());
        if (!data.tail.empty()) {
            const auto tail = std::span{surface_data_}.subspan(surface_header_size_);
            std::memcpy(tail.data(), data.tail.data(), data.tail.size());
            std::ranges::fill(tail.subspan(data.tail.size()), std::byte{});
            ++surface_tail_revision_;
        }
    }
    ++surface_revision_;
    return true;
}

bool VulkanRenderer::has_material_program(std::uint16_t program) const noexcept {
    return program==0 || std::ranges::binary_search(material_programs_,program);
}

bool VulkanRenderer::set_runtime_light_gain(SceneNodeId id, float gain) noexcept {
    if (!id || !(gain >= 0.F && gain <= 1.F)) return false;
    auto it = std::ranges::lower_bound(local_light_bindings_, id.index, {},
        [](const LocalLightBinding& b) { return b.id.index; });
    if (it == local_light_bindings_.end() || it->id != id) return false;
    bool changed = false;
    for (; it != local_light_bindings_.end() && it->id == id; ++it) {
        auto& light = local_light_storage_[it->slot];
        const float energy = it->intensity * gain;
        if (light.color_intensity.w == energy) continue;
        gi_local_dirty_ |= light.contributes_to_voxel_gi();
        light.color_intensity.w = energy;
        gi_local_dirty_ |= light.contributes_to_voxel_gi();
        changed = true;
    }
    if (changed && ++local_light_revision_ == 0U) ++local_light_revision_;
    return true;
}

void VulkanRenderer::reset_runtime_light_gains() noexcept {
    bool changed = false;
    for (const auto& binding : local_light_bindings_) {
        auto& light = local_light_storage_[binding.slot];
        const float energy = binding.intensity * binding.initial_gain;
        if (light.color_intensity.w == energy) continue;
        gi_local_dirty_ |= light.contributes_to_voxel_gi();
        light.color_intensity.w = energy;
        gi_local_dirty_ |= light.contributes_to_voxel_gi();
        changed = true;
    }
    if (changed && ++local_light_revision_ == 0U) ++local_light_revision_;
}

bool VulkanRenderer::set_runtime_emitters(std::span<const RuntimeEmitter> lights, float scale) noexcept {
    return set_runtime_light_batch(lights, {}, scale);
}

bool VulkanRenderer::set_runtime_lights(std::span<const RuntimePointLight> lights, float scale) noexcept {
    return set_runtime_light_batch({}, lights, scale);
}

bool VulkanRenderer::set_runtime_light_batch(
    std::span<const RuntimeEmitter> emitters, std::span<const RuntimePointLight> points, float scale) noexcept {
    const auto base = authored_light_count_;
    if (!(scale >= 0.F && scale <= 1.F) || points.size() > maximum_local_lights - base) return false;
    const auto available = maximum_local_lights - base - points.size();
    if (emitters.size() > available) return false;

    // The preallocated upload scratch has no outstanding readers. Stage the
    // variable-size prefix before changing any cache or the active list.
    const auto capacity = std::min(available, local_lights_upload_.size());
    std::size_t written = 0;
    std::uint32_t prefix_cubes = 0;
    bool spots = false, density = false;
    for (const auto& source : emitters) {
        const auto& emitter = source.emitter;
        GpuPunctualLight packed{};
        if (!emitter.valid() || emitter.count() > capacity - written ||
            !make_gpu_punctual_light(source.light, source.type, source.world, packed)) return false;
        spots |= source.type == PunctualLightType::spot;
        density |= emitter.density > 0.F;
        packed.color_intensity.w *= scale * emitter.initial_gain;
        for (unsigned i = 0; i < emitter.count(); ++i) {
            auto sample = emitter.sample(packed, source.world, emitter.offset(i), source.light.scattering_percent);
            for (int k = 0; k < 3; ++k)
                if (!std::isfinite(sample.position_range[k])) return false;
            if (sample.spot_scale_offset.w > 0.F) {
                if (++prefix_cubes > max_point_shadow_cubes - authored_cube_count_) return false;
                sample.spot_scale_offset.w = static_cast<float>(authored_cube_count_ + prefix_cubes);
            }
            local_lights_upload_[written++] = sample;
        }
    }
    std::uint32_t shadows = 0, volumes = 0;
    for (const auto& p : points) {
        for (int k = 0; k < 3; ++k) {
            if (!std::isfinite(p.position[k]) || !(p.color[k] >= 0.F && p.color[k] <= 1.F)) return false;
        }
        if (!(p.range > p.source_radius * 2.F && p.range <= 1000.F) ||
            !(p.intensity_candela >= 0.F && p.intensity_candela <= 1.e6F) ||
            !(p.scattering >= 0.F && p.scattering <= 1.F)) return false;
        if (p.casts_shadow()) {
            if (!(p.source_radius >= .02F) || ++shadows > max_point_shadow_cubes - authored_cube_count_ - prefix_cubes) return false;
        } else if (p.scattering > 0.F) ++volumes;
    }
    if (scale == 0.F) {
        written = 0;
        points = {};
        prefix_cubes = shadows = volumes = 0;
        spots = density = false;
    }
    const auto staged = std::span<const GpuPunctualLight>{local_lights_upload_}.first(written);
    const auto point_base = base + staged.size();
    const auto total = point_base + points.size();
    if (total > local_light_storage_.size() ||
        (legacy_spot_mask_ && point_base > SpotVisibility::window_size)) return false;

    // Neither the scratch list nor the destination can grow or allocate
    // in this noexcept path. Reset reactivated slots before comparing them.
    const auto old_count = local_light_count();
    bool changed = compact_point_count_ != points.size() || total != old_count;
    for (auto i = total; i < old_count && !gi_local_dirty_; ++i)
        gi_local_dirty_ = local_light_storage_[i].contributes_to_voxel_gi();
    const auto lights = std::span{local_light_storage_}.first(total);
    if (total > old_count) std::ranges::fill(lights.subspan(old_count), GpuPunctualLight{});
    const auto assign_cube = [&](std::uint32_t atlas, std::size_t slot, glm::vec4 bounds, float near_plane) noexcept {
        const auto owners = std::span{point_cube_slots_};
        assert(atlas < owners.size() && slot < lights.size());
        const auto& old = lights[slot];
        if (atlas >= authored_cube_count_ + runtime_shadow_count_ || owners[atlas] != slot ||
            old.position_range != bounds || old.spot_scale_offset.x != near_plane)
            std::span{point_shadow_valid_}[atlas] = false;
        owners[atlas] = static_cast<std::uint32_t>(slot);
    };
    for (std::size_t i = 0; i < staged.size(); ++i) {
        const auto& next = staged[i];
        auto& previous = lights[base + i];
        if (next.spot_scale_offset.w > 0.F)
            assign_cube(static_cast<unsigned>(next.spot_scale_offset.w) - 1U, base + i,
                        next.position_range, next.spot_scale_offset.x);
        if (previous.position_range == next.position_range && previous.color_intensity == next.color_intensity &&
            previous.direction_type == next.direction_type && previous.spot_scale_offset == next.spot_scale_offset)
            continue;
        gi_local_dirty_ |= previous.contributes_to_voxel_gi() || next.contributes_to_voxel_gi();
        previous = next;
        changed = true;
    }

    // Stable partition into [shadowed | volume | surface-only] directly
    // in the compact suffix. Both lists share the point shadow atlas.
    std::uint32_t cube = 0, volume = shadows, plain = shadows + volumes;
    for (const auto& p : points) {
        const bool shadow = p.casts_shadow();
        const auto i = shadow ? cube++ : p.scattering > 0.F ? volume++ : plain++;
        assert(i < points.size());
        auto& dst = lights[point_base + i];
        const glm::vec4 bounds(p.position, p.range);
        const glm::vec4 energy(p.color, p.intensity_candela * scale);
        const auto atlas = authored_cube_count_ + prefix_cubes + i;
        const glm::vec4 params(p.source_radius, p.scattering, 0.F, shadow ? static_cast<float>(atlas + 1) : -1.F);
        if (shadow) assign_cube(atlas, point_base + i, bounds, p.source_radius);
        const auto tag = GpuPunctualLight::type_tag(false,p.voxel_gi);
        const bool emitter_changed = dst.position_range != bounds || dst.color_intensity != energy ||
                                     dst.direction_type.w != tag;
        if (emitter_changed || dst.spot_scale_offset != params) {
            if (emitter_changed)
                gi_local_dirty_ |= dst.contributes_to_voxel_gi() || (p.voxel_gi && energy.w > 0.F);
            dst = GpuPunctualLight{bounds, {0,0,0,tag}, energy, params};
            changed = true;
        }
    }
    runtime_spots_ = spots;
    runtime_density_ = density;
    compact_volume_count_ = shadows + volumes;
    compact_scattering_count_ = volumes;
    compact_point_count_ = static_cast<std::uint32_t>(points.size());
    runtime_light_count_ = static_cast<std::uint32_t>(total - base);
    runtime_shadow_count_ = prefix_cubes + shadows;
    runtime_emission_ = scale;
    if (changed && ++local_light_revision_ == 0U) ++local_light_revision_;
    return true;
}

bool VulkanRenderer::set_hair_render_settings(HairRenderSettings settings) noexcept {
    if (to_token(settings.mode).empty() || !std::isfinite(settings.fiber_fraction) ||
        settings.fiber_fraction < 0.F || settings.fiber_fraction > 1.F ||
        (settings.mode != HairMode::mesh && !enable_tressfx_) ||
        (settings.mode == HairMode::full && !enable_tressfx_detail_)) return false;
    if (settings == hair_render_settings_) return true;
    // The regular activation transition refreshes both skinned poses on
    // the first frame without motion. A density edit retains all history.
    if ((settings.mode == HairMode::mesh) != (hair_render_settings_.mode == HairMode::mesh))
        shadow_dirty_ = true;
    hair_render_settings_ = settings;
    invalidate_temporal_history();
    return true;
}

bool VulkanRenderer::set_lod_fade(LodFadePattern pattern, float seconds) noexcept {
    if ((pattern != LodFadePattern::off && pattern != LodFadePattern::bayer4 &&
         pattern != LodFadePattern::bayer8) || !std::isfinite(seconds) ||
        seconds < 0.05F || seconds > 2.0F) return false;
    if (pattern == lod_fade_pattern_ && seconds == lod_fade_seconds_) return true;
    lod_fade_pattern_ = pattern;
    lod_fade_seconds_ = seconds;
#if NANE_EDITOR_ENABLED
    reset_lod_fades_ = true;
    reset_lod_history_ = true;
    packet_document_revision_ = 0;
#endif
    invalidate_temporal_history();
    exposure_reset_pending_ = true;
    return true;
}
#if NANE_EDITOR_ENABLED
bool VulkanRenderer::set_runtime_transform(SceneNodeId id, TransformRows transform) noexcept {
    if (!runtime_transforms_.contains(id)) {
        const auto it = std::ranges::lower_bound(local_light_bindings_, id.index, {},
            [](const LocalLightBinding& b) { return b.id.index; });
        if (it == local_light_bindings_.end() || it->id != id) return false;
        const glm::vec3 forward{-transform.x.z, -transform.y.z, -transform.z.z};
        const auto position = [&](glm::vec2 offset) {
            const glm::vec4 local(offset, 0.F, 1.F);
            return glm::vec3(glm::dot(transform.x, local), glm::dot(transform.y, local), glm::dot(transform.z, local));
        };
        // Validate the whole emitter before moving any sample.
        auto last = it;
        for (; last != local_light_bindings_.end() && last->id == id; ++last) {
            auto check = local_light_storage_[last->slot];
            if (!set_punctual_light_pose(check, position(last->offset), forward)) return false;
        }
        bool changed = false;
        for (auto sample = it; sample != last; ++sample) {
            auto& light = local_light_storage_[sample->slot];
            const auto old = light;
            (void)set_punctual_light_pose(light, position(sample->offset), forward);
            if (light.position_range != old.position_range || light.direction_type != old.direction_type) {
                gi_local_dirty_ |= light.contributes_to_voxel_gi();
                if (light.spot_scale_offset.w > 0.F)
                    point_shadow_valid_[static_cast<unsigned>(light.spot_scale_offset.w) - 1U] = false;
                changed = true;
            }
        }
        if (changed && ++local_light_revision_ == 0U) ++local_light_revision_;
        return true;
    }
    const auto revision = runtime_transforms_.revision();
    const bool result = runtime_transforms_.set(id, transform);
    const bool first_binding = result && runtime_transforms_.mark_runtime_driven(id);
    const bool moved = revision != runtime_transforms_.revision();
    if (gi_provisioned_ && (first_binding || moved))
        voxel_scene_.set_transform(id, transform, voxel_dirty_, true);
    if (moved) {
        if (!sky_occluders_by_node_.empty()) refit_sky_occluder(id);
        // A snapshot registers every instance, including buildings. Promote
        // a whole instanced draw on its first actual motion until the next
        // snapshot. Invalidate the old depth, including the vacated footprint.
        if (id.index < node_record_heads_.size()) {
            for (auto i = node_record_heads_[id.index]; i < visibility_sources_.size() &&
                 i < node_record_next_.size(); i = node_record_next_[i]) {
                hlod_.detach(i);
                shadow_source_pages_.mark_moving(i);
                const auto group = visibility_sources_[i].group_lod & VisibilitySource::group_mask;
                if (group < 2U || group - 2U >= editor_model_draws_.size()) continue;
                auto& draw = editor_model_draws_[group - 2U];
                if (draw.static_caster) {
                    draw.static_caster = false;
                    draw.outside_camera_frustum = false;
                    // A promoted caster leaves only its own lane. A new host
                    // head still issues the packet when the first member moves.
                    // Each frame picks up the change after its own fence.
                    if (!sun_batches_.empty()) {
                        auto& packet = draw_sun_batches_[group - 2U];
                        if (packet != UINT32_MAX) {
                            auto& batch = sun_batches_[packet];
                            // Preserve equal-depth order inside the packet. The reserved
                            // range stays in place, only its live prefix shrinks.
                            const auto begin = sun_sources_.begin() + batch.first;
                            const auto end = begin + batch.count;
                            const auto live = std::remove_if(begin, end, [group](const glm::uvec4& entry) {
                                return entry.w == group - 2U;
                            });
                            assert(end - live == 1);
                            batch.count = static_cast<unsigned>(live - begin);
                            batch.head = batch.count ? begin->w : UINT32_MAX;
                            packet = UINT32_MAX;
                            ++sun_membership_revision_;
                        }
                    }
                    // A moving member can enter a previously rejected packet
                    // without a camera change or a new frustum test.
                    if (!static_draw_plan_.empty()) {
                        const auto packet = draw_batches_[group - 2U];
                        if (packet != UINT32_MAX) {
                            auto& batch = static_draw_plan_[packet];
                            assert(batch.rigid_count);
                            --batch.rigid_count;
                            editor_model_draws_[batch.head].outside_camera_frustum = false;
                        }
                    }
                    // The old transform may still contribute to a cached rigid pyramid.
                    if (hiz_rigid_only_) hiz_valid_ = false;
                    point_partition_valid_ = false;
                    ++caster_revision_;
                    moving_shadow_casters_ = true;
                    point_shadow_valid_.fill(false);
                    static_shadow_valid_ = static_shadow_clean_live_mask_ = 0;
                }
            }
        }
        shadow_dirty_ = true;
    }
    return result;
}
void VulkanRenderer::set_visibility_settings(VisibilitySettings settings) noexcept {
    settings.lod_pixel_error = std::isfinite(settings.lod_pixel_error)
                                   ? std::clamp(settings.lod_pixel_error, min_lod_error_pixels, max_lod_error_pixels)
                                   : 1.0F;
    if (!std::isfinite(settings.hlod_pixels) || settings.hlod_pixels < 0.F) settings.hlod_pixels = 0.F;
    if (settings.hlod != visibility_settings_.hlod || settings.hlod_pixels != visibility_settings_.hlod_pixels)
        invalidate_temporal_history();
    settings.cluster_error_pixels = valid_lod_error_pixels(settings.cluster_error_pixels)
        ? settings.cluster_error_pixels : 1.0F;
    if (!valid_impostor_diameter_pixels(settings.impostor_diameter_pixels))
        settings.impostor_diameter_pixels = default_impostor_diameter_pixels;
    if (!valid_foliage_alpha_distance(settings.foliage_alpha.distance_m))
        settings.foliage_alpha.distance_m = FoliageAlphaSettings{}.distance_m;
    if (!valid_snow_mesh_distance(settings.snow_mesh_distance_m))
        settings.snow_mesh_distance_m = default_snow_mesh_distance_m;
    settings.impostor_type = effective_impostor_type(settings.impostor_type, settings.spherical_impostors);
    settings.spherical_impostors = settings.impostor_type == ImpostorType::spherical;
    if (settings.impostor_type != visibility_settings_.impostor_type) {
        // Re-select cached draw ranges on the next scene snapshot. Keep live transforms.
        editor_scene_revision_ = 0;
        reset_lod_fades_ = true;
    }
    if (settings.impostor_type != visibility_settings_.impostor_type ||
        settings.impostor_quality != visibility_settings_.impostor_quality ||
        settings.impostor_debug != visibility_settings_.impostor_debug) invalidate_temporal_history();
    const auto& previous_alpha = visibility_settings_.foliage_alpha;
    if (settings.foliage_alpha.mode != previous_alpha.mode ||
        (settings.foliage_alpha.mode == FoliageAlphaMode::distance && settings.foliage_alpha.distance_m != previous_alpha.distance_m))
        invalidate_temporal_history();
    static_shadow_valid_ = static_shadow_clean_live_mask_ = 0;
    point_shadow_valid_.fill(false);
    if (settings.lod != visibility_settings_.lod) {
        reset_lod_history_ = true;
        reset_lod_fades_ = true;
    }
    visibility_settings_ = settings;
    hiz_valid_ = false;
    packet_document_revision_ = 0;
    shadow_dirty_ = true;
}
Bounds VulkanRenderer::posed_submesh_bounds(const EditorModelDraw& draw) noexcept {
    const auto& asset = editor_model_assets_[draw.asset_index];
    const auto& part = asset.submeshes[draw.submesh_index];
    Bounds local = asset.bounds;
    if (!draw.uses_skinned_pool && part.geometry_bounds) {
        local = *part.geometry_bounds;
        local.extent += glm::vec3(spom_reach(part.tessellation));
    }
    if (draw.uses_skinned_pool) {
        const auto index = find_skinned_slot_index(draw.node_id);
        if (index) {
            auto& slot = skinned_node_slots_[*index];
            glm::vec3 low(std::numeric_limits<float>::max()), high(std::numeric_limits<float>::lowest());
            // Each skinned point is a convex combination of its joint-transformed
            // positions. Their union bounds every rendered LOD, including widened ribbons.
            for (const auto& influence : part.joint_bounds) {
                const auto j = std::min(influence.joint, slot.bone_count - 1U);
                const auto& m = skinned_bone_matrices_[slot.bone_offset + j];
                const auto b = transform_bounds(influence.bounds, glm::row(m, 0), glm::row(m, 1), glm::row(m, 2));
                low = glm::min(low, b.center - b.extent);
                high = glm::max(high, b.center + b.extent);
            }
            if (!part.joint_bounds.empty())
                local = {(low + high) * .5F, (high - low) * .5F + glm::vec3(.0001F + spom_reach(part.tessellation))};
            if (slot.posed_bounds) {
                low = glm::min(slot.posed_bounds->center - slot.posed_bounds->extent, local.center - local.extent);
                high = glm::max(slot.posed_bounds->center + slot.posed_bounds->extent, local.center + local.extent);
                slot.posed_bounds = Bounds{(low + high) * .5F, (high - low) * .5F};
            } else {
                slot.posed_bounds = local;
            }
        }
    }
    return local;
}

namespace {
constexpr float sky_occluder_radius = 32.0F;
float squared_box_distance(glm::vec3 point, glm::vec3 low, glm::vec3 high) noexcept {
    const auto delta = glm::max(glm::max(low - point, point - high), glm::vec3(0));
    return glm::dot(delta, delta);
}
}

TransformRows VulkanRenderer::occluder_transform(const ModelOccluder& source) const noexcept {
    const auto id = scene_metadata_[source.instance].id;
    if (runtime_transforms_.contains(id)) return runtime_transforms_.current(id);
    const auto& instance = editor_scene_instances_[source.instance];
    return {instance.model_row_0, instance.model_row_1, instance.model_row_2};
}

VulkanRenderer::SkyOccluderRegion VulkanRenderer::sky_occluder_region(const ModelOccluder& source) const noexcept {
    const auto t = occluder_transform(source);
    const auto bounds = transform_bounds(editor_model_assets_[source.asset].bounds, t.x, t.y, t.z);
    return {bounds.center - bounds.extent, bounds.center + bounds.extent};
}

void VulkanRenderer::clear_sky_occluders() noexcept {
    if (lighting_uniforms_.sky_occluder_info.x != 0.F) {
        for (auto& frame : frames_) frame.lighting_needs_static_reset = true;
    }
    lighting_uniforms_.sky_occluder_info = glm::vec4(0.0F);
    sky_occluder_leaves_.clear();
    sky_occluder_tree_.clear();
    sky_occluders_by_node_.clear();
    sky_occluders_dirty_ = true;
}

void VulkanRenderer::merge_sky_occluder_children(std::size_t parent) noexcept {
    const auto& a = sky_occluder_tree_[2 * parent];
    const auto& b = sky_occluder_tree_[2 * parent + 1];
    sky_occluder_tree_[parent] = {glm::min(a.low, b.low), glm::max(a.high, b.high)};
}

void VulkanRenderer::build_sky_occluders() {
    // One leaf per bounded scene instance, regardless of how many boxes its asset shares.
    for (std::uint32_t i = 0; i < model_occluders_.size(); ++i) {
        if (!editor_model_assets_[model_occluders_[i].asset].is_skinned())
            sky_occluder_leaves_.push_back({i, 0});
    }
    const auto count = sky_occluder_leaves_.size();
    if (count == 0) return;
    sky_occluder_tree_.resize(2 * count);
    sky_occluders_by_node_.reserve(count);
    glm::dvec3 low(std::numeric_limits<double>::max()), high(-std::numeric_limits<double>::max());
    for (const auto& leaf : sky_occluder_leaves_) {
        const auto bounds = sky_occluder_region(model_occluders_[leaf.source]);
        low = glm::min(low, glm::dvec3(bounds.low));
        high = glm::max(high, glm::dvec3(bounds.high));
    }
    const auto scale = 1023.0 / glm::max(high - low, glm::dvec3(0.001));
    for (auto& leaf : sky_occluder_leaves_) {
        const auto bounds = sky_occluder_region(model_occluders_[leaf.source]);
        const auto center = (glm::dvec3(bounds.low) + glm::dvec3(bounds.high)) * 0.5;
        auto normalized = (center - low) * scale;
        for (int k = 0; k < 3; ++k) if (!std::isfinite(normalized[k])) normalized[k] = 0.0;
        const glm::uvec3 cell(glm::clamp(normalized, 0.0, 1023.0));
        leaf.key = static_cast<std::uint32_t>(glm::bitfieldInterleave(cell.x, cell.y, cell.z));
    }
    std::ranges::sort(sky_occluder_leaves_, [](const auto& a, const auto& b) {
        return a.key != b.key ? a.key < b.key : a.source < b.source;
    });
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto& source = model_occluders_[sky_occluder_leaves_[i].source];
        sky_occluder_tree_[count + i] = sky_occluder_region(source);
        const auto id = scene_metadata_[source.instance].id;
        if (id) sky_occluders_by_node_.emplace_back(id.index, i);
    }
    for (auto parent = count - 1; parent > 0; --parent) merge_sky_occluder_children(parent);
    std::ranges::sort(sky_occluders_by_node_);
}

void VulkanRenderer::refit_sky_occluder(SceneNodeId id) noexcept {
    auto binding = std::ranges::lower_bound(sky_occluders_by_node_, std::pair{id.index, 0U});
    for (; binding != sky_occluders_by_node_.end() && binding->first == id.index; ++binding) {
        const auto& source = model_occluders_[sky_occluder_leaves_[binding->second].source];
        if (scene_metadata_[source.instance].id != id) continue;
        const auto index = sky_occluder_leaves_.size() + binding->second;
        auto& bounds = sky_occluder_tree_[index];
        const auto next = sky_occluder_region(source);
        // Movement can rotate a blocker without changing the bounds of its mesh.
        sky_occluders_dirty_ |= squared_box_distance(sky_occluder_eye_, bounds.low, bounds.high) <=
            sky_occluder_radius * sky_occluder_radius ||
            squared_box_distance(sky_occluder_eye_, next.low, next.high) <= sky_occluder_radius * sky_occluder_radius;
        bounds = next;
        for (auto parent = index / 2; parent > 0; parent /= 2) merge_sky_occluder_children(parent);
    }
}

void VulkanRenderer::update_sky_occluders(glm::vec3 camera) noexcept {
    const auto travel = camera - sky_occluder_eye_;
    if (!sky_occluders_dirty_ && (sky_occluder_leaves_.empty() || glm::dot(travel, travel) < 0.25F)) return;
    sky_occluder_eye_ = camera;
    sky_occluders_dirty_ = false;
    auto& output = lighting_uniforms_.sky_occluder_rows;
    std::array<float, max_sky_occluders> scores{};
    std::array<TransformRows, max_sky_occluders> selected_rows{};
    std::array<SkyOccluderFace, max_sky_occluders> selected_faces{};
    std::size_t count = 0;
    const auto visit = [&](auto&& self, std::size_t index) -> void {
        const auto& bounds = sky_occluder_tree_[index];
        if (squared_box_distance(camera, bounds.low, bounds.high) > sky_occluder_radius * sky_occluder_radius) return;
        if (index < sky_occluder_leaves_.size()) {
            self(self, index * 2);
            self(self, index * 2 + 1);
            return;
        }
        const auto& source = model_occluders_[sky_occluder_leaves_[index - sky_occluder_leaves_.size()].source];
        const auto t = occluder_transform(source);
        const auto linear = glm::transpose(glm::mat3(glm::vec3(t.x), glm::vec3(t.y), glm::vec3(t.z)));
        for (const auto& box : editor_model_assets_[source.asset].occlusion_boxes) {
            const auto& h = box.half_extents;
            const auto& p = box.center;
            const auto center = linear * glm::vec3(p[0], p[1], p[2]) + glm::vec3(t.x.w, t.y.w, t.z.w);
            const std::array edge{linear[0] * h[0], linear[1] * h[1], linear[2] * h[2]};
            const auto extent = glm::abs(edge[0]) + glm::abs(edge[1]) + glm::abs(edge[2]);
            const float distance2 = squared_box_distance(camera, center - extent, center + extent);
            if (distance2 > sky_occluder_radius * sky_occluder_radius) continue;
            const std::array face{glm::cross(edge[1], edge[2]), glm::cross(edge[2], edge[0]), glm::cross(edge[0], edge[1])};
            const float volume = glm::dot(edge[0], face[0]);
            if (!std::isfinite(volume) || std::abs(volume) < 1e-9F) continue;
            const std::array area2{glm::dot(face[0], face[0]), glm::dot(face[1], face[1]), glm::dot(face[2], face[2])};
            const auto thin = static_cast<unsigned>(std::max_element(area2.begin(), area2.end()) - area2.begin());
            const auto u = (thin + 1) % 3, v = (thin + 2) % 3;
            const float d2 = std::max(distance2, 0.25F);
            const float score = area2[thin] / ((glm::dot(edge[u], edge[u]) + d2) * (glm::dot(edge[v], edge[v]) + d2));
            if (!(score > 0.0F) || (count == scores.size() && score <= scores.back())) continue;
            const auto slot = static_cast<std::size_t>(std::upper_bound(scores.begin(), scores.begin() + count,
                score, std::greater<float>{}) - scores.begin());
            const auto last = std::min(count, scores.size() - 1);
            for (auto j = last; j > slot; --j) {
                scores[j] = scores[j - 1];
                selected_rows[j] = selected_rows[j - 1];
                selected_faces[j] = selected_faces[j - 1];
            }
            // Cofactors invert the full affine basis, including reflections and shear.
            // The face with maximum area has the smallest perpendicular separation.
            const auto row = [&](unsigned axis) {
                const auto n = face[axis] / volume;
                return glm::vec4(n, -glm::dot(n, center));
            };
            scores[slot] = score;
            selected_rows[slot] = {row(u), row(v), row(thin)};
            selected_faces[slot] = {source.instance, thin, p[thin], {p[u], p[v]}, {h[u], h[v]}};
            count = std::min(count + 1, scores.size());
        }
    };
    if (!sky_occluder_tree_.empty()) visit(visit, 1);
    const auto groups = group_sky_occluders(std::span(selected_faces).first(count));
    for (std::size_t i = 0; i < count; ++i) output[i] = selected_rows[groups.order[i]];
    lighting_uniforms_.sky_occluder_info = {static_cast<float>(count), static_cast<float>(groups.ends), 0, 0};
    // Static lighting otherwise skips the UBO write after its first two frames.
    for (auto& frame : frames_) frame.lighting_needs_static_reset = true;
}

ViewFrustum VulkanRenderer::camera_visibility_frustum(const glm::mat4& padded_vp, glm::vec3 eye) const {
    ViewFrustum frustum(padded_vp);
    if (!visibility_settings_.frustum || !visibility_settings_.occlusion) return frustum;
    for (const auto& source : model_occluders_) {
        const auto transform = occluder_transform(source);
        const auto world = [&](glm::vec3 p, float w) {
            const glm::vec4 h(p,w);
            return glm::vec3(glm::dot(transform.x,h), glm::dot(transform.y,h), glm::dot(transform.z,h));
        };
        for (const auto& box : editor_model_assets_[source.asset].occlusion_boxes) {
            const glm::vec3 center(box.center[0], box.center[1], box.center[2]);
            const auto& half = box.half_extents;
            const auto axis = std::min_element(half.begin(), half.end()) - half.begin();
            const int a = static_cast<int>((axis + 1) % 3), b = static_cast<int>((axis + 2) % 3);
            glm::vec3 u(0), v(0);
            u[a] = half[a]; v[b] = half[b];
            frustum.clip_to_opaque_quad(world(center - u - v, 1), world(2.F * u, 0),
                                        world(2.F * v, 0), padded_vp, eye);
        }
    }
    return frustum;
}

bool VulkanRenderer::weather_eligible(const EditorModelDraw& draw, const EditorModelSubmesh& mesh) noexcept {
    return !draw.uses_skinned_pool && !draw.tessellation.enabled() && !mesh.emissive &&
           mesh.impostor_sphere.w == 0.F && mesh.material.model == MaterialModel::standard &&
           (draw.coverage & (material_coverage_transparent_mask | material_grass_wind_bit)) == 0;
}

void VulkanRenderer::prepare_spom_lods(const glm::mat4& vp, VkExtent2D extent,
                                        const ViewFrustum& frustum) noexcept {
    camera_has_spom_ = false;
    if (spom_draw_indices_.empty()) return;
    // New snapshots and the first runtime motion of a rigid group change
    // the partition. Ordinary poses only touch its small moving prefix.
    const bool regroup = spom_caster_revision_ != caster_revision_;
    if (regroup) {
        const auto first_rigid = std::partition(spom_draw_indices_.begin(), spom_draw_indices_.end(),
            [this](auto i) { return !editor_model_draws_[i].static_caster; });
        moving_spom_count_ = static_cast<std::size_t>(first_rigid - spom_draw_indices_.begin());
        spom_caster_revision_ = caster_revision_;
    }
    const bool refresh = regroup || packet_document_revision_ != editor_scene_revision_ ||
        packet_view_projection_ != vp || packet_extent_.width != extent.width || packet_extent_.height != extent.height ||
        (!gpu_visibility_active_ && packet_runtime_revision_ != runtime_transforms_.revision());
    if (refresh) rigid_camera_spom_ = false;
    const auto count = refresh ? spom_draw_indices_.size() : moving_spom_count_;
    const bool varying = enable_spom_lod_ && visibility_settings_.lod;
    const auto project = [&](const Bounds& bounds, float offset) {
        const auto p = lod_projection(bounds, vp, {extent.width, extent.height});
        return p.nearest_depth > 0.F ? offset * p.pixels / p.nearest_depth : 1.F;
    };
    for (const auto index : std::span{spom_draw_indices_}.first(count)) {
        auto& draw = editor_model_draws_[index];
        if (!varying) {
            draw.spom_camera_weight = 1.F;
            draw.spom_world_reach = 0.F;
        } else if (draw.static_caster && gpu_visibility_active_ && draw.spom_world_reach > 0.F &&
                   (draw.outside_camera_frustum || draw.instance_count == 1U)) {
            // Rigid bounds and scale survive camera motion. The GPU packet
            // has already rejected whole groups against the padded frustum.
            const auto& b = world_bounds_[draw.first_instance];
            draw.spom_camera_weight = draw.outside_camera_frustum || !frustum.intersects(b)
                ? 0.F : spom_weight(project(b, draw.spom_world_reach));
        } else {
            const float reach = spom_reach(draw.tessellation);
            float world = 0.F, projected = 0.F;
            // One indexed pass shares its pipeline and push constants across
            // instances. Off-screen casters still matter to the light.
            for (auto i = draw.first_instance; i < draw.first_instance + draw.instance_count; ++i) {
                const auto& inst = gpu_visibility_active_ ? scene_packet_[i].current : editor_scene_instances_[i];
                const auto& x = inst.model_row_0;
                const auto& y = inst.model_row_1;
                const auto& z = inst.model_row_2;
                const float offset = reach * lod_transform_scale(x, y, z) * scene_metadata_[i].lod.effective_detail();
                world = std::max(world, offset);
                Bounds bounds = world_bounds_[i];
                if (gpu_visibility_active_ && !draw.static_caster) {
                    const auto& source = visibility_sources_[i];
                    bounds = transform_bounds({source.center, glm::vec3(source.extent)}, x, y, z);
                }
                if (frustum.intersects(bounds)) projected = std::max(projected, project(bounds, offset));
            }
            draw.spom_camera_weight = spom_weight(projected);
            draw.spom_world_reach = world;
        }
        if (draw.camera_spom() && !(draw.coverage & material_coverage_transparent_mask)) {
            if (draw.static_caster) rigid_camera_spom_ = true;
            else camera_has_spom_ = true;
        }
    }
    camera_has_spom_ |= rigid_camera_spom_;
}

void VulkanRenderer::prepare_scene_packet(const glm::mat4 &vp, glm::vec3 camera, VkExtent2D extent) {
    WeatherVisibility weather{};
    if (fog_active()) {
        const auto& f = displayed_weather_.fog;
        weather.fog = {f.density, f.base_height, f.height_falloff, f.start_distance};
        weather.limits = {f.maximum_distance, 1.F - f.maximum_opacity, 0.F, 0.F};
        if (rain_active() || (lighting_settings_.dynamic && f.sun_scattering > 0.F))
            weather.limits.w = -1.F;
    }
    if (snow_active() && weather.limits.w >= 0.F) {
        weather.limits.z = snowMinimumExtinction(displayed_weather_.snowfall, displayed_weather_.blizzard);
        weather.limits.w = lighting_uniforms_.rain_velocity.w;
    }
    const bool weather_changed = packet_weather_ != weather;
    packet_weather_ = weather;
    const auto forward = glm::normalize(glm::vec3(glm::row(vp, 3)));
    // Large discontinuities and long pauses snap instead of fading stale LODs.
    // Normal continuous motion advances in seconds, independent of frame rate.
    const bool track_fades = lod_fade_pattern_ != LodFadePattern::off || local_lod_fades_;
    if (track_fades &&
        (!lod_camera_valid_ || glm::length(camera - lod_camera_position_) > 25.0F ||
         glm::dot(forward, lod_camera_forward_) < 0.70710678F || fsr_frame_time_ms_ > 250.0F)) {
        reset_lod_fades_ = true;
        reset_lod_history_ = true;
    }
    lod_camera_position_ = camera;
    lod_camera_forward_ = forward;
    lod_camera_valid_ = track_fades;
    const bool gpu = visibility_pipeline_.get() != VK_NULL_HANDLE && !scene_metadata_.empty() &&
                     visibility_settings_.backend != VisibilitySettings::Backend::cpu &&
                     (visibility_settings_.backend == VisibilitySettings::Backend::gpu ||
                      cluster_lod_enabled_ || scene_metadata_.size() >= 1024);
    if (gpu) {
        if (!gpu_visibility_active_) {
            gpu_packet_revision_ = 0;
            reset_lod_history_ = true;
        }
        gpu_visibility_active_ = true;
        prepare_gpu_scene_packet(vp, camera, extent, weather_changed);
        return;
    }
    if (gpu_visibility_active_) {
        gpu_visibility_active_ = false;
        reset_lod_fades_ = true;
        packet_document_revision_ = 0;
        for (auto &frame : frames_) {
            frame.scene_revision = 0;
        }
    }
    const bool data_changed = packet_runtime_revision_ != runtime_transforms_.revision() ||
                              packet_document_revision_ != editor_scene_revision_;
    const bool pose_changed = packet_skin_palette_revision_ != skin_palette_revision_;
    const bool skin_draws_changed = packet_skinned_draw_revision_ != skinned_draw_revision_;
    const bool blend_impostors = lod_fade_pattern_ != LodFadePattern::off && visibility_settings_.lod;
    const bool reset_fade = reset_lod_fades_ || packet_document_revision_ != editor_scene_revision_;
    // Without camera-dependent membership/LOD, only clip.w can change the
    // coarse keys. Exact equality also permits lateral motion and AA jitter
    // to reuse the packet when that row remains bit-for-bit unchanged.
    const bool depth_order_unchanged = !visibility_settings_.coarse_front_to_back ||
        glm::row(vp, 3) == glm::row(packet_view_projection_, 3);
    if (weather == WeatherVisibility{} && !weather_changed && !data_changed && !skin_draws_changed &&
        !pose_changed && !lod_fades_active_ && !reset_fade && depth_order_unchanged && !visibility_settings_.frustum &&
        (!visibility_settings_.occlusion ||
         scene_metadata_.size() < visibility_settings_.occlusion_threshold) &&
        (!visibility_settings_.lod || (editor_model_draws_.empty() && !editor_terrain_visible_))) {
        return;
    }
    if (!weather_changed && !data_changed && !skin_draws_changed && !pose_changed && !lod_fades_active_ && !reset_fade && extent.width == packet_extent_.width &&
        extent.height == packet_extent_.height && vp == packet_view_projection_) {
        return;
    }
    assert(scene_metadata_.size() == editor_scene_instances_.size());
    const auto count = static_cast<std::uint32_t>(scene_metadata_.size());
    const auto guard = glm::vec2(2.0F) / glm::vec2(extent.width, extent.height);
    auto padded_vp = vp;
    for (int column = 0; column < 4; ++column) {
        padded_vp[column][0] *= 1.0F - guard.x;
        padded_vp[column][1] *= 1.0F - guard.y;
    }
    const auto frustum = camera_visibility_frustum(padded_vp, camera);
    const auto terrain_projection =
        lod_projection(terrain_bounds_, vp, {extent.width, extent.height});
    terrain_lod_ = visibility_settings_.lod
                       ? select_lod(terrain_lod_error_, 1, terrain_projection.nearest_depth,
                                    terrain_projection.pixels, terrain_lod_,
                                    visibility_settings_.lod_pixel_error)
                       : 0;
    const bool use_occlusion =
        visibility_settings_.occlusion && count >= visibility_settings_.occlusion_threshold &&
        (count <= 2048 || visibility_settings_.backend == VisibilitySettings::Backend::cpu);
    OcclusionGrid occlusion;
    std::array<std::pair<float, std::uint32_t>, 16> occluders{};
    if (data_changed) {
        for (std::uint32_t i = 0; i < count; ++i) {
            auto &instance = editor_scene_instances_[i];
            const auto &metadata = scene_metadata_[i];
            if (runtime_transforms_.contains(metadata.id)) {
                const auto t = runtime_transforms_.current(metadata.id);
                instance.model_row_0 = t.x;
                instance.model_row_1 = t.y;
                instance.model_row_2 = t.z;
            }
            world_bounds_[i] = transform_bounds(metadata.local_bounds, instance.model_row_0,
                                                instance.model_row_1, instance.model_row_2);
        }
    }
    if (data_changed || skin_draws_changed || pose_changed) {
        const bool full_skin_refresh = data_changed || skin_draws_changed;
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
                const auto& instance = editor_scene_instances_[i];
                world_bounds_[i] = transform_bounds(local, instance.model_row_0, instance.model_row_1, instance.model_row_2);
            }
        }
        for (auto& slot : skinned_node_slots_) {
            slot.bounds_pose_revision = slot.pose_revision;
        }
    }
    prepare_spom_lods(vp, extent, frustum);
    bounds_hierarchy_active_ = false;
    if (visibility_settings_.frustum && visibility_settings_.cpu_hierarchy) {
        if (hierarchy_rebuild_required_ || (data_changed && !world_hierarchy_.valid())) {
            // Topology changes are cold scene preparation. Transform changes
            // retain the balanced topology and only refit its enclosure.
            static_cast<void>(world_hierarchy_.build(world_bounds_));
            hierarchy_rebuild_required_ = false;
        } else if (data_changed || skin_draws_changed || pose_changed) {
            static_cast<void>(world_hierarchy_.refit(world_bounds_));
        }
        bounds_hierarchy_active_ = world_hierarchy_.query(frustum, instance_visibility_);
    }
    if (bounds_hierarchy_active_) {
        // BoundsHierarchy::query already wrote 0/1 visibility for every instance.
        // Only touch world_bounds_ and cold scene_metadata_ for visible instances
        // when occlusion is enabled.
        if (use_occlusion) {
            for (std::uint32_t i = 0; i < count; ++i) {
                if (!instance_visibility_[i]) {
                    continue;
                }
                if (scene_metadata_[i].occluder) {
                    const auto &b = world_bounds_[i];
                    const float distance = glm::length(b.center - camera);
                    const float score = glm::length(b.extent) / std::max(distance, 0.01F);
                    if (score > 0.05F) {
                        auto worst = std::min_element(occluders.begin(), occluders.end());
                        if (score > worst->first) {
                            *worst = {score, i};
                        }
                    }
                }
            }
        }
    } else if (!visibility_settings_.frustum) {
        std::fill_n(instance_visibility_.begin(), count, std::uint8_t{1U});
        if (use_occlusion) {
            for (std::uint32_t i = 0; i < count; ++i) {
                if (scene_metadata_[i].occluder) {
                    const auto &b = world_bounds_[i];
                    const float distance = glm::length(b.center - camera);
                    const float score = glm::length(b.extent) / std::max(distance, 0.01F);
                    if (score > 0.05F) {
                        auto worst = std::min_element(occluders.begin(), occluders.end());
                        if (score > worst->first) {
                            *worst = {score, i};
                        }
                    }
                }
            }
        }
    } else {
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto &b = world_bounds_[i];
            const bool visible = frustum.intersects(b);
            instance_visibility_[i] = visible ? 1U : 0U;
            if (use_occlusion && visible && scene_metadata_[i].occluder) {
                const float distance = glm::length(b.center - camera);
                const float score = glm::length(b.extent) / std::max(distance, 0.01F);
                if (score > 0.05F) {
                    auto worst = std::min_element(occluders.begin(), occluders.end());
                    if (score > worst->first) {
                        *worst = {score, i};
                    }
                }
            }
        }
    }
    if (use_occlusion) {
        occlusion.clear();
        for (const auto [score, index] : occluders) {
            if (score == 0.0F) {
                continue;
            }
            const auto &instance = editor_scene_instances_[index];
            auto corners = bounds_corners(scene_metadata_[index].local_bounds);
            for (auto &point : corners) {
                const glm::vec4 p(point, 1);
                point = {glm::dot(instance.model_row_0, p), glm::dot(instance.model_row_1, p),
                         glm::dot(instance.model_row_2, p)};
            }
            occlusion.add_box(corners, padded_vp, guard);
        }
    }
    const bool test_occlusion = use_occlusion && occlusion.has_coverage();
    visibility_statistics_ = {};
    weather_rejected_ = 0;
    visibility_statistics_.impostor_atlas_bytes = impostor_atlas_bytes_;
    visibility_statistics_.submitted = count;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!instance_visibility_[i]) {
            ++visibility_statistics_.frustum_rejected;
        } else if (test_occlusion && occlusion.occluded(world_bounds_[i], padded_vp, guard)) {
            instance_visibility_[i] = 0;
            ++visibility_statistics_.occlusion_rejected;
        }
    }
    visibility_scratch_.clear();
    const auto sort_range = [this, &vp](std::size_t first) {
        const std::size_t range_size = visibility_scratch_.size() - first;
        if (!visibility_settings_.coarse_front_to_back || range_size < 2) {
            return;
        }
        // Preserve batching boundaries and source indices. Only the appended
        // visible packet changes order; the shadow/source packet stays intact.
        // Tokens in [first, end) are emitted in strictly ascending source-index
        // order, so a stable counting sort over the near 256 buckets (0..2048 m)
        // plus an overflow tail yields the exact same order as sorting by
        // (coarse_depth_key, source_index) in O(N) sequential passes.
        constexpr std::size_t bucket_count = 256U;
        std::array<std::uint32_t, bucket_count + 1U> counts{};
        coarse_depth_keys_.resize(range_size);
        coarse_sort_scratch_.resize(range_size);
        const std::uint32_t* const src = visibility_scratch_.data() + first;
        for (std::size_t k = 0; k < range_size; ++k) {
            const auto source_index = lod_visibility_source(src[k]);
            const auto key = coarse_depth_key(world_bounds_[source_index], vp);
            coarse_depth_keys_[k] = key;
            ++counts[key < bucket_count ? key : bucket_count];
        }
        std::array<std::uint32_t, bucket_count + 1U> offsets{};
        std::uint32_t running = 0U;
        for (std::size_t b = 0; b <= bucket_count; ++b) {
            offsets[b] = running;
            running += counts[b];
        }
        const std::uint32_t overflow_begin = offsets[bucket_count];
        const std::uint32_t overflow_count = counts[bucket_count];
        for (std::size_t k = 0; k < range_size; ++k) {
            const auto key = coarse_depth_keys_[k];
            const std::size_t bucket = key < bucket_count ? key : bucket_count;
            coarse_sort_scratch_[offsets[bucket]++] = src[k];
        }
        if (overflow_count >= 2U) {
            std::sort(
                coarse_sort_scratch_.begin() + static_cast<std::ptrdiff_t>(overflow_begin),
                coarse_sort_scratch_.begin() + static_cast<std::ptrdiff_t>(overflow_begin + overflow_count),
                [this, &vp](std::uint32_t left, std::uint32_t right) {
                    left = lod_visibility_source(left);
                    right = lod_visibility_source(right);
                    return std::pair{coarse_depth_key(world_bounds_[left], vp), left} <
                           std::pair{coarse_depth_key(world_bounds_[right], vp), right};
                });
        }
        std::memcpy(visibility_scratch_.data() + first, coarse_sort_scratch_.data(),
                    range_size * sizeof(std::uint32_t));
    };
    const auto add_range = [this, &sort_range](std::uint32_t begin, std::uint32_t end) {
        const auto first = visibility_scratch_.size();
        for (auto i = begin; i < end; ++i) {
            if (instance_visibility_[i]) {
                visibility_scratch_.push_back(i);
            }
        }
        sort_range(first);
        return static_cast<std::uint32_t>(visibility_scratch_.size() - first);
    };
    visible_ground_count_ = add_range(0, editor_ground_count_);
    visible_cube_count_ =
        add_range(editor_ground_count_, editor_ground_count_ + editor_cube_count_);
    visibility_statistics_.triangles = visible_ground_count_ * 2ULL + visible_cube_count_ * 12ULL;
    visibility_statistics_.lod_instances[0] = visible_ground_count_ + visible_cube_count_;
    visible_model_draws_.clear();
    bool lod_changed = false;
    lod_fades_active_ = false;
    const float focal_pixels = .5F * std::max(glm::length(glm::vec3(glm::row(vp, 0))) * extent.width,
                                                 glm::length(glm::vec3(glm::row(vp, 1))) * extent.height);
    for (const auto &draw : editor_model_draws_) {
        const auto &asset = editor_model_assets_[draw.asset_index];
        const auto &submesh = asset.submeshes[draw.submesh_index];
        const bool check_weather = weather != WeatherVisibility{} && weather_eligible(draw, submesh);
        for (auto i = draw.first_instance; i < draw.first_instance + draw.instance_count; ++i) {
            const auto &instance = editor_scene_instances_[i];
            const float scale = lod_transform_scale(instance.model_row_0,
                instance.model_row_1, instance.model_row_2);
            const auto &b = world_bounds_[i];
            const auto& policy = scene_metadata_[i].lod;
            float weather_scale = 1.F;
            if (check_weather && instance_visibility_[i]) {
                const glm::vec3 delta = b.center - camera;
                const glm::vec3 gap = glm::max(glm::abs(delta) - b.extent, glm::vec3(0));
                const auto& f = weather.fog;
                const auto& w = weather.limits;
                weather_scale = weatherLodScale(glm::length(gap), std::abs(delta.y) + b.extent.y,
                    gap.x * gap.x + gap.z * gap.z, camera.y, f.x, f.y, f.z, f.w, w.x, w.y, w.z, w.w);
                if (weather_scale < 0.F ||
                    (snowCanHideDistance(w.z) && w.w >= 0.F && submesh.weather_cells != ~std::uint64_t{} &&
                     snow_hides_footprint(submesh.weather_cells, scene_metadata_[i].local_bounds,
                        instance.model_row_0, instance.model_row_1, instance.model_row_2, camera, w.z))) {
                    instance_visibility_[i] = 0;
                    ++visibility_statistics_.occlusion_rejected;
                    ++weather_rejected_;
                    weather_scale = 1.F;
                }
            }
            if (instance_visibility_[i] && submesh.impostor_sphere.w != 0.F) {
                const glm::vec4 p(glm::vec3(submesh.impostor_sphere), 1.F);
                const glm::vec3 anchor(glm::dot(instance.model_row_0, p), glm::dot(instance.model_row_1, p),
                                       glm::dot(instance.model_row_2, p));
                const float radius = std::abs(submesh.impostor_sphere.w) * scale;
                const float depth = glm::dot(glm::row(vp, 3), glm::vec4(anchor, 1)) - radius;
                const bool shell = submesh.impostor_sphere.w < 0.F;
                unsigned coverage = 0;
                if (scene_impostors_fit_ && visibility_settings_.impostor_type != ImpostorType::off && visibility_settings_.lod && depth > 0.F) {
                    const float diameter = 2.F * radius * focal_pixels;
                    const float limit = depth * visibility_settings_.impostor_diameter_pixels * submesh.impostor_diameter_scale * policy.impostor_scale;
                    if (!blend_impostors) coverage = diameter <= limit ? 254U : 0U;
                    else if (diameter <= .875F * limit) coverage = 254U;
                    else if (diameter < 1.125F * limit)
                        coverage = static_cast<unsigned>(std::lround(254.F * (1.F - glm::smoothstep(.875F, 1.125F, diameter / limit))));
                }
                if (coverage > 0 && coverage < 254) {
                    // Bytes 0 and 1 retain their culled / fully visible meanings.
                    instance_visibility_[i] = static_cast<std::uint8_t>(1U + coverage);
                } else if ((coverage == 254) != shell) {
                    instance_visibility_[i] = 0;
                    --visibility_statistics_.submitted;
                }
                if (shell && instance_visibility_[i]) {
                    ++visibility_statistics_.impostors;
                    visibility_statistics_.impostor_triangles += submesh.index_count/3;
                }
            }
            LodProjection lod_view{};
            if (submesh.lod_sphere.w > 0.F) {
                const glm::vec4 p(glm::vec3(submesh.lod_sphere), 1.F);
                const glm::vec3 center(glm::dot(instance.model_row_0, p), glm::dot(instance.model_row_1, p),
                                       glm::dot(instance.model_row_2, p));
                lod_view = {glm::length(center - camera) - submesh.lod_sphere.w * scale, focal_pixels};
            } else {
                lod_view = lod_projection(b, vp, {extent.width, extent.height});
            }
            const auto choose_lod = [&](float multiplier) {
                return select_lod(std::span{submesh.lod_error}.first(policy.max_level + 1U),
                    scale * policy.effective_detail(), lod_view.nearest_depth, lod_view.pixels,
                    instance_lods_[i], visibility_settings_.lod_pixel_error * multiplier);
            };
            // Keep nominal hysteresis independent of the temporary fog
            // budget so a stationary camera recovers the same clear LOD.
            const unsigned nominal = visibility_settings_.lod && (!draw.uses_skinned_pool || asset.skinned_lods)
                ? choose_lod(1.F) : 0;
            unsigned lod = nominal;
            if (weather_scale > 1.F && visibility_settings_.lod && submesh.lod_count[nominal]) {
                const unsigned reduced = choose_lod(weather_scale);
                if (submesh.lod_count[reduced]) lod = reduced;
            }
            // Finite error also represents intentional removal in authored LODs.
            const auto usable = std::isfinite(submesh.lod_error[lod]) ? lod : 0;
            auto &fade = instance_lod_fades_[i];
            lod_changed |= fade.current != usable;
            instance_lods_[i] = static_cast<std::uint8_t>(nominal);
            if (visibility_settings_.lod && policy.fade.value_or(lod_fade_pattern_) != LodFadePattern::off) {
                advance_lod_fade(fade, usable, fsr_frame_time_ms_ * 0.001F,
                                 policy.fade_seconds.value_or(lod_fade_seconds_), true, reset_fade);
                // Re-entry starts at the visible target, as on the GPU.
                if (!instance_visibility_[i]) fade = {usable, usable, 1.F, false};
                lod_fades_active_ |= fade.previous != fade.current && fade.progress < 1.0F;
            } else {
                fade = {usable, usable, 1.F, true};
            }
        }
        for (unsigned lod = 0; lod < model_lod_count; ++lod) {
            const auto first = visibility_scratch_.size();
            auto visible = draw;
            visible.lod = static_cast<std::uint8_t>(lod);
            visible.first_instance = static_cast<std::uint32_t>(visibility_scratch_.size());
            visible.instance_count = 0;
            visible.first_index = lod == 0 ? draw.first_index : submesh.lod_first[lod];
            visible.index_count = lod == 0 ? draw.index_count : submesh.lod_count[lod];
            for (auto i = draw.first_instance; i < draw.first_instance + draw.instance_count; ++i) {
                const auto &fade = instance_lod_fades_[i];
                const bool blending_impostor = instance_visibility_[i] > 1U;
                const bool transitioning = !blending_impostor && fade.previous != fade.current && fade.progress < 1.0F;
                const auto current_lod = fade.current;
                if (instance_visibility_[i] && (current_lod == lod ||
                    (transitioning && fade.previous == lod))) {
                    std::optional<std::uint32_t> token{i};
                    if (blending_impostor) {
                        const float phase = float(instance_visibility_[i] - 1U) / 254.F;
                        token = encode_lod_visibility(i, phase, submesh.impostor_sphere.w > 0.F, LodFadePattern::bayer8);
                    } else if (transitioning) {
                        token = encode_lod_visibility(i, fade.progress, fade.previous == lod,
                                                      scene_metadata_[i].lod.fade.value_or(lod_fade_pattern_));
                    }
                    assert(token.has_value());
                    visibility_scratch_.push_back(*token);
                    ++visible.instance_count;
                }
            }
            if ((visible.coverage & material_coverage_transparent_mask) != 0U) {
                if (visibility_scratch_.size() - first >= 2U) {
                    std::sort(
                        visibility_scratch_.begin() + static_cast<std::ptrdiff_t>(first),
                        visibility_scratch_.end(),
                        [this, camera](std::uint32_t left, std::uint32_t right) {
                            left = lod_visibility_source(left);
                            right = lod_visibility_source(right);
                            const glm::vec3 d_left = world_bounds_[left].center - camera;
                            const glm::vec3 d_right = world_bounds_[right].center - camera;
                            const float l_sq = glm::dot(d_left, d_left);
                            const float r_sq = glm::dot(d_right, d_right);
                            return l_sq != r_sq ? l_sq > r_sq : left < right;
                        });
                }
            } else {
                sort_range(first);
            }
            if (visible.instance_count) {
                visible_model_draws_.push_back(visible);
                visibility_statistics_.lod_instances[lod] += visible.instance_count;
                visibility_statistics_.triangles +=
                    std::uint64_t(visible.index_count / 3) * visible.instance_count;
            }
        }
    }
    // Draw emission counts include both LODs; visibility counts unique sources.
    visibility_statistics_.visible = visibility_statistics_.submitted - visibility_statistics_.frustum_rejected -
                                      visibility_statistics_.occlusion_rejected;
    reset_lod_fades_ = false;
    if (data_changed) {
        scene_packet_.clear();
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto &current = editor_scene_instances_[i];
            const auto id = scene_metadata_[i].id;
            const auto previous =
                runtime_transforms_.contains(id)
                    ? runtime_transforms_.previous(id)
                    : TransformRows{current.model_row_0, current.model_row_1, current.model_row_2};
            scene_packet_.push_back({current, previous});
            scene_metadata_[i].pack_material(scene_packet_.back().current.material, i);
        }
        ++source_packet_revision_;
    }
    if (data_changed || skin_draws_changed || lod_changed || visible_indices_ != visibility_scratch_) {
        // Camera/LOD changes only rebuild indices. Original records retain
        // their transforms and material data for both camera and shadow draws.
        visible_indices_.assign(visibility_scratch_.begin(), visibility_scratch_.end());
        ++packet_revision_;
    }
    visibility_statistics_.packet_revision = packet_revision_;
    packet_runtime_revision_ = runtime_transforms_.revision();
    packet_document_revision_ = editor_scene_revision_;
    packet_skinned_draw_revision_ = skinned_draw_revision_;
    packet_skin_palette_revision_ = skin_palette_revision_;
    packet_view_projection_ = vp;
    packet_extent_ = extent;
}
#endif
} // namespace nane
