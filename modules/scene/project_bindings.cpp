#include "prepared_document.hpp"
#include "binary_store.hpp"
#include "project_bindings.hpp"
#include "gameplay_defaults.hpp"
#include "contact_properties.hpp"
#include "scene_components.hpp"
#include "native_asset_path.hpp"
#include "scene_uuid.hpp"
#include "skeletal_animation.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <set>
#include <limits>
#include <stdexcept>

namespace nane {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr std::size_t maximum_bytes = std::size_t{4} * 1024 * 1024;

fs::path utf8_path(std::string_view name) {
    return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(name.data()), name.size())).make_preferred();
}

// Transparent map lookup keeps SDK reads allocation-free and works with a
// missing optional section or a moved-from catalog.
const Json* member(const Json* parent, std::string_view key) noexcept {
    const auto* map = parent ? parent->get_ptr<const Json::object_t*>() : nullptr;
    if (!map) return nullptr;
    const auto it = map->find(key);
    return it == map->end() ? nullptr : &it->second;
}

bool valid_id(std::string_view name) {
    return !name.empty() && name.size() <= 127 &&
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
        std::string_view::npos;
}

bool short_string(const Json& data, std::size_t limit) {
    if (!data.is_string()) return false;
    const auto& s = data.get_ref<const std::string&>();
    return !s.empty() && s.size() <= limit && s.find('\0') == s.npos && component_detail::valid_utf8_text(s);
}

bool asset_type(std::string_view kind) {
    return kind == "audio" || kind == "animation" || kind == "material" ||
           kind == "texture" || kind == "model" || kind == "file" || kind == "prefab";
}

bool valid_value(const Json& item, bool schema) {
    if (!item.is_object() || !item.contains("type") || !short_string(item["type"], 32) ||
        !item.contains("value") || (item.contains("label") && !short_string(item["label"], 255)) ||
        (item.contains("help") && !short_string(item["help"], 2048))) return false;
    const auto& kind = item["type"].get_ref<const std::string&>();
    const auto& v = item["value"];
    if (kind != "int" && kind != "float" && (item.contains("min") || item.contains("max") ||
        item.contains("step"))) return false;
    if (kind == "shader") return !schema && v.is_number_integer() && v>=1 && v<=65535;
    if (kind == "bool") return v.is_boolean();
    if (kind == "text") return v.is_string() && (v == "" || short_string(v, 4096));
    if (kind == "entity") return schema && v.is_object() && v.size() == 1 && v.contains("$entity") && v["$entity"] == "";
    if (kind == "float" || kind == "int") {
        const auto number = [&](const Json& x) {
            return (kind == "int" ? x.is_number_integer() : x.is_number()) &&
                std::isfinite(x.get<double>()) && std::abs(x.get<double>()) <=
                (kind == "int" ? 16'777'216. : double(std::numeric_limits<float>::max()));
        };
        if (!number(v)) return false;
        for (const char* key : {"min", "max", "step"})
            if (item.contains(key) && !number(item[key])) return false;
        return (!item.contains("step") || item["step"] > 0) &&
            (item.contains("min") == item.contains("max")) &&
            (!item.contains("min") || (item["min"] < item["max"] && v >= item["min"] && v <= item["max"]));
    }
    if (kind == "color") return v.is_array() && v.size() == 3 &&
        std::ranges::all_of(v, [](const Json& x) { return x.is_number() && x >= 0 && x <= 1; });
    if (kind == "choice") {
        const auto it = item.find("choices");
        return it != item.end() && it->is_array() && it->size() <= 1024 &&
            v.is_number_integer() && v >= 0 && v < it->size() &&
            std::ranges::all_of(*it, [](const Json& x) { return short_string(x, 255); });
    }
    if (!asset_type(kind) || !v.is_string()) return false;
    const auto& path = v.get_ref<const std::string&>();
    if (schema && path.empty()) return true;
    return ProjectBindings::accepts_asset(kind,path);
}

