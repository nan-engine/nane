#include "editor_workspace.hpp"

#include <SDL3/SDL.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <memory>
#include <string_view>

namespace nane {
namespace {

// Use the same names and bounds when reading and writing the editor section.
template<class Visit>
void fields(EditorWorkspace& w, Visit visit) {
    visit("Skeleton", w.skeleton);
    visit("Splines", w.splines);
    visit("NavigationOverlay", w.navigation);
    visit("ViewportStats", w.viewport_stats);
    visit("Backdrop", w.backdrop, 0, static_cast<int>(EditorBackdrop::grid));
    visit("CameraSpeedMultiplier", w.camera_speed_multiplier,
          EditorWorkspace::min_camera_speed_multiplier, EditorWorkspace::max_camera_speed_multiplier);
    visit("CompactUi", w.compact_ui);
    visit("AssetGrid", w.asset_grid);
    visit("Wireframe", w.wireframe);
    visit("WeatherPreview", w.weather_preview);
    visit("Operation", w.operation, 0, static_cast<int>(EditorGizmoOperation::scale));
    visit("Space", w.space, 0, static_cast<int>(EditorGizmoSpace::local));
    visit("Snap", w.snap);
    visit("TranslationSnap", w.translation_snap, 0.01F, 100.F);
    visit("RotationSnap", w.rotation_snap, 0.01F, 100.F);
    visit("ScaleSnap", w.scale_snap, 0.01F, 100.F);
    visit("LockCamera", w.lock_camera);
    visit("Curves", w.curves);
    visit("SequencerSettings", w.sequencer_settings);
    visit("TimelineZoom", w.timeline_zoom, 0.25F, 8.F);
    visit("TerrainTools", w.terrain_tools);
    visit("LevelGenerator", w.level_generator);
    visit("Streaming", w.streaming);
    visit("Ocean", w.ocean);
    visit("Snow", w.snow);
    visit("NavMesh", w.navmesh);
    visit("Pathfinder", w.pathfinder);
    visit("Behavior", w.behavior);
    visit("BlurMode", w.motion_blur.mode, 0, static_cast<int>(MotionBlurMode::all));
    visit("BlurQuality", w.motion_blur.quality, 0, static_cast<int>(MotionBlurQuality::high));
    visit("BlurShutter", w.motion_blur.shutter, 0, static_cast<int>(MotionBlurShutter::trailing));
    visit("BlurAngle", w.motion_blur.shutter_angle_degrees, 0.F, 360.F);
    visit("BlurRadius", w.motion_blur.maximum_radius_pixels, 1.F, 64.F);
    visit("BlurFadeStart", w.motion_blur.camera_fade_start, 0.F, 10000.F);
    visit("BlurFadeEnd", w.motion_blur.camera_fade_end, 0.F, 10000.F);
    visit("WindowX", w.x, -100000, 100000);
    visit("WindowY", w.y, -100000, 100000);
    visit("WindowWidth", w.width, 0, 32768);
    visit("WindowHeight", w.height, 0, 32768);
    visit("Maximized", w.maximized);
}

constexpr bool valid_key(std::string_view id) noexcept {
    return !id.empty() && id.size() <= 256 && id.find_first_of("\r\n=") == id.npos;
}

// These IDs use the ImGui ID stack, including the window, bar and plugin scope.
bool read_id(std::string_view text, std::uint32_t& id) noexcept {
    if (text.size() != 8) return false;
    const auto end = std::to_address(text.end());
    const auto result = std::from_chars(std::to_address(text.begin()), end, id, 16);
    return result.ec == std::errc{} && result.ptr == end && id != 0;
}

void read_field(EditorWorkspace& workspace, std::string_view line) {
    const auto separator = line.find('=');
    if (separator == line.npos) return;
    const auto key = line.substr(0, separator);
    const auto value = line.substr(separator + 1);
    constexpr std::size_t max_entries = 8192;
    if (key.starts_with("Choice.")) {
        const auto id = key.substr(7);
        int number{};
        const auto end = std::to_address(value.end());
        const auto result = std::from_chars(std::to_address(value.begin()), end, number);
        if (valid_key(id) && result.ec == std::errc{} && result.ptr == end && number >= 0 &&
            workspace.choices.size() < max_entries)
            workspace.choices[std::string(id)] = number;
        return;
    }
    if (key.starts_with("Tab.")) {
        std::uint32_t bar{}, tab{};
        if (read_id(key.substr(4), bar) && read_id(value, tab) && workspace.tabs.size() < max_entries)
            workspace.tabs[bar] = tab;
        return;
    }
    if (value == "0" || value == "1") {
        if (key.starts_with("Section.")) {
            std::uint32_t id{};
            if (read_id(key.substr(8), id) && workspace.sections.size() < max_entries)
                workspace.sections[id] = value == "1";
            return;
        }
        if (key.starts_with("Panel.") || key.starts_with("Toggle.")) {
            auto& flags = key.starts_with("Panel.") ? workspace.panels : workspace.toggles;
            const auto id = key.substr(key.find('.') + 1);
            if (valid_key(id) && flags.values.size() < max_entries) flags(id) = value == "1";
            return;
        }
        // Before panel registration the editor wrote these keys without a prefix.
        if (key == "AnimationGameplay" || key == "UiLocalization" || key == "Sequencer" ||
            key == "NavigationAI" || key == "AudioInput" || key == "Weather" || key == "Participants" ||
            key == "MaterialEditor" || key == "WhiteBox" || key == "Team") {
            workspace.panels(key) = value == "1";
            return;
        }
    }
    if (value.size() <= 32767) {
        if (key == "AssetFolder") { workspace.asset_folder = value; return; }
        if (key == "MaterialPath") { workspace.material_path = value; return; }
        if (key == "ModelPath") { workspace.model_path = value; return; }
        if (key == "SequencePath") { workspace.sequence_path = value; return; }
        if (key == "SelectedNode") { workspace.selected_uuid = value; return; }
    }
    fields(workspace, [&]<class T, class Number = int>(
        const char* name, T& target, Number low = 0, Number high = 1) {
        if (key != name) return;
        Number number{};
        const auto end = std::to_address(value.end());
        const auto result = std::from_chars(std::to_address(value.begin()), end, number);
        if (result.ec == std::errc{} && result.ptr == end &&
            number >= low && number <= high)
            target = static_cast<T>(number);
    });
}

} // namespace

void EditorWorkspace::register_settings() {
    ImGuiSettingsHandler handler;
    handler.TypeName = "Nane";
    handler.TypeHash = ImHashStr(handler.TypeName);
    handler.UserData = this;
    handler.ReadInitFn = [](ImGuiContext*, ImGuiSettingsHandler* h) {
        *static_cast<EditorWorkspace*>(h->UserData) = {};
    };
    handler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler* h, const char* name) -> void* {
        if (std::string_view(name) != "Workspace") return nullptr;
        static_cast<EditorWorkspace*>(h->UserData)->has_section = true;
        return h->UserData;
    };
    handler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void* entry, const char* line) {
        read_field(*static_cast<EditorWorkspace*>(entry), line);
    };
    handler.ApplyAllFn = [](ImGuiContext*, ImGuiSettingsHandler* h) {
        auto& w = *static_cast<EditorWorkspace*>(h->UserData);
        if (w.has_section) return;
        // Legacy layouts have no visibility flags. Only user-docked optional
        // panels are evidence of intent; Material Editor is docked by default.
        const auto docked = [](const char* name) {
            const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr(name));
            return settings && settings->DockId != 0;
        };
        w.panels("Weather") = docked("Weather");
        w.panels("Participants") = docked("Participants");
        w.panels("WhiteBox") = docked("White Box");
    };
    handler.WriteAllFn = [](ImGuiContext* ctx, ImGuiSettingsHandler* h, ImGuiTextBuffer* out) {
        out->append("[Nane][Workspace]\n");
        auto& workspace = *static_cast<EditorWorkspace*>(h->UserData);
        // ImGui writes dock selections, but not nested tab bars. Merge instead
        // of replacing so hidden panels and temporarily absent plugins survive.
        for (int i = 0; i < ctx->TabBars.GetMapSize(); ++i) {
            const auto* bar = ctx->TabBars.TryGetMapData(i);
            if (!bar || (bar->Flags & ImGuiTabBarFlags_DockNode)) continue;
            const auto selected = bar->NextSelectedTabId ? bar->NextSelectedTabId : bar->SelectedTabId;
            if (selected) workspace.tabs[bar->ID] = selected;
        }
        const auto write_flags = [out](const char* prefix, const WorkspaceFlags& flags) {
            for (const auto& [key, value] : flags.values)
                if (valid_key(key)) out->appendf("%s.%s=%d\n", prefix, key.c_str(), int(value));
        };
        write_flags("Panel", workspace.panels);
        write_flags("Toggle", workspace.toggles);
        for (const auto& [key, value] : workspace.choices)
            if (valid_key(key)) out->appendf("Choice.%s=%d\n", key.c_str(), value);
        for (auto [id, open] : workspace.sections) out->appendf("Section.%08X=%d\n", id, int(open));
        for (auto [bar, tab] : workspace.tabs) out->appendf("Tab.%08X=%08X\n", bar, tab);
        const auto path = [out](const char* name, const std::string& value) {
            if (!value.empty() && value.find_first_of("\r\n") == value.npos)
                out->appendf("%s=%s\n", name, value.c_str());
        };
        path("AssetFolder", workspace.asset_folder);
        path("MaterialPath", workspace.material_path);
        path("ModelPath", workspace.model_path);
        path("SequencePath", workspace.sequence_path);
        path("SelectedNode", workspace.selected_uuid);
        fields(workspace, [out]<class T, class Number = int>(
            const char* name, T value, Number = 0, Number = 1) {
            std::array<char, 32> buffer{};
            const auto result = std::to_chars(buffer.data(), std::to_address(buffer.end()), static_cast<Number>(value));
            if (result.ec != std::errc{}) return;
            out->append(name);
            out->append("=");
            out->append(buffer.data(), result.ptr);
            out->append("\n");
        });
        out->append("\n");
    };
    ImGui::AddSettingsHandler(&handler);
}

