# v1.92.8 stores the first secondary viewport's VkFormat address in the
# long-lived backend InitInfo. That viewport can then be destroyed while the
# pointer is retained. Generate a reviewable pinned-source patch that moves
# the format into backend-owned storage. Secondary windows start in FIFO.
# A panel can skip a busy swapchain image without delaying the scene viewport.
set(
    NANE_IMGUI_GENERATED_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/generated/imgui"
)
file(MAKE_DIRECTORY "${NANE_IMGUI_GENERATED_DIR}")
file(
    READ
    "${dearimgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp"
    NANE_IMGUI_VULKAN_SOURCE
)
set(NANE_IMGUI_VULKAN_PATCHED "${NANE_IMGUI_VULKAN_SOURCE}")
function(nane_patch_viewport_backend old new)
    string(FIND "${NANE_IMGUI_VULKAN_PATCHED}" "${old}" position)
    if(position EQUAL -1)
        message(FATAL_ERROR "Pinned Dear ImGui viewport backend marker missing: ${old}")
    endif()
    string(REPLACE "${old}" "${new}" patched "${NANE_IMGUI_VULKAN_PATCHED}")
    set(NANE_IMGUI_VULKAN_PATCHED "${patched}" PARENT_SCOPE)
endfunction()
set(pipeline_member "    VkPipeline                  PipelineForViewports;   // pipeline for secondary viewports (created by backend)")
nane_patch_viewport_backend("${pipeline_member}"
    "${pipeline_member}\n    VkFormat                    PipelineForViewportsColorFormat; // nane: lifetime owned by backend")
nane_patch_viewport_backend("pipeline_info->PipelineRenderingCreateInfo.pColorAttachmentFormats = &wd->SurfaceFormat.format;"
    "bd->PipelineForViewportsColorFormat = wd->SurfaceFormat.format;\n            pipeline_info->PipelineRenderingCreateInfo.pColorAttachmentFormats = &bd->PipelineForViewportsColorFormat;")
nane_patch_viewport_backend("VkPresentModeKHR present_modes[] = { VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_KHR };"
    "VkPresentModeKHR present_modes[] = { VK_PRESENT_MODE_FIFO_KHR };")
nane_patch_viewport_backend("struct ImGui_ImplVulkan_ViewportData\n{"
    "struct ImGui_ImplVulkan_ViewportData\n{\n    VkPresentModeKHR RequestedMode = VK_PRESENT_MODE_FIFO_KHR;\n    bool Panel = true;\n    bool SkipPresent = false;")
nane_patch_viewport_backend(
    "err = vkAcquireNextImageKHR(v->Device, wd->Swapchain, UINT64_MAX, fsd->ImageAcquiredSemaphore, VK_NULL_HANDLE, &wd->FrameIndex);"
    "err = vkAcquireNextImageKHR(v->Device, wd->Swapchain, vd->Panel ? 0 : UINT64_MAX, fsd->ImageAcquiredSemaphore, VK_NULL_HANDLE, &wd->FrameIndex);\n            vd->SkipPresent = err == VK_NOT_READY || err == VK_TIMEOUT;\n            if (vd->SkipPresent) return;")
nane_patch_viewport_backend("if (vd->SwapChainNeedRebuild) // Frame data became invalid"
    "if (vd->SkipPresent || vd->SwapChainNeedRebuild) // No presentable image")
nane_patch_viewport_backend(
    "void ImGui_ImplVulkan_RenderDrawData(ImDrawData* draw_data, VkCommandBuffer command_buffer, VkPipeline pipeline)"
    "void nane::draw_imgui_region(ImDrawData* draw_data, VkCommandBuffer command_buffer, VkPipeline pipeline, const VkRect2D* region)")
nane_patch_viewport_backend("// Clamp to viewport as vkCmdSetScissor()"
    "if (region) nane::clip_imgui_region(clip_min, clip_max, *region);\n                // Clamp to viewport as vkCmdSetScissor()")
nane_patch_viewport_backend("struct ImGui_ImplVulkan_FrameRenderBuffers\n{"
    "struct ImGui_ImplVulkan_FrameRenderBuffers\n{\n    int UploadedFrame;")
nane_patch_viewport_backend("if (draw_data->TotalVtxCount > 0)\n    {\n        // Create or resize"
    "if (draw_data->TotalVtxCount > 0 && rb->UploadedFrame != ImGui::GetFrameCount())\n    {\n        rb->UploadedFrame = ImGui::GetFrameCount();\n        // Create or resize")
file(
    WRITE
    "${NANE_IMGUI_GENERATED_DIR}/imgui_impl_vulkan_nane.cpp"
    "${NANE_IMGUI_VULKAN_PATCHED}"
)

add_library(nane_imgui_vk STATIC imgui_vulkan_backend.cpp)
target_include_directories(nane_imgui_vk PRIVATE "${NANE_IMGUI_GENERATED_DIR}")
target_compile_definitions(nane_imgui_vk PRIVATE IMGUI_IMPL_VULKAN_USE_VOLK VK_NO_PROTOTYPES)
target_link_libraries(nane_imgui_vk PUBLIC nane_imgui volk::volk)

add_library(nane_render_gui STATIC gui_window.cpp render_gui.cpp ui_texture_preview.cpp)
nane_configure_executable(nane_render_gui 1)
target_link_libraries(nane_render_gui PUBLIC nane::render nane_imgui PRIVATE nane_imgui_vk)
add_library(nane::render_gui ALIAS nane_render_gui)
