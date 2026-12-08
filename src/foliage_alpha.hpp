#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {
enum class FoliageAlphaMode : std::uint8_t { always, distance, off };
inline constexpr float min_foliage_alpha_distance_m = 1.F;
inline constexpr float max_foliage_alpha_distance_m = 5000.F;

struct FoliageAlphaSettings {
    FoliageAlphaMode mode = FoliageAlphaMode::always;
    float distance_m = 100.F;
    friend bool operator==(const FoliageAlphaSettings&, const FoliageAlphaSettings&) = default;
};

[[nodiscard]] constexpr bool valid_foliage_alpha_distance(double meters) noexcept {
    return meters >= min_foliage_alpha_distance_m && meters <= max_foliage_alpha_distance_m;
}
[[nodiscard]] constexpr std::string_view to_token(FoliageAlphaMode mode) noexcept {
    switch (mode) {
    case FoliageAlphaMode::distance: return "distance";
    case FoliageAlphaMode::off: return "off";
    default: return "always";
    }
}
[[nodiscard]] constexpr std::optional<FoliageAlphaMode> parse_foliage_alpha_mode(std::string_view token) noexcept {
    if (token == "always") return FoliageAlphaMode::always;
    if (token == "distance") return FoliageAlphaMode::distance;
    if (token == "off") return FoliageAlphaMode::off;
    return std::nullopt;
}
} // namespace nane
