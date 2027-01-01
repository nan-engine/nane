#pragma once

#include <volk.h>

namespace nane {
// Non-owning view of the resident geometry page or a per-frame skin buffer.
// Binding identity includes the range: different models may share both handles.
struct ModelDepthBinding {
    VkBuffer vertex{}, index{};
    VkDeviceSize vertex_base{}, index_base{};
    VkIndexType type = VK_INDEX_TYPE_UINT32;
    bool compact{}, xyz{}; // Pose indices keep the full vertex stride.

    bool operator==(const ModelDepthBinding&) const = default;

    void bind(VkCommandBuffer cmd) const noexcept {
        vkCmdBindVertexBuffers(cmd, 0, 1, &vertex, &vertex_base);
        vkCmdBindIndexBuffer(cmd, index, index_base, type);
    }
};
} // namespace nane
