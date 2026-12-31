#include "dev_asset_tree.hpp"
#include "binary_store.hpp"
#include "native_asset_path.hpp"
#include "project_system.hpp"

#include <algorithm>
#include <stdexcept>
#include <string_view>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nane {
namespace {
namespace fs = std::filesystem;
constexpr std::size_t example_limit = 12;
constexpr auto guidance =
    " Dev V2 reads typed records from assets/store.nane. Loose files do not update the VFS, even when "
    "the logical name ends in .json. Keep sources outside assets/. Use store_document for documents, "
    "import_binary_assets for new assets or publish_binary_package for versioned packages "
    "from .nane/work/import-<id>/assets. "
    "Verify the published data before moving any originals. During migration use the verified Retire step.";

std::string lower_ascii(std::string text) noexcept {
    for (char& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}

bool loose_asset(const fs::path& relative) {
    // Match the import and migration formats. Arbitrary license text, external
    // authoring projects, SPIR-V, store segments and transaction files can coexist.
    const auto name = lower_ascii(content_name(relative));
    if (name.starts_with("saves/") && name.ends_with(".nanesave.json")) return false;
    constexpr std::string_view extensions[]{
        ".json", ".nanecanvas", ".nanemesh", ".naneskin", ".nanemorph", ".naneanim", ".nanetex",
        ".nanecollision", ".nanetopology", ".nanecluster", ".nanemeshlets", ".nanelod",
        ".bin", ".rgba8", ".png", ".jpg", ".jpeg", ".pgm",
        ".tga", ".hdr", ".bmp", ".dds", ".ktx", ".ktx2", ".exr", ".webp", ".tif", ".tiff",
        ".wav", ".ogg", ".flac", ".mp3", ".fbx", ".obj", ".gltf", ".glb", ".dae", ".ply", ".stl", ".3ds"
    };
    return std::ranges::any_of(extensions, [&](auto ext) { return name.ends_with(ext); });
}

void require_plain(const fs::path& path) {
#ifdef _WIN32
    const auto flags = GetFileAttributesW(path.c_str());
    if (flags == INVALID_FILE_ATTRIBUTES || (flags & FILE_ATTRIBUTE_REPARSE_POINT))
#else
    if (fs::is_symlink(fs::symlink_status(path)))
#endif
        throw std::runtime_error("Linked or inaccessible path " + content_name(path));
}
}

DevAssetTree inspect_dev_asset_tree(const ProjectInspection& project) {
    if (project.manifest.storage != StorageMode::dev || !binary_store(project.project_directory)) return {};
    return inspect_binary_asset_tree(project.assets_directory);
}

DevAssetTree inspect_binary_asset_tree(const fs::path& directory) {
    DevAssetTree result;
    try {
        const auto assets = extended_windows_path(directory);
        require_plain(assets);
        for (const auto& item : fs::recursive_directory_iterator(assets)) {
            require_plain(item.path()); // Reject junctions before the iterator can descend.
            if (!item.is_regular_file()) continue;
            const auto relative = item.path().lexically_relative(assets);
            if (!loose_asset(relative)) continue;
            ++result.loose_count;
            auto path = "assets/" + content_name(relative);
            auto& examples = result.examples;
            if (examples.size() == example_limit && path >= examples.back()) continue;
            examples.insert(std::ranges::lower_bound(examples, path), std::move(path));
            if (examples.size() > example_limit) examples.pop_back();
        }
        result.checked = true;
        if (result.loose_count) {
            result.diagnostic = "NANE_DEV_LOOSE_ASSETS: found " + std::to_string(result.loose_count) +
                " physical asset file(s) under " + content_name(directory) + "." + guidance;
            for (const auto& path : result.examples) result.diagnostic += "\n  " + path;
            if (result.loose_count > result.examples.size())
                result.diagnostic += "\n  ... and " + std::to_string(result.loose_count - result.examples.size()) + " more";
        }
    } catch (const std::exception& ex) {
        result.diagnostic = "NANE_DEV_ASSET_SCAN_FAILED: cannot inspect " +
            content_name(directory) + " (" + ex.what() + ")";
    }
    return result;
}

std::string loose_asset_output_error(const fs::path& output) {
    try {
        const auto path = fs::weakly_canonical(fs::absolute(output));
        for (auto dir = path; dir.has_relative_path(); dir = dir.parent_path()) {
            if (lower_ascii(content_name(dir.filename())) != "assets" || !binary_store(dir.parent_path())) continue;
            ProjectManifest manifest;
            std::string error;
            if (!load_project_manifest(dir.parent_path() / project_manifest_filename, manifest, error)) return error;
            if (manifest.storage == StorageMode::dev)
                return "NANE_DEV_LOOSE_ASSETS: refusing loose output at " + content_name(path) + "." + guidance;
        }
        return {};
    } catch (const std::exception& ex) {
        return "Cannot check asset destination " + content_name(output) + " (" + ex.what() + ")";
    }
}

std::string staged_asset_output_error(const fs::path& staging, std::span<const fs::path> entries) {
    try {
        const auto base = extended_windows_path(staging);
        const auto check = [&](const fs::path& path) {
            require_plain(path);
            const auto name = path.lexically_relative(base);
            if (fs::is_regular_file(path) && loose_asset(name))
                throw std::runtime_error("NANE_DEV_LOOSE_ASSETS: refusing Studio output assets/" +
                    content_name(name) + ". Put game assets in runtime_root(), keep editable sources archived." + guidance);
        };
        for (const auto& relative : entries) {
            const auto normalized = relative.lexically_normal();
            const auto name = lower_ascii(content_name(normalized));
            if (name == "store.nane" || name.starts_with("store.nane/"))
                return "NANE_DEV_LOOSE_ASSETS: reserved Studio destination assets/" + content_name(relative) + "." + guidance;
            const auto entry = (base / normalized).make_preferred();
            check(entry);
            if (fs::is_directory(entry))
                for (const auto& file : fs::recursive_directory_iterator(entry)) check(file.path());
        }
        return {};
    } catch (const std::exception& ex) {
        return ex.what();
    }
}
}
