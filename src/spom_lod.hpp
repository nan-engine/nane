#pragma once

#include "cooked_model_asset.hpp"
#include <algorithm>
#include <cmath>

namespace nane {
// The original surface sits at displacement_center within the height field.
// Use the longest possible offset, including a recess on a top-anchored map.
[[nodiscard]] inline float spom_reach(const MaterialTessellation& relief) noexcept {
    if (!relief.enabled()) return 0.F;
    return relief.displacement_scale * std::max(relief.displacement_center, 1.F - relief.displacement_center);
}

// Project in render pixels for the camera, in shadow texels for each light.
// A smooth fade leaves a flat surface before switching to the ordinary
// material pipeline. A non-finite projection keeps full detail.
[[nodiscard]] inline float spom_weight(float projected_reach) noexcept {
    if (!std::isfinite(projected_reach)) return 1.F;
    constexpr float flat = .25F, full = .5F;
    const float t = std::clamp((projected_reach - flat) / (full - flat), 0.F, 1.F);
    return t * t * (3.F - 2.F * t);
}
} // namespace nane
