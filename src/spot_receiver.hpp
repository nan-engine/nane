#pragma once

#include "spot_depth_cache.hpp"
#include <glm/mat4x4.hpp>

namespace nane {

// Only for tiles regenerated every frame. Stationary snapshots must survive a
// camera turn, so their casters are never restricted to the current view.
struct SpotReceiver {
    // Plane offsets are relative to the light. The light and every potentially
    // visible receiver lie in all five half spaces, as does their entire segment.
    std::array<glm::vec4, 5> planes{};
    SpotRegion region{};
    bool restricted = false;

    [[nodiscard]] bool accepts(const Bounds& box, glm::vec3 origin) const noexcept {
        if (!restricted) return true;
        const auto d = box.center - origin;
        for (const auto& plane : planes) {
            const auto n = glm::vec3(plane);
            if (glm::dot(n, d) + plane.w + glm::dot(glm::abs(n), box.extent) < 0.F) return false;
        }
        return true;
    }
};

inline SpotReceiver spot_receiver(const SpotShadowSet::Light& lamp, unsigned edge,
                                  const glm::mat4& view, glm::vec2 scale,
                                  glm::vec2 inverse_extent) noexcept {
    SpotReceiver result{};
    result.region = {0U, 0U, edge, edge};
    if (!edge || !(lamp.position_range.w > 0.F) || !(lamp.slope > 0.F) ||
        !(std::abs(scale.x) > 0.F && std::abs(scale.y) > 0.F)) return result;

    // The unjittered projection is shared with clustered lighting. Expand the
    // sides for subpixel projection offsets and roundoff at the screen edges.
    const auto rows = glm::transpose(view);
    const auto forward = -rows[2];
    const auto size = glm::abs(scale) / (glm::vec2(1.F) + 8.F * inverse_extent);
    const std::array sides{forward + size.x * rows[0], forward - size.x * rows[0],
                           forward + size.y * rows[1], forward - size.y * rows[1], forward};
    const float range = lamp.position_range.w;
    const auto pos = glm::vec4(glm::vec3(lamp.position_range), 1.F);
    const float inv_len = 1.F / std::sqrt(1.F + lamp.slope * lamp.slope);
    const float sin_angle = lamp.slope * inv_len;
    auto lo = glm::vec2(-1.F), hi = glm::vec2(1.F);
    result.restricted = true;
    for (unsigned i = 0; i < sides.size(); ++i) {
        const auto& side = sides[i];
        auto normal = glm::vec3(side);
        const float length = glm::length(normal);
        const float rounding = 0.002F * length + 2.e-6F * glm::dot(glm::abs(side), glm::abs(pos));
        const float distance = glm::dot(side, pos) + rounding;
        const float axial = glm::dot(normal, lamp.axis);
        const float radial = glm::length(normal - axial * lamp.axis);
        const float reach = axial >= inv_len * length ? length
            : std::max(0.F, axial * inv_len + radial * sin_angle);
        if (distance + range * reach < 0.F) {
            result.region = {};
            return result;
        }

        if (distance < 0.F) {
            // The lamp lies outside this plane. In lamp space a receiver is
            // origin + z*(axis + slope*(u*right + v*up)), where z <= range.
            // Use that upper bound to cut away directions that never enter.
            normal += (distance / range) * lamp.axis;
            const float a = glm::dot(normal, lamp.axis);
            const auto b = lamp.slope * glm::vec2(glm::dot(normal, lamp.right), glm::dot(normal, lamp.up));
            const auto bound = -glm::vec2(a) - glm::abs(glm::vec2(b.y, b.x));
            for (int k = 0; k < 2; ++k) {
                if (b[k] > 1.e-6F) lo[k] = std::max(lo[k], bound[k] / b[k]);
                if (b[k] < -1.e-6F) hi[k] = std::min(hi[k], bound[k] / b[k]);
            }
        }
        // Include neighbouring caster rays used by the tent filter, PCF and
        // the edge clamp. Four texels in either axis exceed their support.
        const float guard = 8.F * lamp.slope * range / float(edge) *
            (std::abs(glm::dot(normal, lamp.right)) + std::abs(glm::dot(normal, lamp.up)));
        result.planes[i] = glm::vec4(normal, std::max(0.F, distance) + guard + rounding);
    }
    const auto pixel = [edge](float v, float pad) {
        return static_cast<unsigned>(std::clamp((v + 1.F) * (0.5F * float(edge)) + pad, 0.F, float(edge)));
    };
    result.region = {pixel(lo.x, -4.F), pixel(lo.y, -4.F), pixel(hi.x, 5.F), pixel(hi.y, 5.F)};
    return result;
}

} // namespace nane