bool valid_markers(const Json& events) {
    if (!events.is_array() || events.size() > 65536U) return false;
    for (const auto& event : events) {
        if (!event.is_object() || !event.contains("phase") || !event["phase"].is_number() ||
            !(event["phase"] >= 0 && event["phase"] <= 1) ||
            !event.contains("kind") || !short_string(event["kind"],32) ||
            !event.contains("name") || !short_string(event["name"],255)) return false;
        AnimationEventKind kind;
        if (!parse_animation_event_kind(event["kind"].get_ref<const std::string&>(),kind)) return false;
        const auto payload = event.find("payload");
        if (payload != event.end() && *payload != "" && !short_string(*payload,4096)) return false;
        if (kind == AnimationEventKind::sound_cue && (payload == event.end() || *payload == "" ||
            !valid_audio_source_reference(payload->get_ref<const std::string&>()))) return false;
        const auto value = event.find("value");
        if (value != event.end() && (!value->is_number() || !std::isfinite(value->get<float>()))) return false;
    }
    return true;
}

bool check_file(const fs::path& root, const fs::path& rel, bool optional) {
    std::error_code ec;
    const auto target = root / rel;
    auto path = root;
    for (const auto& part : rel) {
        path /= part;
        if (fs::is_symlink(path)) return false;
    }
    const auto actual = weakly_canonical_asset_path(target, ec);
    return !ec && actual == target && (fs::is_regular_file(target) || (optional && !fs::exists(target)));
}

bool read_file(const fs::path& root, std::string_view model, Json& result, std::string& error,
               const std::shared_ptr<AssetVfs>& view) {
    const auto rel = ProjectBindings::file(model);
    if (rel.empty()) {
        error = "Invalid project binding path.";
        return false;
    }
    if (view) {
        if (const auto* entry = view->lookup(content_name(rel))) {
            const auto bytes = view->read_all(*entry,maximum_bytes);
            result = entry->kind == "meta" ? Json::from_msgpack(bytes) : Json::parse(bytes);
            if (!ProjectBindings::validate(result,!model.empty(),error)) return false;
            view->confirm(*entry,0,bytes.size());
            return true;
        }
        result = {{"version",1},{"slots",Json::object()}};
        return true;
    }
    if (!check_file(root, rel, true)) {
        error = "Invalid project binding path.";
        return false;
    }
    const auto path = root / rel;
    if (!fs::exists(path)) {
        result = {{"version", 1}, {"slots", Json::object()}};
        return true;
    }
    if (fs::file_size(path) > maximum_bytes) {
        error = "Project bindings exceed 4 MiB.";
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    std::vector<std::set<std::string>> keys;
    result = Json::parse(input, [&](int depth, Json::parse_event_t event, Json& data) {
        if (depth > 16) throw std::runtime_error("Bindings are nested too deeply.");
        if (event == Json::parse_event_t::object_start) keys.emplace_back();
        if (event == Json::parse_event_t::object_end) keys.pop_back();
        if (event == Json::parse_event_t::key && !keys.back().insert(data.get<std::string>()).second)
            throw std::runtime_error("Duplicate binding key: " + data.get<std::string>());
        return true;
    });
    return ProjectBindings::validate(result, !model.empty(), error);
}
} // namespace

bool read_contact_properties(const Json& material, ContactProperties& out,
                             std::string& error, Json* normalized) {
    const auto* fields = member(&material,"contact");
    if (fields && (!fields->is_object() || fields->size()>128)) {
        error = "Expected up to 128 contact properties.";
        return false;
    }
    ContactProperties next;
    if (fields) {
        next.fields.reserve(fields->size());
        for (const auto& [key,entry] : fields->items()) {
            error = "Invalid contact property: " + key;
            if (!valid_id(key) || !entry.is_object() || !entry.contains("value") ||
                !entry.contains("type")) return false;
            const auto& type = entry.at("type");
            const auto& value = entry.at("value");
            ContactProperty field{key,{}};
            if (type == "audio") {
                if (!value.is_string() || value == "" || entry.contains("min") || entry.contains("max") ||
                    entry.contains("step") || (entry.contains("label") && !short_string(entry.at("label"),255)) ||
                    (entry.contains("help") && !short_string(entry.at("help"),2048)) ||
                    !valid_audio_source_reference(value.get_ref<const std::string&>())) return false;
                field.value = ContactAudio{value.get<std::string>()};
            } else {
                if (!valid_value(entry,false)) return false;
                if (type == "float") field.value = value.get<float>();
                else if (type == "int") field.value = value.get<std::int32_t>();
                else if (type == "bool") field.value = value.get<bool>();
                else if (type == "color") field.value = value.get<std::array<float,3>>();
                else if (type == "text") field.value = value.get<std::string>();
                else return false;
            }
            next.fields.push_back(std::move(field));
        }
    }
    // Import the old standalone material attribute as an ordinary named field.
    constexpr std::string_view legacy = "shoe_contact_sound";
    const auto* old = member(&material,legacy);
    if (old) {
        if (next.find(legacy) || next.fields.size()>=128 || !old->is_string() || *old=="" ||
            !valid_audio_source_reference(old->get_ref<const std::string&>())) {
            error = "Invalid or conflicting legacy contact property.";
            return false;
        }
        next.fields.push_back({std::string(legacy),ContactAudio{old->get<std::string>()}});
    }
    if (normalized) {
        *normalized = fields ? *fields : Json::object();
        if (old) (*normalized)[legacy] = {{"type","audio"},{"value",*old}};
    }
    out = std::move(next);
    error.clear();
    return true;
}

