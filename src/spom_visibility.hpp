#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <limits>

namespace nane {

// The two stages share the camera's graphics push block. Check its fifth
// member and the fragment depth contract even in stripped project binaries.
// An incompatible resolve would read the wrong winner and leave holes.
[[nodiscard]] constexpr bool has_spom_visibility_layout(
    std::span<const std::uint32_t> code, bool resolve) noexcept {
    constexpr unsigned execution_mode = 16, type_int = 21, type_vector = 23, type_struct = 30,
                       type_pointer = 32, variable = 59, member_decorate = 72;
    constexpr unsigned early_fragment_tests = 9, depth_replacing = 12, push_constant = 9, offset = 35;
    if (code.size() < 5 || code[0] != 0x07230203U) return false;
    unsigned uint_id = 0, pair_id = 0, block = 0, pointer = 0;
    bool early = false, depth = false, keys = false;
    for (std::size_t i = 5; i < code.size();) {
        const auto count = code[i] >> 16U, op = code[i] & 0xffffU;
        if (!count || count > code.size() - i) return false;
        if (op == execution_mode && count == 3) {
            early |= code[i + 2] == early_fragment_tests;
            depth |= code[i + 2] == depth_replacing;
        } else if (op == type_int && count == 4 && code[i + 2] == 32 && !code[i + 3]) {
            uint_id = code[i + 1];
        } else if (op == type_vector && count == 4 && code[i + 2] == uint_id && code[i + 3] == 2) {
            pair_id = code[i + 1];
        } else if (op == type_struct && count == 10 && pair_id && code[i + 6] == pair_id &&
                   code[i + 2] == uint_id && code[i + 4] == uint_id && code[i + 5] == uint_id && !pointer) {
            block = code[i + 1];
        } else if (op == type_pointer && count == 4 && block && code[i + 2] == push_constant && code[i + 3] == block) {
            pointer = code[i + 1];
        } else if (op == variable && count >= 4 && pointer && code[i + 1] == pointer && code[i + 3] == push_constant) {
            keys = true;
        }
        i += count;
    }
    if (!keys || early != resolve || depth == resolve) return false;
    // Decorations precede the declarations in a validated SPIR-V module.
    for (std::size_t i = 5; i < code.size(); i += code[i] >> 16U)
        if (code[i] == ((5U << 16U) | member_decorate) && code[i + 1] == block &&
            code[i + 2] == 4 && code[i + 3] == offset) return code[i + 4] == 16;
    return false;
}

// A clear texel uses UINT32_MAX. The other word stores the full ray distance
// and the LOD transition role. Source IDs are the original instance indices,
// even after GPU compaction or CPU sorting.
struct SpomPrimitiveRange {
    std::uint32_t bias{}, stride{};

    [[nodiscard]] constexpr bool valid() const noexcept { return stride != 0; }

    [[nodiscard]] constexpr std::uint32_t key(std::uint32_t source, std::uint32_t primitive) const noexcept {
        return bias + source * stride + primitive;
    }
};
static_assert(sizeof(SpomPrimitiveRange) == 8);

struct SpomPrimitiveAllocator {
    std::uint32_t next{};

    // Address only relief draws. An unrepresentable range uses the ordinary
    // depth and material shaders. Other draws can still reuse their ray hits.
    [[nodiscard]] constexpr SpomPrimitiveRange reserve(
        std::uint32_t first, std::uint32_t instances, std::uint32_t max_indices) noexcept {
        const auto triangles = max_indices / 3U;
        const auto size = std::uint64_t{triangles} * instances;
        constexpr auto end = std::numeric_limits<std::uint32_t>::max();
        if (!size || size > end - next || instances - 1U > end - first) return {};
        // Unsigned modular arithmetic folds the draw's source origin into
        // one multiply-add in GLSL. The reserved interval never wraps.
        const auto bias = next - first * triangles;
        next += static_cast<std::uint32_t>(size);
        return {bias, triangles};
    }
};

} // namespace nane
