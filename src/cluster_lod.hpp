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
// Replaces authored coarse ranges with cluster proxies. LOD0 stays contiguous for
// collision, GI and full-detail tools. Nodes never cross a material boundary.
[[nodiscard]] ClusterLodForest prepare_cluster_lod(CookedModelAsset& model, const std::filesystem::path& asset_root = {});

} // namespace nane
