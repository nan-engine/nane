#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include <vector>

namespace nane {

[[nodiscard]] std::vector<std::uint32_t> read_shader_words(const std::filesystem::path& path,
                                                         std::size_t limit=16U<<20);

inline constexpr std::array<std::string_view, 4> ocean_shader_files{
    "ocean.frag.spv", "ocean_aa.frag.spv", "ocean_sss.frag.spv", "ocean_aa_sss.frag.spv"};

// Structural check for the packaged entry point. Full Vulkan validation is
// performed by spirv-val when the author compiles the project shader.
[[nodiscard]] inline bool has_shader_entry(std::span<const std::uint32_t> words, std::uint32_t model) noexcept {
    if (words.size() < 5 || words[0] != 0x07230203U || words[3] == 0 || words[4] != 0) return false;
    bool found = false;
    for (std::size_t i = 5; i < words.size();) {
        const auto length = words[i] >> 16U;
        if (length == 0 || length > words.size() - i) return false;
        if ((words[i] & 0xffffU) == 15 && length >= 5 && words[i+1] == model &&
            words[i+3] == 0x6e69616dU && (words[i+4] & 0xffU) == 0) found = true;
        i += length;
    }
    return found;
}
[[nodiscard]] inline bool has_shader_main(std::span<const std::uint32_t> words, bool vertex, bool compute=false) noexcept {
    return has_shader_entry(words, compute ? 5U : vertex ? 0U : 4U);
}
[[nodiscard]] inline bool has_fragment_main(std::span<const std::uint32_t> words) noexcept {
    return has_shader_main(words, false);
}
} // namespace nane
