#include "vulkan_renderer.hpp"
#include "scene_uuid.hpp"
#include "startup_trace.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace nane {
namespace {
constexpr std::size_t max_cache_bytes = 128U * 1024U * 1024U;

std::filesystem::path environment_path(const char* name) {
    const char* value = SDL_getenv(name);
    if (!value || !*value) return {};
    return std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(value)));
}

std::filesystem::path cache_directory() {
    if (auto override = environment_path("NANE_PIPELINE_CACHE_DIR"); !override.empty()) return override;
#ifdef _WIN32
    auto root = environment_path("LOCALAPPDATA");
#else
    auto root = environment_path("XDG_CACHE_HOME");
    if (root.empty()) {
        root = environment_path("HOME");
        if (!root.empty()) root /= ".cache";
    }
#endif
    return root.empty() ? root : root / "nane" / "cache" / "vulkan";
}

std::vector<std::byte> read_cache(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    if (!input) return {};
    const std::streamoff size = input.tellg();
    if (size < 32 || size > static_cast<std::streamoff>(max_cache_bytes)) return {};
    std::vector<std::byte> data(static_cast<std::size_t>(size));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(data.data()), size)) return {};
    return data;
}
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
    const std::filesystem::path legacy = "pipeline_cache.bin";
    const auto directory = cache_directory();
    const auto& gpu = context_->properties();
    // Fixed slots per adapter. A driver change invalidates the old UUID in place.
    pipeline_cache_path_ = directory.empty() ? legacy : directory /
        (std::to_string(gpu.vendorID) + "-" + std::to_string(gpu.deviceID) + ".bin");
    auto data = read_cache(pipeline_cache_path_);
    if (!validate_pipeline_cache_data(data)) {
        data.clear();
        if (pipeline_cache_path_ != legacy) {
            data = read_cache(legacy);
            if (!validate_pipeline_cache_data(data)) data.clear();
        }
    }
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
    std::filesystem::path temporary;
    std::error_code ec;
    try {
        std::size_t size = 0;
        if (vkGetPipelineCacheData(context_->device(), pipeline_cache_, &size, nullptr) != VK_SUCCESS ||
            !size || size > max_cache_bytes) return;
        std::vector<std::byte> data(size);
        if (vkGetPipelineCacheData(context_->device(), pipeline_cache_, &size, data.data()) != VK_SUCCESS ||
            size > data.size() || !validate_pipeline_cache_data(std::span(data).first(size))) return;

        if (pipeline_cache_path_.has_parent_path()) {
            std::filesystem::create_directories(pipeline_cache_path_.parent_path(), ec);
            if (ec) return;
        }
        // Readers see one complete snapshot, including when two projects exit together.
        auto candidate = pipeline_cache_path_;
        candidate += "." + format_scene_uuid(generate_scene_uuid()) + ".tmp";
        temporary.swap(candidate);
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(size));
        output.close();
        if (output) {
            std::filesystem::rename(temporary, pipeline_cache_path_, ec);
            if (!ec) return;
        }
    } catch (...) {
        // Persistence is optional (read-only profile, disk full, memory pressure).
    }
    if (!temporary.empty()) std::filesystem::remove(temporary, ec);
    std::fputs("warning: unable to save Vulkan pipeline cache\n", stderr);
}
} // namespace nane
