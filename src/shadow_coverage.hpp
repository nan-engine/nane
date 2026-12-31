#pragma once

#include "model_lod_limits.hpp"
#include "shadow_region.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>

namespace nane {
inline constexpr std::array<float, 5> shadow_split_depths{0.1F, 12, 32, 80, 192};
inline constexpr float shadow_caster_padding = 192.0F;

// A shadow-only index range never participates in camera LOD selection.
// Each enabled level must already skin every vertex referenced by this range.
struct ShadowIndexRange {
    std::uint32_t first{}, count{}, levels{};
    float error{};
};
static_assert(sizeof(ShadowIndexRange) == 16 && offsetof(ShadowIndexRange, error) == 12);

// A shadow draw reuses the pose dispatched for its selected mesh LOD. An
// alternate index range can only reference vertices inside that prefix.
[[nodiscard]] constexpr std::uint32_t skin_shadow_levels(
    std::uint32_t index_count, std::uint32_t last_vertex,
    const std::array<std::uint32_t, model_lod_count>& counts,
    const std::array<std::uint32_t, model_lod_count>& vertex_ends) noexcept {
    if (index_count == 0U) return 0U;
    std::uint32_t mask = 0U;
    for (unsigned lod = 1; lod < model_lod_count; ++lod) {
        if (last_vertex < vertex_ends.at(lod) && index_count < counts.at(lod)) mask |= 1U << lod;
    }
    return mask;
}

struct ShadowReceiverPadding {
    float sprite_radius{};
    bool snowfall{};
};

// A point C can affect this slice only if C - t * light reaches a receiver
// for some t >= 0. Expanding every half-space by the box support is conservative:
// all six tests must share a distance, but may use different points on the box.
struct ShadowCasterVolume {
    std::array<glm::vec4, 6> planes{};
    glm::vec4 light{}; // w == 0 leaves the full light tile available.

