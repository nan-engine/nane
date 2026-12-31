#pragma once
#include "model_lod_limits.hpp"
#include "gpu_buffer.hpp"
#include "device_object.hpp"
#include "scene_visibility.hpp"
#include "shadow_coverage.hpp"
#include <glm/glm.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace nane {
// The ground and cube groups always exist, even when all sources are models.
inline constexpr std::size_t builtin_visibility_groups = 2U;

// Four aggregates, the per-level histogram, then impostors, suppressed alternatives and impostor triangles.
inline constexpr VkDeviceSize visibility_header_bytes = (7U + model_lod_count) * sizeof(std::uint32_t);

// Count the actual graphics layouts. The compute pass has a separate
// four-buffer layout and requires no material or sampled-image features.
struct GeometryDescriptorUse {
    std::uint32_t storage{}, sampled{};
    std::uint32_t vertex_resources{}, fragment_resources{};
    std::uint32_t vertex_storage{}, fragment_storage{}, fragment_sampled{};

    void add(std::span<const VkDescriptorSetLayoutBinding> bindings) noexcept {
        for (const auto& binding : bindings) {
            const auto n = binding.descriptorCount;
            const bool buffer = binding.descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            const bool image = binding.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            if (buffer) storage += n;
            if (image) sampled += n;
            if (binding.stageFlags & VK_SHADER_STAGE_VERTEX_BIT) {
                vertex_resources += n;
                if (buffer) vertex_storage += n;
            }
            if (binding.stageFlags & VK_SHADER_STAGE_FRAGMENT_BIT) {
                fragment_resources += n;
                if (buffer) fragment_storage += n;
                if (image) fragment_sampled += n;
            }
        }
    }
    [[nodiscard]] bool accepts_batch(const VkPhysicalDeviceLimits& limits, unsigned images) const noexcept {
        return limits.maxBoundDescriptorSets >= 4 &&
            storage + 2 <= limits.maxDescriptorSetStorageBuffers &&
            sampled + images <= limits.maxDescriptorSetSamplers &&
            sampled + images <= limits.maxDescriptorSetSampledImages &&
            vertex_resources + 1 <= limits.maxPerStageResources &&
            fragment_resources + 1 + images <= limits.maxPerStageResources &&
            vertex_storage + 1 <= limits.maxPerStageDescriptorStorageBuffers &&
            fragment_storage + 1 <= limits.maxPerStageDescriptorStorageBuffers &&
            fragment_sampled + images <= limits.maxPerStageDescriptorSamplers &&
            fragment_sampled + images <= limits.maxPerStageDescriptorSampledImages;
    }
};

struct alignas(16) VisibilitySource {
    glm::vec3 center{};
    // 19 bits for the draw group, 10 for detail in 1/128 steps, 3 for the last mesh LOD.
    std::uint32_t group_lod{};
    glm::vec4 extent{};
    static constexpr unsigned group_mask = (1U << 19U) - 1U;
};
struct alignas(16) VisibilityGroup {
    glm::uvec4 range{};
    std::array<std::uint32_t, model_lod_count> counts{};
    std::array<std::uint32_t, model_lod_count> firsts{};
    std::array<float, model_lod_count> errors{};
    std::uint64_t weather_cells{};
    glm::vec4 lod_sphere{}, impostor_sphere{};
};
struct alignas(16) WeatherVisibility {
    glm::vec4 fog{};    // density, base elevation, height falloff, clear start
    glm::vec4 limits{}; // max range, min fog transmission, snow extinction, shelter width (-1 disables rejection)
    friend bool operator==(const WeatherVisibility&, const WeatherVisibility&) = default;
};
// One word per row of the 32x32 history mask shared with surface_visibility.glsl.
using HizHistoryMask = std::array<std::uint32_t, 32>;
struct alignas(16) VisibilityUniforms {
    glm::mat4 view_projection{1};
    glm::mat4 hiz_view_projection{1};
    std::array<glm::vec4, 6> planes{};
    glm::vec4 camera_pixels{};
    glm::vec4 guard_error{};
    glm::vec4 hiz_params{};
    glm::uvec4 flags{};
    std::array<float, OcclusionGrid::width * OcclusionGrid::height> grid{};
    glm::vec4 cover_center{}, cover_extent{};
    WeatherVisibility weather{};
    HizHistoryMask invalid_history{};
    float frame_seconds{};
    std::uint32_t object_fades{};
};
struct alignas(16) ShadowVisibilityUniforms {
    std::array<glm::vec4, 24> cascade_planes{};
    glm::vec4 cascade_pixels_per_meter{};
    glm::uvec4 config{}; // x: source_count, y: group_count, z: cascade_mask, w: lod_enabled
    glm::vec4 params{};  // x: lod_pixel_error, y: card diameter, z: first shadow range (zero disables)
    // Word offset and length of the active group and source lists. Zero
    // offsets select the dense scene, including complete cache refills.
    glm::uvec4 work{};
    std::array<ShadowCasterVolume, 4> receivers{};
};
static_assert(sizeof(VisibilitySource) == 32 && offsetof(VisibilityGroup, lod_sphere) == 96 && offsetof(VisibilityGroup, impostor_sphere) == 112 && sizeof(VisibilityGroup) == 128);
static_assert(offsetof(VisibilityUniforms, grid) == 288);
static_assert(offsetof(VisibilityUniforms, invalid_history) == 2656 && sizeof(HizHistoryMask) == 8 * 16);
static_assert(offsetof(VisibilityUniforms, frame_seconds) == 2784 && offsetof(VisibilityUniforms, object_fades) == 2788);
static_assert(offsetof(VisibilityGroup, weather_cells) == 88 && sizeof(WeatherVisibility) == 32);
static_assert(offsetof(ShadowVisibilityUniforms, work) == 432 &&
              offsetof(ShadowVisibilityUniforms, receivers) == 448 &&
              sizeof(ShadowVisibilityUniforms) == 448 + 4 * 112);
