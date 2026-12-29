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
// A package owns exactly the cooked outputs of its last successful import.
// An empty previous revision creates a package and cannot overwrite any asset.
struct BinaryPackageUpdate {
    std::string entry, previous, revision;
};
std::string binary_package_revision(const AssetVfs& view, std::string_view entry);
bool publish_binary_package(const std::filesystem::path& project, const std::filesystem::path& staging_assets,
                            const BinaryPackageUpdate& update, std::string& error);
}
