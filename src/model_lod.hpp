#pragma once
#include "cooked_model_asset.hpp"
#include "cooked_texture_asset.hpp"
#include <span>
namespace nane {
[[nodiscard]] std::optional<CookedTextureAsset> load_model_texture_rgba(
    const std::optional<std::filesystem::path>& reference, const std::filesystem::path& asset_root);
[[nodiscard]] std::optional<CookedTextureAsset> load_foliage_opacity(
    const CookedModelMaterial& material, const std::filesystem::path& asset_root);
[[nodiscard]] float append_cluster_crown(CookedModelAsset& model, const CookedModelMaterial& material,
    const std::optional<CookedTextureAsset>& opacity, std::span<const unsigned> base_indices,
    glm::vec3 low, glm::vec3 high, std::size_t remaining_indices, std::size_t proxy_indices);

enum class ModelLodUvPolicy { standard, preserve_mapping };

// Cold asset-preparation step, also usable by the background loader. Position,
// normal/UV seams and submesh borders are preserved; vertices are shared.
void prepare_model_lods(CookedModelAsset &model, const std::filesystem::path& asset_root = {},
                        ModelLodUvPolicy uv_policy = ModelLodUvPolicy::standard);
// Lossless cold-path indexing/cache preparation. Coarse LOD vertices are packed
// first so the frequently drawn distant instances fetch a compact working set.
void optimize_model_geometry(CookedModelAsset &model);
// Source vertex for each compacted tuple. The cooker permutes unsanitized wire
// weights the same way so that the game still normalizes exactly once.
void optimize_model_geometry(CookedModelAsset &model,std::vector<unsigned>& source_vertices);
// Cold preparation of LOD1..LOD5. Legacy two-reference assets get a generated
// fourth level from LOD2. Names map materials to LOD0; absent materials have a
// finite error and an empty range, distinguishing authored removal from no LOD.
// Each supplied model uses the same local coordinate system as LOD0.
void prepare_authored_model_lods(CookedModelAsset &model,
                                std::span<const CookedModelAsset> levels,
                                std::size_t maximum_geometry_bytes,
                                const std::filesystem::path& asset_root = {});
} // namespace nane
