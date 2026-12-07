#include "vulkan_renderer.hpp"
#include <algorithm>

namespace nane {
#if NANE_EDITOR_ENABLED
void VulkanRenderer::define_wireframe_pipeline(const VkGraphicsPipelineCreateInfo& source,
        GraphicsPipeline& ordinary, VkShaderModule fragment, VkShaderModule edge_vertex, bool model) {
    // Use the same sample count, attachment formats, layout and vertex representation
    // as the color pass. The overlay only writes color and preserves motion and depth.
    auto info = source;
    auto raster = *source.pRasterizationState;
    raster.polygonMode = VK_POLYGON_MODE_LINE;
    raster.depthBiasEnable = VK_TRUE;
    raster.depthBiasConstantFactor = 1.F;
    raster.depthBiasSlopeFactor = .5F;
    info.pRasterizationState = &raster;
    auto depth = *source.pDepthStencilState;
    depth.depthWriteEnable = VK_FALSE;
    depth.depthCompareOp = VK_COMPARE_OP_GREATER_OR_EQUAL;
    info.pDepthStencilState = &depth;
    auto blend = *source.pColorBlendState;
    std::array<VkPipelineColorBlendAttachmentState, 4> masks{};
    if (blend.attachmentCount == 0 || blend.attachmentCount > masks.size()) fatal("Unsupported wireframe color attachment count.");
    masks[0].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    blend.pAttachments = masks.data();
    info.pColorBlendState = &blend;
    auto samples = *source.pMultisampleState;
    samples.alphaToCoverageEnable = VK_FALSE;
    info.pMultisampleState = &samples;

    std::array<VkPipelineShaderStageCreateInfo, 4> stages;
    if (source.stageCount != 2 && source.stageCount != 4) fatal("Unsupported wireframe shader stages.");
    std::copy_n(source.pStages, source.stageCount, stages.begin());
    stages[source.stageCount - 1].module = fragment;
    stages[source.stageCount - 1].pSpecializationInfo = nullptr;
    info.pStages = stages.data();
    auto vertices = *source.pVertexInputState;
    std::array<VkVertexInputAttributeDescription, 2> attributes{};
    if (source.stageCount == 2) {
        stages[0].module = edge_vertex;
        unsigned count = 0;
        for (const auto& a : std::span(vertices.pVertexAttributeDescriptions, vertices.vertexAttributeDescriptionCount))
            if (a.location == 0 || (model && a.location == 2)) {
                assert(count < attributes.size());
                attributes[count++] = a;
            }
        vertices.vertexAttributeDescriptionCount = count;
        vertices.pVertexAttributeDescriptions = attributes.data();
        vertices.vertexBindingDescriptionCount = 1;
        info.pVertexInputState = &vertices;
    }
    ordinary.wireframe = &graphics_pipelines_.emplace_back(*context_, pipeline_cache_, info, "Triangle wireframe overlay");
    if (model && source.stageCount == 2) {
        constexpr VkBool32 enabled = VK_TRUE;
        const VkSpecializationMapEntry entry{7, 0, sizeof(enabled)};
        const VkSpecializationInfo spec{1, &entry, sizeof(enabled), &enabled};
        stages[0].pSpecializationInfo = &spec;
        ordinary.wireframe->grass = &graphics_pipelines_.emplace_back(*context_, pipeline_cache_, info, "Grass triangle wireframe overlay");
    }
}
#endif
} // namespace nane
