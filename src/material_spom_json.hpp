#pragma once

#include "cooked_model_asset.hpp"

#include <nlohmann/json.hpp>

namespace nane {

// The legacy block keeps its enable semantics, including maximum_factor == 1.
// New materials only need a height map and an SPOM block.
[[nodiscard]] inline std::optional<MaterialTessellation> read_material_spom(const nlohmann::json& material) {
    const auto spom = material.find("spom");
    const auto tessellation = material.find("tessellation");
    const bool legacy = tessellation != material.end();
    if (legacy == (spom != material.end())) return std::nullopt;
    const auto& block = legacy ? *tessellation : *spom;
    if (!block.is_object()) return std::nullopt;
    MaterialTessellation settings{};
    settings.enabled_flag = 1U;
    const auto number = [&](const char* key, float lo, float hi, float& out, bool required = false) {
        const auto it = block.find(key);
        if (it == block.end()) return !required;
        if (!it->is_number()) return false;
        const auto value = it->get<double>();
        if (!(value >= lo && value <= hi)) return false;
        out = static_cast<float>(value);
        return true;
    };
    const auto flag = [&](const char* key, std::uint32_t& out) {
        const auto it = block.find(key);
        if (it == block.end()) return true;
        if (!it->is_boolean()) return false;
        out = it->get<bool>() ? 1U : 0U;
        return true;
    };
    if (!flag("enabled", settings.enabled_flag) || !flag("up_facing_only", settings.up_facing_only) ||
        !number("displacement_scale", 0.F, 10000.F, settings.displacement_scale, legacy) ||
        !number("displacement_center", 0.F, 1.F, settings.displacement_center, legacy) ||
        !number("normal_threshold", -1.F, 1.F, settings.normal_threshold) ||
        !number("uv_edge_fade", 0.F, .5F, settings.uv_edge_fade)) return std::nullopt;
    if (legacy && (!number("target_edge_pixels", 1.F, 1024.F, settings.target_edge_pixels, true) ||
                   !number("maximum_factor", 1.F, 64.F, settings.maximum_factor, true))) return std::nullopt;
    if (const auto it = block.find("max_steps"); it != block.end()) {
        if (!it->is_number_integer() || *it < 4 || *it > 64) return std::nullopt;
        settings.max_steps = it->get<std::uint32_t>();
    }
    return settings;
}

} // namespace nane
