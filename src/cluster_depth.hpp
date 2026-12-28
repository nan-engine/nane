#pragma once

#include "camera_projection.hpp"
#include "punctual_light.hpp"
#include <algorithm>
#include <cmath>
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

} // namespace nane
