#pragma once

namespace nane {

inline constexpr float default_snow_mesh_distance_m = 72.0F;
inline constexpr float min_snow_mesh_distance_m = 36.0F;
inline constexpr float max_snow_mesh_distance_m = 600.0F;

[[nodiscard]] constexpr bool valid_snow_mesh_distance(double meters) noexcept {
    return meters >= min_snow_mesh_distance_m && meters <= max_snow_mesh_distance_m;
}

} // namespace nane
