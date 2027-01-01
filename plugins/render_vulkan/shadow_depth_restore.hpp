#pragma once

#include "device_object.hpp"
#include "gpu_texture.hpp"

namespace nane {

// One immutable pipeline per depth format and one descriptor per source atlas.
// Rebind the source only after retiring all submissions that sampled it.
struct ShadowDepthRestore {
    DeviceObject<VkDescriptorSetLayout> set_layout;
    DeviceObject<VkDescriptorPool> pool;
    VkDescriptorSet set = VK_NULL_HANDLE; // observer, owned by pool
    DeviceObject<VkPipelineLayout> layout;
    DeviceObject<VkPipeline> pipeline;

    [[nodiscard]] bool ready() const noexcept {
        return pipeline.get() != VK_NULL_HANDLE && set != VK_NULL_HANDLE;
    }

    void set_source(VkDevice device, const GpuTexture& source) const noexcept {
        const VkDescriptorImageInfo sampled{source.sampler(), source.view(),
                                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set,
                                         0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sampled};
        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }

    void bind(VkCommandBuffer cmd, VkExtent2D extent) const noexcept {
        const VkViewport viewport{0.F, 0.F, static_cast<float>(extent.width),
                                  static_cast<float>(extent.height), 0.F, 1.F};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline.get());
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout.get(), 0U, 1U, &set, 0U, nullptr);
        vkCmdSetViewport(cmd, 0U, 1U, &viewport);
    }
};

} // namespace nane
