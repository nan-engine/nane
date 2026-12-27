#include "editor_workspace.hpp"
#include "editor_panels.hpp"

#include <imgui.h>

#include <iostream>
#include <string>

namespace {

struct Session {
    nane::EditorWorkspace workspace;
    Session() {
        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::GetIO().DisplaySize = {800, 600};
        ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        workspace.register_settings();
    }
    ~Session() { ImGui::DestroyContext(); }
};

bool check_workspace() {
    constexpr auto legacy = "[Window][Weather]\nSize=422,860\nDockId=0x00000001,1\n\n"
                            "[Window][Material Editor]\nDockId=0x00000004\n\n";
    std::string settings;
    nane::EditorWorkspace expected;
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(legacy);
        auto& w = editor.workspace;
        if (w.camera_speed_multiplier != 1.0F) return false;
        if (!w.panels("Weather") || w.panels("MaterialEditor") || !w.panels("AudioInput")) return false;

        // Loading a previously docked Weather window with no provider hides it
        // without discarding the preference for the next enabled session.
        if (w.weather_panel_visible(false) || !w.weather_panel_visible(true)) return false;
        w.panels("Weather") = false;
        if (w.weather_panel_visible(true)) return false;
        w.panels("Weather") = true;
        w.panels("AnimationGameplay") = w.panels("UiLocalization") = false;
        w.panels("Participants") = w.panels("MaterialEditor") = w.panels("WhiteBox") = true;
        w.panels("Sequencer") = w.panels("NavigationAI") = w.panels("AudioInput") = false;
        w.panels("Extras.Test window") = true;
        w.panels("Snap") = false;
        w.panels("Optional tab", true) = false;
        w.toggles("Provider.Markers", true) = false;
        w.choices["Provider.Mode"] = 3;
        w.asset_folder = "art/collection=2";
        w.model_path = "models/test.naneasset.json";
        w.material_path = "materials/test.nanematerial.json";
        w.sequence_path = "cutscenes/test.json";
        w.selected_uuid = "23db1fe2-fb25-472c-90ca-49393c5ab30c";
        w.motion_blur.camera_fade_end = 800.F;
        w.skeleton = w.splines = w.navigation = w.viewport_stats = false;
        w.camera_speed_multiplier = 37.25F;
        w.wireframe = w.weather_preview = true;
        w.asset_grid = false;
        w.compact_ui = false;
        w.viewport_stats = true;
        w.backdrop = nane::EditorBackdrop::grid;
        w.operation = nane::EditorGizmoOperation::scale;
        w.space = nane::EditorGizmoSpace::local;
        w.snap = true;
        w.translation_snap = 1.25F;
        w.rotation_snap = 45.F;
        w.scale_snap = 0.025F;
        w.lock_camera = false;
        w.curves = w.sequencer_settings = true;
        w.timeline_zoom = 3.5F;
        w.terrain_tools = w.level_generator = w.streaming = true;
        w.ocean = w.navmesh = w.pathfinder = false;
        w.snow = w.behavior = true;
        w.x = -1500;
        w.y = 90;
        w.width = 1280;
        w.height = 800;
        w.maximized = true;
        expected = w;
        expected.has_section = true;
        settings = ImGui::SaveIniSettingsToMemory();
    }
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(settings.c_str());
        if (editor.workspace != expected) return false;
        if (!editor.workspace.panels("Extras.Test window") || editor.workspace.panels("Optional tab", true) ||
            editor.workspace.toggles("Provider.Markers", true) ||
            editor.workspace.choice("Provider.Mode", 3) != 3 || editor.workspace.choice("Provider.Mode", 2))
            return false;
        editor.workspace.panels("Weather") = false;
        settings = ImGui::SaveIniSettingsToMemory();
        if (!settings.contains("[Window][Weather]")) return false;
    }
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(settings.c_str());
        expected.panels("Weather") = false;
        if (editor.workspace != expected) return false;
        ImGui::LoadIniSettingsFromMemory("[Nane][Workspace]\nWeather=2\nBackdrop=999\nOperation=-1\nSpace=9\n"
            "CameraSpeedMultiplier=0\nCameraSpeedMultiplier=101\nCameraSpeedMultiplier=nan\n"
            "TranslationSnap=nan\nScaleSnap=0\nRotationSnap=1000\nTimelineZoom=2oops\n"
            "WindowWidth=99999999999999999\nUnknown=3\nSequencer=0\n"
            "Panel.Bad=2\nToggle.Bad=yes\nChoice.Bad=2x\nSection.00000000=1\nTab.12345678=notanid\n");
        expected = {};
        expected.has_section = true;
        expected.panels("Sequencer") = false;
        if (editor.workspace != expected) return false;
    }
    return true;
}

