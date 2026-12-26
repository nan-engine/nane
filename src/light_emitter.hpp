#pragma once

#include "punctual_light.hpp"
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>

namespace nane {

// A finite emitter is sampled in local XY. Every sample uses the same
// photometric profile, GI and shadow policy. Total on-axis energy is fixed.
struct LightEmitter {
    enum class Shape { single, line, rectangle, disk, ring };
    Shape shape{};
    float width = 1.F, height = 1.F;
    unsigned columns = 1, rows = 1;
    float shadow_near = 0.F;
    float density = 0.F;
    unsigned profile = 0;
    float initial_gain = 1.F;

    [[nodiscard]] bool valid() const noexcept {
        return initial_gain >= 0.F && initial_gain <= 1.F &&
               profile <= GpuPunctualLight::max_profile && shape >= Shape::single && shape <= Shape::ring &&
               width >= .001F && width <= 1000.F && height >= .001F && height <= 1000.F &&
               shadow_near >= 0.F && shadow_near <= 500.F && density >= 0.F && density <= .25F &&
               columns && columns <= maximum_local_lights && rows && rows <= maximum_local_lights &&
               count() <= maximum_local_lights;
    }

    [[nodiscard]] unsigned count() const noexcept {
        if (shape == Shape::single) return 1;
        return shape == Shape::line || shape == Shape::ring ? columns : columns * rows;
    }

    [[nodiscard]] glm::vec2 offset(unsigned i) const noexcept {
        if (shape == Shape::single) return {};
        const float u = (float(i % columns) + .5F) / float(columns);
        const float v = (float(i / columns) + .5F) / float(rows);
        if (shape == Shape::line) return {(u - .5F) * width, 0.F};
        if (shape == Shape::rectangle) return {(u - .5F) * width, (v - .5F) * height};
        const float a = 2.F * std::numbers::pi_v<float> * (columns == 1 ? v : u);
        // Equal area annuli. A single sample represents the centre of the disk.
        const float r = shape == Shape::ring ? .5F : count() == 1 ? 0.F : .5F * std::sqrt(v);
        return {r * width * std::cos(a), r * height * std::sin(a)};
    }

    // Call after validating the emitter and packing its origin once.
    [[nodiscard]] GpuPunctualLight sample(GpuPunctualLight light, const glm::mat4& world,
                                           glm::vec2 local, std::uint8_t scattering) const noexcept {
        if (profile) {
            const auto tag = light.direction_type.w;
            light.direction_type.w = GpuPunctualLight::type_tag(tag > .5F, tag >= 0.F && tag <= 1.F, scattering, profile);
        }
        light.color_intensity.w /= float(count());
        light.spot_scale_offset.z += density;
        if (light.spot_scale_offset.w > 0 && shadow_near > 0)
            light.spot_scale_offset.x = std::clamp(shadow_near, .001F, .5F * light.position_range.w);
        const glm::vec3 p = world * glm::vec4(local, 0.F, 1.F);
        light.position_range = glm::vec4(p, light.position_range.w);
        return light;
    }
};

struct RuntimeEmitter {
    PunctualLight light{};
    PunctualLightType type = PunctualLightType::point;
    glm::mat4 world{1.F};
    LightEmitter emitter{};
};

inline constexpr auto light_emitter_type = "nane.emitter";

[[nodiscard]] bool read_light_emitter(const nlohmann::json& data, LightEmitter& out);
} // namespace nane
