#include "project_plugin_host.hpp"
#include "project_plugins.hpp"
#define NANE_PLUGIN_HOST
#include "nane_plugin.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bit>
#include <cstdio>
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
    struct Loaded {
        Library library;
        NanePluginV1 api;
    };
    State() = default;
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    State(State&&) = delete;
    State& operator=(State&&) = delete;
    NanePluginHost host{};
    std::vector<Loaded> loaded;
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
    if (root.empty()) return;
    const auto packages = plugins::read_lock(root);
    const auto ids = plugins::active(packages);
    if (ids.empty()) return;
    plugins::check_engine(packages, ids, NANE_PLUGIN_ENGINE_VERSION);
    auto next = std::make_unique<State>();
    next->host = {1, NANE_PLUGIN_ENGINE_VERSION, editor, plugin_log, &services};
    next->loaded.reserve(ids.size());
    for (const auto& id : ids) {
        const auto& p = packages.at(id);
        if (!p.contains("binary")) throw std::runtime_error(id + ": build the plugin before startup");
        const auto dll = plugins::binary_path(root, p);
        if (plugins::digest(dll) != p.at("binary").get_ref<const std::string&>())
            throw std::runtime_error(id + ": DLL checksum mismatch");
        Library lib(LoadLibraryExW(dll.c_str(), nullptr,
                                   LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!lib) throw std::runtime_error(id + ": cannot load DLL, Win32 " + std::to_string(GetLastError()));
        const auto query = std::bit_cast<decltype(&nane_plugin_v1)>(GetProcAddress(lib.get(), "nane_plugin_v1"));
        const auto* api = query ? query() : nullptr;
        if (!api || !api->id || !api->version || id != api->id ||
            p.at("version").get_ref<const std::string&>() != api->version)
            throw std::runtime_error(id + ": DLL does not match plugin ABI, id or version");
        if (api->start && !api->start(&next->host)) throw std::runtime_error(id + ": startup failed");
        next->loaded.push_back({std::move(lib), *api});
    }
    state_ = std::move(next);
}

void ProjectPluginHost::update(float seconds) const noexcept {
    if (state_)
        for (const auto& plugin : state_->loaded)
            if (const auto callback = plugin.api.before_update) callback(seconds);
}

void ProjectPluginHost::render(const PluginFrame& frame) const noexcept {
    if (state_)
        for (const auto& plugin : state_->loaded)
            if (const auto callback = plugin.api.after_render) callback(frame.editor_preview, frame.submitted);
}
} // namespace nane