bool ProjectBindings::safe_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > 4096 || !component_detail::valid_utf8_text(path) ||
        path.find_first_of("\\:*?\"<>|") != path.npos) return false;
    for (const unsigned char c : path) if (c < 32) return false;
    for (;;) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        if (part.empty() || part.back() == '.' || part.back() == ' ') return false;
        if (slash == path.npos) return true;
        path.remove_prefix(slash + 1);
    }
}

bool ProjectBindings::accepts_asset(std::string_view kind, std::string_view path) noexcept {
    if (!asset_type(kind)) return false;
    if (!ProjectBindings::safe_path(path)) return false;
    if (kind == "animation") return path.ends_with(".naneanim");
    if (kind == "audio") return !path.starts_with('@') && valid_audio_asset_reference(path);
    if (kind == "material") return path.ends_with(".nanematerial.json");
    if (kind == "texture") return path.ends_with(".nanetexture.json");
    if (kind == "model") return path.ends_with(".naneasset.json");
    if (kind == "prefab") return valid_prefab_asset_path(path);
    return true;
}

fs::path ProjectBindings::file(std::string_view model) {
    if (model.empty()) return fs::path("config") / "bindings.json";
    if (!safe_path(model) || !model.ends_with(".naneasset.json")) return {};
    return fs::path("config") / "bindings" / utf8_path(model).replace_extension(".bindings.json");
}

bool ProjectBindings::validate(const Json& data, bool model, std::string& error) {
    error = "Expected version 1 with slots and optional component schemas and animation sets.";
    if (!data.is_object() || !data.contains("version") || data["version"] != 1 ||
        !data.contains("slots") || !data["slots"].is_object() || data["slots"].size() > 16384 ||
        data.size() != std::size_t{2} + data.contains("components") + data.contains("animation_sets")) return false;
    if (data.contains("animation_sets")) {
        error = "Invalid animation sets.";
        const auto& sets = data.at("animation_sets");
        if (model || !sets.is_object() || sets.size()>1024) return false;
        for (const auto& [key, item] : sets.items()) {
            error = "Invalid animation set: " + key;
            if (!valid_id(key) || !item.is_object() || !item.contains("assets") || !item.contains("clips")) return false;
            for (std::string_view list : {"assets","clips"}) {
                const bool assets = list == "assets";
                const auto& values = item.at(list);
                if (!values.is_array() || values.empty() || values.size() > 16384) return false;
                std::set<std::string, std::less<>> seen;
                for (const auto& entry : values) {
                    if (!short_string(entry,assets ? 4096 : 127)) return false;
                    const auto& value = entry.get_ref<const std::string&>();
                    if (!seen.insert(value).second ||
                        (assets && (!safe_path(value) || !value.ends_with(".naneasset.json")))) return false;
                }
            }
        }
    }
    std::set<unsigned> programs;
    std::set<std::pair<unsigned,std::string>> targets;
    for (const auto& [id, entry] : data["slots"].items()) {
        error = "Invalid binding: " + id;
        if (!valid_value(entry, false) ||
            (!(model && entry["type"] == "animation" && short_string(id, 127)) && !valid_id(id))) return false;
        if (entry["type"]=="shader" && !programs.insert(entry["value"].get<unsigned>()).second) {
            error = "Two material shaders use the same program number: " + id;
            return false;
        }
        if (entry.contains("events") && (!model || entry["type"] != "animation" ||
            !valid_markers(entry["events"]))) {
            error = "Invalid animation events for " + id;
            return false;
        }
        if (!model) continue;
        if (entry["type"] == "animation") continue;
        if ((entry["type"] != "material" && entry["type"] != "texture") ||
            !entry.contains("index") || !entry["index"].is_number_integer() ||
            entry["index"] < 0 || entry["index"] >= 100000) return false;
        std::string channel;
        if (entry["type"] == "texture") {
            if (!entry.contains("channel") || !short_string(entry["channel"], 64)) return false;
            channel = entry["channel"].get<std::string>();
            if (channel != "base_color" && channel != "emissive" && channel != "normal" &&
                channel != "metallic_roughness" && channel != "displacement" && channel != "landscape_detail" &&
                channel != "detail") return false;
        }
        if (!targets.emplace(entry["index"].get<unsigned>(), channel).second) return false;
    }
    if (!model && !validate_gameplay_defaults(data["slots"], error)) return false;
    if (data.contains("components")) {
        error = "Invalid component registry.";
        if (model || !data["components"].is_object() || data["components"].size() > 1024) return false;
        for (const auto& [id, type] : data["components"].items()) {
            error = "Invalid project component: " + id;
            if (!valid_id(id) || id.starts_with("nane.") || !type.is_object() ||
                !type.contains("label") || !short_string(type["label"], 255) ||
                !type.contains("fields") || !type["fields"].is_object() || type["fields"].empty() ||
                type["fields"].size() > 512) return false;
            for (const char* key : {"kinds", "assets"}) {
                const auto list = type.find(key);
                if (list == type.end()) continue;
                if (!list->is_array() || list->empty() ||
                    !std::ranges::all_of(*list, [](const Json& x){ return short_string(x, 4096); })) return false;
            }
            for (const auto& [key, prop] : type.at("fields").items()) {
                error.assign("Invalid component field: ").append(id).append(".").append(key);
                if (!valid_id(key) || !valid_value(prop, true)) return false;
            }
        }
    }
    error.clear();
    return true;
}

