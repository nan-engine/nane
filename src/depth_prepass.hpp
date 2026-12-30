#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {

// Partial covers terrain and primitive scene/cube batches, excluding imported
// model batches. Full covers every opaque batch.
enum class DepthPrepass : std::uint8_t { off, partial, full, automatic };

// Count authored foliage draws once per scene revision. Changing the depth
// strategy with the visible count would thrash pipelines when turning around.
[[nodiscard]] constexpr bool dense_foliage_prepass(std::uint32_t cards, bool msaa) noexcept {
    // MSAA cutouts write sample coverage in the color pass and skip prepass.
    return !msaa && cards >= 1024U;
}

// Depth work scales with geometry, while the lighting it avoids scales with
// shaded pixels. Keep the old floor for small views. Use the internal extent
// so upscaling does not buy a second pass at the display resolution.
[[nodiscard]] constexpr bool clustered_prepass_fits(
    std::uint64_t triangles, std::uint32_t width, std::uint32_t height) noexcept {
    constexpr std::uint64_t triangles_per_pixel = 3;
    const auto pixels = static_cast<std::uint64_t>(width) * height;
    // Divide rounding up instead of multiplying a potentially 64-bit area.
    return triangles <= 2'000'000ULL || (triangles - 1U) / triangles_per_pixel < pixels;
}

// The depth pyramid and its resulting visibility counts each arrive after
// a frame fence. Keep early Z through that round trip after a count spike.
// Count rendered frames, since a stationary view can reuse one result forever.
[[nodiscard]] constexpr std::uint32_t clustered_prepass_window(
    std::uint32_t remaining, bool fits, std::uint32_t frames_in_flight) noexcept {
    if (fits) return 1U + 2U * frames_in_flight;
    return remaining ? remaining - 1U : 0U;
}

[[nodiscard]] constexpr std::string_view to_token(DepthPrepass mode) noexcept {
    switch (mode) {
    case DepthPrepass::off: return "off";
    case DepthPrepass::partial: return "partial";
    case DepthPrepass::full: return "full";
    case DepthPrepass::automatic: return "auto";
    }
    return "unknown";
}

[[nodiscard]] constexpr std::optional<DepthPrepass> parse_depth_prepass(
    std::string_view value) noexcept {
    if (value == "off") return DepthPrepass::off;
    if (value == "partial") return DepthPrepass::partial;
    if (value == "full") return DepthPrepass::full;
    if (value == "auto") return DepthPrepass::automatic;
    return std::nullopt;
}

} // namespace nane
