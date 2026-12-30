#pragma once

#include "lighting_settings.hpp"

namespace nane {

// Transient display state, never part of scene lighting or its undo history.
enum class VoxelDebugView : std::uint32_t { off, grid, cascades, voxels };
inline constexpr std::array<std::string_view, 4> voxel_debug_names{"off", "grid", "cascades", "voxels"};

struct VoxelDebugSettings {
    VoxelDebugView view{};
    std::uint32_t cascade{}; // 0 blends all published levels, 1..N isolates one.
};

[[nodiscard]] constexpr VoxelDebugSettings cycle_voxel_debug(
    VoxelDebugSettings current, bool select_level, bool reset) noexcept {
    if (reset) return {};
    if (select_level) {
        if (current.view == VoxelDebugView::off) current.view = VoxelDebugView::grid;
        current.cascade = (current.cascade + 1U) % (gi_cascade_count + 1U);
    } else {
        current.view = static_cast<VoxelDebugView>(
            (static_cast<unsigned>(current.view) + 1U) % voxel_debug_names.size());
        if (current.view == VoxelDebugView::off) current.cascade = 0;
    }
    return current;
}

} // namespace nane
