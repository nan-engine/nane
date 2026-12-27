#define NANE_PLUGIN_IMPLEMENTATION
#include "physics_simulation.hpp"
#include "cooked_audio_asset.hpp"
#include "nane_weather.hpp"
#include "runtime_component.hpp"
#include "gameplay_session.hpp"

namespace {
bool probe_storage(NaneServices services,const char* output) noexcept {
    const auto* io=nane_service<NaneVfsV1>(services,"nane.vfs");
    const auto* local=nane_service<NaneStorageV1>(services,"nane.storage");
    NaneAssetRef ref{};
    std::uint64_t size{};
    std::array<char,4> bytes{};
    std::array<unsigned char,32+1024> buffer{};
    std::array<float,256> decoded{};
    if (!io || !local || io->resolve(io->context,"short.wav",&ref,&size)!=NANE_IO_OK ||
        (size!=44+512 && size!=buffer.size())) return false;
    const bool prepared=size==buffer.size();
    const auto header=prepared?32U:44U;
    const auto stride=prepared?4U:2U;
    const auto pcm=std::span(buffer).first(static_cast<std::size_t>(size));
    if (io->read_range(io->context,ref,0,pcm.data(),size)!=NANE_IO_OK ||
        !nane::read_embedded_audio(pcm,48000,1,decoded) || decoded[0]!=.25F || decoded[48]!=-.25F) return false;
    std::uint64_t stream{},count{};
    if (io->resolve(io->context,"long.wav",&ref,&size)!=NANE_IO_OK ||
        io->open_stream(io->context,ref,"all",0,&stream,&size)!=NANE_IO_OK) return false;
    const bool ok=io->seek(io->context,stream,header+stride*96000)==NANE_IO_OK &&
        io->read_stream(io->context,stream,pcm.data()+header,256*stride,&count)==NANE_IO_OK && count==256*stride &&
        nane::read_embedded_audio(pcm,48000,1,decoded) && decoded[0]==.25F && decoded[48]==-.25F;
    io->close_stream(io->context,stream);
    return ok && io->resolve(io->context,"probe.bin",&ref,&size)==NANE_IO_OK && size==8 &&
        io->read_range(io->context,ref,2,bytes.data(),4)==NANE_IO_OK &&
        std::string_view(bytes.data(),4)=="DATA" &&
        local->replace(local->context,NANE_SETTINGS,output,bytes.data(),4)==NANE_IO_OK;
}
struct TestModule {
    bool configure_module(const nane::GameModuleHostContext& host, std::string& error) {
        if (host.services.find && !probe_storage(host.services,"game-probe.bin")) return false;
        auto& registry = host.session->gameplay_world().behaviors();
        // The isolated headless host has no test behavior to replace.
        if (!registry.find("host.entry") && host.asset_root && host.project_root &&
            *host.asset_root==*host.project_root/"assets")
            return host.services.find && host.input_actions;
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
NANE_DECLARE_VFS_ONLY()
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
    return simulation && simulation.advance(0) && probe_storage(host->services,"plugin-probe.bin");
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
