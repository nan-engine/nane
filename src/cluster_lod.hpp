#pragma once

#include "cooked_model_asset.hpp"
#include <glm/vec4.hpp>
#include <vector>

namespace nane {

// Preorder threads the tree: accepting or rejecting a node skips its descendants.
// xyz is the local bounds, w is accumulated object-space error (extent.w is unused).
struct alignas(16) ClusterLodNode {
    glm::vec4 center_error{}, extent{};
    std::uint32_t first_index{}, index_count{}, end{}, leaves{};
};
static_assert(sizeof(ClusterLodNode) == 48 && offsetof(ClusterLodNode, first_index) == 32);

using ClusterLodForest = std::vector<std::vector<ClusterLodNode>>;
// Only selected sections get an additional, independently cullable representation.
// All original indices, vertex IDs, material boundaries and LODs stay intact.
struct ClusterLodBuild {
    std::uint32_t minimum_triangles{};
    bool include_masked = true;
};
[[nodiscard]] bool cluster_lod_surface(const CookedModelMaterial& material) noexcept;
[[nodiscard]] ClusterLodForest prepare_cluster_lod(CookedModelAsset& model,
    const std::filesystem::path& asset_root = {}, ClusterLodBuild policy = {});

} // namespace nane
