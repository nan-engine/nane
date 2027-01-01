#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace nane {
// Half-open texel bounds relative to the origin of a shadow tile.
struct ShadowRegion {
    unsigned left{}, top{}, right{}, bottom{};
    bool empty() const noexcept { return left >= right || top >= bottom; }
    bool contains(ShadowRegion b) const noexcept {
        return left <= b.left && top <= b.top && right >= b.right && bottom >= b.bottom;
    }
    bool intersects(ShadowRegion b) const noexcept {
        return !b.empty() && left < b.right && b.left < right && top < b.bottom && b.top < bottom;
    }
    void include(ShadowRegion b) noexcept {
        if (b.empty()) return;
        if (empty()) { *this = b; return; }
        left = std::min(left,b.left); top = std::min(top,b.top);
        right = std::max(right,b.right); bottom = std::max(bottom,b.bottom);
    }
    bool near_or_overlaps(ShadowRegion b, unsigned pad) const noexcept {
        if (empty() || b.empty()) return false;
        const unsigned r_pad = right + pad;
        const unsigned b_pad = bottom + pad;
        const unsigned br_pad = b.right + pad;
        const unsigned bb_pad = b.bottom + pad;
        return left <= br_pad && b.left <= r_pad && top <= bb_pad && b.top <= b_pad;
    }
    std::uint64_t area() const noexcept {
        return empty() ? 0ULL : std::uint64_t(right - left) * std::uint64_t(bottom - top);
    }
};

// Only a replacement on a regular clock step starts with partial coverage.
// Reusing that projection after a camera turn, a particle burst or a render
// size change may require additional texels. Expand once to the entire tile
// before visibility, so both the cull and the copy consume valid depths.
[[nodiscard]] inline bool prepare_rigid_shadow_region(
    ShadowRegion& coverage, ShadowRegion requested, unsigned tile, bool valid, bool clock_refresh) noexcept {
    const ShadowRegion full{0U, 0U, tile, tile};
    const bool bounded = !requested.empty() && full.contains(requested);
    if (valid && full.contains(coverage) && coverage.contains(bounded ? requested : full)) return false;
    coverage = !valid && clock_refresh && bounded ? requested : full;
    return true;
}

struct ShadowCascadeUpdate {
    std::uint32_t mask{};  // Cascades to refresh in this frame slot.
    std::uint32_t reuse{}; // Cascades using rigid depth, including first population.

    // Coverage describes where moving casters were tested. Even a complete
    // rigid copy (or a clean tile with no copy) can omit a stationary actor
    // just outside the previous receiver, until the camera turns towards it.
    void record_coverage(std::array<ShadowRegion, 4>& live,
                         const std::array<ShadowRegion, 4>& receivers, ShadowRegion full) const noexcept {
        for (unsigned c = 0; c < live.size(); ++c) {
            const auto bit = 1U << c;
            if (mask & bit) live.at(c) = (reuse & bit) ? receivers.at(c) : full;
        }
    }
};

} // namespace nane
