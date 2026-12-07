#pragma once
#include <cstddef>

namespace nane {
inline constexpr float min_lod_error_pixels = 0.1F;
inline constexpr float max_lod_error_pixels = 8.0F;
[[nodiscard]] constexpr bool valid_lod_error_pixels(double value) noexcept {
    return value >= 0.1 && value <= 8.0;
}
inline constexpr std::size_t model_lod_count = 6U;
} // namespace nane
