#pragma once
#include "asset_vfs.hpp"
#include <nlohmann/json_fwd.hpp>

namespace nane {
bool binary_store(const std::filesystem::path& project);
std::shared_ptr<AssetVfs> binary_view(const std::filesystem::path& assets);
bool store_document(const std::filesystem::path& file, nlohmann::json doc, std::string& error);
bool erase_document(const std::filesystem::path& file, std::string& error);
bool import_binary_assets(const std::filesystem::path& project, const std::filesystem::path& staging_assets,
                          std::string& error);
}
