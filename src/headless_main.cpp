#include "game_module_loader.hpp"
#include "asset_vfs.hpp"
#include "dev_asset_tree.hpp"
#include "prepared_collision.hpp"
#include "frame_plugins.hpp"
#include "fly_camera.hpp"
#include "gameplay_session.hpp"
#include "runtime_assets.hpp"
#include "scene_io.hpp"

#include <charconv>
#include <iostream>

namespace {
// Only the startup collision pass is allowed to pull new shapes. This owner
// precedes the session so all borrowed hulls outlive its physics world.
struct CollisionBank {
    std::shared_ptr<nane::AssetVfs> mount;
    mutable std::map<std::string,nane::CookedModelCollision,std::less<>> shapes;
    mutable std::exception_ptr failure;
    mutable std::uint64_t bytes{};
    static const nane::CookedModelCollision* query(const void* owner,std::string_view path) noexcept {
        const auto& bank=*static_cast<const CollisionBank*>(owner);
        if (bank.failure || !bank.mount) return nullptr;
        try {
            if (const auto i=bank.shapes.find(path);i!=bank.shapes.end()) return &i->second;
            const auto key=std::string(path)+".nanecollision";
            const auto* entry=bank.mount->lookup(key);
            if (!entry) return nullptr; // pre-section snapshots
            if (entry->kind!="collision" || bank.shapes.size()>=65536)
                throw std::runtime_error("Invalid collision entry or capacity");
            const auto data=bank.mount->read_all(*entry,(256U<<20)-bank.bytes);
            auto shape=nane::decode_collision(data);
            bank.bytes+=data.size();
            return &bank.shapes.emplace(path,std::move(shape)).first->second;
        } catch (...) {bank.failure=std::current_exception();return nullptr;}
    }
};
int simulate(const nane::RuntimeAssetRoot& root, std::uint32_t ticks,std::shared_ptr<nane::AssetVfs> content) {
    if (root.development && content && content->index().binary) {
        const auto tree = nane::inspect_binary_asset_tree(root.path);
        if (!tree.diagnostic.empty()) std::cerr << "Dev warning: " << tree.diagnostic << '\n';
    }
    if (content) nane::publish_assets(root.path,content);
    else content=nane::mount_runtime_assets(root);
    auto startup=content ? std::make_unique<nane::ContentServices>(root.project_root,nullptr) : nullptr;
    nane::SceneDocument scene;
    std::string error;
    if (!nane::load_startup_scene(root.path / root.startup_scene_relative_path, scene, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    nane::InputActionSystem input;
    input.set_hardware_polling_enabled(false);
    const auto bindings=root.path/"config/input_bindings.json";
    if ((content ? content->lookup("config/input_bindings.json")!=nullptr : std::filesystem::is_regular_file(bindings)) &&
        !nane::load_input_bindings_file(bindings,input,error)) {
        std::cerr<<error<<'\n';
        return 1;
    }
    CollisionBank bank{content};
    nane::GameplayRendererBridge physics{.collision_provider={&bank,CollisionBank::query}};
    nane::GameplaySession session;
    nane::FramePlugins plugins({scene, session, input});
#ifdef _WIN32
    plugins.load_project(root.project_root,false,std::move(startup));
#endif
    nane::LoadedGameModule module;
    session.set_content_asset_root(root.path);
    if (!session.load_project_defaults(scene,error)) {
        std::cerr<<error<<'\n';
        return 1;
    }
    const nane::GameModuleHostContext host{
        .project_root = &root.project_root, .asset_root = &root.path,
        .scene = &scene, .session = &session, .input_actions = &input, .services = plugins.services(),
    };
    if (!root.game_module_path.empty() && !module.load(root.game_module_path, host, false, error)) {
        std::cerr << error << '\n';
        return 1;
    }
    std::vector<nane::SceneGpuInstance> instances;
    std::vector<nane::SceneModelInstance> models;
    std::vector<nane::ScenePunctualLight> lights;
    const auto initial = scene.build_render_view(instances, models, lights, plugins.services());
    const auto start_camera = nane::scene_startup_camera(scene);
    auto camera = start_camera;
    const bool started=session.start(scene, initial, start_camera, camera, error, content ? &physics : nullptr, nullptr, &input);
    if (bank.failure) {
        if (started) session.stop();
        std::rethrow_exception(bank.failure);
    }
    if (!started) {
        std::cerr << error << '\n';
        return 1;
    }
    if (content) std::cout<<"Headless collision shapes: "<<bank.shapes.size()<<" ("<<bank.bytes<<" bytes)\n";
    std::uint32_t completed = 0;
    constexpr float step = 1.0F / 60.0F;
    while (completed < ticks) {
        input.begin_frame(step);
        plugins.before_update(step);
        if (!session.update_headless({}, step, scene, camera, {}, {}, {1280U, 720U}, nullptr, &input)) break;
        ++completed;
    }
    session.stop();
    module.unload(&session);
    std::cout << "Simulated " << completed << " ticks for " << root.project_name << '\n';
    return completed == ticks ? 0 : 1;
}
}

int main(int argc, char** argv) {
    if ((argc != 3 && argc != 5) || std::string_view(argv[1]) != "--project" ||
        (argc == 5 && std::string_view(argv[3]) != "--ticks")) {
        std::cerr << "Usage: nane_headless --project <directory> [--ticks <positive count>]\n";
        return 2;
    }
    std::uint32_t ticks = 1;
    if (argc == 5) {
        const std::string_view text = argv[4];
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), ticks);
        if (error != std::errc{} || end != text.data() + text.size() || !ticks) {
            std::cerr << "Invalid tick count\n";
            return 2;
        }
    }
    try {
        std::shared_ptr<nane::AssetVfs> content;
        const auto root=nane::find_runtime_asset_root(argv[2],&content);
        if (root) return simulate(*root,ticks,std::move(content));
        std::cerr << "Cannot open project " << argv[2] << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
