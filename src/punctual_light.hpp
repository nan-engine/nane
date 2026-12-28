#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

namespace nane {

// One workgroup per source fits the Vulkan 1.3 portable X dispatch limit.
// Volumetric lists pack the source ID and its first depth slice together.
inline constexpr std::uint32_t maximum_local_lights = 65'535U;
inline constexpr float punctual_light_minimum_distance = 0.1F;

enum class PunctualLightType : std::uint8_t { point, spot };

enum class LocalLightBackend : std::uint8_t { off, forward, clustered, automatic };

[[nodiscard]] constexpr std::string_view to_token(LocalLightBackend backend) noexcept {
    switch (backend) {
    case LocalLightBackend::off: return "off";
    case LocalLightBackend::forward: return "forward";
    case LocalLightBackend::clustered: return "clustered";
    case LocalLightBackend::automatic: return "auto";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<LocalLightBackend> parse_local_light_backend(
    std::string_view value) noexcept {
    if (value == "off") return LocalLightBackend::off;
    if (value == "forward") return LocalLightBackend::forward;
    if (value == "clustered") return LocalLightBackend::clustered;
    if (value == "auto") return LocalLightBackend::automatic;
    return std::nullopt;
}

inline constexpr std::uint32_t local_light_cluster_x = 32U;
inline constexpr std::uint32_t local_light_cluster_y = 18U;
inline constexpr std::uint32_t local_light_cluster_z = 32U;
// A dense view repacks the entire grid into the same storage. This
// stride is only the single-pass fast path, never a visible light cutoff.
inline constexpr std::uint32_t local_light_inline_count = 192U;
inline constexpr std::uint32_t local_light_cluster_count =
    local_light_cluster_x * local_light_cluster_y * local_light_cluster_z;

static_assert(maximum_local_lights <= 65535U);
static_assert(1ULL * local_light_cluster_count * maximum_local_lights <= UINT32_MAX);

struct LocalLightStatistics {
    std::uint32_t assignments = 0U;
    std::uint32_t overflow_clusters = 0U;
    std::uint32_t maximum_list_length = 0U;
    std::uint32_t dropped_lights = 0U;
};

// An optional game-supplied batch, independent of authored scene lights.
// Only points with a shadow near plane occupy the six-face atlas.
// Both kinds share maximum_local_lights with the authored scene.
// Six tiles per point on a 24 x 24 cube atlas. Authored and transient
// sources consume the same pool. The old name remains for SDK clients.
inline constexpr std::uint32_t max_point_shadow_cubes = 96;
inline constexpr std::uint32_t max_shadowed_runtime_lights = max_point_shadow_cubes;
// Existing clients size their arrays for a fully shadowed batch.
inline constexpr std::uint32_t max_runtime_point_lights = max_shadowed_runtime_lights;
struct RuntimePointLight {
    // A zero near plane opts out of shadows. Scattering is independent.
    // Keep the existing aggregate layout for compiled game modules.
    static constexpr float unshadowed = 0.F;
    [[nodiscard]] bool casts_shadow() const noexcept { return source_radius != unshadowed; }

    glm::vec3 position{};
    float range = 5.F;
    glm::vec3 color{1.F};
    float intensity_candela = 12.F;
    float source_radius = 0.15F;
    float scattering = 0.F;
    bool voxel_gi = true;
};

struct PunctualLight {
    glm::vec3 color{1.0F};
    float intensity_candela = 100.0F;
    float range = 10.0F;
    float inner_cone_degrees = 20.0F;
    float outer_cone_degrees = 30.0F;
    bool night_only = false;
    bool cast_shadows = false; // Point cube or project-selectable spot projection.
    bool voxel_gi = true;
    // Fraction of the weather volume response, independent of surface light.
    std::uint8_t scattering_percent = 100;

    friend bool operator==(const PunctualLight&, const PunctualLight&) = default;
};

// std430 record. Range and photometric properties are independent of node scale.
struct alignas(16) GpuPunctualLight {
    glm::vec4 position_range{};
    // W > 0.5 always means spot. Values outside [0,1] opt out of indirect
    // lighting without changing the direct shader or the std430 layout.
    // Keep the original tags for profile zero. The other disjoint intervals
    // store a 7-bit percentage and a 12-bit project key with exact binary
    // arithmetic. Existing type and GI comparisons keep the same meaning.
    // See shaders/light_profile.glsl for the matching shader helpers.
    static constexpr unsigned max_profile = 4095;
    static constexpr float type_tag(bool spot, bool indirect, std::uint8_t scattering_percent = 100,
                                    unsigned profile = 0) noexcept {
        if (profile && profile <= max_profile) {
            const auto code = float((unsigned(scattering_percent) << 12U) | profile) / 4194304.F;
            if (spot) return (indirect ? .5625F : 1.5625F) + code;
            return indirect ? .3125F + code : -1.3125F - code;
        }
        if (!spot) {
            // Full-strength points retain the original 0 / -1 tags.
            const float reduction = (100.F - float(scattering_percent)) / 400.F;
            return indirect ? reduction : -1.F - reduction;
        }
        return (indirect ? .75F : 1.75F) + float(scattering_percent) / 400.F;
    }
    // XYZ is the normalized world direction.
    glm::vec4 direction_type{};
    glm::vec4 color_intensity{};
    // Authored/mixed: XY spot scale/offset or point near plane. The integer
    // part of Z is the night flag (uploaded as layer + 2 for selected spots),
    // its fraction is additional volume density [0,.25]. W is zero,
    // -2 for a spot candidate, positive for an assigned point cube (one-based).
    // Runtime: X near plane, Y scattering, Z zero, W cube index + 1 or -1 without a cube.
    glm::vec4 spot_scale_offset{};

    [[nodiscard]] std::uint16_t profile_id() const noexcept {
        const auto tag = direction_type.w;
        const float first = tag < 0.F ? 1.3125F : tag <= .5F ? .3125F : tag <= 1.F ? .5625F : 1.5625F;
        const float code = (tag < 0.F ? -tag : tag) - first;
        if (!(code >= 0.F && code < .125F)) return 0;
        return static_cast<std::uint16_t>(static_cast<unsigned>(code * 4194304.F) & max_profile);
    }

    [[nodiscard]] bool contributes_to_voxel_gi() const noexcept {
        return direction_type.w >= 0.F && direction_type.w <= 1.F && color_intensity.w > 0.F;
    }
};

static_assert(sizeof(GpuPunctualLight) == 64U);

// One frame, synchronous borrowing only. The project writes indices into the
// candidates span, in priority order. The renderer owns projection and storage.
struct SpotShadowCandidate {
    glm::vec3 position{};
    float range{};
    float intensity{};
    bool marked{};
    bool night_only{};
    std::uint16_t profile{};
};
struct SpotShadowView {
    glm::vec3 eye{}, forward{};
    bool night{};
    std::span<const SpotShadowCandidate> candidates;
};
using SelectSpotShadowsFn = std::size_t (*)(std::uint64_t instance, bool preview,
    const SpotShadowView& view, std::span<std::uint32_t> output) noexcept;
// Optional view of authored spots, independent of shadow selection. The
// project opts individual lights in using indices from the borrowed span.
// Distances are camera-to-emitter metres. Zero disables that component.
// Preserve the v1 callback ABI. Large authored lists are passed in consecutive
// windows, each with zero-based indices relative to the borrowed window.
struct alignas(16) SpotVisibility {
    static constexpr std::size_t window_size = 4096;
    float detail_m{}, cone_m{}, halo_m{}, halo_gain{};
    std::array<std::uint32_t, window_size / 32U> mask{};

    void enable(std::size_t index) noexcept {
        if (index < window_size) mask[index / 32U] |= 1U << (index % 32U);
    }
};
using SpotVisibilityFn = void (*)(std::uint64_t instance, bool preview,
    std::span<const GpuPunctualLight> authored, SpotVisibility& output) noexcept;
struct SpotLightHooks {
    SelectSpotShadowsFn select{};
    std::uint64_t instance{};
    bool preview{};
    SpotVisibilityFn visibility{};
};
using SpotShadowSelector = SpotLightHooks;

// The SSBO tail holds the complete mask. Only the first window is mirrored
// in the original frame UBO so offsets of unrelated uniforms remain stable.
inline constexpr std::size_t spot_visibility_offset_bytes = sizeof(GpuPunctualLight) * maximum_local_lights;
struct SpotVisibilityBatch {
    std::array<std::uint32_t, (maximum_local_lights + 31U) / 32U> words{};
    SpotVisibility first{};
    void collect(SpotLightHooks hooks, std::span<const GpuPunctualLight> authored) noexcept {
        constexpr auto page = SpotVisibility::window_size;
        static_assert(page % 32U == 0U);
        // An empty frame or a shorter list must not keep old mask pages.
        *this = {};
        if (!hooks.visibility || authored.size() > maximum_local_lights) return;
        for (std::size_t start = 0; start < authored.size(); start += page) {
            SpotVisibility out{};
            const auto rest = authored.subspan(start);
            hooks.visibility(hooks.instance, hooks.preview,
                             rest.size() > page ? rest.first(page) : rest, out);
            if (!start) first = out;
            const auto page_words = std::span{words}.subspan(start / 32U, out.mask.size());
            std::ranges::copy(out.mask, page_words.begin());
        }
    }
};
static_assert(SpotVisibilityBatch{}.words.size() % (SpotVisibility::window_size / 32U) == 0);

[[nodiscard]] glm::vec2 clustered_light_depth_range(
    std::span<const GpuPunctualLight> lights, const glm::mat4& view) noexcept;

[[nodiscard]] bool valid_punctual_light(
    const PunctualLight& light,
    PunctualLightType type) noexcept;
[[nodiscard]] float punctual_distance_attenuation(
    float distance,
    float range) noexcept;
[[nodiscard]] float punctual_spot_attenuation(
    float cosine,
    float inner_cone_degrees,
    float outer_cone_degrees) noexcept;
[[nodiscard]] bool set_punctual_light_pose(
    GpuPunctualLight& light, glm::vec3 position, glm::vec3 forward) noexcept;
[[nodiscard]] bool make_gpu_punctual_light(
    const PunctualLight& light,
    PunctualLightType type,
    const glm::mat4& world_transform,
    GpuPunctualLight& output) noexcept;

} // namespace nane
