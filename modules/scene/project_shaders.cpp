#include "project_shaders.hpp"
#include "ocean_shader.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <set>
#include <vector>

namespace nane {
namespace {
namespace fs = std::filesystem;

bool valid_name(std::string_view name) {
    return !name.empty() && name.size() <= 255 && name.front() != '.' && name.back() != '.' &&
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_")
            == std::string_view::npos;
}

bool is_local(const fs::path& directory, const fs::path& relative) {
    auto path = directory;
    if (fs::is_symlink(path)) return false;
    for (const auto& part : relative) {
        path /= part;
        if (fs::is_symlink(path)) return false;
    }
    // Also refuse directory junctions that redirect the read outside the project.
    return fs::is_regular_file(path) && fs::canonical(path) ==
        fs::canonical(directory.parent_path()) / directory.filename() / relative;
}
} // namespace

bool load_project_shaders(const fs::path& directory, const fs::path& stock,
                          ProjectShaderStages& stages, std::string& error,
                          std::vector<std::uint16_t>& programs, bool surface_family,
                          std::vector<ToneMapper>* mappers) {
    error.clear();
    try {
        ProjectShaderStages next;
        std::vector<ToneMapper> available{ToneMapper::reinhard, ToneMapper::gt7};
        std::vector<std::uint16_t> compiled;
        const auto manifest = directory / project_shader_manifest;
        if (!directory.empty() && fs::exists(manifest)) {
            using Json = nlohmann::json;
            if (!is_local(directory, project_shader_manifest) || fs::file_size(manifest) > std::uintmax_t{256} * 1024) {
                error = "Invalid project shader manifest location or size.";
                return false;
            }
            std::ifstream input(manifest, std::ios::binary);
            bool duplicate = false;
            std::set<std::string> root_keys;
            const auto root = Json::parse(input, [&](int depth, Json::parse_event_t event, Json& data) {
                if (depth > 3) throw std::runtime_error("Unexpected nested shader manifest field");
                if (event == Json::parse_event_t::key && depth == 1 &&
                    !root_keys.insert(data.get<std::string>()).second) duplicate = true;
                if (event == Json::parse_event_t::key && depth == 2 &&
                    !next.try_emplace(data.get<std::string>()).second) duplicate = true;
                return true;
            });
            if (duplicate || !root.is_object() || root.size() != 2U + root.contains("programs") + root.contains("tone_mappers") || !root.contains("version") ||
                root.at("version") != 1 || !root.at("stages").is_object() ||
                next.size() != root.at("stages").size() || next.size() > 1024) {
                error = "Expected version 1 and a unique stages object in shaders/stages.json.";
                return false;
            }
            if (const auto list = root.find("tone_mappers"); list != root.end()) {
                error = "Expected up to 256 sorted unique project tone mappers.";
                if (!list->is_array() || list->empty() || list->size() > 256) return false;
                for (const auto& item : *list) {
                    if (!item.is_string()) return false;
                    const auto name = parse_tone_mapper(item.get_ref<const std::string&>());
                    if (!name || !name->project() ||
                        (available.size() > 2 && name->token() <= available.back().token())) return false;
                    available.push_back(*name);
                }
                // All paths that write the final display color must agree on the same indices.
                for (const char* stage : {"tonemap", "tonemap_quad", "composite", "motion_blur_scene",
                        "motion_blur_reconstructed", "smaa_neighborhood", "smaa_neighborhood_blurred",
                        "smaa_temporal_resolve"}) {
                    const std::string key = std::string(stage) + ".frag.spv";
                    if (!next.contains(key) || root.at("stages").at(key) != "tone_mappers/" + key) {
                        error = "Incomplete tone mapper library. Rebuild --tone-mappers for " + key;
                        return false;
                    }
                }
                error.clear();
            }
            if (const auto ids = root.find("programs"); ids != root.end()) {
                if (!ids->is_array() || ids->size()>16384 ||
                    (!ids->empty() && !surface_family && !next.contains("editor_model.frag.spv"))) {
                    error = "Material programs require a list of IDs and a model shader.";
                    return false;
                }
                for (const auto& id : *ids) {
                    if (!id.is_number_integer() || id<1 || id>65535 ||
                        (!compiled.empty() && id<=compiled.back())) {
                        error = "Expected ascending unique material program numbers in [1,65535].";
                        return false;
                    }
                    compiled.push_back(id.get<std::uint16_t>());
                }
            }
            for (auto& [key, file] : next) {
                const auto& value = root.at("stages").at(key);
                const auto model = shader_stage_model(key);
                if (!model || !valid_name(key) || !fs::is_regular_file(stock / key) || !value.is_string()) {
                    error = "Unknown project shader stage or invalid mapping: " + key;
                    return false;
                }
                const auto& name = value.get_ref<const std::string&>();
                if (name.starts_with("tone_mappers/") &&
                    (available.size() <= 2 || name != "tone_mappers/" + key)) {
                    error = "Display stage lacks a matching project tone mapper registry: " + key;
                    return false;
                }
                if (name.size() > 512 || name.empty() || name.front() == '/' ||
                    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_/") != name.npos ||
                    name.find("//") != std::string::npos ||
                    name.find('\0') != std::string::npos || shader_stage_model(name) != model) {
                    error = "Invalid shader path or stage for " + key;
                    return false;
                }
                file = fs::path(name).make_preferred();
                if (!std::ranges::all_of(file, [](const auto& part) { return valid_name(part.string()); }) ||
                    !is_local(directory, file)) {
                    error = "Missing or unsafe project shader: " + name;
                    return false;
                }
                const auto path = directory / file;
                const auto bytes = fs::file_size(path);
                if (bytes < 20 || bytes % 4 || bytes > std::uintmax_t{16} * 1024 * 1024) {
                    error = "Invalid shader byte count: " + name;
                    return false;
                }
                std::vector<std::uint32_t> words(static_cast<std::size_t>(bytes / 4));
                std::ifstream binary(path, std::ios::binary);
                if (!binary.read(reinterpret_cast<char*>(words.data()), static_cast<std::streamsize>(bytes)) ||
                    !has_shader_entry(words, *model)) {
                    error.assign("Invalid SPIR-V main for ").append(key).append(" in ").append(name);
                    return false;
                }
            }
        }
        stages.swap(next);
        programs.swap(compiled);
        if (mappers) mappers->swap(available);
        return true;
    } catch (const std::exception& ex) {
        error = std::string("Cannot load shaders/stages.json: ") + ex.what();
        return false;
    }
}
} // namespace nane
