#pragma once

#include "object_lod.hpp"
#include <nlohmann/json.hpp>

namespace nane {

inline nlohmann::json encode_object_lod(const ObjectLod& lod) {
    nlohmann::json result{{"detail_scale", lod.detail_scale}, {"max_level", lod.max_level},
                          {"impostor_scale", lod.impostor_scale}};
    if (lod.fade) result["fade"] = to_token(*lod.fade);
    if (lod.fade_seconds) result["fade_seconds"] = *lod.fade_seconds;
    return result;
}

inline bool decode_object_lod(const nlohmann::json& j, ObjectLod& lod) {
    if (!j.is_object()) return false;
    if (const auto it = j.find("max_level"); it != j.end()) {
        if (!it->is_number_unsigned() || it->get<std::uint64_t>() >= model_lod_count) return false;
        lod.max_level = it->get<unsigned>();
    }
    for (auto [name, dst] : {std::pair{"detail_scale", &lod.detail_scale}, {"impostor_scale", &lod.impostor_scale}}) {
        if (const auto it = j.find(name); it != j.end()) {
            if (!it->is_number()) return false;
            *dst = it->get<float>();
        }
    }
    if (const auto it = j.find("fade"); it != j.end()) {
        if (!it->is_string()) return false;
        const auto& token = it->get_ref<const std::string&>();
        if (token == "inherit") lod.fade.reset();
        else if (!(lod.fade = parse_lod_fade_pattern(token))) return false;
    }
    if (const auto it = j.find("fade_seconds"); it != j.end()) {
        if (!it->is_number()) return false;
        lod.fade_seconds = it->get<float>();
    }
    return lod.valid();
}

} // namespace nane