// Shared with the camera cut. Read back together with the visibility statistics.
inline constexpr unsigned cluster_counters = 6;
inline constexpr unsigned hlod_counters = 6;
inline constexpr unsigned cluster_task_lanes = 64;
struct GpuVisibilityFrame {
    VkDeviceAddress mesh_view_address = 0;
    GpuBuffer visible, indirect, metadata, groups, uniform, staging, readback;
    GpuBuffer mip_feedback, shadow_feedback;
    // Four six-bit groups for submitted indirect commands, followed by direct LOD bits.
    std::vector<std::uint32_t> shadow_calls;
    std::uint32_t shadow_groups{};
    bool mip_pending=false;
    // Descriptor range used by this submission. Other frames can have
    // different material counts until their own fences retire.
    VkDeviceSize mip_feedback_bytes{};
    GpuBuffer shadow_indirect, shadow_uniform;
    std::uint64_t shadow_work_revision = 0, shadow_prefix_revision = 0;
    glm::uvec4 shadow_work{};
    GpuBuffer hlod_nodes, hlod_draws, hlod_staging, hlod_retired;
    VkDescriptorSet hlod_set = VK_NULL_HANDLE;
    std::size_t hlod_dirty{};
    std::uint64_t hlod_revision{};
    bool hlod_statistics{};
    GpuBuffer cluster_nodes, cluster_tasks, cluster_staging, cluster_draws;
    VkDescriptorSet cluster_set = VK_NULL_HANDLE;
    GpuBuffer batch_lookup, batch_commands, sun_batch_commands;
    std::uint32_t sun_batch_header = 0, sun_batch_mask = 0;
    std::uint64_t sun_membership_revision = 0;
    // A frame owns all pages until its submission fence retires.
    DeviceObject<VkDescriptorPool> batch_pool;
    std::array<VkDescriptorSet, 2> batch_compute_sets{};
    std::vector<VkDescriptorSet> batch_sets;
    std::vector<unsigned> changed_batch_textures;
    std::vector<std::uint8_t> changed_batch_flags;
    std::uint64_t batch_revision = 0;
    VkDescriptorSet descriptor = VK_NULL_HANDLE;
    VkDescriptorSet shadow_descriptor = VK_NULL_HANDLE;
    std::uint64_t scene_revision = 0;
    std::uint64_t skin_palette_revision = 0;
    std::uint64_t view_revision = 0;
    bool statistics_valid = false, content_feedback = false;
    std::uint32_t statistics_sources = 0, statistics_groups = 0;
    std::vector<std::uint32_t> dirty_records;
    std::vector<std::uint8_t> dirty_flags;
};
} // namespace nane
