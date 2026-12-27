#pragma once

#include "tone_mapping.hpp"
#include <filesystem>
#include <map>
#include <optional>
#include <string_view>
#include <cstdint>
#include <vector>
#include <string>

namespace nane {

// Key is the renderer's stage filename. Values are relative to assets/shaders.
// Loading is transactional, including validation of stages not used on this GPU.
using ProjectShaderStages = std::map<std::string, std::filesystem::path, std::less<>>;
inline constexpr auto project_shader_manifest = "stages.nane";
inline constexpr auto legacy_shader_manifest = "stages.json";
[[nodiscard]] bool migrate_shader_manifest(const std::filesystem::path& shader_directory, std::string& error);
[[nodiscard]] inline constexpr std::optional<std::uint32_t> shader_stage_model(std::string_view name) noexcept {
    if (name.ends_with(".vert.spv")) return 0;
    if (name.ends_with(".frag.spv")) return 4;
    if (name.ends_with(".comp.spv")) return 5;
    if (name.ends_with(".task.spv")) return 5364;
    if (name.ends_with(".mesh.spv")) return 5365;
    return {};
}
[[nodiscard]] bool load_project_shaders(const std::filesystem::path& directory,
    const std::filesystem::path& stock, ProjectShaderStages& stages, std::string& error,
    std::vector<std::uint16_t>& programs, bool surface_family = false,
    std::vector<ToneMapper>* mappers = nullptr);

} // namespace nane
