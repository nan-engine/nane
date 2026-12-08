#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace nane {

// One static coastal patch. Samples follow world +X, then +Z, at both endpoints.
// The two vec4 header slots and packed centimetres are shared with ocean.frag.
struct alignas(16) OceanBathymetry {
    static constexpr std::size_t side = 64;
    std::array<float, 2> origin_xz{};
    std::array<float, 2> size_xz{};
    float datum_y{};
    std::array<float, 3> padding{};
    std::array<std::int16_t, side * side> samples_cm{};

    [[nodiscard]] bool valid() const noexcept {
        return std::isfinite(origin_xz[0]) && std::isfinite(origin_xz[1]) &&
            std::isfinite(datum_y) && size_xz[0] >= 0.01F && size_xz[0] <= 1000000.F &&
            size_xz[1] >= 0.01F && size_xz[1] <= 1000000.F;
    }
};
static_assert(std::endian::native == std::endian::little);
static_assert(offsetof(OceanBathymetry, samples_cm) == 32 && sizeof(OceanBathymetry) == 8224);

} // namespace nane