bool ProjectBindings::load(const fs::path& assets, std::string_view model, std::string& error) {
    error.clear();
    try {
        std::error_code ec;
        auto view=assets.is_absolute() && assets==assets.lexically_normal() ? mounted_assets(assets) : nullptr;
        auto root = view ? assets : weakly_canonical_asset_path(fs::absolute(assets), ec);
        if (!ec && !view && !assets.empty()) view = mounted_assets(root);
        if (!ec && !view && root.filename() == "assets") view = binary_view(root);
        if (view && view->index().binary)
            if (auto pending = view->pending_edit.load()) view = std::move(pending);
        if (ec || assets.empty() || (!view && !fs::is_directory(root))) {
            error = "Invalid asset root for bindings.";
            return false;
        }
        Json next;
        if (!read_file(root, model, next, error, view)) return false;
        model_ = model;
        root_ = std::move(root);
        document_ = std::move(next);
        return true;
    } catch (const std::exception& ex) {
        error = std::string("Cannot load project bindings: ") + ex.what();
        return false;
    }
}

bool ProjectBindings::save(const Json& candidate, std::string& error) {
    try {
        if (root_.empty()) { error = "Load project bindings before saving."; return false; }
        if (!validate(candidate, !model_.empty(), error)) return false;
        const auto view = root_.filename() == "assets" ? binary_view(root_) : nullptr;
        const auto mount = mounted_assets(root_);
        if (mount && !mount->index().development) {
            error = "Cannot save bindings to a read-only content package.";
            return false;
        }
        const auto still_current = [&] {
            Json disk;
            if (!read_file(root_, model_, disk, error, view ? binary_view(root_) : nullptr)) return false;
            if (disk == document_) return true;
            error = "Bindings changed on disk. Reload before saving.";
            return false;
        };
        if (!still_current()) return false;
        const auto exists = [&](const std::string& name) {
            return view ? view->lookup(name) != nullptr : check_file(root_,utf8_path(name),false);
        };
        const auto asset_exists = [&](const std::string& id, const Json& item) {
            if (!asset_type(item.at("type").get_ref<const std::string&>())) return true;
            const auto& name = item.at("value").get_ref<const std::string&>();
            if (name.empty() || exists(name)) return true;
            error = "Missing or redirected asset for " + id + ": " + name;
            return false;
        };
        ProjectBindings project;
        for (const auto& [id, item] : candidate.at("slots").items()) {
            if (!asset_exists(id,item)) return false;
            if (!item.contains("events")) continue;
            for (const auto& event : item.at("events")) {
                if (event.at("kind") != "sound_cue") continue;
                const auto& source = event.at("payload").get_ref<const std::string&>();
                if (source.starts_with('@')) {
                    if (project.document().empty() && !project.load(root_,{},error)) return false;
                    if (project.slot(std::string_view(source).substr(1),"audio")) continue;
                } else if (exists(source)) {
                    continue;
                }
                error.assign("Unknown audio source for marker on ").append(id).append(": ").append(source);
                return false;
            }
        }
        if (candidate.contains("components"))
            for (const auto& [type, definition] : candidate.at("components").items())
                for (const auto& [key, item] : definition.at("fields").items())
                    if (!asset_exists(std::string(type).append(".").append(key),item)) return false;
        if (!model_.empty() && !validate_model(candidate, error)) return false;
        auto updated = candidate;
        const auto path = root_ / file(model_);
        if (view) {
            if (Json::to_msgpack(updated).size() > maximum_bytes) {
                error = "Project bindings exceed 4 MiB.";
                return false;
            }
            if (!still_current() || !store_document(path,updated,error)) return false;
            document_.swap(updated);
            return true;
        }
        const auto bytes = updated.dump(2) + "\n";
        if (bytes.size() > maximum_bytes) { error = "Project bindings exceed 4 MiB."; return false; }
        fs::create_directories(path.parent_path());
        auto tmp = path;
        tmp += ".tmp-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        std::ofstream out(tmp, std::ios::binary | std::ios::noreplace);
        if (!out) { error = "Cannot create a temporary bindings file."; return false; }
        struct Cleanup {
            fs::path path;
            ~Cleanup() { if (!path.empty()) { std::error_code ec; fs::remove(path, ec); } }
        } cleanup{tmp};
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) { error = "Failed to write bindings."; return false; }
        // Loading the candidate model and its textures may take time.
        // Catch edits made by another tool during that validation.
        if (!still_current()) return false;
        fs::rename(tmp, path);
        cleanup.path.clear();
        document_.swap(updated);
        return true;
    } catch (const std::exception& ex) {
        error = std::string("Cannot save project bindings: ") + ex.what();
        return false;
    }
}