std::string_view EditorWorkspace::serialize_settings() const {
    // A click queues the next tab until the next frame. The built-in docking
    // writer only looks at the node, so a save on the click frame would lag.
    for (const auto& entry : ImGui::GetCurrentContext()->DockContext.Nodes.Data) {
        auto* node = static_cast<ImGuiDockNode*>(entry.val_p);
        if (!node || !node->TabBar) continue;
        const auto queued = node->TabBar->NextSelectedTabId;
        if (queued && ImGui::TabBarFindTabByID(node->TabBar, queued)) node->SelectedTabId = queued;
    }
    std::size_t size{};
    const char* data = ImGui::SaveIniSettingsToMemory(&size);
    ImGui::GetIO().WantSaveIniSettings = false;
    return {data, size};
}

void EditorWorkspace::remember_window(SDL_Window* window) noexcept {
    const auto flags = SDL_GetWindowFlags(window);
    if (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_MINIMIZED)) return;
    maximized = (flags & SDL_WINDOW_MAXIMIZED) != 0;
    if (maximized) return;
    SDL_GetWindowPosition(window, &x, &y);
    SDL_GetWindowSize(window, &width, &height);
}

void EditorWorkspace::restore_window(SDL_Window* window) const noexcept {
    if (width > 0 && height > 0) {
        const SDL_Point center{x + width / 2, y + height / 2};
        SDL_Rect area{};
        auto display = SDL_GetDisplayForPoint(&center);
        if (!display) display = SDL_GetPrimaryDisplay();
        if (SDL_GetDisplayUsableBounds(display, &area)) {
            // Keep the title bar reachable after a display is disconnected.
            int top = 0, left = 0, bottom = 0, right = 0;
            SDL_GetWindowBordersSize(window, &top, &left, &bottom, &right);
            const int w = std::min(width, area.w - left - right);
            const int h = std::min(height, area.h - top - bottom);
            if (w > 0 && h > 0) {
                SDL_SetWindowSize(window, w, h);
                SDL_SetWindowPosition(window,
                    std::clamp(x, area.x + left, area.x + area.w - w - right),
                    std::clamp(y, area.y + top, area.y + area.h - h - bottom));
            }
        }
    }
    if (maximized) SDL_MaximizeWindow(window);
}

} // namespace nane
