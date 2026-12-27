#pragma once
#include "editor_workspace.hpp"
#include "nane_editor_panels.h"
#include <imgui_internal.h>
#include <array>
#include <cstdio>
#include <string_view>
#include <utility>

namespace nane::editor_panels {

// The settings handler belongs to this context. Standalone previews and the
// game can use the same widgets without registering an editor workspace.
inline EditorWorkspace* workspace() {
    const auto* handler = ImGui::FindSettingsHandler("Nane");
    return handler ? static_cast<EditorWorkspace*>(handler->UserData) : nullptr;
}

template<class Draw>
inline bool expandable(const char* label, Draw draw) {
    auto* state = workspace();
    const auto id = ImGui::GetID(label);
    if (state) {
        const auto saved = state->sections.find(id);
        if (saved != state->sections.end()) ImGui::SetNextItemOpen(saved->second);
    }
    const bool open = draw();
    if (state && ImGui::GetItemID() == id && ImGui::IsItemToggledOpen()) state->sections[id] = open;
    return open;
}

inline bool section(const char* label, ImGuiTreeNodeFlags flags = 0) {
    return expandable(label, [&] { return ImGui::CollapsingHeader(label, flags); });
}

template<class... Args>
inline bool tree(const char* label, ImGuiTreeNodeFlags flags = 0, Args... args) {
    return expandable(label, [&] { return ImGui::TreeNodeEx(label, flags, args...); });
}

// The editor owns this ImGui context. The shared IO slot also reaches native
// panels hosted by a DLL with its own ImGui globals. Never cache DLL pointers.
class Scope {
    NaneServices plugins_, module_;
    void* previous_; // borrowed from the host
public:
    Scope(NaneServices plugins, NaneServices module) noexcept
        : plugins_(plugins), module_(module), previous_(std::exchange(ImGui::GetIO().UserData,this)) {}
    ~Scope() { ImGui::GetIO().UserData = previous_; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    template<class Visitor>
    static void components(Visitor visit) {
        const auto* scope = static_cast<const Scope*>(ImGui::GetIO().UserData);
        if (!scope) return;
        constexpr std::string_view prefix{NANE_EDITOR_COMPONENT_PREFIX};
        for (const auto services : {scope->plugins_,scope->module_}) {
            if (!services.at) continue;
            for (uint32_t i = 0; const auto* s = services.at(services.context,i); ++i) {
                if (!s->name || !std::string_view(s->name).starts_with(prefix) || !s->table ||
                    s->version != NANE_EDITOR_COMPONENT_VERSION || s->bytes < sizeof(NaneEditorComponentV1)) continue;
                const auto& type = *static_cast<const NaneEditorComponentV1*>(s->table);
                const char* key = s->name + prefix.size();
                if (*key && type.label && type.fields) visit(key, type);
            }
        }
    }

    static NaneEditorUiV1 widgets(const char* panel, const char* tab) {
        return {
            panel,tab,
            [](const char* label) { ImGui::SeparatorText(label); },
            [](const char* text) { ImGui::TextWrapped("%s",text); },
            [](const char* text) {
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s",text);
            },
            [](const char* label, int* value) -> int {
                bool checked = *value != 0;
                if (!ImGui::Checkbox(label,&checked)) return 0;
                *value = checked;
                return 1;
            },
            [](const char* label, float* value, float step, float lo, float hi) -> int {
                return ImGui::DragFloat(label,value,step,lo,hi,"%.2f",ImGuiSliderFlags_AlwaysClamp);
            },
            [](const char* label, int* value, float step, int lo, int hi) -> int {
                return ImGui::DragInt(label,value,step,lo,hi,"%d",ImGuiSliderFlags_AlwaysClamp);
            },
            [](const char* label, int* value, const char* const* options, int count) -> int {
                return options && count > 0 && ImGui::Combo(label,value,options,count);
            },
            [](const char* label, char* text, uint32_t bytes) -> int {
                return text && bytes && ImGui::InputText(label,text,bytes);
            },
            [](const char* label) -> int { return ImGui::Button(label); },
            []() -> int { return ImGui::IsItemDeactivatedAfterEdit(); }
        };
    }

    static void draw(const char* panel, const char* tab = nullptr) {
        const auto* scope = static_cast<const Scope*>(ImGui::GetIO().UserData);
        if (!scope) return;
        const auto ui = widgets(panel, tab);
        int source = 0;
        for (const auto& services : {scope->plugins_,scope->module_}) {
            ++source;
            if (!services.at) continue;
            for (uint32_t i=0; const auto* service = services.at(services.context,i); ++i) {
                if (!service->name || !std::string_view(service->name).starts_with(NANE_EDITOR_PANEL_PREFIX) ||
                    service->version != NANE_EDITOR_PANEL_VERSION || service->bytes < sizeof(NaneEditorPanelV1) ||
                    !service->table) continue;
                const auto& part = *static_cast<const NaneEditorPanelV1*>(service->table);
                if (!part.draw || !part.panel || std::string_view(part.panel) != panel ||
                    std::string_view(part.tab ? part.tab : "") != (tab ? tab : "")) continue;
                ImGui::PushID(source);
                ImGui::PushID(service->name);
                part.draw(part.context, &ui);
                ImGui::PopID();
                ImGui::PopID();
            }
        }
    }

    template<class Visitor>
    static void windows(Visitor visit) {
        const auto* scope = static_cast<const Scope*>(ImGui::GetIO().UserData);
        auto* state = workspace();
        if (!scope || !state) return;
        constexpr std::string_view prefix{NANE_EDITOR_WINDOW_PREFIX};
        for (const auto& services : {scope->plugins_, scope->module_}) {
            if (!services.at) continue;
            for (uint32_t i = 0; const auto* s = services.at(services.context, i); ++i) {
                if (!s->name || !s->table || s->version != NANE_EDITOR_WINDOW_VERSION ||
                    s->bytes < sizeof(NaneEditorWindowV1)) continue;
                const std::string_view key(s->name);
                if (!key.starts_with(prefix) || key.size() == prefix.size() || key.size() > 256 ||
                    key.find_first_of("=\r\n#") != key.npos) continue;
                const auto& window = *static_cast<const NaneEditorWindowV1*>(s->table);
                if (!window.title || !*window.title || !window.draw) continue;
                std::array<char, 512> name;
                const int length = std::snprintf(name.data(), name.size(), "%s###%s", window.title, s->name);
                if (length <= 0 || static_cast<std::size_t>(length) >= name.size()) continue;
                visit(name.data(), state->panels(key, window.default_open != 0), window);
            }
        }
    }
};

// Use these two entry points for every editor window and nested tab. They
// preserve ImGui's Begin/End contract, including collapsed or hidden panels.
template<class Header>
inline bool begin(const char* name, bool* open, ImGuiWindowFlags flags, Header header) {
    // A restored dock can span editor and plugin windows. None of their
    // first Begin calls should take selection from the saved tab.
    if (ImGui::GetFrameCount() == 1 && workspace()) flags |= ImGuiWindowFlags_NoFocusOnAppearing;
    if (!ImGui::Begin(name,open,flags)) return false;
    header();
    Scope::draw(name);
    return true;
}
inline bool begin(const char* name, bool* open = nullptr, ImGuiWindowFlags flags = 0) {
    return begin(name,open,flags,[] {});
}
inline bool begin_tab(const char* panel, const char* name, bool* open = nullptr, ImGuiTabItemFlags flags = 0) {
    // Queue selection only while the bar is being populated for the first
    // time. Forcing it every frame would override mouse and keyboard changes.
    if (const auto* bar = ImGui::GetCurrentTabBar(); bar && bar->PrevFrameVisible < 0) {
        if (const auto* state = workspace()) {
            const auto saved = state->tabs.find(bar->ID);
            if (saved != state->tabs.end() && saved->second == ImGui::GetID(name))
                flags |= ImGuiTabItemFlags_SetSelected;
        }
    }
    if (!ImGui::BeginTabItem(name,open,flags)) return false;
    Scope::draw(panel,name);
    return true;
}

inline void window_menu() {
    Scope::windows([](const char* name, bool& open, const NaneEditorWindowV1&) {
        ImGui::MenuItem(name, nullptr, &open);
    });
}

inline void draw_windows(ImGuiWindowFlags flags) {
    Scope::windows([flags](const char* name, bool& open, const NaneEditorWindowV1& window) {
        if (!open) return;
        ImGui::SetNextWindowSize({420, 360}, ImGuiCond_FirstUseEver);
        if (begin(name, &open, flags)) {
            const NaneEditorWindowUiV1 ui{
                Scope::widgets(window.title, nullptr),
                [](const char* label, int initial) -> int {
                    auto& values = workspace()->sections;
                    const auto id = ImGui::GetID(label);
                    const auto it = values.find(id);
                    bool value = it == values.end() ? initial != 0 : it->second;
                    if (ImGui::Checkbox(label, &value)) values[id] = value;
                    return value;
                },
                [](const char* label, int initial) -> int {
                    return section(label, initial ? ImGuiTreeNodeFlags_DefaultOpen : 0);
                },
                [](const char* id, const char* const* labels, int count) {
                    int selected = -1;
                    if (id && labels && count > 0 && ImGui::BeginTabBar(id)) {
                        for (int i = 0; i < count; ++i) {
                            if (labels[i] && begin_tab(ImGui::GetCurrentWindow()->Name, labels[i])) {
                                selected = i;
                                ImGui::EndTabItem();
                            }
                        }
                        ImGui::EndTabBar();
                    }
                    return selected;
                }
            };
            window.draw(window.context, &ui);
        }
        ImGui::End();
    });
}

} // namespace nane::editor_panels
