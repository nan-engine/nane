#pragma once

#include "camera_projection.hpp"
#include "punctual_light.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <glm/vec4.hpp>

namespace nane {

// Keep the actual near/far planes for culling. When lights straddle the eye,
// merge up to the first four octaves into slice zero, leaving at least eight
// octaves for the logarithmic distribution. Shorter views stay unchanged.
// Both the surface and compute shaders clamp the slice index at zero. The
// compute shader also uses w to reconstruct the other cells' depth bounds.
[[nodiscard]] inline glm::vec4 cluster_depth_log(glm::vec2 depths) noexcept {
    constexpr float max_origin = camera_near * 16.F;
    constexpr float min_ratio = 256.F;
    const float first = std::max(depths.x, std::min(max_origin, depths.y / min_ratio));
    const float interval = std::log2(depths.y / first) / static_cast<float>(local_light_cluster_z);
    return {1.F / interval, -std::log2(first) / interval, interval, first};
}

// Bound the union of the cell AABBs in cluster_lights.comp, restricted to
// each light's own depth interval. A tile can extend to either edge of the
// screen but never past it. Keep near-plane crossings and the last slice,
// which also receives fragments beyond the configured cluster range.
[[nodiscard]] inline bool clustered_light_candidates(
    std::span<const GpuPunctualLight> lights, const glm::mat4& view,
    glm::vec2 projection, bool night) noexcept {
    const float sx = std::abs(projection.x);
    const float sy = std::abs(projection.y);
    if (!(sx > 0.F && sy > 0.F && std::isfinite(sx) && std::isfinite(sy))) return true;
    const float origin = std::abs(view[3].x) + std::abs(view[3].y) + std::abs(view[3].z);
    for (const auto& light : lights) {
        const auto& p = light.position_range;
        // Use the source tag, before the spot atlas reuses it for a layer.
        if ((!night && light.spot_scale_offset.z > .5F) ||
            light.color_intensity.w <= 0.F || p.w <= 0.F) continue;
        const glm::vec4 center = view * glm::vec4{p.x, p.y, p.z, 1.F};
        // Bound CPU/GPU differences in the rigid view transform and the
        // perspective divide, including cancellation at large coordinates.
        const float magnitude = origin + std::abs(p.x) + std::abs(p.y) + std::abs(p.z) + p.w + 1.F;
        const float radius = p.w + 32.F * std::numeric_limits<float>::epsilon() * magnitude;
        const float far_depth = radius - center.z;
        if (far_depth < 0.F || (std::abs(center.x) - radius) * sx > far_depth ||
            (std::abs(center.y) - radius) * sy > far_depth) continue;
        return true;
    }
    return false;
}

} // namespace nane
