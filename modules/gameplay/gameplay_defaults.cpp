#include "gameplay_defaults.hpp"
#include "gameplay_session.hpp"
#include "project_bindings.hpp"
#include "scene_transform.hpp"
#include <cmath>
#include <type_traits>

namespace nane {
namespace {
using Json = nlohmann::json;
constexpr std::string_view editor_menu_slot = "nane.ui.editor_start_in_main_menu";

struct Defaults {
    GameplayPlayerSetup player{};
    ThirdPersonCameraConfig camera{};
    GameUiConfig ui{};
    std::string node;
    bool look = true;
    bool has_ui{};

    template<class Visitor>
    void visit(Visitor field) {
        field("nane.player.node", node);
        field("nane.player.disable_default_cube", player.disable_default_player_cube);
        field("nane.player.animated", player.use_animated_character);
        field("nane.player.spawn_distance", player.spawn_distance, 0.F, 100000.F);
        auto& m = player.animated_character_config.movement;
        field("nane.movement.walk_speed", m.walk_speed, .001F, 10000.F);
        field("nane.movement.run_speed", m.run_speed, .001F, 10000.F);
        field("nane.movement.jump_speed", m.jump_speed, .001F, 10000.F);
        field("nane.movement.gravity", m.gravity, .001F, 10000.F);
        field("nane.movement.turn_speed_radians", m.turn_speed_radians, .001F, 10000.F);
        field("nane.movement.capsule_radius", m.capsule_radius, .001F, 10000.F);
        field("nane.movement.capsule_height", m.capsule_height, .002F, 20000.F);
        field("nane.movement.step_height", m.step_height, 0.F, 10000.F);
        field("nane.movement.max_slope_degrees", m.max_slope_degrees, 5.F, 85.F);

        field("nane.camera.look", look);
        field("nane.camera.distance", camera.distance, .1F, 100000.F);
        field("nane.camera.minimum_distance", camera.minimum_distance, .1F, 100000.F);
        field("nane.camera.target_height", camera.target_height, .001F, 10000.F);
        field("nane.camera.mouse_sensitivity", camera.mouse_sensitivity, .000001F, 10.F);
        field("nane.camera.default_pitch", camera.default_pitch_radians, -1.57079F, 1.57079F);
        field("nane.camera.min_pitch", camera.minimum_pitch_radians, -1.57079F, 1.57079F);
        field("nane.camera.max_pitch", camera.maximum_pitch_radians, -1.57079F, 1.57079F);
        field("nane.camera.probe_radius", camera.collision_probe_radius, .02F, 2.F);

        field("nane.ui.start_in_main_menu", ui.start_in_main_menu);
        field("nane.ui.auto_pause", ui.auto_pause_enabled);
        field("nane.ui.hud", ui.show_default_hud);
        field("nane.ui.crosshair", ui.show_crosshair);
        field("nane.ui.fps", ui.show_fps);
        field("nane.ui.subtitles", ui.show_subtitles);
        field("nane.ui.markers", ui.show_world_markers);
        field("nane.ui.marker_dialogue", ui.auto_trigger_marker_dialogue);
        field("nane.ui.title", ui.title_text);
        field("nane.ui.subtitle", ui.subtitle_text);

        auto& a = player.animated_character_config.animation;
        const auto clip = [&](const std::string& key, CharacterClipBinding& c) {
            field(key + ".clip", c.clip_name);
            field(key + ".loop", c.loop);
            field(key + ".root_motion", c.use_root_motion);
            field(key + ".speed", c.playback_speed, .001F, 1000.F);
            field(key + ".nominal_speed", c.nominal_speed_mps, 0.F, 10000.F);
        };
        clip("nane.animation.idle", a.idle);
        clip("nane.animation.walk", a.walk);
        clip("nane.animation.run", a.run);
        clip("nane.animation.stop", a.stop);
        clip("nane.animation.turn_left", a.turn_left);
        clip("nane.animation.turn_right", a.turn_right);
        clip("nane.animation.jump", a.jump);
        clip("nane.animation.fall", a.fall);
        clip("nane.animation.land", a.land);
        field("nane.animation.root_bone", a.root_motion_bone);
        field("nane.animation.crossfade", a.crossfade_seconds, 0.F, 100.F);
        field("nane.animation.turn_threshold", a.turn_threshold_rad_s, 0.F, 10000.F);
        field("nane.animation.walk_threshold", a.walk_threshold, 0.F, 10000.F);
        field("nane.animation.run_threshold", a.run_threshold, 0.F, 10000.F);
        field("nane.animation.stop_duration", a.stop_duration_seconds, 0.F, 100.F);
        field("nane.animation.land_duration", a.land_duration_seconds, 0.F, 100.F);
        field("nane.animation.coyote_time", a.coyote_time_seconds, 0.F, 100.F);
        field("nane.animation.jump_buffer", a.jump_buffer_seconds, 0.F, 100.F);

        const auto event = [&](const std::string& key, MovementNoise::Event& e) {
            field(key + ".loudness", e.loudness, 0.F, 1000.F);
            field(key + ".radius", e.radius, 0.F, 100000.F);
            field(key + ".cooldown", e.cooldown, 0.F, 1000.F);
        };
        event("nane.noise.run", player.noise.run);
        event("nane.noise.jump", player.noise.jump);
        event("nane.noise.landing", player.noise.landing);
        field("nane.noise.landing_threshold", player.noise.landing_threshold, 0.F, 10000.F);
    }

