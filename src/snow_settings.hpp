#pragma once

#include <array>
#include <cmath>

namespace nane {

// Horizontal bed in world metres. Depth is measured up from center.y.
struct SnowSurfaceSettings {
    bool enabled = false;
    std::array<float, 3> center{};
    std::array<float, 2> size{14.0F, 10.5F};
    float depth = 0.20F;
    friend bool operator==(const SnowSurfaceSettings&, const SnowSurfaceSettings&) = default;

    [[nodiscard]] bool valid() const noexcept {
        for (const float x : center) if (!(std::abs(x) <= 100000.0F)) return false;
        for (const float x : size) if (!(x >= 2.0F && x <= 32.0F)) return false;
        return depth >= 0.02F && depth <= 1.0F;
    }
};
} // namespace nane
