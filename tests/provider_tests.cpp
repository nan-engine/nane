#include "project_plugin_host.hpp"
#include "scene_io.hpp"
#include "storage_build.hpp"
#include "project_system.hpp"
#include "project_plugins.hpp"
#include "runtime_assets.hpp"
#include <set>
#include "physics_simulation.hpp"
#include "gameplay_session.hpp"
#include "input_actions.hpp"
#include "game_module_loader.hpp"
#include "scene_document.hpp"
#include "asset_vfs.hpp"

#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <limits>
#include <share.h>
#include <stdexcept>
#include <thread>

namespace {
using namespace nane;
using namespace nane::plugins;
void require(bool ok) {
    if (!ok) throw std::runtime_error("Plugin integration check failed");
}

void test_module_publication(const GameModuleHostContext& host, const fs::path& source,
                             const fs::path& non_module) {
    using namespace std::chrono_literals;
    using Clock = std::chrono::steady_clock;
    const auto dll = *host.project_root / "publication.dll";
    fs::copy_file(source, dll);
    LoadedGameModule module;
    std::string error;
    auto load = [&] { return module.load(dll, host, false, error); };
    const auto dev = AssetVfs::preview_dev(*host.project_root, encode_index(AssetIndex{}));
    {
        std::ifstream lock(dll, std::ios::binary, _SH_DENYRW);
        require(lock.is_open());
        // Without a Dev mount a sharing violation must still fail immediately.
        const auto start = Clock::now();
        require(!load() && !module.is_loaded() && error.contains("Win32 error 32"));
        require(Clock::now() - start < 500ms);
        publish_assets(*host.asset_root, dev);
        const auto blocked = Clock::now();
        require(!load() && !module.is_loaded() && error.contains("Win32 error 32") &&
                error.contains("publication.dll") && error.contains("still busy"));
        const auto elapsed = Clock::now() - blocked;
        std::cout << "Dev module lock timeout " << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
                  << " ms: " << error << std::endl;
        require(elapsed >= 500ms && elapsed < 3s);
    }
    require(load() && module.is_loaded() && error.empty());
    module.unload();
    const auto publish = [&](const fs::path& replacement) {
        std::ifstream input(replacement, std::ios::binary);
        std::ofstream output(dll, std::ios::binary, _SH_DENYRW);
        output << input.rdbuf();
        require(output.good());
        return std::jthread([file = std::move(output)]() mutable {
            std::this_thread::sleep_for(120ms);
            file.close();
        });
    };
    {
        auto publisher = publish(source);
        require(load() && module.is_loaded() && error.empty());
        require(module.module_name() == "behavior-test");
        module.unload();
    }
    // A real failure after the lock clears must replace the transient diagnostic.
    auto publisher = publish(non_module);
    const auto start = Clock::now();
    require(!load() && !module.is_loaded() && error.contains("does not export") &&
            !error.contains("Win32 error 32"));
    require(Clock::now() - start < 800ms);
}

void test_rigid_bodies(NaneServices services) {
    const auto expect = [](bool ok, const char* why) { if (!ok) throw std::runtime_error(why); };
    const auto near = [](float a, float b) { return std::abs(a - b) < 1.e-5f; };
    constexpr auto planar = NANE_DOF_TRANSLATION_X | NANE_DOF_TRANSLATION_Z | NANE_DOF_ROTATION_Y;
    NaneDynamicBox box{};
    box.half_extent = {.5f, .5f, .5f};
    box.state.rotation.w = 1;
    box.mass = 1;
    box.allowed_dofs = NANE_DOF_ALL;
    RigidBodyWorld world(services), independent(services);
    expect(world && independent && world.set_gravity({}) && independent.set_gravity({0,-12,0}),
           "Independent rigid worlds must be available");
    expect(!services.find(services.context, NANE_RIGID_BODIES_SERVICE, 2, 1) &&
           !services.find(services.context, NANE_RIGID_BODIES_SERVICE, 1, sizeof(NaneRigidBodiesV1) + 1),
           "Reject mismatched rigid body service version and table size");
    const auto free_body = world.add_box(box);
    const auto falling = independent.add_box(box);
    NaneRigidBodyState state{{1,2,3},{1,2,3,4},{3,6,-9},{.3f,-.2f,.1f}};
    NaneRigidBodyState out{};
    const auto normalized = 1.f / std::sqrt(30.f);
    expect(world.set_state(free_body, state) && world.get_state(free_body, out) &&
           out.position.x == 1 && out.position.y == 2 && out.position.z == 3 &&
           near(out.rotation.x,normalized) && near(out.rotation.y,2*normalized) &&
           near(out.rotation.z,3*normalized) && near(out.rotation.w,4*normalized) &&
           out.linear_velocity.x == 3 && out.linear_velocity.y == 6 &&
           out.linear_velocity.z == -9 && out.angular_velocity.x == .3f &&
           out.angular_velocity.y == -.2f && out.angular_velocity.z == .1f, "Full state round trip");
    for (float dt : {1.f/480, 1.f/240, 1.f/120, 1.f/333}) {
        expect(world.step(dt) && world.get_state(free_body,out) &&
               near(out.position.x,state.position.x + 3*dt) && near(out.position.y,state.position.y + 6*dt) &&
               near(out.position.z,state.position.z - 9*dt), "Free motion must advance by exactly dt");
        state = out;
    }
    expect(independent.get_state(falling,out) && out.position.y == 0 && independent.step(1.f/120) &&
           independent.get_state(falling,out) && near(out.linear_velocity.y,-.1f), "Separate clocks and gravity");
    const float nan = std::numeric_limits<float>::quiet_NaN();
    expect(!world.step(0) && !world.step(-1) && !world.step(nan) && !world.set_gravity({0,nan,0}) &&
           !world.set_state(free_body,{}) && !world.get_state(world.invalid,out) &&
           !world.get_state(0x180000000ULL,out), "Reject invalid state, time and handles");
    auto bad = box;
    bad.mass = 0;
    expect(world.add_box(bad) == world.invalid, "Reject zero mass");
    bad = box;
    bad.allowed_dofs = 0;
    expect(world.add_box(bad) == world.invalid, "Reject locked dynamic body");
    bad = box;
    bad.inertia.y = nan;
    expect(world.add_box(bad) == world.invalid, "Reject invalid inertia");
    expect(world.remove(free_body) && !world.remove(free_body), "Remove exactly once");
    auto small = box;
    small.half_extent = {.005f,.005f,.005f};
    small.mass = .01f;
    const auto tiny = world.add_box(small);
    expect(tiny != world.invalid && world.remove(tiny), "Support small positive principal moments");
    // Exercise the native BodyID sequence wrap, including the repeated index.
    for (int i = 0; i < 300; ++i) {
        const auto id = world.add_box(box);
        expect(id != world.invalid && !world.get_state(free_body,out) && !world.set_state(free_body,state) &&
               !world.remove(free_body) && world.remove(id), "Recycling must not revive stale handles");
    }

    box.allowed_dofs = planar;
    box.restitution = .5f;
    const auto impact = [&](int hz, float offset, float inertia) {
        expect(world.set_gravity({0,-9.81f,0}), "Set gravity for locked axis test");
        auto moving = box;
        moving.state.position = {-1.5f,2,offset};
        moving.state.linear_velocity = {8,1,0};
        moving.state.angular_velocity = {1,0,1};
        moving.inertia.y = inertia;
        moving.ccd = 1;
        auto target = moving;
        target.mass = 3;
        target.state.position = {0,2,0};
        target.state.linear_velocity = {};
        const auto a = world.add_box(moving), b = world.add_box(target);
        NaneRigidBodyState first{}, second{};
        expect(world.set_state(a,moving.state), "External pose and velocity before contact");
        const auto locked = [](const NaneRigidBodyState& s) {
            return s.position.y == 2 && s.linear_velocity.y == 0 && s.angular_velocity.x == 0 &&
                   s.angular_velocity.z == 0 && s.rotation.x == 0 && s.rotation.z == 0;
        };
        for (int i = 0; i < hz / 4; ++i) {
            expect(world.step(1.f / hz) && world.get_state(a,first) && world.get_state(b,second) &&
                   locked(first) && locked(second), "No out-of-plane drift during impact");
        }
        expect(std::abs(first.linear_velocity.x + 3*second.linear_velocity.x - 8) < .001f &&
               std::abs(first.linear_velocity.z + 3*second.linear_velocity.z) < .001f,
               "Unequal masses conserve total momentum");
        if (offset == 0) {
            expect(std::abs(first.linear_velocity.x + 1) < .01f && std::abs(second.linear_velocity.x - 3) < .01f,
                   "Central impact must transfer impulse according to mass and restitution");
        } else {
            expect(std::abs(second.angular_velocity.y) > .1f && std::abs(second.rotation.y) > .01f,
                   "Off-center impact must rotate target about Y");
        }
        expect(world.remove(a) && world.remove(b), "Release both bodies after contact");
        return std::abs(second.angular_velocity.y);
    };
    for (int hz : {120,240,480}) {
        impact(hz,0,0);
        const float automatic = impact(hz,.7f,0);
        const float custom = impact(hz,.7f,4);
        expect(custom < automatic, "Larger local inertia must reduce rotation");
    }
    // Only the rotated long axis can reach the incoming body within this interval.
    const auto slide = [&](float friction) {
        auto moving = box;
        moving.allowed_dofs = NANE_DOF_TRANSLATION_X | NANE_DOF_TRANSLATION_Z;
        moving.state.position.x = -1.3f;
        moving.state.linear_velocity = {6,0,2};
        moving.half_extent = {.2f,.4f,.2f};
        moving.friction = friction;
        moving.restitution = 0;
        auto target = moving;
        target.state = {{}, {0,1,0,1}, {}, {}};
        target.half_extent = {.1f,.5f,.9f};
        const auto a = world.add_box(moving), b = world.add_box(target);
        for (int i = 0; i < 16; ++i) expect(world.step(1.f/240), "Step sliding contact");
        NaneRigidBodyState result{};
        expect(world.get_state(b,result) && result.linear_velocity.x > 0 && world.remove(a) && world.remove(b),
               "Oriented box should contact along its rotated long axis");
        return result.linear_velocity.z;
    };
    expect(near(slide(0),0) && slide(.8f) > .5f, "Friction must transfer tangential momentum");
    box.ccd = 1;
    box.half_extent = {.05f,.05f,.05f};
    box.state.position.x = -1.5f;
    box.state.linear_velocity.x = 240;
    const auto fast = world.add_box(box);
    box.state.position.x = box.state.linear_velocity.x = 0;
    const auto thin = world.add_box(box);
    expect(fast != world.invalid && world.step(1.f/120) && world.get_state(thin,out) && out.linear_velocity.x > 0,
           "Linear cast must catch a box crossing a thinner target in one step");
}

void test_simulation(NaneServices services) {
    test_rigid_bodies(services);
    const auto expect = [](bool ok, const char* why) { if (!ok) throw std::runtime_error(why); };
    const auto length = [](NaneVector3 v) { return glm::length(glm::vec3(v.x,v.y,v.z)); };

    {
        PhysicsSimulation world(services);
        const auto floor = world.add_static_box({0,-.1f,0}, {4,.1f,4});
        const auto ball = world.add_ball({0,1,1}, .24f, {0,2,-3});
        const auto curtain = world.add_curtain({-.45f,1.65f,0}, 4, 4, .3f);
        std::array<NaneVector3,16> points{};
        NaneVector3 p{};
        bool healthy = floor != world.invalid && ball != world.invalid && curtain != world.invalid;
        float swing = 0;
        for (unsigned i=0;i<120;++i) {
            healthy &= world.advance(1.f/120.f) && world.cloth_vertices(curtain,points);
            swing = std::max(swing,std::abs(points[10].z));
        }
        expect(healthy && swing > .01f, "Jolt ball deflects the suspended cloth");
        expect(glm::length(glm::vec3(points[0].x,points[0].y,points[0].z)-glm::vec3(-.45f,1.65f,0)) < .0001f, "Pinned cloth edge stays at its anchor");
        expect(world.position(ball,p) && p.y >= .22f, "Jolt sphere remains over the floor");
        expect(!world.position(0x80000000U,p) && !world.advance(-1), "Invalid Jolt handles and delta are rejected");

        const std::array<NaneGuide,3> guides{{
            {{.08f,.14f,0},{.15f,.07f,-.02f}},{{-.08f,.14f,0},{-.15f,.07f,-.02f}},{{0,.14f,-.09f},{0,.05f,-.17f}}
        }};
        CardHair groom(services, guides);
        float peak = 0;
        for (unsigned i=0;i<120;++i) {
            const auto offsets = groom.update({.13f*std::sin(i*.09f),1.6f,0},{0,0,0,1},1.f/60);
            for (const auto offset : offsets) { const auto d=length(offset); healthy &= std::isfinite(d) && d < .0351f; peak=std::max(peak,d); }
        }
        expect(healthy && peak > .001f, "Jolt hair responds to animated roots with bounded finite tip offsets");
        groom.reset();
        expect(length(groom.update({100,0,0},{0,0,0,1},0)[0]) < .003f, "Hair resets after a teleport");
    }
}
void wave(const fs::path& path,std::uint32_t samples) {
    std::ofstream file(path,std::ios::binary);
    file.exceptions(std::ios::badbit|std::ios::failbit);
    auto word=[&](auto x){file.write(reinterpret_cast<const char*>(&x),sizeof x);};
    file<<"RIFF"; word(36U+2*samples); file<<"WAVEfmt "; word(16U);
    word(std::uint16_t{1}); word(std::uint16_t{1}); word(48000U); word(96000U);
    word(std::uint16_t{2}); word(std::uint16_t{16}); file<<"data"; word(2*samples);
    for (std::uint32_t i=0;i<samples;++i) word(static_cast<std::int16_t>((i%96<48)?8192:-8192));
}
struct Project {
    fs::path root = fs::temp_directory_path() /
        ("nane_providers_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Project() { require(fs::create_directory(root)); }
    ~Project() noexcept {
        std::error_code ec;
        fs::remove_all(root, ec);
        if (ec) std::fprintf(stderr, "Failed to remove test project\n");
    }
    Json packages = Json::object();
    void add(std::string id, const fs::path& dll, Json deps = Json::array()) {
        auto& p = packages[id];
        p = {{"engine", "*"}, {"version", "1.0.0"}, {"direct", true}, {"enabled", true},
             {"binary", digest(dll)}, {"dependencies", std::move(deps)}};
        const auto dest = binary_path(root, p);
        fs::create_directories(dest.parent_path());
        fs::copy_file(dll, dest);
        save();
    }
    void save() const { write_json(root / lock_name, Json{{"format", 1}, {"packages", packages}}); }
};

void test_standard(FramePluginServices& frame, const std::set<std::string>& expected) {
    Project project;
    const auto bin = executable_directory().value();
    const auto packages = resolve(read_project(project.root), bin);
    require(packages.size() == expected.size() && active(packages).size() == expected.size());
    {
        ProjectPluginHost host;
        host.load(project.root, frame, true);
        const auto s = host.services();
        const auto has = [&](const char* name) { return s.find && s.find(s.context, name, 1, 1); };
        for (const auto& id : expected) {
            require(packages.at(id).at("standard") == true);
            require(digest(standard_binary(bin, id)) == packages.at(id).at("binary").get<std::string>());
            if (id == "jolt") {
                require(has("nane.physics") && has("nane.hair"));
                test_simulation(s);
            } else if (id == "snow") {
                require(has("nane.weather.snow") && nane_service<WeatherChannelV1>(s,"nane.weather.snow"));
            } else if (id == "scatter") {
                require(has("nane.vegetation.scatter"));
            } else {
                const auto service = (id == "weather" || id == "vegetation" || id == "landscape" || id == "team"
                                      ? "nane." : "nane.weather.") + id;
                require(has(service.c_str()));
            }
        }
        require(!s.at || !s.at(s.context, static_cast<uint32_t>(expected.size() + 2 * expected.count("jolt") + 2)));
    }
    require(!fs::exists(project.root / lock_name));
    const auto select = [&](const Json& prefs) {
        write_json(project.root / lock_name, Json{{"format", 1}, {"packages", Json::object()}, {"standard", prefs}});
    };
    if (expected.contains("team")) {
        require(packages.at("team").value("development", false));
        const auto output = project.root / "ship";
        fs::create_directory(output);
        ship(project.root, output, bin);
        require(!resolve(read_project(output), bin).at("team").at("enabled").get<bool>());
        select({{"team", false}});
        ProjectPluginHost disabled;
        disabled.load(project.root, frame, true);
        const auto services = disabled.services();
        require(!services.find || !services.find(services.context, "nane.team", 1, 1));
    }
    if (expected.contains("snow")) {
        select({{"snow", false}});
        ProjectPluginHost host;
        host.load(project.root, frame, false);
        const auto s = host.services();
        require(!nane_service<WeatherChannelV1>(s,"nane.weather.snow") && s.find && s.find(s.context, "nane.weather", 1, 1));
    }
    select({{"weather", false}, {"vegetation", false}});
    {
        ProjectPluginHost host;
        host.load(project.root, frame, false);
        const auto s = host.services();
        require(!nane_service<WeatherChannelV1>(s,"nane.weather.snow"));
        require(!s.find || (!s.find(s.context, "nane.weather", 1, 1) &&
                            !s.find(s.context, "nane.weather.storm", 1, 1) &&
                            !s.find(s.context, "nane.vegetation.scatter", 1, 1)));
        require(bool(s.find && s.find(s.context, "nane.landscape", 1, 1)) == expected.contains("landscape"));
    }
    select({{"*", false}});
    ProjectPluginHost empty;
    empty.load(project.root, frame, false);
    require(nane_service<NaneVfsV1>(empty.services(),"nane.vfs"));
    require(nane_service<NaneStorageV1>(empty.services(),"nane.storage"));
    require(!RigidBodyWorld(empty.services()));
}
}

int main(int argc, char** argv) try {
    using namespace nane;
    require(argc >= 2);
    SceneDocument scene;
    GameplaySession session;
    InputActionSystem input;
    FramePluginServices frame{scene, session, input};
    if (std::string_view(argv[1]) == "--standard") {
        test_standard(frame, std::set<std::string>(argv + 2, argv + argc));
        return 0;
    }
    require(argc >= 3);
    Project fixture;
    fs::create_directories(fixture.root/"assets");
    std::ofstream(fixture.root/"assets/probe.bin",std::ios::binary)<<"00DATA00";
    wave(fixture.root/"assets/short.wav",256);
    wave(fixture.root/"assets/long.wav",192000);
    {
        auto& registry = session.gameplay_world().behaviors();
        require(registry.register_behavior("host.entry", {}));
        GameModuleHostContext host{.project_root = &fixture.root, .asset_root = &fixture.root,
                                   .scene = &scene, .session = &session};
        std::string error;
        LoadedGameModule module;
        require(!module.load(argv[2],host,false,error) && error == "fixture configuration rejected");
        require(registry.find("host.entry") && !registry.find("project.entry"));
        host.input_actions = &input;
        ProjectPluginHost services;
        services.load(fixture.root,frame,false);
        host.services=services.services();
        require(module.load(argv[2],host,false,error));
        require(registry.find("project.entry") && !registry.find("host.entry"));
        require(fs::file_size(fixture.root/"saved/settings/game-probe.bin")==4);
        LoadedGameModule moved(std::move(module));
        moved.unload();
        require(registry.find("host.entry") && !registry.find("project.entry"));
        if (argc == 3) test_module_publication(host, argv[2], argv[1]);
        require(registry.find("host.entry") && !registry.find("project.entry"));
    }
    auto rejected = [&] {
        ProjectPluginHost host;
        try { host.load(fixture.root, frame, false); }
        catch (const std::runtime_error&) { require(!host.services().find); return; }
        throw std::runtime_error("Invalid plugin graph was accepted");
    };
    require(!PhysicsSimulation(NaneServices{}));
    require(!RigidBodyWorld(NaneServices{}));
    fixture.add("consumer", argv[2]);
    rejected();
    fixture.add("probe", argv[1]);
    const auto catalog = fixture.root / "assets/config/bindings.json";
    fs::create_directories(catalog.parent_path());
    auto config = Json::parse(R"({"version":1,"slots":{},"components":{"probe.label":{
        "label":"Label","fields":{"text":{"type":"text","value":"A"}}}}})");
    auto& consumer = fixture.packages["consumer"];
    consumer["dependencies"].push_back({{"id","probe"}, {"version","1.0.0"}});
    fixture.save();
    for (int i = 0; i < 3; ++i) {
        ProjectPluginHost host;
        auto& value = config["components"]["probe.label"]["fields"]["text"]["value"];
        value = "A";
        write_json(catalog, config);
        host.load(fixture.root, frame, i == 0);
        require(fs::file_size(fixture.root/"saved/settings/plugin-probe.bin")==4);
        const auto s = host.services();
        require(s.at && s.at(s.context, 0) && s.at(s.context, 1) && s.at(s.context, 2) && s.at(s.context, 3) && s.at(s.context, 4) && !s.at(s.context, 5));
        const auto a = scene.create_node("a", SceneNodeKind::folder);
        const auto b = scene.create_node("b", SceneNodeKind::folder);
        const auto prefix = i ? "play/" : "preview/";
        require(scene.set_component(a, "probe.label", Json::object()));
        host.update(.1F, i ? ComponentPhase::play : ComponentPhase::edit);
        require(scene.node(a)->get().name == (i ? "play/A" : "edit/A") && scene.node(b)->get().name == "b");
        require(scene.set_component(b, "probe.label", {{"text","B"}}));
        host.update(.1F, ComponentPhase::paused);
        require(scene.node(b)->get().name == "b");
        host.update(.1F);
        require(scene.node(b)->get().name == std::string(prefix) + "B");
        host.update(.1F);
        host.update(.1F);
        std::string error;
        value = "C";
        write_json(catalog, config);
        require(host.reload_bindings(error));
        host.update(.1F);
        require(scene.node(a)->get().name == std::string(prefix) + "C");
        require(scene.remove_component(b, "probe.label") && scene.rename_node(b, "untouched"));
        require(scene.destroy_subtree(a));
        const auto c = scene.create_node("c", SceneNodeKind::folder);
        require(scene.set_component(c, "probe.label", Json::object()));
        write_json(catalog, Json::object());
        require(!host.reload_bindings(error) && !error.empty());
        host.update(.1F);
        require(scene.node(c)->get().name == std::string(prefix) + "C" && scene.node(b)->get().name == "untouched");
        require(scene.destroy_subtree(b) && scene.destroy_subtree(c));
        write_json(catalog, config);
        require(s.find && !s.find(s.context, NANE_PHYSICS_SERVICE, 2, 1) &&
                !s.find(s.context, NANE_PHYSICS_SERVICE, 1, sizeof(NanePhysicsV1) + 1));
        PhysicsSimulation world(s);
        require(!RigidBodyWorld(s)); // Legacy provider has only the original physics table.
        const auto body = world.add_ball({1,0,0}, 1, {0,2,0});
        NaneVector3 p{};
        require(world.advance(1.5F) && world.position(body,p) && p.x == 1 && p.y == 3);
        require(world.add_curtain({}, 2, 2, 1) == world.invalid);
    }
    {
        std::string error;
        ProjectManifest manifest;
        manifest.name="Provider V2";
        manifest.game_module="bin/probe.dll";
        manifest.executable="probe.exe";
        fs::create_directories(fixture.root/"bin");
        fs::copy_file(argv[2],fixture.root/manifest.game_module);
        fs::create_directories(fixture.root/"assets/scenes");
        require(save_project_manifest(manifest,fixture.root/project_manifest_filename,error));
        require(save_scene_file(SceneDocument::make_default(),fixture.root/"assets"/manifest.startup_scene,error));
        std::ofstream(fixture.root/"pack_rules.json")<<R"({"version":1,"native_access":"vfs","chunks":[
            {"id":"audio","when":"before_play","order":1,"priority":"required","retain":"session","items":[{"path":"short.wav","section":"clip"}]},
            {"id":"probe","when":"before_play","order":2,"priority":"required","retain":"active","items":[{"path":"probe.bin"}]}]})";
        const auto ship_root=fixture.root/"v2";
        fs::create_directories(ship_root/"assets");
        ship_catalog(fixture.root,ship_root);
        auto mount=AssetVfs::open(ship_root,false);
        require(mount->requires_vfs_module());
        require(!fs::exists(ship_root/"assets/probe.bin") && !fs::exists(ship_root/"assets/short.wav"));
        manifest.storage=StorageMode::ship;
        require(save_project_manifest(manifest,ship_root/project_manifest_filename,error));
        const auto bin=executable_directory().value();
        ship(fixture.root,ship_root,bin);
        fs::create_directories(ship_root/"bin");
        fs::copy_file(argv[2],ship_root/manifest.game_module);
        verify_isolated_ship(bin,ship_root);
        require(fs::file_size(ship_root/"saved/settings/game-probe.bin")==4 &&
                fs::file_size(ship_root/"saved/settings/plugin-probe.bin")==4);
        const auto ship_assets=ship_root/"assets";
        publish_assets(ship_assets,mount);
        ProjectPluginHost services;
        services.load(ship_root,frame,false);
        require(mount->lookup("short.wav")->blocks.front().offset==24);
        const auto traffic=mount->traffic();
        require(traffic.served_from_memory>=560);
        GameModuleHostContext host{.project_root=&ship_root,.asset_root=&ship_assets,.scene=&scene,.session=&session};
        host.input_actions=&input;
        host.services=services.services();
        LoadedGameModule module;
        require(module.load(ship_root/manifest.game_module,host,false,error));
        require(mount->traffic().served_from_memory>=traffic.served_from_memory+560);
        module.unload();
    }
    if (argc >= 5) {
        fixture.add("weather", argv[4]);
        consumer["dependencies"].push_back({{"id", "weather"}, {"version", "1.0.0"}});
        fixture.save();
        ProjectPluginHost host;
        host.load(fixture.root, frame, false);
        WeatherSystem weather(host.services());
        WeatherSettings settings;
        settings.rain.enabled = settings.snow.enabled = true;
        weather.reset(settings);
        require(weather.sea_state() == .875F && settings.sea_state == default_sea_state);
        require(!weather.rainfall() && !weather.snowfall());
    }
    consumer["version"] = "1.0.1";
    fixture.save();
    rejected(); // already-started provider must be rolled back
    if (argc >= 4) {
        fixture.add("jolt", argv[3]);
        consumer["version"] = "1.0.0";
        fixture.save();
        rejected(); // two providers for one service
        fixture.packages.erase("probe");
        consumer["dependencies"][0]["id"] = "jolt";
        fixture.save();
        for (int i = 0; i < 3; ++i) {
            ProjectPluginHost host;
            host.load(fixture.root, frame, false);
            test_simulation(host.services());
        }
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
