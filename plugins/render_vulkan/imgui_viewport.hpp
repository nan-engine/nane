#pragma once
#include <volk.h>

struct ImGuiViewport;
struct ImDrawData;
namespace nane {
void draw_imgui_region(ImDrawData* data, VkCommandBuffer command, VkPipeline pipeline, const VkRect2D* region);
VkPresentModeKHR configure_imgui_viewport(ImGuiViewport& viewport, VkPresentModeKHR requested, bool panel);
}
