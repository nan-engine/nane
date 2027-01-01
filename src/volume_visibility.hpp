#pragma once

#include "punctual_light.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <glm/geometric.hpp>
#include <span>

namespace nane {

// The vertex stage bounds its *entire* projected proxy around the original
// light, including cone displacement, emitter glow and minimum physical size.
// A custom stage without a complete declaration always runs.
struct LightVolumeBounds {
    float minimum_metres{}, range_scale{}, padding_pixels{};

    [[nodiscard]] bool valid() const noexcept {
        return range_scale >= 1.F && minimum_metres >= 0.F && padding_pixels >= 0.F &&
               std::isfinite(minimum_metres) && std::isfinite(range_scale) && std::isfinite(padding_pixels);
    }
};

// Optional project point_volume.vert contract. Read the three float defaults
// once on load. Decorations precede types and constants in a SPIR-V module.
// A stripped declaration or another constant type cannot enable rejection.
[[nodiscard]] inline LightVolumeBounds light_volume_bounds(std::span<const std::uint32_t> code) noexcept {
    constexpr unsigned decorate = 71, spec_id = 1, type_float = 22, spec_constant = 50;
    constexpr unsigned first = 501; // metres, range multiplier, screen pixels
    std::array<unsigned, 3> ids{};
    std::array<float, 3> values{};
    unsigned float_type = 0, found = 0;
    for (std::size_t i = 5; i < code.size();) {
        const auto count = code[i] >> 16U;
        const auto op = code[i] & 0xffffU;
        if (!count || count > code.size() - i) return {};
        if (op == decorate && count == 4 && code[i + 2] == spec_id) {
            const auto slot = code[i + 3] - first;
            if (slot < ids.size()) {
                if (ids[slot] || !code[i + 1]) return {};
                ids[slot] = code[i + 1];
            }
        } else if (op == type_float && count == 3 && code[i + 2] == 32) {
            float_type = code[i + 1];
        } else if (op == spec_constant && count == 4 && float_type && code[i + 1] == float_type) {
            for (unsigned j = 0; j < ids.size(); ++j) {
                if (!ids[j] || ids[j] != code[i + 2]) continue;
                values[j] = std::bit_cast<float>(code[i + 3]);
                found |= 1U << j;
            }
        }
        i += count;
    }
    if (found != 7U || ids[0] == ids[1] || ids[1] == ids[2] || ids[0] == ids[2]) return {};
    const LightVolumeBounds bounds{values[0], values[1], values[2]};
    return bounds.valid() ? bounds : LightVolumeBounds{};
}

[[nodiscard]] inline bool light_volume_candidates(
    std::span<const GpuPunctualLight> lights, const glm::mat4& vp, glm::vec3 eye,
    float pixel_size_at_unit_distance, bool night, LightVolumeBounds bounds) noexcept {
    if (!bounds.valid() || !(pixel_size_at_unit_distance > 0.F)) return true;
    const auto scale = [&](int i) { return glm::length(glm::vec3{vp[0][i], vp[1][i], vp[2][i]}); };
    const float sx = scale(0), sy = scale(1), sw = std::max(scale(3), 1.F);
    if (!(sx > 0.F && sy > 0.F)) return true;
    const float origin = std::abs(eye.x) + std::abs(eye.y) + std::abs(eye.z);
    for (const auto& light : lights) {
        const auto& p = light.position_range;
        if ((!night && light.spot_scale_offset.z > .5F) ||
            light.color_intensity.w <= 0.F || p.w <= 0.F) continue;
        const glm::vec4 clip = vp * glm::vec4{p.x, p.y, p.z, 1.F};
        const float pixel = glm::distance(eye, glm::vec3{p}) * pixel_size_at_unit_distance;
        const float radius = std::max(bounds.minimum_metres, p.w * bounds.range_scale + bounds.padding_pixels * pixel);
        // Enclose the jittered clip-space rectangle before perspective divide.
        // The margin covers world-space cancellation and the shader's 1e-5 guard.
        const float size = origin + std::abs(p.x) + std::abs(p.y) + std::abs(p.z) + radius + 1.F;
        const float r = radius + 64.F * std::numeric_limits<float>::epsilon() * size + 1e-5F;
        const float back = clip.w + sw * r;
        if (back < 0.F || std::abs(clip.x) > back + sx * r || std::abs(clip.y) > back + sy * r) continue;
        return true;
    }
    return false;
}

} // namespace nane