    bool operator==(const ShadowCasterVolume&) const noexcept = default;
    [[nodiscard]] bool intersects(glm::vec3 center, glm::vec3 extent) const noexcept {
        if (light.w == 0.F) return true;
        float lo = 0.F, hi = light.w;
        for (const auto& plane : planes) {
            const glm::vec3 n{plane};
            const auto support = glm::dot(n, center) + plane.w + glm::dot(glm::abs(n), extent);
            const auto slope = glm::dot(n, glm::vec3(light));
            if (slope > 0.F) hi = std::min(hi, support / slope);
            else if (slope < 0.F) lo = std::max(lo, support / slope);
            else if (support < 0.F) return false;
            if (lo > hi) return false;
        }
        return true;
    }
};
static_assert(sizeof(ShadowCasterVolume) == 7 * sizeof(glm::vec4));

[[nodiscard]] inline ShadowCasterVolume shadow_caster_volume(
    const glm::mat4& view, const glm::mat4& projection, unsigned cascade, float aspect,
    float vertical_fov, unsigned tile, unsigned viewport_min, ShadowReceiverPadding padding = {}) noexcept {
    if (cascade >= 4 || !(aspect > 0.F && std::isfinite(aspect)) ||
        !(vertical_fov >= 10.F && vertical_fov <= 140.F) || !tile || !viewport_min ||
        !(padding.sprite_radius >= 0.F && std::isfinite(padding.sprite_radius))) return {};
    const auto basis = glm::transpose(glm::mat3(projection));
    const float scale = std::min(glm::length(basis[0]), glm::length(basis[1]));
    const float z_scale = glm::length(basis[2]);
    if (!(scale > 0.F && std::isfinite(scale) && z_scale > 0.F && std::isfinite(z_scale))) return {};
    // Four world texels cover the diagonal PCF footprint and raster rounding.
    // A cached projection can be a frame older than the current solar direction.
    const float guard = 8.F / (scale * float(tile));
    const float start = cascade ? .9F * shadow_split_depths.at(cascade) : 0.F;
    const float end = shadow_split_depths.at(std::size_t{cascade} + 1U);
    const float y = std::tan(glm::radians(vertical_fov) * .5F) *
                    ((padding.snowfall ? 1.04F : 1.F) + 4.F / float(viewport_min));
    const float x = y * aspect;
    const float r = padding.sprite_radius;
    const auto to_world = glm::transpose(view);
    ShadowCasterVolume volume{{glm::vec4{0,0,-1,-start}, glm::vec4{0,0,1,end},
                               glm::vec4{1,0,-x,r}, glm::vec4{-1,0,-x,r},
                               glm::vec4{0,1,-y,r}, glm::vec4{0,-1,-y,r}},
                              glm::vec4{-basis[2] / z_scale, 1.F / z_scale + guard}};
    for (auto& plane : volume.planes) {
        plane = to_world * plane;
        // Include cancellation at large world coordinates as well as the filter.
        plane.w += guard * glm::length(glm::vec3(plane)) + 1.e-6F * (1.F + std::abs(plane.w));
        if (!std::isfinite(plane.w)) return {};
    }
    return volume;
}

// Project the visible receiver slice onto the existing light grid. Neither
// the projection nor the set of off-camera casters depends on this rectangle.
// Orthographic extrema are attained on one of the two end rectangles.
[[nodiscard]] inline ShadowRegion shadow_receiver_region(
    const glm::mat4& light_from_view, std::size_t cascade, float aspect, float vertical_fov,
    unsigned tile, unsigned viewport_min, ShadowReceiverPadding padding = {}) noexcept {
    const ShadowRegion full{0, 0, tile, tile};
    if (cascade >= 4U || !(aspect > 0.F && std::isfinite(aspect)) ||
        !(vertical_fov >= 10.F && vertical_fov <= 140.F) || !viewport_min || !tile ||
        !(padding.sprite_radius >= 0.F && std::isfinite(padding.sprite_radius)))
        return full;
    // Allow for jitter and half-resolution fog. Snowfall vertices reject
    // flake centers outside 1.04 times the clip extent (snowfall.vert).
    const float clip = padding.snowfall ? 1.04F : 1.F;
    const float tangent = glm::tan(glm::radians(vertical_fov) * .5F) * (clip + 4.F / viewport_min);
    const auto axis_x = glm::abs(glm::vec2(light_from_view[0]));
    const auto axis_y = glm::abs(glm::vec2(light_from_view[1]));
    const auto half = tangent * (aspect * axis_x + axis_y);
    const auto sprites = padding.sprite_radius * (axis_x + axis_y);
    glm::vec2 low{1.F}, high{-1.F};
    for (const float depth : {cascade ? .9F * shadow_split_depths.at(cascade) : 0.F,
                              shadow_split_depths.at(std::size_t{cascade} + 1U)}) {
        const auto center = glm::vec2(light_from_view[3]) - depth * glm::vec2(light_from_view[2]);
        const auto extent = depth * half + sprites;
        if (!std::isfinite(center.x) || !std::isfinite(center.y) ||
            !std::isfinite(extent.x) || !std::isfinite(extent.y)) return full;
        low = glm::min(low, center - extent);
        high = glm::max(high, center + extent);
    }
    // Expand past the two-texel PCF footprint and round out to stable blocks.
    // Full tiles remain the fallback for degenerate or off-atlas projections.
    constexpr double block = 32.0;
    constexpr double guard = 8.0;
    const auto begin = [tile](float edge) noexcept {
        const auto value = std::floor(((edge + 1.0) * (.5 * tile) - guard) / block) * block;
        return static_cast<unsigned>(std::clamp(value, 0.0, static_cast<double>(tile)));
    };
    const auto end = [tile](float edge) noexcept {
        const auto value = std::ceil(((edge + 1.0) * (.5 * tile) + guard) / block) * block;
        return static_cast<unsigned>(std::clamp(value, 0.0, static_cast<double>(tile)));
    };
    const ShadowRegion rect{begin(low.x), begin(low.y), end(high.x), end(high.y)};
    return rect.empty() ? full : rect;
}

// Limit only the XY planes of a moving caster query. The whole light depth
// interval stays in play, including occluders behind the camera. Keep the
// original two-texel guard around either the complete tile or the scissor.
[[nodiscard]] inline glm::mat4 shadow_caster_projection(
    glm::mat4 light, unsigned tile, ShadowRegion region = {}) noexcept {
    const auto edge = static_cast<float>(std::max(tile, 16U));
    glm::vec2 center{0.F};
    glm::vec2 scale{1.F - 4.F / edge};
    if (tile >= 16U && !region.empty() && region.right <= tile && region.bottom <= tile &&
        (region.right - region.left < tile || region.bottom - region.top < tile)) {
        const glm::vec2 lo{region.left, region.top}, hi{region.right, region.bottom};
        center = (lo + hi) / edge - 1.F;
        scale = edge / (hi - lo + 4.F);
    }
    for (int col = 0; col < 4; ++col) {
        auto& column = light[col];
        column.x = (column.x - column.w * center.x) * scale.x;
        column.y = (column.y - column.w * center.y) * scale.y;
    }
    return light;
}

// A one-second clock tick can refresh two pairs over consecutive frames.
// Pair the narrowest slice with the widest. Only a covered, resident tile
// can keep its old projection, and a pending update always finishes now.
[[nodiscard]] inline bool stage_shadow_clock_update(
    std::array<glm::mat4, 4>& next, const std::array<glm::mat4, 4>& previous,
    std::uint32_t reusable, bool pending, double step_seconds) noexcept {
    if (!reusable || pending || !std::isfinite(step_seconds) ||
        std::abs(step_seconds - 1.0) > 1.e-6) return false;
    std::uint32_t changed = 0;
    for (unsigned i = 0; i < next.size(); ++i)
        if (next[i] != previous[i]) changed |= 1U << i;
    const int count = std::popcount(changed);
    if (count <= 2) return false;
    const auto candidates = changed & reusable;
    if (!candidates) return false;
    if (count == 3) {
        const auto last = std::bit_width(candidates) - 1U;
        next[last] = previous[last];
    } else {
        // Prefer deferring the two middle cascades. Mandatory refreshes
        // take precedence, even if only one tile can be deferred.
        unsigned deferred = 0;
        for (const unsigned i : {2U, 1U, 3U, 0U}) {
            if (!(candidates & (1U << i))) continue;
            next[i] = previous[i];
            if (++deferred == 2) break;
        }
    }
    return true;
}

// Geometric coverage is separate from the light direction. A one-frame
// clock transition uses it with the old light basis and its own depth tile.
[[nodiscard]] inline std::uint32_t covered_shadow_cascades(
    const std::array<glm::mat4, 4>& previous, const glm::mat4& view, float aspect,
    float fov_degrees, unsigned tile_resolution) noexcept {
    if (!(fov_degrees >= 10 && fov_degrees <= 140 && aspect > 0) || tile_resolution <= 8)
        return 0;
    std::uint32_t mask = 0;
    const auto camera = glm::inverse(view);
    const float tangent = std::tan(glm::radians(fov_degrees) * 0.5F);
    // The comparison filter requires two texels. Leave one more for jitter.
    const float edge = 1.0F - 6.0F / static_cast<float>(tile_resolution);
    for (unsigned i = 0; i < previous.size(); ++i) {
        const auto& old = previous[i];
        const auto m = old * camera;
        // Project the two frustum rectangles. Extremes of an affine map over
        // their convex hull occur on one of these rectangles' eight corners.
        const auto half_size = tangent * (aspect * glm::abs(glm::vec3(m[0])) + glm::abs(glm::vec3(m[1])));
        const float padding = shadow_caster_padding * glm::length(glm::vec3(old[0][2], old[1][2], old[2][2]));
        const auto covered = [&](float depth) {
            const auto center = glm::vec3(m[3]) - depth * glm::vec3(m[2]);
            const auto extent = depth * half_size;
            return std::abs(center.x) + extent.x <= edge && std::abs(center.y) + extent.y <= edge &&
                   center.z - extent.z >= padding && center.z + extent.z <= 1.0F - padding;
        };
        if (covered(i ? 0.9F * shadow_split_depths[i] : shadow_split_depths[0]) &&
            covered(shadow_split_depths[i + 1]))
            mask |= 1U << i;
    }
    return mask;
}

// In an ordinary frame retain a grid only when its entire light basis is
// identical. Wind, caster motion and animation still invalidate live depth.
inline void retain_covered_shadow_cascades(
    std::array<glm::mat4, 4>& next, const std::array<glm::mat4, 4>& previous,
    const glm::mat4& view, float aspect, float fov_degrees, unsigned tile_resolution) noexcept {
    const auto covered = covered_shadow_cascades(previous, view, aspect, fov_degrees, tile_resolution);
    for (unsigned i = 0; i < next.size(); ++i) {
        const auto& old = previous[i];
        if ((covered & (1U << i)) && next[i][0] == old[0] && next[i][1] == old[1] && next[i][2] == old[2])
            next[i] = old;
    }
}
} // namespace nane
