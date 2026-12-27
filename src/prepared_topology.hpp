#pragma once
#include "asset_preparation.hpp"
#include "asset_vfs.hpp"
namespace nane {
[[nodiscard]] AssetBytes bake_topology(CookedModelAsset& model,const std::filesystem::path& root,
                                       bool clusters,MeshShaderMode mode);
[[nodiscard]] bool load_cluster_topology(PreparedModel& entry,CookedModelAsset& model);
[[nodiscard]] bool load_meshlet_topology(PreparedModel& entry,const CookedModelAsset& model,MeshShaderMode mode);
}
