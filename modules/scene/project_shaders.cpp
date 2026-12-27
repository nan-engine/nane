#include "project_shaders.hpp"
#include "ocean_shader.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <utility>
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

constexpr std::size_t max_manifest_size = 256U << 10;
struct ShaderCatalog {
    std::map<std::string,std::string> stages;
    std::vector<std::uint16_t> programs;
    std::vector<std::string> tones;
    bool operator==(const ShaderCatalog&) const = default;
};

void require(bool condition) {
    if (!condition) throw std::runtime_error("Invalid shader stage index or version.");
}

ShaderCatalog read_catalog(const fs::path& directory, bool binary) {
    const auto name = binary ? project_shader_manifest : legacy_shader_manifest;
    const auto path = directory / name;
    require(is_local(directory,name) && fs::file_size(path) <= max_manifest_size);
    std::ifstream input(path,std::ios::binary);
    ShaderCatalog result;
    if (binary) {
        input.exceptions(std::ios::failbit | std::ios::badbit);
        // NANESHD1 uses little-endian 16-bit counts, string lengths and material IDs.
        char magic[8];
        input.read(magic,sizeof(magic));
        require(std::string_view(magic,sizeof(magic)) == "NANESHD1");
        const auto number = [&] {
            unsigned char bytes[2];
            input.read(reinterpret_cast<char*>(bytes),2);
            return static_cast<std::uint16_t>(bytes[0] | (bytes[1] << 8));
        };
        const auto token = [&] {
            const auto length = number();
            require(length && length <= 512);
            std::string text(length,'\0');
            input.read(text.data(),length);
            return text;
        };
        auto stages = number(), programs = number(), tones = number();
        require(stages <= 1024 && programs <= 16384 && tones <= 256);
        for (unsigned i=0; i<stages; ++i) {
            auto key = token();
            require(result.stages.emplace(std::move(key),token()).second);
        }
        for (unsigned i=0; i<programs; ++i) result.programs.push_back(number());
        for (unsigned i=0; i<tones; ++i) result.tones.push_back(token());
        require(input.peek() == std::char_traits<char>::eof());
    } else {
        using Json = nlohmann::json;
        std::set<std::string> root_keys, stage_keys;
        const auto root = Json::parse(input,[&](int depth, Json::parse_event_t event, Json& data) {
            require(depth <= 3);
            if (event == Json::parse_event_t::key)
                require((depth == 1 ? root_keys : stage_keys).insert(data.get<std::string>()).second);
            return true;
        });
        require(root.is_object() && root.size() == 2U + root.contains("programs") + root.contains("tone_mappers") &&
                root.at("version") == 1 && root.at("stages").is_object() && root.at("stages").size() <= 1024);
        root.at("stages").get_to(result.stages);
        if (const auto list = root.find("tone_mappers"); list != root.end()) {
            require(list->is_array() && !list->empty() && list->size() <= 256);
            list->get_to(result.tones);
        }
        if (const auto ids = root.find("programs"); ids != root.end()) {
            require(ids->is_array() && ids->size() <= 16384);
            for (const auto& id : *ids) {
                require(id.is_number_integer() && id >= 1 && id <= 65535);
                result.programs.push_back(id.get<std::uint16_t>());
            }
        }
    }
    std::uint16_t previous{};
    for (const auto id : result.programs) {
        require(id > previous);
        previous = id;
    }
    return result;
}
} // namespace

