#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace nane {
enum class MeshShaderMode : std::uint8_t { off, vegetation, terrain, on };

struct DepthGeometryStats {
    std::uint64_t bytes{}, referenced{}, positions{}, skin_bytes{};
    std::uint32_t skin_camera_groups{}, skin_sun_groups{};
    std::uint32_t models{}, narrow{}, point_groups{}, spot_groups{};
    // Recorded groups include indirect draws which visibility can empty.
    // The sun count includes each cascade actually recorded in this frame.
    std::uint32_t camera_groups{}, sun_groups{}, camera_batches{}, sun_batches{};
    // Previous completed frame slot, only with NANE_PROFILE_DEPTH=1.
    std::uint32_t measured_passes{};
    std::uint64_t camera_primitives{}, camera_vs{}, sun_primitives{}, sun_vs{};
};

struct MeshShaderStats {
    MeshShaderMode mode = MeshShaderMode::off;
    std::uint32_t draw_commands = 0, terrain_commands = 0;
    bool enabled = false;
    bool tasks = false;
    std::uint32_t static_batches = 0, static_groups = 0, hiz_dispatches = 0;
    DepthGeometryStats depth{};
};

[[nodiscard]] constexpr std::optional<MeshShaderMode> parse_mesh_shader_mode(std::string_view mode) noexcept {
    if (mode == "off") return MeshShaderMode::off;
    if (mode == "vegetation") return MeshShaderMode::vegetation;
    if (mode == "terrain") return MeshShaderMode::terrain;
    if (mode == "on") return MeshShaderMode::on;
    return std::nullopt;
}
[[nodiscard]] constexpr std::string_view to_token(MeshShaderMode mode) noexcept {
    switch (mode) {
    case MeshShaderMode::vegetation: return "vegetation";
    case MeshShaderMode::terrain: return "terrain";
    case MeshShaderMode::on: return "on";
    default: return "off";
    }
}
} // namespace nane
