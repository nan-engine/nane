#include "storage_build.hpp"
#include "prepared_topology.hpp"
#include "vfs_commands.hpp"
#include <charconv>
#include "project_system.hpp"
#include "project_bindings.hpp"
#include "binary_store.hpp"
#include "dev_asset_tree.hpp"
#include "asset_importer.hpp"
#include "content_manifest.hpp"
#include "texture_compression.hpp"
#include "terrain_paint.hpp"

#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using Json = nlohmann::json;

struct CommandLineOptions {
    std::filesystem::path export_dir{};
    std::filesystem::path cooked_dir{};
    bool dry_run = false;
    bool show_help = false;
};

void print_usage(const char* const program_name) {
    std::cout << "Usage: " << program_name
              << " --export-dir <path> --cooked-dir <path> [--dry-run] [--help]\n\n"
              << "       " << program_name << " --encode-texture <asset-root> <texture.nanetexture.json> <new.nanetex> [alpha-cutoff]\n\n"
              << "       " << program_name << " --paint-material <asset-root> <recipe.json> <new-package>\n"
              << "       --migrate-storage <project> --dry-run|--apply|--resume|--binary|--verify|--rollback <id>\n"
              << "       --check-cluster-lods <project>     Replay the Dev cluster policy and compare stored trees\n"
              << "       --prepare-cluster-lods <project>   Add missing trees without replacing authored assets\n"
              << "       --check-asset-tree <project>   Read-only binary Dev scan, nonzero on loose assets\n"
              << "       --prepare-storage <project> | --inspect-storage <project>\n"
              << "       --migrate-storage <project> --verify-catalog   Migration only, allows pending originals\n"
              << "       --storage-report <project> [--inventory] | --compact-ddc <dev>\n"
              << "       --remove-dev-packages <project> --dry-run|--apply [--purge-data] [--expect <token>] <entry>...\n"
              << "           Exact _packages keys relative to assets/. --purge-data zeroes only retired unique blocks.\n"
              << "       --vfs-json <project>   One vfs.* request on stdin, JSON result on stdout\n"
              << "       --shader-slots <project>\n"
              << "       --apply-storage-patch <game> <update> <base-id> | --rollback-storage-patch <game> <id>\n"
              << "Options:\n"
              << "  --export-dir <path>   Directory containing source manifests and assets\n"
              << "  --cooked-dir <path>   Destination root for cooked engine content\n"
              << "  --dry-run             Validate manifests and source files without writing outputs\n"
              << "  --help, -h            Show this help text\n";
}

[[nodiscard]] bool parse_arguments(
    const int argc,
    char* argv[],
    CommandLineOptions& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            options.show_help = true;
            return true;
        }
        if (arg == "--dry-run") {
            options.dry_run = true;
            continue;
        }
        if (arg == "--export-dir") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --export-dir requires a directory path\n";
                return false;
            }
            options.export_dir = argv[++i];
            continue;
        }
        if (arg.starts_with("--export-dir=")) {
            options.export_dir = arg.substr(std::string_view("--export-dir=").size());
            continue;
        }
        if (arg == "--cooked-dir") {
            if (i + 1 >= argc) {
                std::cerr << "Error: --cooked-dir requires a directory path\n";
                return false;
            }
            options.cooked_dir = argv[++i];
            continue;
        }
        if (arg.starts_with("--cooked-dir=")) {
            options.cooked_dir = arg.substr(std::string_view("--cooked-dir=").size());
            continue;
        }

        std::cerr << "Error: unrecognized command line argument '" << arg << "'\n";
        return false;
    }

    if (options.export_dir.empty()) {
        std::cerr << "Error: --export-dir is required\n";
        return false;
    }
    if (options.cooked_dir.empty()) {
        std::cerr << "Error: --cooked-dir is required\n";
        return false;
    }

    return true;
}