bool migrate_shader_manifest(const fs::path& directory,std::string& error) {
    error.clear();
    try {
        if (!fs::exists(directory / legacy_shader_manifest)) return true;
        const auto catalog = read_catalog(directory,false);
        const auto target = directory / project_shader_manifest;
        if (fs::exists(target)) {
            require(read_catalog(directory,true) == catalog);
            return true;
        }
        std::string bytes = "NANESHD1";
        const auto number = [&](std::size_t value) {
            require(value <= 65535U);
            bytes.push_back(static_cast<char>(value & 255U));
            bytes.push_back(static_cast<char>(value >> 8));
        };
        const auto token = [&](const std::string& text) {
            require(!text.empty() && text.size() <= 512);
            number(text.size());
            bytes += text;
        };
        number(catalog.stages.size());
        number(catalog.programs.size());
        number(catalog.tones.size());
        for (const auto& [key,path] : catalog.stages) { token(key); token(path); }
        for (const auto id : catalog.programs) number(id);
        for (const auto& tone : catalog.tones) token(tone);
        require(bytes.size() <= max_manifest_size);
        auto tmp = target;
        tmp += ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::ofstream out(tmp,std::ios::binary | std::ios::noreplace);
        if (!out) throw std::runtime_error("Cannot create temporary shader stage index.");
        struct Cleanup {
            fs::path path;
            ~Cleanup() { if (!path.empty()) { std::error_code ec; fs::remove(path,ec); } }
        } cleanup{tmp};
        out.write(bytes.data(),static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) throw std::runtime_error("Cannot write shader stage index.");
        fs::rename(tmp,target);
        cleanup.path.clear();
        return true;
    } catch (const std::exception& ex) {
        error = std::string("Cannot migrate shader stage index: ") + ex.what();
        return false;
    }
}

bool load_project_shaders(const fs::path& directory, const fs::path& stock,
                          ProjectShaderStages& stages, std::string& error,
                          std::vector<std::uint16_t>& programs, bool surface_family,
                          std::vector<ToneMapper>* mappers) {
    error.clear();
    try {
        ProjectShaderStages next;
        std::vector<ToneMapper> available{ToneMapper::reinhard, ToneMapper::gt7};
        std::vector<std::uint16_t> compiled;
        const bool binary = !directory.empty() && fs::exists(directory / project_shader_manifest);
        if (binary || (!directory.empty() && fs::exists(directory / legacy_shader_manifest))) {
            auto catalog = read_catalog(directory,binary);
            if (!catalog.tones.empty()) {
                error = "Expected up to 256 sorted unique project tone mappers.";
                for (const auto& item : catalog.tones) {
                    const auto name = parse_tone_mapper(item);
                    if (!name || !name->project() ||
                        (available.size() > 2 && name->token() <= available.back().token())) return false;
                    available.push_back(*name);
                }
                // All paths that write the final display color must agree on the same indices.
                for (const char* stage : {"tonemap", "tonemap_quad", "composite", "motion_blur_scene",
                        "motion_blur_reconstructed", "smaa_neighborhood", "smaa_neighborhood_blurred",
                        "smaa_temporal_resolve"}) {
                    const std::string key = std::string(stage) + ".frag.spv";
                    if (!catalog.stages.contains(key) || catalog.stages.at(key) != "tone_mappers/" + key) {
                        error = "Incomplete tone mapper library. Rebuild --tone-mappers for " + key;
                        return false;
                    }
                }
                error.clear();
            }
            if (!catalog.programs.empty() && !surface_family && !catalog.stages.contains("editor_model.frag.spv")) {
                error = "Material programs require a list of IDs and a model shader.";
                return false;
            }
            compiled = std::move(catalog.programs);
            for (const auto& [key,name] : catalog.stages) {
                const auto model = shader_stage_model(key);
                if (!model || !valid_name(key) || !fs::is_regular_file(stock / key)) {
                    error = "Unknown project shader stage or invalid mapping: " + key;
                    return false;
                }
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
                auto& file = next[key];
                file = fs::path(name).make_preferred();
                if (!std::ranges::all_of(file, [](const auto& part) { return valid_name(part.string()); }) ||
                    !is_local(directory, file)) {
                    error = "Missing or unsafe project shader: " + name;
                    return false;
                }
                const auto path = directory / file;
                const auto words=read_shader_words(path);
                if (!has_shader_entry(words, *model)) {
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
        error = std::string("Cannot load project shader stage index: ") + ex.what();
        return false;
    }
}
} // namespace nane
