#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace nane {

// Vulkan reports memory occupied by entire VMA blocks. Unused suballocations
// are still available to the allocator. Account for non-VMA consumers too.
[[nodiscard]] constexpr std::uint64_t model_heap_headroom(
    std::uint64_t budget, std::uint64_t usage,
    std::uint64_t block_bytes, std::uint64_t allocation_bytes) noexcept {
    const auto other = usage - std::min(usage, block_bytes);
    const auto remaining = budget - std::min(budget, other);
    return remaining - std::min(remaining, allocation_bytes);
}

struct ModelPageTail {
    std::uint64_t vertices{}, indices{};
};

struct ModelUploadSpace {
    std::uint64_t charge{}, extra_indices{};
    bool append{};
};

// A shared page is already paid for. Charge only new allocations, even when
// the remaining heap budget is zero. Both ranges must use the same page.
[[nodiscard]] constexpr std::optional<ModelUploadSpace> model_upload_space(
    std::uint64_t available, ModelPageTail tail, std::uint64_t vertices,
    std::uint64_t indices, std::uint64_t other) noexcept {
    if (other > available) return {};
    const auto free = available - other;
    if (vertices <= tail.vertices && indices <= tail.indices)
        return ModelUploadSpace{other, tail.indices - indices, true};
    if (vertices > free || indices > free - vertices) return {};
    const auto remaining = free - vertices - indices;
    return ModelUploadSpace{available - remaining, remaining, false};
}

} // namespace nane
