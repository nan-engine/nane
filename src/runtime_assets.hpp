#pragma once
#include "mesh_shader_mode.hpp"
#include "scene_draw_capacity.hpp"
#include "solar_day.hpp"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace nane {

inline constexpr const char* canonical_scene_relative_path =
    "scenes/editor_scene.json";

class AssetVfs;
struct RuntimeAssetRoot {
    std::filesystem::path path{};
    std::filesystem::path project_root{};
    std::filesystem::path project_icon_path{};
    std::filesystem::path game_module_path{};
    std::string project_name{};
    std::string startup_scene_relative_path{canonical_scene_relative_path};
    bool project_owned = false;
    bool project_keyboard_shortcuts = false;
    bool prepared = false;
    bool development = false;
    std::string ocean_shader{};
    std::string surface_shader{};
    bool temporal_anti_aliasing = false;
    bool cluster_lod = false;
    MeshShaderMode mesh_shaders = MeshShaderMode::off;
    float cluster_error_pixels = 1.F;
    float hlod_pixels = 0.F;
    bool compact_depth{};
    std::uint32_t scene_draw_capacity = default_scene_draw_capacity;
    std::optional<SolarDay> solar_day{};
    [[nodiscard]] std::filesystem::path surface_shader_directory() const {
        return surface_shader.empty() ? std::filesystem::path{} : path / "shaders" / surface_shader;
    }
    [[nodiscard]] std::filesystem::path ocean_shader_directory() const {
        return ocean_shader.empty() ? std::filesystem::path{} : path / "shaders" / ocean_shader;
    }
};

class SceneDocument;
struct DevUpdates {
    // The watcher owns the prepared document until take transfers its snapshot.
    virtual void track_scene(std::string key, std::uint64_t hash)=0;
    std::shared_ptr<SceneDocument> scene;
    std::uint64_t scene_hash{};
    virtual ~DevUpdates()=default;
    // No lock, allocation or OS query while there are no pending changes.
    virtual std::shared_ptr<AssetVfs> take(std::string& error)=0;
};
std::unique_ptr<DevUpdates> observe_dev_assets(const RuntimeAssetRoot& root);
std::shared_ptr<AssetVfs> mount_runtime_assets(const RuntimeAssetRoot& root);

// Assets installed alongside a host are independent of the open game project.
[[nodiscard]] std::optional<std::filesystem::path> executable_directory();

// Optional explicit toolchain selection for external hosts.
[[nodiscard]] std::optional<std::filesystem::path> configured_engine_bin();

// Cold lookup. Precedence:
// 1. Non-empty explicit_project_path (--project CLI flag) -> validates project
//    manifest + assets/, fails without fallback if invalid.
// 2. NANE_PROJECT_ROOT environment variable -> validates project manifest +
//    assets/, fails without fallback if invalid.
// 3. NANE_ASSET_ROOT environment variable -> selects that assets directory
//    directly (non-project-owned), failing without fallback if invalid.
// 4. Executable directory (<exe>/project.naneproject.json) so bundled standalone
//    project executables work from any working directory.
// 5. Current working directory inside a valid project (project.naneproject.json).
// 6. Engine checkout (CMakeLists.txt + assets/) or packaged <exe>/assets.
[[nodiscard]] std::optional<RuntimeAssetRoot> find_runtime_asset_root(std::string_view,std::shared_ptr<AssetVfs>*);
[[nodiscard]] std::optional<RuntimeAssetRoot> find_runtime_asset_root(
    std::string_view explicit_project_path = {});

// Discovers the engine repository root (or executable parent directory when
// running from a standalone build) so tools can locate sibling executables
// and the default projects/ directory.
[[nodiscard]] std::optional<std::filesystem::path> find_engine_workspace_root();

} // namespace nane
