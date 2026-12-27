#include "content_services.hpp"
#include "project_plugin_host.hpp"
#include "project_plugins.hpp"
#include "audio_engine.hpp"
#include "runtime_component.hpp"
#include "runtime_assets.hpp"
#define NANE_PLUGIN_HOST
#include "nane_plugin.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "game_host_path.hpp"
#include <bit>
#include <cstdio>
#include <cstring>
#include <span>
#include <stdexcept>

namespace nane {
namespace {
struct Unload {
    void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
};
using Library = std::unique_ptr<std::remove_pointer_t<HMODULE>, Unload>;
void plugin_log(const char* message) noexcept {
    if (message) std::fprintf(stderr, "[plugin] %s\n", message);
}
} // namespace

struct ProjectPluginHost::State {
    static constexpr std::string_view prefix = NANE_RUNTIME_COMPONENT_PREFIX;
    struct Component {
        std::string_view type;
        std::reference_wrapper<const RuntimeComponentV1> handler;
        std::vector<SceneNodeId> nodes{};
        std::uint64_t scene{}, content{}, structure{};
        ComponentPhase phase{};
    };
    struct Loaded {
        Library library;
        NanePluginV1 api;
        std::span<const NaneService> tables{}; // immutable storage in library
        std::vector<Component> components{};
    };
    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;
    NanePluginHost host{};
    NanePluginHostV2 host_v2{};
    std::unique_ptr<ContentServices> content;
    std::vector<Loaded> loaded;
    std::filesystem::path component_assets;
    ProjectBindings bindings;

    bool reload(std::string& error) {
        if (component_assets.empty()) return true;
        if (!bindings.load(component_assets, {}, error)) return false;
        for (auto& plugin : loaded)
            for (auto& component : plugin.components) component.scene = 0;
        return true;
    }

    static const NaneService* at(const void* context, uint32_t index) noexcept {
        if (!context) return nullptr;
        for (const auto& plugin : static_cast<const State*>(context)->loaded) {
            if (index < plugin.tables.size()) return &plugin.tables[index];
            index -= static_cast<uint32_t>(plugin.tables.size());
        }
        const auto& content=static_cast<const State*>(context)->content;
        return content && index<content->tables.size() ? &content->tables[index] : nullptr;
    }

    static const void* find(const void* context, const char* name, uint32_t version, uint32_t bytes) noexcept {
        if (!context || !name) return nullptr;
        if (const auto& content=static_cast<const State*>(context)->content) {
            for (const auto& service : content->tables)
                if (service.version==version && service.bytes>=bytes && std::strcmp(name,service.name)==0)
                    return service.table;
        }
        for (const auto& plugin : static_cast<const State*>(context)->loaded) {
            for (const auto& service : plugin.tables) {
                if (service.version == version && service.bytes >= bytes &&
                    std::strcmp(service.name, name) == 0) return service.table;
            }
        }
        return nullptr;
    }

