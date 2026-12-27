#include "local_storage.hpp"
#include "vulkan_renderer.hpp"
#include "scene_uuid.hpp"
#include "startup_trace.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace nane {
namespace {
constexpr std::size_t max_cache_bytes = 128U * 1024U * 1024U;

} // namespace

bool VulkanRenderer::validate_pipeline_cache_data(
    const std::span<const std::byte> data) const noexcept {
    struct CacheHeader {
        std::uint32_t header_size;
        std::uint32_t header_version;
        std::uint32_t vendor_id;
        std::uint32_t device_id;
        std::array<std::uint8_t, VK_UUID_SIZE> uuid;
    };
    static_assert(sizeof(CacheHeader) == 32);
    if (data.size_bytes() < sizeof(CacheHeader)) {
        return false;
    }
    CacheHeader header{};
    std::memcpy(&header, data.data(), sizeof(header));
    const auto& properties = context_->properties();
    return header.header_size >= sizeof(CacheHeader) &&
           header.header_size <= data.size_bytes() &&
           header.header_version ==
               VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           header.vendor_id == properties.vendorID &&
           header.device_id == properties.deviceID &&
           std::equal(
               header.uuid.begin(),
               header.uuid.end(),
               properties.pipelineCacheUUID);
}

void VulkanRenderer::create_pipeline_cache() {
    pipeline_cache_path_.clear();
    const auto& gpu = context_->properties();
    std::string error;
    if (!shader_root_.empty()) {
        pipeline_cache_path_ = local_path(shader_root_.parent_path().parent_path(),
            ".nane/cache/vulkan/" + std::to_string(gpu.vendorID) + "-" +
            std::to_string(gpu.deviceID) + ".bin", false, error);
    }
    std::vector<std::uint8_t> data;
    if (pipeline_cache_path_.empty() || !read_local_file(pipeline_cache_path_, max_cache_bytes, data, error) ||
        !validate_pipeline_cache_data(std::as_bytes(std::span(data)))) data.clear();
    const VkPipelineCacheCreateInfo info{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
        .initialDataSize = data.size(),
        .pInitialData = data.empty() ? nullptr : data.data(),
    };
    VK_CHECK(vkCreatePipelineCache(context_->device(), &info, nullptr, &pipeline_cache_));
    trace_startup(data.empty() ? "empty pipeline cache" : "compatible pipeline cache loaded");
}

void VulkanRenderer::save_pipeline_cache() const noexcept {
    if (!pipeline_cache_ || pipeline_cache_path_.empty()) return;
    try {
        std::size_t size = 0;
        if (vkGetPipelineCacheData(context_->device(), pipeline_cache_, &size, nullptr) != VK_SUCCESS ||
            !size || size > max_cache_bytes) return;
        std::vector<std::byte> data(size);
        if (vkGetPipelineCacheData(context_->device(), pipeline_cache_, &size, data.data()) != VK_SUCCESS ||
            size > data.size() || !validate_pipeline_cache_data(std::span(data).first(size))) return;

        std::string error;
        if (atomic_local_write(pipeline_cache_path_, std::span(data).first(size), false, error)) return;
    } catch (...) {
        // Cache persistence is optional.
    }
    std::fputs("warning: unable to save Vulkan pipeline cache\n", stderr);
}
} // namespace nane
