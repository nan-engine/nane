#pragma once

#include "asset_vfs.hpp"
#include "binary_store.hpp"

#include <nlohmann/json.hpp>
#include <optional>
#include <utility>

namespace nane::metadata_io {

// Standalone tools can read an authored document without a running game.
// A published runtime snapshot always takes precedence.
inline std::shared_ptr<AssetVfs> view(const std::filesystem::path& assets) {
    if (auto mount = mounted_assets(assets)) {
        if (mount->index().binary)
            if (auto pending = mount->pending_edit.load()) return pending;
        return mount;
    }
    return assets.filename() == "assets" ? binary_view(std::filesystem::absolute(assets)) : nullptr;
}

inline std::pair<std::shared_ptr<AssetVfs>,std::string> source(const std::filesystem::path& file) {
    for (auto base = file.parent_path(); !base.empty() && base != base.root_path(); base = base.parent_path()) {
        if (base.filename() != "assets") continue;
        if (auto mount = view(base)) return {mount,content_name(file.lexically_relative(base))};
    }
    return {};
}

inline bool managed(const std::filesystem::path& assets) {
    if (assets.filename() != "assets") return false;
    if (auto mount = mounted_assets(assets); mount && (mount->index().binary || !mount->index().development))
        return true;
    return binary_store(std::filesystem::absolute(assets).parent_path());
}

// An empty optional means the destination belongs to a loose project or
// an explicit export outside assets. A failed binary save never falls back.
inline std::optional<bool> save(const std::filesystem::path& file,const nlohmann::json& document,
                                std::size_t limit,std::string& error) {
    try {
        const auto absolute = std::filesystem::absolute(file).lexically_normal();
        for (auto base = absolute.parent_path(); !base.empty() && base != base.root_path(); base = base.parent_path()) {
            if (!managed(base)) continue;
            if (auto mount = mounted_assets(base); mount && !mount->index().development) {
                error = "Cannot edit a read-only content package.";
                return false;
            }
            if (nlohmann::json::to_msgpack(document).size() > limit) {
                error = "Binary document exceeds the asset size limit.";
                return false;
            }
            return store_document(absolute,document,error);
        }
        return std::nullopt;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

} // namespace nane::metadata_io
