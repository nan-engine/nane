#pragma once

#include "scene_document.hpp"
#include "object_lod_fields_json.hpp"
#include "vegetation_layer.hpp"
#include <nlohmann/json.hpp>

namespace nane {

inline bool valid_placement_key(PlacementId id) noexcept {
    const auto candidate = static_cast<std::uint32_t>(id) >> 10U;
    return (id >> 32U) < max_scene_nodes && candidate > 0 && candidate <= max_vegetation_candidates &&
           (id & 1023U) <= 512U;
}

inline bool write_object_lods(nlohmann::json& encoded, const SceneNode& node) {
    if (node.lod) {
        if (!node.lod->valid()) return false;
        encoded["lod"] = encode_object_lod(*node.lod);
    }
    if (!node.placement_lods) return true;
    if (node.placement_lods->size() > max_scene_nodes ||
        (node.kind != SceneNodeKind::vegetation_layer && node.kind != SceneNodeKind::vegetation_preset)) return false;
    PlacementId previous = 0;
    for (const auto& [id, lod] : *node.placement_lods) {
        if (!valid_placement_key(id) || id <= previous || !lod.valid()) return false;
        encoded["placement_lods"].push_back({{"id", id}, {"lod", encode_object_lod(lod)}});
        previous = id;
    }
    return true;
}

inline bool read_object_lods(const nlohmann::json& encoded, SceneNode& node) {
    if (const auto it = encoded.find("lod"); it != encoded.end() && !decode_object_lod(*it, node.lod.emplace())) return false;
    const auto entries = encoded.find("placement_lods");
    if (entries == encoded.end()) return true;
    if (!entries->is_array() || entries->size() > max_scene_nodes ||
        (node.kind != SceneNodeKind::vegetation_layer && node.kind != SceneNodeKind::vegetation_preset)) return false;
    std::vector<PlacementLod> overrides;
    overrides.reserve(entries->size());
    for (const auto& item : *entries) {
        if (!item.contains("id") || !item["id"].is_number_unsigned() || !item.contains("lod")) return false;
        PlacementLod entry{item["id"].get<PlacementId>()};
        if (!valid_placement_key(entry.id) || !decode_object_lod(item["lod"], entry.lod)) return false;
        overrides.push_back(entry);
    }
    std::ranges::sort(overrides, {}, &PlacementLod::id);
    if (std::ranges::adjacent_find(overrides, {}, &PlacementLod::id) != overrides.end()) return false;
    if (!overrides.empty()) node.placement_lods = std::make_shared<const std::vector<PlacementLod>>(std::move(overrides));
    return true;
}

} // namespace nane
