#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace nane {
struct ProjectInspection;

struct DevAssetTree {
    bool checked{};
    std::uint64_t loose_count{};
    std::vector<std::string> examples;
    std::string diagnostic;
};

// Cold path only. A valid mounted catalog says nothing about physical exports.
[[nodiscard]] DevAssetTree inspect_dev_asset_tree(const ProjectInspection& project);
[[nodiscard]] DevAssetTree inspect_binary_asset_tree(const std::filesystem::path& assets);

// For tools that write loose files, before creating or replacing any output.
[[nodiscard]] std::string loose_asset_output_error(const std::filesystem::path& output);
// Check the actual files a paired Studio commit would move into live assets/.
[[nodiscard]] std::string staged_asset_output_error(const std::filesystem::path& staging,
                                                    std::span<const std::filesystem::path> entries);
}
