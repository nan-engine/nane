#pragma once
#include "prepared_document.hpp"
#include "mesh_shader_mode.hpp"
#include "cluster_lod_build.hpp"
#include <functional>
#include <stdexcept>

namespace nane {
struct StorageWriterBusy final : std::runtime_error {
    StorageWriterBusy() : std::runtime_error("Project writer busy") {}
};
#ifdef _WIN32
void verify_isolated_ship(const std::filesystem::path& bin, const std::filesystem::path& folder);
#endif
// A missing hash means create-only. Existing documents are compared under the
// same writer lock that publishes the entire batch.
struct DocumentEdit {
    std::string path;
    nlohmann::json value;
    std::optional<std::uint64_t> expected;
};
std::shared_ptr<AssetVfs> commit_documents(const std::filesystem::path& assets,
    std::span<DocumentEdit> edits, std::string& error);
// Append only previously missing derived trees. The catalog generation and
// import settings must still match the inputs verified by the cooker.
struct ClusterSupplement {
    std::string model;
    std::uint64_t model_hash{}, tree_hash{};
};
std::uint64_t add_cluster_supplements(const std::filesystem::path& project, std::uint64_t generation,
    ClusterLodBuild policy, std::span<const ClusterSupplement> additions);
struct ModelBake {
    std::string json_key;
    AssetBytes json_bytes;
    bool has_cooked_mesh{};
    std::string mesh_key;
    AssetBytes mesh_bytes,topology,collision,skin;
    std::vector<std::pair<std::string, float>> alpha_cutoffs;
};
struct TextureBake {
    std::string json_key;
    AssetBytes json_bytes;
    std::string nanetex_key;
    AssetBytes nanetex_bytes;
};
ModelBake prepare_model(const std::filesystem::path&, const std::string&, nlohmann::json,bool,MeshShaderMode, ClusterLodBuild policy = {});
TextureBake prepare_texture(const std::filesystem::path&, const std::string&, nlohmann::json, float);
struct BuildSummary {
    std::uint64_t generation{}, converted{}, written{}, textures{};
    std::uint64_t hashed_bytes{}, reused_inputs{}, registry_bytes{};
    std::uint64_t directory_opens{}, individual_probes{};
    std::vector<std::string> changed;
};
BuildSummary refresh_dev_catalog(const std::filesystem::path&,std::span<const std::string>,bool strict);
BuildSummary refresh_watched_catalog(const std::filesystem::path&,std::span<const std::string>,std::string& warning);
nlohmann::json compact_dev_catalog(const std::filesystem::path& root);
struct DevPackageRemoval {
    bool apply{}, purge_data{};
    std::string expected; // Optional dry-run token for the exact selection and project revision.
};
nlohmann::json remove_dev_packages(const std::filesystem::path& project,
                                   std::span<const std::string> entries, const DevPackageRemoval& options);
BuildSummary build_dev_catalog(const std::filesystem::path& root);
std::size_t ship_catalog(const std::filesystem::path& root,const std::filesystem::path& target);
nlohmann::json apply_storage_patch(const std::filesystem::path& game,const std::filesystem::path& update,
                                    std::uint64_t expected);
nlohmann::json rollback_storage_patch(const std::filesystem::path& game,std::uint64_t expected);
void validate_pack_rules(const std::filesystem::path&, const AssetIndex&,const nlohmann::json&);
nlohmann::json storage_report(const AssetIndex&);
using MigrationProgress=std::function<void(std::string_view)>;
bool manage_storage(const std::filesystem::path&,std::string_view,std::string_view,std::string&,const MigrationProgress&);
bool manage_storage(const std::filesystem::path& project,std::string_view action,std::string_view id,
                    std::string& report);
}
