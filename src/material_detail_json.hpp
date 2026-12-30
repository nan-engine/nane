#pragma once

#include "cooked_model_asset.hpp"
#include <algorithm>
#include <nlohmann/json.hpp>

namespace nane {

// The runtime can obtain the map from a model binding instead of textures.detail.
[[nodiscard]] inline std::optional<MaterialDetail> read_material_detail(const nlohmann::json& material) {
    const auto block = material.find("detail");
    if (block == material.end() || !block->is_object()) return {};
    const auto number = [&](const char* key, double lo, double hi, float& out) {
        const auto it = block->find(key);
        if (it == block->end() || !it->is_number()) return false;
        const double value = it->get<double>();
        if (!(value >= lo && value <= hi)) return false;
        out = static_cast<float>(value);
        return true;
    };
    MaterialDetail detail;
    if (!number("repeats_u", 1.e-6, 1.e6, detail.repeats.x) ||
        !number("repeats_v", 1.e-6, 1.e6, detail.repeats.y) ||
        !number("normal_strength", 0, 1, detail.normal_strength) ||
        !number("brightness_strength", 0, 1, detail.brightness_strength) ||
        !number("roughness_strength", 0, 1, detail.roughness_strength)) return {};
    return detail;
}

inline nlohmann::json material_detail_json(const MaterialDetail& detail) {
    return {{"repeats_u", std::max(1.e-6, double(detail.repeats.x))},
            {"repeats_v", std::max(1.e-6, double(detail.repeats.y))},
            {"normal_strength", detail.normal_strength}, {"brightness_strength", detail.brightness_strength},
            {"roughness_strength", detail.roughness_strength}};
}
} // namespace nane