[[nodiscard]] bool is_model_source(const std::filesystem::path& path) {
    const std::string ext = path.extension().string();
    std::string lower_ext;
    lower_ext.reserve(ext.size());
    for (const char c : ext) {
        lower_ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return lower_ext == ".glb" || lower_ext == ".gltf";
}

[[nodiscard]] std::filesystem::path normalize_for_overlap_check(const std::filesystem::path& path, std::error_code& ec) {
    std::filesystem::path canonical = std::filesystem::weakly_canonical(path, ec);
    if (ec) {
        return {};
    }
    canonical = canonical.lexically_normal();
    while (canonical.has_relative_path() && canonical.filename().empty()) {
        canonical = canonical.parent_path();
    }
    return canonical;
}

[[nodiscard]] bool path_components_equal(
    const std::filesystem::path& a,
    const std::filesystem::path& b) {
#ifdef _WIN32
    const auto& as = a.native();
    const auto& bs = b.native();
    if (as.size() != bs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < as.size(); ++i) {
        if (std::towlower(static_cast<wint_t>(as[i])) != std::towlower(static_cast<wint_t>(bs[i]))) {
            return false;
        }
    }
    return true;
#else
    return a == b;
#endif
}

[[nodiscard]] bool is_ancestor_or_same_path(
    const std::filesystem::path& candidate_ancestor,
    const std::filesystem::path& candidate_descendant) {
    auto it_a = candidate_ancestor.begin();
    auto it_d = candidate_descendant.begin();
    for (; it_a != candidate_ancestor.end() && it_d != candidate_descendant.end(); ++it_a, ++it_d) {
        if (!path_components_equal(*it_a, *it_d)) {
            return false;
        }
    }
    return it_a == candidate_ancestor.end();
}

[[nodiscard]] bool validate_cook_directories(
    const std::filesystem::path& export_dir,
    const std::filesystem::path& cooked_dir) {
    std::error_code ec;
    const std::filesystem::path canon_export = normalize_for_overlap_check(export_dir, ec);
    if (ec || canon_export.empty()) {
        std::cerr << "Error: failed to resolve --export-dir path " << export_dir << "\n";
        return false;
    }
    const std::filesystem::path canon_cooked = normalize_for_overlap_check(cooked_dir, ec);
    if (ec || canon_cooked.empty()) {
        std::cerr << "Error: failed to resolve --cooked-dir path " << cooked_dir << "\n";
        return false;
    }
    if (is_ancestor_or_same_path(canon_export, canon_cooked) ||
        is_ancestor_or_same_path(canon_cooked, canon_export)) {
        std::cerr << "Error: --export-dir and --cooked-dir must not overlap or be identical ("
                  << canon_export << " vs " << canon_cooked << ")\n";
        return false;
    }
    return true;
}

bool report_asset_tree(const nane::ProjectInspection& project, Json& report) {
    const auto tree = nane::inspect_dev_asset_tree(project);
    report["physical_assets"] = {{"checked",tree.checked},{"loose_count",tree.loose_count},
                                  {"examples",tree.examples},{"diagnostic",tree.diagnostic}};
    if (tree.diagnostic.empty()) return true;
    std::cerr << tree.diagnostic << '\n';
    return false;
}

[[nodiscard]] Json serialize_vec3(const glm::vec3& v) {
    return Json::array({v.x, v.y, v.z});
}

[[nodiscard]] Json serialize_quat_xyzw(const glm::quat& q) {
    return Json::array({q.x, q.y, q.z, q.w});
}

// Offline counterpart of Ship for artists reviewing block-compressed mips in a loose project.
int encode_texture(int argc, char* argv[]) {
    if ((argc != 5 && argc != 6) || std::filesystem::path(argv[4]).extension() != ".nanetex") {
        print_usage(argv[0]);
        return 1;
    }
    if (const auto error = nane::loose_asset_output_error(argv[4]); !error.empty()) {
        std::cerr << error << '\n';
        return 1;
    }
    float cutoff = 0.0F;
    if (argc == 6) {
        const std::string_view value(argv[5]);
        const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), cutoff);
        if (ec != std::errc{} || end != value.data() + value.size() ||
            !std::isfinite(cutoff) || cutoff < 0.0F || cutoff > 1.0F) {
            std::cerr << "Alpha cutoff must be between 0 and 1.\n";
            return 1;
        }
    }
    const auto source = nane::load_cooked_texture_asset(argv[2], argv[3]);
    if (!source) {
        std::cerr << source.error().message << '\n';
        return 1;
    }
    const auto format = nane::select_shipped_texture_format(source->semantic);
    std::vector<std::uint8_t> bytes;
    std::uint32_t levels{};
    std::string error;
    if (!nane::cook_texture_to_nanetex(*source, cutoff, format, bytes, levels, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    const std::filesystem::path output(argv[4]);
    std::ofstream file(output, std::ios::binary | std::ios::noreplace);
    if (!file) {
        std::cerr << "Cannot create a new texture payload at " << output << '\n';
        return 1;
    }
    file.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) {
        std::error_code ec;
        std::filesystem::remove(output, ec);
        std::cerr << "Incomplete write for " << output << '\n';
        return 1;
    }
    std::cout << Json{{"storage",format == nane::CookedTexturePixelFormat::bc4_unorm ? "bc4" : "bc7"},
                      {"dimensions",{source->width,source->height}},{"mip_levels",levels}}.dump() << '\n';
    return 0;
}

