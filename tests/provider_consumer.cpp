#define NANE_PLUGIN_IMPLEMENTATION
#include "physics_simulation.hpp"
#include "nane_weather.hpp"
#include "runtime_component.hpp"
#include "gameplay_session.hpp"

namespace {
struct TestModule {
    bool configure_module(const nane::GameModuleHostContext& host, std::string& error) {
        auto& registry = host.session->gameplay_world().behaviors();
        if (!registry.unregister_behavior("host.entry") || registry.unregister_behavior("host.entry"))
            return false;
        registry.clear();
        registry.register_behavior("project.entry", {.on_start = [](nane::GameplayBehaviorContext&) {}});
        if (host.input_actions) return true;
        error = "fixture configuration rejected";
        return false;
    }
};
}
NANE_DEFINE_GAME_MODULE(TestModule, "behavior-test")

namespace {
void apply_label(void*, const nane::RuntimeComponentFrame& frame) noexcept {
    if (!frame.changed || frame.seconds <= 0 || frame.phase == nane::ComponentPhase::paused) return;
    for (auto id : frame.nodes) {
        const auto node = frame.host.scene.node(id);
        if (!node) continue;
        const auto* label = frame.bindings.field(frame.type, "text", node->get().component(frame.type));
        if (!label || !label->is_string()) continue;
        const auto prefix = frame.phase == nane::ComponentPhase::edit ? "edit/" : frame.editor ? "preview/" : "play/";
        (void)frame.host.scene.rename_node(id, prefix + label->get_ref<const std::string&>());
    }
}

int start(const NanePluginHostV2* host) noexcept {
    nane::PhysicsSimulation simulation(host->services);
    return simulation && simulation.advance(0);
}
}
extern "C" const NanePluginV2* nane_plugin_v2() {
    static const nane::WeatherModifierV1 modifier{
        [](nane::WeatherSettings& s) noexcept { s.sea_state = .875F; }
    };
    static constexpr nane::RuntimeComponentV1 label{.update = apply_label};
    static const NaneService tables[]{
        {"nane.weather.modifier.test", 1, sizeof(modifier), &modifier},
        {NANE_RUNTIME_COMPONENT_PREFIX "probe.label", 1, sizeof(label), &label}
    };
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "consumer", "1.0.0", 2, tables, start};
    return &plugin;
}
