#pragma once
#include "asset_preparation.hpp"
#include "asset_vfs.hpp"
namespace nane {
// Offline index-only levels for a model that has only its primary mesh.
// Each error is a lower bound in model space, including animation clearance.
struct IndexLodPolicy {
    std::array<float, model_lod_count> min_error{};
    float min_reduction{};
};
inline constexpr std::string_view index_lod_suffix = ".nanelod";
[[nodiscard]] AssetBytes bake_index_lods(const CookedModelAsset& model, const std::filesystem::path& root,
                                         const IndexLodPolicy& policy);
[[nodiscard]] bool apply_index_lods(CookedModelAsset& model, std::span<const std::uint8_t> data);
[[nodiscard]] bool load_index_lods(const PreparedModel& entry, CookedModelAsset& model);

inline constexpr std::string_view cluster_lod_suffix = ".nanecluster";
[[nodiscard]] AssetBytes bake_cluster_lods(const CookedModelAsset& source, const std::filesystem::path& root,
                                           ClusterLodBuild policy = {});
// Validate the same cut invariants for decoded supplements and in-memory previews.
void validate_cluster_tree(std::span<const ClusterLodNode> tree, const CookedModelSubmesh& part,
                           std::size_t index_count);
// A stale source binding leaves the indexed model and its other levels untouched.
[[nodiscard]] bool apply_cluster_lods(CookedModelAsset& model, ClusterLodForest& forest,
                                      std::span<const std::uint8_t> data);

[[nodiscard]] AssetBytes bake_topology(CookedModelAsset& model,const std::filesystem::path& root,
                                       bool clusters,MeshShaderMode mode, ClusterLodBuild policy = {});
[[nodiscard]] bool load_cluster_topology(PreparedModel& entry,CookedModelAsset& model);
[[nodiscard]] bool load_meshlet_topology(PreparedModel& entry,const CookedModelAsset& model,MeshShaderMode mode);
}
