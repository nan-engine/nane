#pragma once
#include "cooked_model_asset.hpp"

namespace nane {
struct BakedTreeViews {
    static constexpr int tile = 64, columns = 8, rows = 4;
    static constexpr int width = tile * columns, height = tile * rows;
    glm::vec3 center{}, radii{};
    static constexpr int light_tile = tile / 2, light_width = light_tile * columns, light_height = light_tile * rows;
    std::vector<std::uint8_t> rgba, normal_depth, surface;
};
[[nodiscard]] BakedTreeViews bake_tree_views(const CookedModelAsset& model, const std::filesystem::path& root);
} // namespace nane