// Checking the mounted catalog also covers assets imported outside the
// startup scene. Do not construct a second inventory from game object names.
Json check_cluster_lods(const nane::ProjectInspection& project,bool apply) {
    const auto& settings = project.manifest;
    if (settings.storage != nane::StorageMode::dev || !settings.cluster_lod || !settings.cluster_lod_auto_bake)
        throw std::runtime_error("Expected a Dev project with automatic cluster LOD compilation.");
    const auto view = nane::binary_view(project.assets_directory);
    if (!view) throw std::runtime_error("Cannot open the binary Dev catalog.");
    nane::publish_assets(project.assets_directory,view);
    const auto& policy = settings.cluster_build;
    std::uint64_t models{}, candidates{}, matching{}, trees{}, bytes{}, new_bytes{};
    std::vector<nane::ClusterSupplement> additions;
    auto issues = Json::array();
    for (const auto& [path,entry] : view->index().assets) {
        if (entry.kind != "meta" || !path.ends_with(".naneasset.json")) continue;
        const auto name = path + std::string(nane::cluster_lod_suffix);
        const auto* stored = view->lookup(name);
        const auto doc = Json::from_msgpack(view->read_all(entry,nane::maximum_prepared_asset_bytes));
        if (doc.value("kind","") != "model") continue;
        ++models;
        if (!stored && (doc.contains("skeleton") || doc.contains("morphs") ||
            !std::ranges::any_of(doc.at("submeshes"), [&](const Json& part) {
                const auto n = part.at("index_count").get<std::uint64_t>()/3;
                return n > nane::cluster_leaf_triangles && n >= policy.minimum_triangles;
            }))) continue;
        ++candidates;
        auto model = nane::load_cooked_model_asset(project.assets_directory,path);
        if (!model) throw std::runtime_error(path + " - " + model.error().message);
        auto expected = nane::bake_cluster_lods(*model,project.assets_directory,policy);
        if (!stored && expected.empty()) continue;
        if (!stored) {
            new_bytes += expected.size();
            if (apply) {
                additions.push_back({path,entry.hash,nane::asset_hash(expected)});
                continue;
            }
        }
        if (!stored || expected.empty() || stored->kind!="clusters" ||
            view->read_all(*stored,nane::maximum_prepared_asset_bytes)!=expected) {
            issues.push_back({{"model",path},{"reason",!stored ? "missing" : expected.empty() ? "excess" : "stale"}});
            continue;
        }
        nane::ClusterLodForest forest;
        if (!nane::apply_cluster_lods(*model,forest,expected))
            throw std::runtime_error("Unbound cluster data for " + path);
        for (const auto& tree : forest) if (!tree.empty()) ++trees;
        ++matching;
        bytes += expected.size();
    }
    auto generation=view->index().generation;
    if (apply && issues.empty() && !additions.empty())
        generation=nane::add_cluster_supplements(project.project_directory,generation,policy,additions);
    return {{"generation",generation},{"models",models},{"tested",candidates},{"new_bytes",new_bytes},
            {"existing_assets",view->index().assets.size()},
            {"added",issues.empty() ? additions.size() : 0},
            {"matching",matching},{"trees",trees},{"bytes",bytes},{"issues",std::move(issues)}};
}

} // namespace

