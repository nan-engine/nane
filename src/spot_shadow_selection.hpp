#pragma once

#include "punctual_light.hpp"
#include <glm/geometric.hpp>
#include <algorithm>
#include <array>
#include <bitset>
#include <cassert>
#include <cmath>
#include <span>

namespace nane {

inline constexpr unsigned max_spot_atlas_slots = 128U;

// Per-draw recording budgets for the combined scene geometry, independent of
// the number of requested views. Keep only the selected projections.
struct SpotShadowSet {
    static constexpr unsigned max_parts = 4096, max_triangles = 4 * 1024 * 1024;
    struct Light {
        unsigned index{};
        glm::vec4 position_range{};
        float slope{};
        glm::vec3 axis{0,-1,0}, right{1,0,0}, up{0,0,1};

        // Keep the original XZ projection for downlights. The same basis is
        // used in spot_depth.glsl for depth generation and receiver lookup.
        void orient(glm::vec3 direction) noexcept {
            axis = direction;
            const auto reference = std::abs(axis.z)<.95F ? glm::vec3(0,0,1) : glm::vec3(0,1,0);
            right = glm::normalize(glm::cross(reference, axis));
            up = glm::cross(axis, right);
        }
        bool same_projection(const Light& other) const noexcept {
            return index == other.index && position_range == other.position_range &&
                   slope == other.slope && axis == other.axis;
        }
    };
    std::array<Light, max_spot_atlas_slots> lights{};
    unsigned count = 0;

    bool same_layers(const SpotShadowSet& other) const noexcept {
        if (count != other.count) return false;
        for (unsigned i = 0; i < count; ++i)
            if (lights[i].index != other.lights[i].index || lights[i].slope != other.lights[i].slope) return false;
        return true;
    }

    // Keep the inactive tail out of the per-frame copy.
    void assign(const SpotShadowSet& other) noexcept {
        count = other.count;
        std::copy_n(other.lights.begin(), count, lights.begin());
    }
};

// The backend only exposes active lights representable by its perspective
// projection. The project owns inclusion, priority and the requested count.
struct SpotShadowRequests {
    std::array<SpotShadowCandidate, maximum_local_lights> candidates{};
    std::array<std::uint32_t, maximum_local_lights> sources{};
    std::array<std::uint32_t, maximum_local_lights> indices{};
    SpotShadowSet selected{};

    // Preserve texture slots across priority changes without changing the set
    // requested by the project. A different order alone needs no new shadows.
    void retain_layers(const SpotShadowSet& previous) noexcept {
        const unsigned shared = std::min(previous.count, selected.count);
        for (unsigned i=0; i<selected.count; ++i) indices[selected.lights[i].index] = i;
        for (unsigned i=0; i<shared; ++i) {
            const auto id = previous.lights[i].index;
            const auto pos = indices[id];
            if (pos >= selected.count || selected.lights[pos].index != id || pos == i) continue;
            std::swap(selected.lights[pos],selected.lights[i]);
            indices[selected.lights[pos].index] = pos;
            indices[id] = i;
        }
    }

    void collect(SpotShadowSelector selector, std::span<const GpuPunctualLight> lights,
                 glm::vec3 eye, glm::vec3 forward, bool night, unsigned available_layers) noexcept {
        selected.count = 0;
        if (!available_layers || lights.size() > candidates.size()) return;
        unsigned count = 0;
        for (unsigned i = 0; i < lights.size(); ++i) {
            const auto& l = lights[i];
            const auto params = l.spot_scale_offset;
            if (l.direction_type.w <= .5F || params.x <= 0 ||
                l.color_intensity.w <= 0 || (!night && params.z > .5F)) continue;
            const float cosine = -params.y / params.x;
            if (!(cosine >= .35F && cosine <= .9999F)) continue;
            sources[count] = i;
            candidates[count++] = {glm::vec3(l.position_range), l.position_range.w,
                                   l.color_intensity.w, params.w == -2.F, params.z > .5F, l.profile_id()};
        }
        if (!count) return;
        const SpotShadowView view{eye, forward, night, std::span(candidates).first(count)};
        const auto output = std::span(indices).first(std::min({count, available_layers, max_spot_atlas_slots}));
        std::fill(output.begin(), output.end(), ~0U);
        std::size_t requested = 0;
        if (selector.select) requested = selector.select(selector.instance, selector.preview, view, output);
        else {
            // Ordinary authored lights work in an empty project. A registered
            // selector owns the complete decision, including an empty result.
            for (unsigned i=0; i<count && requested<output.size(); ++i)
                if (candidates[i].marked) output[requested++] = i;
        }
        if (requested > output.size()) return;
        std::bitset<maximum_local_lights> seen;
        for (const auto index : output.first(requested)) {
            if (index >= count || seen[index]) continue;
            seen[index] = true;
            const auto id = sources[index];
            const auto& source = lights[id];
            const float cosine = -source.spot_scale_offset.y / source.spot_scale_offset.x;
            assert(id < lights.size() && selected.count < selected.lights.size());
            auto& lamp = selected.lights[selected.count++];
            lamp = {id, source.position_range, std::sqrt(1.F - cosine * cosine) / cosine};
            lamp.orient(glm::vec3(source.direction_type));
        }
    }
};

} // namespace nane
