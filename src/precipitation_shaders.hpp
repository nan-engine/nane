#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

namespace nane {
// Optional project stages in the surface family. Absent stages use the
// engine shaders. Overrides must preserve the corresponding pipeline ABI.
// Optional pair. Set 0 binding 25 is a frame-local SSBO starting with a
// VkDrawIndirectCommand initialized to {3,0,0,0}, followed by 64 bytes per
// candidate. Local size 64. The first uint push constant is the candidate
// count. Append at most one triangle per invocation, keeping firstInstance=0.
// Instance zero of the direct shader still draws the distant atmosphere.
// Older precipitation stages read the inline prefix at binding 22
// without checking the per-cell selector. The matching specialization
// constant in cluster_list.glsl signals support for packed lists even
// after SPIR-V debug names are stripped.
[[nodiscard]] constexpr bool requires_inline_precipitation_lists(
    std::span<const std::uint32_t> words) noexcept {
    constexpr std::uint32_t decorate = 71, spec_id = 1, binding = 33;
    constexpr std::uint32_t cluster_binding = 22, packed_lists_spec_id = 22;
    bool reads_clusters = false;
    for (std::size_t i = 5; i < words.size();) {
        const auto length = words[i] >> 16U;
        if (!length || length > words.size() - i) return true;
        if (length == 4 && (words[i] & 0xffffU) == decorate) {
            if (words[i+2] == spec_id && words[i+3] == packed_lists_spec_id) return false;
            if (words[i+2] == binding && words[i+3] == cluster_binding) reads_clusters = true;
        }
        i += length;
    }
    return reads_clusters;
}

inline constexpr std::string_view snowfall_cull = "snowfall.comp.spv";
inline constexpr std::string_view snowfall_draw = "snowfall_indirect.vert.spv";
inline constexpr std::array<std::string_view, 6> precipitation_shader_files{
    "snowfall.vert.spv", "snowfall.frag.spv", "rain.vert.spv", "rain.frag.spv",
    snowfall_cull, snowfall_draw};
}