int main(int argc, char* argv[]) {
    const bool vfs=argc==3 && std::string_view(argv[1])=="--vfs-json";
    if (vfs || (argc>1 && std::string_view(argv[1])=="--remove-dev-packages")) {
        try {
            // Avoid both the ANSI code page and filesystem normalization when
            // selecting an exact logical key for a destructive operation.
#ifdef _WIN32
            int count{};
            std::unique_ptr<wchar_t*,decltype(&LocalFree)> wide(CommandLineToArgvW(GetCommandLineW(),&count),LocalFree);
            if (!wide || count!=argc) throw std::runtime_error("Cannot decode Dev package arguments");
            const auto argument=[&](int i){return std::filesystem::path(wide.get()[i]);};
#else
            const auto argument=[&](int i){return std::filesystem::path(argv[i]);};
#endif
            if (vfs) return nane::vfs_tools::command(std::filesystem::absolute(argument(2)).lexically_normal());
            const auto text=[&](int i) {
                const auto value=argument(i).u8string();
                return std::string(value.begin(),value.end());
            };
            const auto mode=argc>3 ? text(3) : "";
            if (mode!="--dry-run" && mode!="--apply")
                throw std::runtime_error("Expected <project> --dry-run|--apply [--purge-data] [--expect <token>] <entry>...");
            nane::DevPackageRemoval options;
            options.apply=mode=="--apply";
            std::vector<std::string> entries;
            for (int i=4;i<argc;++i) {
                const auto arg=text(i);
                if (arg=="--purge-data" && !options.purge_data) options.purge_data=true;
                else if (arg=="--expect" && options.apply && options.expected.empty() && i+1<argc && *argv[i+1])
                    options.expected=text(++i);
                else if (arg.starts_with("--")) throw std::runtime_error("Invalid or duplicate option: "+arg);
                else entries.push_back(arg);
            }
            const auto report=nane::remove_dev_packages(argument(2),entries,options);
            std::cout<<report.dump()<<'\n';
            return 0;
        } catch (const std::exception& ex) { std::cerr<<ex.what()<<'\n'; return 1; }
    }
    if (argc>1 && std::string_view(argv[1])=="--paint-material") {
        if (argc!=5) { print_usage(argv[0]); return 1; }
        try {
            const auto assets=std::filesystem::absolute(argv[2]);
            const std::filesystem::path package=argv[4];
            if (auto view=nane::binary_view(assets)) nane::publish_assets(assets,view);
            if (std::filesystem::file_size(argv[3])>(2U<<20)) throw std::runtime_error("Paint recipe exceeds 2 MiB.");
            std::ifstream input(argv[3],std::ios::binary);
            const auto recipe=Json::parse(input);
            const auto paint=nane::read_terrain_paint(assets,recipe.contains("paint")?recipe.at("paint"):recipe);
            std::string error;
            if (!nane::publish_terrain_material(assets,package,paint,error)) throw std::runtime_error(error);
            std::cout<<(package/"blend.nanematerial.json").generic_string()<<'\n';
            return 0;
        } catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
    }
    if (argc == 3 && std::string_view(argv[1]) == "--shader-slots") {
        try {
            const auto assets = std::filesystem::absolute(argv[2]) / "assets";
            auto view = nane::binary_view(assets);
            if (!view) throw std::runtime_error("Missing binary project store");
            nane::publish_assets(assets,view);
            nane::ProjectBindings catalog;
            std::string error;
            if (!catalog.load(assets,{},error)) throw std::runtime_error(error);
            Json slots = Json::object();
            for (const auto& [name,entry] : catalog.document().at("slots").items())
                if (entry.at("type") == "shader") slots[name] = entry;
            std::cout << Json{{"version",1},{"slots",std::move(slots)}}.dump() << '\n';
            return 0;
        } catch (const std::exception& ex) {
            std::cerr << ex.what() << '\n';
            return 1;
        }
    }
    if (argc>=3 && (std::string_view(argv[1])=="--storage-report" || std::string_view(argv[1])=="--compact-ddc" ||
        std::string_view(argv[1])=="--apply-storage-patch" || std::string_view(argv[1])=="--rollback-storage-patch")) {
        try {
            const auto root=std::filesystem::absolute(argv[2]);
            const auto command=std::string_view(argv[1]);
            nlohmann::json report;
            if (command=="--compact-ddc") {
                if (argc!=3) throw std::runtime_error("Expected Dev project");
                report=nane::compact_dev_catalog(root);
            } else if (command=="--storage-report" && (argc==3 || (argc==4 && std::string_view(argv[3])=="--inventory"))) {
                const auto inspection=nane::inspect_project_directory(root);
                if (inspection.state!=nane::ProjectDiskState::ready) throw std::runtime_error(inspection.diagnostic);
                const bool dev=inspection.manifest.storage==nane::StorageMode::dev;
                const auto view=nane::AssetVfs::open(root,dev);
                report=nane::storage_report(view->index());
                report_asset_tree(inspection,report);
                if (argc==4) {
                    auto& items=report["inventory"]=nlohmann::json::array();
                    for (const auto& [name,e]:view->index().assets)
                        items.push_back({{"path",name},{"kind",e.kind},{"size",e.size},{"dependencies",e.dependencies}});
                    if (view->index().binary) {
                        const auto rules=Json::from_msgpack(view->index().rules);
                        auto& packages=report["packages"]=Json::object();
                        if (rules.contains("_packages"))
                            for (const auto& [entry,package]:rules.at("_packages").items())
                                packages[entry]={{"revision",package.at("revision")},{"member_count",package.at("members").size()}};
                    }
                }
            } else {
                const bool apply=command=="--apply-storage-patch";
                if (argc!=(apply?5:4) || command=="--storage-report") throw std::runtime_error("Expected game [update] build_id");
                const auto id=std::string_view(argv[argc-1]);
                std::uint64_t expected{};
                const auto [ptr,ec]=std::from_chars(id.data(),id.data()+id.size(),expected);
                if (ec!=std::errc{} || ptr!=id.data()+id.size()) throw std::runtime_error("Invalid build id");
                report=apply ? nane::apply_storage_patch(root,std::filesystem::absolute(argv[3]),expected)
                             : nane::rollback_storage_patch(root,expected);
            }
            std::cout<<report.dump()<<'\n';
            return 0;
        } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
    }
    if (argc==3 && (std::string_view(argv[1])=="--check-cluster-lods" ||
                   std::string_view(argv[1])=="--prepare-cluster-lods" ||
                   std::string_view(argv[1])=="--check-asset-tree" || std::string_view(argv[1])=="--inspect-storage" ||
                   std::string_view(argv[1])=="--bundle-dev" || std::string_view(argv[1])=="--compile-dev")) {
        try {
            const auto action=std::string_view(argv[1]);
            auto dir=std::filesystem::absolute(argv[2]);
            auto inspect=nane::inspect_project_directory(dir);
            if (inspect.state!=nane::ProjectDiskState::ready)
                throw std::runtime_error(inspect.diagnostic);
            std::string error;
            nlohmann::json result;
            if (action=="--check-cluster-lods" || action=="--prepare-cluster-lods") {
                result=check_cluster_lods(inspect,action=="--prepare-cluster-lods");
                std::cout<<result.dump()<<'\n';
                return result.at("issues").empty() ? 0 : 1;
            }
            if (action=="--check-asset-tree") {
                const bool clean=report_asset_tree(inspect,result);
                std::cout<<result.dump()<<'\n';
                return clean ? 0 : 1;
            } else if (action=="--inspect-storage") {
                result={{"project_directory",inspect.project_directory},{"assets_directory",inspect.assets_directory},
                    {"executable_path",inspect.executable_path},{"engine_dll_path",inspect.engine_dll_path},
                    {"game_module_path",inspect.game_module_path},{"cmake_lists_path",inspect.cmake_lists_path},
                    {"icon_file_path",inspect.icon_file_path},{"scene_relative_paths",inspect.scene_relative_paths},
                    {"startup_scene_exists",inspect.startup_scene_exists},{"runtime_bundled",inspect.runtime_bundled},
                    {"engine_dll_exists",inspect.engine_dll_exists},{"has_cpp_code",inspect.has_cpp_code},
                    {"game_module_built",inspect.game_module_built},{"icon_exists",inspect.icon_exists}};
                report_asset_tree(inspect,result);
            } else if (inspect.manifest.storage!=nane::StorageMode::dev) {
                throw std::runtime_error("Build Game requires a Dev project");
            } else if (action=="--bundle-dev") {
                const auto prepared=nane::build_dev_catalog(inspect.project_directory);
                nane::BundleProjectRuntimeResult runtime;
                if (!nane::bundle_project_runtime(dir,runtime,error)) throw std::runtime_error(error);
                result={{"generation",prepared.generation},{"converted",prepared.converted},
                    {"project_directory",runtime.project_directory},{"executable_path",runtime.executable_path},
                    {"engine_dll_path",runtime.engine_dll_path},{"icon_path",runtime.icon_path},
                    {"copied_shaders",runtime.copied_shaders},{"copied_engine_dll",runtime.copied_engine_dll},
                    {"copied_fsr3_dll",runtime.copied_fsr3_dll},{"icon_embedded",runtime.icon_embedded}};
            } else {
                nane::CompileProjectModuleResult module;
                if (!nane::compile_project_game_module(dir,module,error)) throw std::runtime_error(error);
                result={{"project_directory",module.project_directory},{"build_directory",module.build_directory},
                        {"module_path",module.module_path},{"built",module.built}};
            }
            std::cout<<'\n'<<result.dump()<<'\n';
            return 0;
        } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
    }
    if (argc>1 && std::string_view(argv[1])=="--migrate-storage") {
        if ((argc!=4 && argc!=5) || (std::string_view(argv[3])=="--rollback")!=(argc==5)) return 2;
        std::string report;
        const bool ok=nane::manage_storage(argv[2],argv[3],argc==5 ? argv[4]:"",report);
        (ok ? std::cout : std::cerr) << report << '\n';
        return ok ? 0 : 1;
    }
    if (argc == 3 && std::string_view(argv[1]) == "--prepare-storage") {
        try {
            auto result = nane::build_dev_catalog(std::filesystem::absolute(argv[2]));
            std::cout << nlohmann::json{{"generation",result.generation},{"converted",result.converted},
                {"input_hash_bytes",result.hashed_bytes},{"reused_inputs",result.reused_inputs},
                {"directory_opens",result.directory_opens},{"individual_probes",result.individual_probes},
                {"registry_bytes",result.registry_bytes},{"written",result.written},{"changed",result.changed}}.dump() << '\n';
            return 0;
        } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    }
    if (argc > 1 && std::string_view(argv[1]) == "--encode-texture") return encode_texture(argc, argv);
    CommandLineOptions options{};
    if (!parse_arguments(argc, argv, options)) {
        print_usage(argv[0]);
        return 1;
    }
    if (options.show_help) {
        print_usage(argv[0]);
        return 0;
    }

    if (!validate_cook_directories(options.export_dir, options.cooked_dir)) {
        return 1;
    }

    std::cout << "[nane_content_cooker] Validating content manifests in "
              << options.export_dir << "...\n";

    const nane::ContentManifestResult manifest_result =
        nane::load_content_manifests(options.export_dir, true);

    if (!manifest_result) {
        std::cerr << "Content cooker error: validation failed\n";
        if (manifest_result.error) {
            std::cerr << "  File:    " << manifest_result.error->file_path.string() << "\n"
                      << "  Pointer: " << manifest_result.error->json_pointer << "\n"
                      << "  Message: " << manifest_result.error->message << "\n";
        }
        return 1;
    }

    const nane::ContentManifests& manifests = manifest_result.value();
    std::cout << "[nane_content_cooker] Manifest validation passed:\n"
              << "  Assets:          " << manifests.asset_manifest.assets.size() << "\n"
              << "  Scene Instances: " << manifests.scene_layout.instances.size() << "\n"
              << "  Scene Markers:   " << manifests.scene_layout.markers.size() << "\n"
              << "  Animation Clips: " << manifests.animation_manifest.clips.size() << "\n";

    // Deduplicate source models
    std::vector<std::string> unique_model_sources;
    std::unordered_set<std::string> seen_model_sources;

    for (const auto& asset : manifests.asset_manifest.assets) {
        if (is_model_source(asset.file)) {
            if (seen_model_sources.insert(asset.file).second) {
                unique_model_sources.push_back(asset.file);
            }
        }
        for (const auto& lod : asset.lods) {
            if (is_model_source(lod.file)) {
                if (seen_model_sources.insert(lod.file).second) {
                    unique_model_sources.push_back(lod.file);
                }
            }
        }
    }

    std::cout << "[nane_content_cooker] Found " << unique_model_sources.size()
              << " unique model source files to process.\n";

    if (options.dry_run) {
        std::cout << "[DRY RUN] All checks passed. Zero files written.\n";
        return 0;
    }

    std::error_code ec;
    const std::filesystem::path assets_root = options.cooked_dir / "assets";
    if (const auto error = nane::loose_asset_output_error(assets_root); !error.empty()) {
        std::cerr << error << '\n';
        return 1;
    }
    std::filesystem::create_directories(assets_root, ec);
    if (ec) {
        std::cerr << "Error: failed to create cooked assets directory "
                  << assets_root << ": " << ec.message() << "\n";
        return 1;
    }

    std::unordered_map<std::string, std::string> cooked_model_lookup;

    for (const std::string& rel_source : unique_model_sources) {
        const std::filesystem::path source_path = options.export_dir / rel_source;
        const std::filesystem::path source_rel_p(rel_source);
        const std::filesystem::path dest_sub =
            source_rel_p.parent_path().empty()
                ? std::filesystem::path("models")
                : (std::filesystem::path("models") / source_rel_p.parent_path());

        const std::filesystem::path dest_full = assets_root / dest_sub;
        std::filesystem::create_directories(dest_full, ec);
        if (ec) {
            std::cerr << "Error: failed to create destination directory "
                      << dest_full << ": " << ec.message() << "\n";
            return 1;
        }

        // Handle re-cooking cleanly: if target slug directory exists, clear it
        const std::string slug = nane::sanitize_imported_asset_slug(source_path.stem().string());
        const std::filesystem::path final_target_dir = dest_full / slug;
        if (std::filesystem::exists(final_target_dir, ec)) {
            std::filesystem::remove_all(final_target_dir, ec);
            if (ec) {
                std::cerr << "Warning: failed to clear existing target "
                          << final_target_dir << ": " << ec.message() << "\n";
            }
        }

        nane::ImportAssetOptions import_options{
            .asset_root = assets_root,
            .destination_directory = dest_sub,
        };

        std::cout << "  Cooking model: " << rel_source << " -> "
                  << (dest_sub / slug).generic_string() << "...\n";

        auto import_outcome = nane::import_asset(source_path, import_options);
        if (!import_outcome) {
            std::cerr << "Error: failed to import asset " << rel_source << ": "
                      << import_outcome.error().message << "\n";
            return 1;
        }

        const std::string primary_cooked =
            import_outcome.value().primary_asset.generic_string();
        cooked_model_lookup[rel_source] = primary_cooked;
    }

    // Build cooked_catalog.json
    Json catalog = Json::object();
    catalog["version"] = 1;

    Json assets_map = Json::object();
    for (const auto& asset : manifests.asset_manifest.assets) {
        Json entry = Json::object();
        entry["id"] = asset.id;
        entry["type"] = asset.type;
        entry["source_file"] = asset.file;

        if (const auto it = cooked_model_lookup.find(asset.file);
            it != cooked_model_lookup.end()) {
            entry["primary_asset"] = it->second;
        } else {
            entry["primary_asset"] = asset.file;
        }

        Json lods_array = Json::array();
        for (const auto& lod : asset.lods) {
            Json lod_entry = Json::object();
            lod_entry["level"] = lod.level;
            lod_entry["source_file"] = lod.file;
            if (const auto it = cooked_model_lookup.find(lod.file);
                it != cooked_model_lookup.end()) {
                lod_entry["file"] = it->second;
            } else {
                lod_entry["file"] = lod.file;
            }
            lods_array.push_back(std::move(lod_entry));
        }
        entry["lods"] = std::move(lods_array);

        Json parts_array = Json::array();
        for (const auto& part : asset.parts) {
            Json part_entry = Json::object();
            part_entry["name"] = part.name;
            part_entry["asset_id"] = part.asset_id;
            part_entry["position"] = serialize_vec3(part.position);
            part_entry["rotation_xyzw"] = serialize_quat_xyzw(part.rotation);
            part_entry["scale"] = serialize_vec3(part.scale);
            parts_array.push_back(std::move(part_entry));
        }
        entry["parts"] = std::move(parts_array);

        Json sockets_array = Json::array();
        for (const auto& sock : asset.sockets) {
            Json sock_entry = Json::object();
            sock_entry["name"] = sock.name;
            sock_entry["position"] = serialize_vec3(sock.position);
            sock_entry["rotation_xyzw"] = serialize_quat_xyzw(sock.rotation);
            sockets_array.push_back(std::move(sock_entry));
        }
        entry["sockets"] = std::move(sockets_array);

        Json colliders_array = Json::array();
        for (const auto& col : asset.colliders) {
            Json col_entry = Json::object();
            col_entry["shape"] = col.shape;
            col_entry["name"] = col.name;
            col_entry["position"] = serialize_vec3(col.position);
            col_entry["size"] = serialize_vec3(col.size);
            col_entry["rotation_xyzw"] = serialize_quat_xyzw(col.rotation);
            col_entry["layer"] = col.layer;
            col_entry["is_trigger"] = col.is_trigger;
            colliders_array.push_back(std::move(col_entry));
        }
        entry["colliders"] = std::move(colliders_array);

        assets_map[asset.id] = std::move(entry);
    }
    catalog["assets"] = std::move(assets_map);

    Json layout_obj = Json::object();
    Json instances_array = Json::array();
    for (const auto& inst : manifests.scene_layout.instances) {
        Json inst_entry = Json::object();
        inst_entry["id"] = inst.id;
        inst_entry["asset_id"] = inst.asset_id;
        inst_entry["position"] = serialize_vec3(inst.position);
        inst_entry["rotation_xyzw"] = serialize_quat_xyzw(inst.rotation);
        inst_entry["scale"] = serialize_vec3(inst.scale);
        instances_array.push_back(std::move(inst_entry));
    }
    layout_obj["instances"] = std::move(instances_array);

    Json markers_array = Json::array();
    for (const auto& marker : manifests.scene_layout.markers) {
        Json marker_entry = Json::object();
        marker_entry["id"] = marker.id;
        marker_entry["kind"] = marker.kind;
        marker_entry["position"] = serialize_vec3(marker.position);
        marker_entry["rotation_xyzw"] = serialize_quat_xyzw(marker.rotation);
        marker_entry["links"] = marker.links;
        if (!marker.group.empty()) {
            marker_entry["group"] = marker.group;
        }
        markers_array.push_back(std::move(marker_entry));
    }
    layout_obj["markers"] = std::move(markers_array);
    catalog["scene_layout"] = std::move(layout_obj);

    Json anim_obj = Json::object();
    Json clips_array = Json::array();
    for (const auto& clip : manifests.animation_manifest.clips) {
        Json clip_entry = Json::object();
        clip_entry["asset_id"] = clip.asset_id;
        clip_entry["name"] = clip.name;
        clip_entry["loop"] = clip.loop;
        clip_entry["root_motion"] = clip.root_motion;
        clip_entry["nominal_speed_mps"] = clip.nominal_speed_mps;

        Json events_array = Json::array();
        for (const auto& ev : clip.events) {
            Json ev_entry = Json::object();
            ev_entry["time"] = ev.time;
            ev_entry["name"] = ev.name;
            ev_entry["payload"] = ev.payload;
            events_array.push_back(std::move(ev_entry));
        }
        clip_entry["events"] = std::move(events_array);
        clips_array.push_back(std::move(clip_entry));
    }
    anim_obj["clips"] = std::move(clips_array);
    catalog["animation_manifest"] = std::move(anim_obj);

    const std::filesystem::path catalog_path =
        options.cooked_dir / "cooked_catalog.json";
    const std::filesystem::path catalog_tmp =
        options.cooked_dir / "cooked_catalog.json.tmp";

    {
        std::ofstream file(catalog_tmp, std::ios::binary | std::ios::trunc);
        if (!file) {
            std::cerr << "Error: failed to open temporary file for writing: "
                      << catalog_tmp << "\n";
            return 1;
        }
        file << catalog.dump(2) << "\n";
        file.flush();
        if (!file) {
            std::cerr << "Error: failed while writing temporary catalog file: "
                      << catalog_tmp << "\n";
            return 1;
        }
    }

#ifdef _WIN32
    if (MoveFileExW(
            catalog_tmp.c_str(),
            catalog_path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        const DWORD last_error = GetLastError();
        std::cerr << "Error: MoveFileExW failed renaming catalog file to "
                  << catalog_path << " (error " << last_error << ")\n";
        return 1;
    }
#else
    std::filesystem::rename(catalog_tmp, catalog_path, ec);
    if (ec) {
        std::cerr << "Error: failed to rename catalog file to "
                  << catalog_path << ": " << ec.message() << "\n";
        return 1;
    }
#endif

    std::cout << "\n========================================\n"
              << "nane Content Cooker - Cooking Succeeded\n"
              << "========================================\n"
              << "Export Dir:     " << options.export_dir.string() << "\n"
              << "Cooked Dir:     " << options.cooked_dir.string() << "\n"
              << "Models Cooked:  " << unique_model_sources.size() << "\n"
              << "Catalog File:   " << catalog_path.string() << "\n"
              << "========================================\n";

    return 0;
}