    template<class T>
    static constexpr const char* kind() {
        if constexpr (std::is_same_v<T,bool>) return "bool";
        else if constexpr (std::is_same_v<T,float>) return "float";
        else return "text";
    }

    // Called only after the generic slot validator has checked types and finiteness.
    bool read(const Json& slots, std::string& error, GameplayStart start) {
        error.clear();
        const auto first = slots.get_ref<const Json::object_t&>().lower_bound("nane.");
        if (first == slots.get_ref<const Json::object_t&>().end() || !first->first.starts_with("nane.")) return true;
        const auto read_field = [&]<class T>(std::string_view key, T& field, float low = 0.F, float high = 0.F) {
            if (!error.empty()) return;
            const auto it = slots.find(key);
            if (it == slots.end()) return;
            if (it->at("type") != kind<T>()) {
                error = std::string(key) + " requires a " + kind<T>() + " slot.";
                return;
            }
            // An editor-only start choice must not opt custom modules into the default HUD or auto-pause.
            has_ui |= key.starts_with("nane.ui.") && key != editor_menu_slot;
            field = it->at("value").get<T>();
            if constexpr (std::is_same_v<T,float>)
                if (field < low || field > high) error = "Out of range: " + std::string(key);
        };
        visit(read_field);
        // Keep the optional override out of generated defaults so missing means inherit.
        if (start == GameplayStart::editor_play)
            read_field(editor_menu_slot, ui.start_in_main_menu);
        if (!error.empty()) return false;
        const auto& movement = player.animated_character_config.movement;
        const auto& animation = player.animated_character_config.animation;
        if (!node.empty() && !parse_scene_uuid(node)) error = "Invalid UUID in nane.player.node.";
        else if (movement.capsule_height < movement.capsule_radius * 2.F)
            error = "Capsule height must cover both end caps.";
        else if (animation.walk_threshold > animation.run_threshold)
            error = "Walk threshold exceeds run threshold.";
        else if (camera.minimum_distance > camera.distance ||
                 camera.minimum_pitch_radians >= camera.maximum_pitch_radians ||
                 camera.default_pitch_radians < camera.minimum_pitch_radians ||
                 camera.default_pitch_radians > camera.maximum_pitch_radians)
            error = "Inconsistent camera distance or pitch limits.";
        return error.empty();
    }
};
} // namespace

bool validate_gameplay_defaults(const Json& slots, std::string& error) {
    // Editor Play includes the shared fields and the optional editor setting.
    return Defaults{}.read(slots, error, GameplayStart::editor_play);
}

bool add_gameplay_defaults(Json& slots, std::string_view prefix) {
    const auto initial = slots.size();
    Defaults{}.visit([&]<class T>(std::string_view key, T& value, float low = 0.F, float high = 0.F) {
        if (!key.starts_with(prefix) || slots.contains(key)) return;
        Json entry{{"type", Defaults::kind<T>()}, {"value",value}};
        if constexpr (std::is_same_v<T,float>) {
            entry["min"] = low;
            entry["max"] = high;
            if (key == "nane.camera.mouse_sensitivity") entry["step"] = .0001F;
        }
        slots[std::string(key)] = std::move(entry);
    });
    return slots.size() != initial;
}

bool GameplaySession::load_project_defaults(const SceneDocument& scene, std::string& error, bool restarting) {
    return load_project_defaults(scene, error, restarting ? GameplayStart::restart : GameplayStart::standalone);
}

bool GameplaySession::load_project_defaults(const SceneDocument& scene, std::string& error, GameplayStart start) {
    error.clear();
    if (active_) { error = "Stop gameplay before loading defaults."; return false; }
    Defaults next;
    if (!content_asset_root_.empty()) {
        ProjectBindings bindings;
        if (!bindings.load(content_asset_root_, {}, error) ||
            !next.read(bindings.document().at("slots"), error, start)) return false;
    }
    if (!next.node.empty()) {
        auto& setup = next.player;
        const auto uuid = parse_scene_uuid(next.node);
        const auto node = uuid ? scene.find_by_uuid(*uuid) : SceneNodeId{};
        const auto world = node ? scene_world_matrix(scene, node) : std::nullopt;
        if (!world) { error = "Cannot resolve nane.player.node in this scene: " + next.node; return false; }
        setup.custom_player_node = node;
        setup.spawn_position = glm::vec3((*world)[3]);
        setup.spawn_yaw_radians = std::atan2((*world)[2].x, (*world)[2].z);
        setup.animated_character_config.model_scale = {
            glm::length(glm::vec3((*world)[0])), glm::length(glm::vec3((*world)[1])),
            glm::length(glm::vec3((*world)[2]))};
    }
    if (start == GameplayStart::restart) next.ui.start_in_main_menu = false;
    player_setup_ = std::move(next.player);
    camera_ = ThirdPersonCamera(next.camera);
    default_camera_look_enabled_ = next.look;
    game_ui_.configure(next.ui);
    game_ui_configured_ = next.has_ui;
    return true;
}

} // namespace nane
