#pragma once

#include <nane/ui_kit.hpp>

namespace nane {

// RMB also controls the fly camera. A drag stays cancelled even if the
// pointer comes back to the original pixel before release.
[[nodiscard]] inline bool viewport_context_click(bool& pressed, bool over_scene) {
    constexpr auto button = ImGuiMouseButton_Right;
    if (ImGui::IsMouseClicked(button)) pressed = over_scene;
    if (!over_scene || ImGui::IsMouseDragging(button)) pressed = false;
    // A fast drag can move and release between two UI frames.
    const auto& io = ImGui::GetIO();
    const float dx = io.MousePos.x - io.MouseClickedPos[button].x;
    const float dy = io.MousePos.y - io.MouseClickedPos[button].y;
    const bool click = pressed && ImGui::IsMouseReleased(button) &&
                       dx * dx + dy * dy < io.MouseDragThreshold * io.MouseDragThreshold;
    if (!ImGui::IsMouseDown(button)) pressed = false;
    return click;
}

struct HierarchyRowInput {
    bool selected;
    bool expansion_toggled;
    bool eye_hovered;
    bool visibility_toggled;
    bool allow_drag;
};

[[nodiscard]] inline HierarchyRowInput hierarchy_row_input(const EditorTreeRowResult row) {
    // UI Kit 1.1 draws the eye in the last 18 px of one InvisibleButton.
    // Preserve that item's ID for drag/drop and the row context menu.
    const float eye_left = ImGui::GetItemRectMax().x - 18.0F;
    const auto& io = ImGui::GetIO();
    const bool hovered = io.MousePos.x >= eye_left && ImGui::IsItemHovered();
    const bool activated = row.selected || row.expansion_toggled;
    const bool from_eye = (activated || ImGui::IsItemActive()) &&
                          io.MouseClickedPos[ImGuiMouseButton_Left].x >= eye_left;
    return {
        .selected = row.selected && !from_eye && !hovered,
        .expansion_toggled = row.expansion_toggled && !from_eye && !hovered,
        .eye_hovered = hovered,
        .visibility_toggled = activated && from_eye && hovered,
        .allow_drag = !from_eye,
    };
}

} // namespace nane
