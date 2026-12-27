#pragma once
#include "asset_vfs.hpp"
#include "cooked_model_asset.hpp"
#include <nlohmann/json_fwd.hpp>

namespace nane {
AssetBytes bake_collision(const CookedModelCollision&);
CookedModelCollision decode_collision(std::span<const std::uint8_t> bytes);
void rebuild_prepared_collision(CookedModelAsset& model,const nlohmann::json& metadata);
}