const Json* ProjectBindings::slot(std::string_view id, std::string_view type) const noexcept {
    const auto* item = member(member(&document_,"slots"),id);
    if (!type.empty()) {
        const auto* kind = member(item,"type");
        const auto* token = kind ? kind->get_ptr<const std::string*>() : nullptr;
        if (!token || *token != type) return nullptr;
    }
    return member(item,"value");
}

std::string_view ProjectBindings::text(std::string_view id, std::string_view type) const noexcept {
    const auto* value = slot(id, type);
    if (value) {
        if (const auto* token = value->get_ptr<const std::string*>()) return *token;
    }
    return {};
}

bool ProjectBindings::validate_instance(std::string_view type, const Json& instance, std::string& error) const {
    error.clear();
    if (!instance.is_object()) { error = "Expected component fields."; return false; }
    const auto types = document_.find("components");
    if (types == document_.end()) return true;
    const auto definition = types->find(type);
    if (definition == types->end()) return true;
    const auto& fields = definition->at("fields");
    for (const auto& [key, value] : instance.items()) {
        const auto field = fields.find(key);
        if (field == fields.end()) continue;
        if (field->at("type") == "entity") {
            if (value.is_object() && value.size() == 1 && value.contains("$entity") &&
                value.at("$entity").is_string()) {
                const auto& text = value.at("$entity").get_ref<const std::string&>();
                if (text.empty() || parse_scene_uuid(text)) continue;
            }
        } else {
            auto item = *field;
            item["value"] = value;
            if (valid_value(item,true)) continue;
        }
        error = "Invalid property " + std::string(type) + "." + key;
        return false;
    }
    return true;
}

const Json* ProjectBindings::field(std::string_view component, std::string_view key, const Json* instance) const noexcept {
    if (const auto* value = member(instance,key)) return value;
    const auto* definition = member(member(&document_,"components"),component);
    return member(member(member(definition,"fields"),key),"value");
}
} // namespace nane