bool check_plugin_window() {
    namespace panels = nane::editor_panels;
    struct Tool { int count{}; bool enabled{}; ImVec2 button; } tool;
    const NaneEditorWindowV1 window{"Preview", 1, &tool, [](void* context, const NaneEditorWindowUiV1* ui) {
        auto& tool = *static_cast<Tool*>(context);
        ++tool.count;
        tool.enabled = ui->option("Show bounds", 0);
        tool.button = ImGui::GetItemRectMin();
        if (ui->section("Options", 1)) {
            const char* pages[]{"A", "B"};
            if (ui->tabs("Pages", pages, 2) >= 0) ui->widgets.text("Options");
        }
    }};
    constexpr auto key = NANE_EDITOR_WINDOW_PREFIX "example.test";
    const NaneService entry{key, NANE_EDITOR_WINDOW_VERSION, sizeof(window), &window};
    const NaneServices services{&entry, nullptr, [](const void* data, uint32_t index) {
        return index == 0 ? static_cast<const NaneService*>(data) : nullptr;
    }};
    const auto frame = [&] {
        ImGui::NewFrame();
        {
            const panels::Scope active(services, {});
            panels::draw_windows(0);
        }
        ImGui::Render();
    };
    std::string saved;
    {
        Session editor;
        frame();
        frame();
        if (tool.count == 0 || tool.enabled) return false;
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(tool.button.x + 7.F, tool.button.y + 7.F);
        frame();
        io.AddMouseButtonEvent(0, true);
        frame();
        io.AddMouseButtonEvent(0, false);
        frame();
        if (!tool.enabled) return false;
        editor.workspace.panels(key) = false;
        saved = ImGui::SaveIniSettingsToMemory();
    }
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(saved.c_str());
        tool = {};
        frame();
        if (tool.count != 0) return false;
        editor.workspace.panels(key) = true;
        frame();
        frame();
        if (!tool.enabled) return false;
    }
    return true;
}

bool check_dock_selection() {
    constexpr const char* windows[] = {"Outline", "Tools", "Extension"};
    const auto draw = [&](bool build, int click = -1) {
        ImGui::NewFrame();
        const auto id = ImGui::DockSpaceOverViewport();
        if (build) {
            for (auto* name : windows) ImGui::DockBuilderDockWindow(name, id);
            ImGui::DockBuilderFinish(id);
        }
        for (auto* name : windows) {
            nane::editor_panels::begin(name);
            ImGui::End();
        }
        const auto* dock = ImGui::DockBuilderGetNode(id);
        if (click >= 0 && dock && dock->TabBar) {
            // Same pending selection as clicking a dock tab in the save frame.
            const auto* window = ImGui::FindWindowByName(windows[click]);
            if (auto* tab = ImGui::TabBarFindTabByID(dock->TabBar, window->TabId))
                ImGui::TabBarQueueFocus(dock->TabBar, tab);
        }
        ImGui::Render();
        return dock && dock->VisibleWindow ? dock->VisibleWindow->TabId : 0U;
    };
    std::string saved;
    for (int selected : {1, 0, 2}) {
        {
            Session editor;
            if (!saved.empty()) ImGui::LoadIniSettingsFromMemory(saved.c_str());
            draw(saved.empty());
            draw(false);
            draw(false, selected);
            saved = editor.workspace.serialize_settings();
        }
        Session reopened;
        ImGui::LoadIniSettingsFromMemory(saved.c_str());
        draw(false);
        draw(false);
        if (draw(false) != ImGui::FindWindowByName(windows[selected])->TabId) return false;
    }
    return true;
}

bool check_widgets() {
    namespace panels = nane::editor_panels;
    ImVec2 header{};
    bool details = false;
    const auto draw = [&](int select = -1) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({10, 10});
        ImGui::SetNextWindowSize({420, 350});
        int active = -1;
        if (panels::begin("Future tool")) {
            details = panels::section("Advanced");
            header = ImGui::GetItemRectMin();
            if (ImGui::BeginTabBar("##pages")) {
                for (int i = 0; i < 2; ++i) {
                    if (panels::begin_tab("Future tool", i ? "Second" : "First", nullptr,
                                          i == select ? ImGuiTabItemFlags_SetSelected : 0)) {
                        active = i;
                        ImGui::EndTabItem();
                    }
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
        ImGui::Render();
        return active;
    };
    std::string saved;
    {
        Session editor;
        draw();
        if (draw() != 0 || details) return false;
        auto& io = ImGui::GetIO();
        io.AddMousePosEvent(header.x + 8.F, header.y + 7.F);
        draw();
        io.AddMouseButtonEvent(0, true);
        draw();
        io.AddMouseButtonEvent(0, false);
        draw(1);
        if (!details) return false;
        // A click can queue the new tab in the same frame as Save.
        saved = ImGui::SaveIniSettingsToMemory();
        if (!saved.contains("Tab.") || !saved.contains("Section.")) return false;
    }
    {
        Session hidden;
        ImGui::LoadIniSettingsFromMemory(saved.c_str());
        saved = ImGui::SaveIniSettingsToMemory();
    }
    {
        Session editor;
        ImGui::LoadIniSettingsFromMemory(saved.c_str());
        draw();
        if (draw() != 1 || !details) return false;
        draw(0);
        if (draw() != 0) return false;
    }
    {
        Session other_project;
        draw();
        if (draw() != 0 || details) return false;
    }
    return true;
}

} // namespace

int main() {
    if (check_workspace() && check_widgets() && check_plugin_window() && check_dock_selection()) return 0;
    std::cerr << "Editor workspace migration or persistence failed\n";
    return 1;
}