    void validate(const NanePluginV2& api, const std::string& id) const {
        if (api.service_count > 64 || (api.service_count && !api.services))
            throw std::runtime_error(id + ": invalid service list");
        const std::span<const NaneService> tables{api.services, api.service_count};
        for (size_t i = 0; i < tables.size(); ++i) {
            const auto& s = tables[i];
            if (!s.name || !*s.name || std::strlen(s.name) > 128 || !s.table || !s.bytes || !s.version)
                throw std::runtime_error(id + ": invalid service descriptor");
            if (const std::string_view name{s.name}; name.starts_with(prefix)) {
                const auto type = name.substr(prefix.size());
                if (type.empty() || type.find_first_not_of(
                        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") != type.npos ||
                    s.version != 1 || s.bytes < sizeof(RuntimeComponentV1))
                    throw std::runtime_error(id + ": invalid runtime component descriptor");
                const auto& handler = *static_cast<const RuntimeComponentV1*>(s.table);
                if (handler.abi_stamp != nane_current_module_abi_stamp() || !handler.update)
                    throw std::runtime_error(id + ": runtime component requires matching SDK and callback");
            }
            if (find(this, s.name, s.version, 0))
                throw std::runtime_error(id + ": another plugin already provides " + s.name);
            for (size_t j = 0; j < i; ++j)
                if (tables[j].version == s.version && std::strcmp(tables[j].name, s.name) == 0)
                    throw std::runtime_error(id + ": duplicate service " + s.name);
        }
    }

    ~State() noexcept {
        // Dependencies stay resident while their consumers shut down.
        while (!loaded.empty()) {
            if (const auto stop = loaded.back().api.stop) stop();
            loaded.pop_back();
        }
    }
};

ProjectPluginHost::ProjectPluginHost() noexcept = default;
ProjectPluginHost::~ProjectPluginHost() noexcept = default;

void ProjectPluginHost::load(const std::filesystem::path& root, FramePluginServices& services, bool editor) {
    load(root,services,editor,{});
}
void ProjectPluginHost::load(const std::filesystem::path& root,FramePluginServices& services,bool editor,
                             std::unique_ptr<ContentServices> content) {
    if (state_) throw std::logic_error("Stop project services before loading another project");
    auto bin = game_host_directory();
    if (bin.empty()) bin = executable_directory().value_or(std::filesystem::path{});
    if (!root.empty() && !bin.empty() && std::filesystem::exists(root) && std::filesystem::equivalent(root, bin))
        bin = plugins::checked_child(bin, "engine");
    const auto packages = plugins::resolve(plugins::read_project(root), bin);
    const auto ids = plugins::active(packages);
    if (!ids.empty()) plugins::check_engine(packages, ids, NANE_PLUGIN_ENGINE_VERSION);
    auto next = std::make_unique<State>();
    if (content) {
        content->attach_audio(services.audio);
        next->content=std::move(content);
    } else if (!root.empty()) next->content=std::make_unique<ContentServices>(root,services.audio);
    next->host = {1, NANE_PLUGIN_ENGINE_VERSION, editor, plugin_log, &services};
    next->host_v2 = {sizeof(NanePluginHostV2), NANE_PLUGIN_ENGINE_VERSION, editor, plugin_log, {next.get(), State::find, State::at}};
    next->loaded.reserve(ids.size());
    for (const auto& id : ids) {
        const auto& p = packages.at(id);
        if (!p.contains("binary")) throw std::runtime_error(id + ": build the plugin before startup");
        const auto dll = p.value("standard", false) ? plugins::standard_binary(bin, id) : plugins::binary_path(root, p);
        if (plugins::digest(dll) != p.at("binary").get_ref<const std::string&>())
            throw std::runtime_error(id + ": DLL checksum mismatch");
        Library lib(LoadLibraryExW(dll.c_str(), nullptr,
                                   LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!lib) throw std::runtime_error(id + ": cannot load DLL, Win32 " + std::to_string(GetLastError()));
        if (const auto query2 = std::bit_cast<decltype(&nane_plugin_v2)>(GetProcAddress(lib.get(), "nane_plugin_v2"))) {
            const auto* api = query2();
            if (!api || api->bytes < sizeof(NanePluginV2) || !api->id || !api->version || id != api->id ||
                p.at("version").get_ref<const std::string&>() != api->version)
                throw std::runtime_error(id + ": invalid v2 ABI, id or version");
            next->validate(*api, id);
            if (api->start && !api->start(&next->host_v2)) throw std::runtime_error(id + ": startup failed");
            // Capacity was reserved before start. Commit cannot allocate or throw.
            next->loaded.push_back({std::move(lib),
                {api->id, api->version, nullptr, api->before_update, api->after_render, api->stop},
                {api->services, api->service_count}});
            auto& owner = next->loaded.back();
            for (const auto& s : owner.tables) {
                const std::string_view name{s.name};
                if (!name.starts_with(State::prefix)) continue;
                next->component_assets = root / "assets";
                owner.components.push_back({name.substr(State::prefix.size()),
                    std::cref(*static_cast<const RuntimeComponentV1*>(s.table))});
            }
            continue;
        }
        const auto query = std::bit_cast<decltype(&nane_plugin_v1)>(GetProcAddress(lib.get(), "nane_plugin_v1"));
        const auto* api = query ? query() : nullptr;
        if (!api || !api->id || !api->version || id != api->id ||
            p.at("version").get_ref<const std::string&>() != api->version)
            throw std::runtime_error(id + ": DLL does not match plugin ABI, id or version");
        if (api->start && !api->start(&next->host)) throw std::runtime_error(id + ": startup failed");
        next->loaded.push_back({std::move(lib), *api});
    }
    std::string error;
    if (!next->reload(error)) throw std::runtime_error(error);
    state_ = std::move(next);
}

NaneServices ProjectPluginHost::services() const noexcept {
    return state_ ? state_->host_v2.services : NaneServices{};
}

bool ProjectPluginHost::reload_bindings(std::string& error) {
    error.clear();
    if (!state_ || !state_->reload(error)) return !state_;
    if (state_->content) {
        auto* audio=static_cast<FramePluginServices*>(state_->host.frame_services)->audio;
        try {
            if (audio && audio->initialized() && !audio->reload_bindings(error)) return false;
            state_->content->refresh();
            state_->content->attach_audio(audio);
        } catch (const std::exception& e) {error=e.what();return false;}
    }
    return true;
}

void ProjectPluginHost::update(float seconds, ComponentPhase phase) {
    if (!state_) return;
    auto& services = *static_cast<FramePluginServices*>(state_->host.frame_services);
    const auto& scene = services.scene;
    for (auto& plugin : state_->loaded) {
        if (const auto callback = plugin.api.before_update) callback(seconds);
        for (auto& c : plugin.components) {
            const bool changed = c.scene != scene.instance_id() || c.content != scene.content_revision() ||
                                 c.structure != scene.structure_revision() || c.phase != phase;
            if (changed) {
                scene.collect_component_nodes(c.type, c.nodes);
                c.scene = scene.instance_id();
                c.content = scene.content_revision();
                c.structure = scene.structure_revision();
                c.phase = phase;
            }
            const auto& handler = c.handler.get();
            handler.update(handler.context, {services, state_->bindings, c.type, c.nodes, seconds,
                                             phase, state_->host.editor != 0, changed});
        }
    }
}

void ProjectPluginHost::render(const PluginFrame& frame) const noexcept {
    if (state_)
        for (const auto& plugin : state_->loaded)
            if (const auto callback = plugin.api.after_render) callback(frame.editor_preview, frame.submitted);
}
} // namespace nane
