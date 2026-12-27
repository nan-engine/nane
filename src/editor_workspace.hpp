#pragma once

#include "motion_blur.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

struct SDL_Window;

namespace nane {

enum class EditorGizmoOperation : std::uint8_t {
    translate,
    rotate,
    scale,
};

enum class EditorBackdrop : std::uint8_t { automatic, scene, grid };

enum class EditorGizmoSpace : std::uint8_t {
    world,
    local,
};

// A window and its menu item share the same flag. References stay valid when
// another panel is registered during drawing. Keep IDs stable across renames.
struct WorkspaceFlags {
    std::map<std::string, bool, std::less<>> values;

    bool& operator()(std::string_view id, bool initial = false) {
        const auto it = values.find(id);
        if (it != values.end()) return it->second;
        return values.emplace(id, initial).first->second;
    }
    bool enabled(std::string_view id) const {
        const auto it = values.find(id);
        return it != values.end() && it->second;
    }
    bool operator==(const WorkspaceFlags&) const = default;
};

// Only workspace preferences belong here. Document data, active tools and
// operations (Play, sharing, imports, pending edits) have separate lifetimes.
struct EditorWorkspace {
    static constexpr float min_camera_speed_multiplier = 0.1F;
    static constexpr float max_camera_speed_multiplier = 100.0F;

    bool has_section = false;
    static WorkspaceFlags default_panels() {
        return {{{"AnimationGameplay", true}, {"UiLocalization", true}, {"Sequencer", true},
                 {"NavigationAI", true}, {"AudioInput", true}}};
    }
    WorkspaceFlags panels = default_panels();
    WorkspaceFlags toggles;
    std::map<std::string, int, std::less<>> choices;
    template<class T>
    std::optional<T> choice(std::string_view id, T maximum) const {
        auto it = choices.find(id);
        if (it == choices.end() || it->second < 0 || it->second > static_cast<int>(maximum))
            return std::nullopt;
        return static_cast<T>(it->second);
    }
    MotionBlurSettings motion_blur{};
    std::map<std::uint32_t, bool> sections;
    std::map<std::uint32_t, std::uint32_t> tabs;
    std::string asset_folder, material_path, model_path, sequence_path, selected_uuid;
    bool skeleton = true;
    bool splines = true;
    bool navigation = true;
    bool viewport_stats = false;
    EditorBackdrop backdrop = EditorBackdrop::automatic;
    float camera_speed_multiplier = 1.0F;
    bool compact_ui = true;
    bool asset_grid = true;
    bool wireframe = false;
    bool weather_preview = false;
    EditorGizmoOperation operation = EditorGizmoOperation::translate;
    EditorGizmoSpace space = EditorGizmoSpace::world;
    bool snap = false;
    float translation_snap = 0.5F;
    float rotation_snap = 15.0F;
    float scale_snap = 0.1F;
    bool lock_camera = true;
    bool curves = false;
    bool sequencer_settings = false;
    float timeline_zoom = 1.0F;
    bool terrain_tools = false;
    bool level_generator = false;
    bool streaming = false;
    bool ocean = true;
    bool snow = false;
    bool navmesh = true;
    bool pathfinder = true;
    bool behavior = false;

    int x = 0, y = 0, width = 0, height = 0;
    bool maximized = false;

    [[nodiscard]] bool weather_panel_visible(bool available) const {
        return available && panels.enabled("Weather");
    }
    bool operator==(const EditorWorkspace&) const = default;
    // The workspace must outlive the ImGui context.
    void register_settings();
    // Borrowed from the current ImGui context until its next settings update.
    [[nodiscard]] std::string_view serialize_settings() const;
    void remember_window(SDL_Window* window) noexcept;
    void restore_window(SDL_Window* window) const noexcept;
};

} // namespace nane
