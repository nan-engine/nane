#pragma once
#include "device_object.hpp"
#include "gpu_buffer.hpp"
#include "gpu_texture.hpp"
#include "scene_visibility.hpp"
#include "spot_depth_cache.hpp"
#include "spot_receiver.hpp"
#include "spot_shadow_atlas.hpp"
#include <array>
#include <vector>

namespace nane {

// GPU-side structures matching shaders/spot_visibility.comp (std430).
struct alignas(16) SpotCullTile {
    glm::vec4 position_range{};
    glm::vec4 axis_slope{};
    glm::vec4 right{};
    glm::vec4 up{};
    std::array<glm::vec4, 5> planes{};
};
static_assert(sizeof(SpotCullTile) == 144U);

struct alignas(16) SpotDrawMeta {
    std::uint32_t first_instance = 0U;
    std::uint32_t instance_count = 0U;
    std::uint32_t first_index = 0U;
    std::uint32_t index_count = 0U;
    std::int32_t vertex_offset = 0;
    std::uint32_t bucket_index = 0U;
    std::uint32_t bucket_cmd_base = 0U;
    std::uint32_t padding = 0U;
};
static_assert(sizeof(SpotDrawMeta) == 32U);

struct SpotAssetBucket {
    VkBuffer vertex = VK_NULL_HANDLE;
    VkBuffer index = VK_NULL_HANDLE;
    std::uint32_t cmd_base = 0U;
    std::uint32_t max_cmds = 0U;
    Bounds static_bounds{};
    VkDeviceSize vertex_base{}, index_base{};
};

// A frame fence protects each slot's sampled 2D depth atlas, draw history, and GPU cull buffers.
struct SpotShadowFrame {
    static constexpr unsigned max_cull_tiles = 32U;
    static constexpr unsigned max_cull_tile_uploads = 256U;
    static constexpr unsigned max_cull_metas = 4096U;
    static constexpr unsigned max_cull_buckets = max_cull_metas;
    static constexpr unsigned max_visible_indices = 524'288U;
    static_assert(max_cull_metas * 64U <= max_visible_indices);
    static_assert(2U * max_spot_atlas_slots <= max_cull_tile_uploads);

    SpotShadowSet spots;
    std::array<SpotAtlasTile, max_spot_atlas_slots> tiles{};
    unsigned tile_count = 0U;
    unsigned atlas_edge = 0U;
    SpotDepthCache depth_cache;
    std::array<std::uint64_t, 5> versions{};
    std::uint64_t static_caster_revision = 0;
    bool recorded = false;
    bool depth_initialized = false;
    GpuTexture depth;

    // Per-frame GPU culling & indirect draw resources (protected by frame fence).
    GpuBuffer cull_tiles;
    GpuBuffer draw_meta_buffer;
    GpuBuffer cull_visible;
    GpuBuffer cull_indirect;
    GpuBuffer cull_counts;
    VkDescriptorSet cull_set = VK_NULL_HANDLE;
    VkDescriptorSet depth_set = VK_NULL_HANDLE;
    VkBuffer bound_instance_buffer = VK_NULL_HANDLE;
    VkBuffer bound_source_buffer = VK_NULL_HANDLE;
    std::uint64_t uploaded_meta_revision = 0U;

    void prepare_depth(VulkanContext& context, VkDescriptorSet lighting, unsigned edge,
                       VkFormat format, VkSampler cmp_sampler);
    bool overlaps(const Bounds& bounds) const noexcept;
};

struct SpotShadowPipeline {
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    bool depth_linear = false;
    VkSampler cmp_sampler{}; // observer, VulkanContext owns the sampler
    DeviceObject<VkDescriptorSetLayout> depth_set_layout;
    DeviceObject<VkDescriptorPool> depth_descriptor_pool;
    DeviceObject<VkPipelineLayout> depth_layout;
    DeviceObject<VkPipeline> depth_pipeline;

    DeviceObject<VkDescriptorSetLayout> restore_set_layout;
    DeviceObject<VkDescriptorPool> restore_descriptor_pool;
    VkDescriptorSet restore_descriptor_set = VK_NULL_HANDLE;
    DeviceObject<VkPipelineLayout> restore_layout;
    DeviceObject<VkPipeline> restore_pipeline;

    // GPU culling pipeline and shared draw-metadata buffer.
    DeviceObject<VkDescriptorSetLayout> cull_set_layout;
    DeviceObject<VkDescriptorPool> cull_descriptor_pool;
    DeviceObject<VkPipelineLayout> cull_layout;
    DeviceObject<VkPipeline> cull_pipeline;
    std::vector<SpotDrawMeta> draw_metas;
    std::vector<SpotAssetBucket> asset_buckets;
    std::uint64_t meta_scene_revision = 0;
    unsigned meta_instance_count = 0;
    bool meta_valid = false;

    SpotShadowRequests requests;
    SpotAtlasAllocator allocator;
    SpotShadowSet active_spots;
    std::array<SpotAtlasTile, max_spot_atlas_slots> active_tiles{};
    unsigned active_tile_count = 0U;
    bool reported_gpu = false;
    unsigned reported_size = 0;
    VkDeviceSize max_allocation = 0;
    VkDeviceSize device_local_memory_bytes = 0;

    // Shared read-only static 2D atlas snapshot across frames in flight.
    GpuTexture static_depth;
    unsigned static_atlas_edge = 0;
    bool static_cache_ready = false;
    bool static_depth_initialized = false;
    std::array<SpotShadowSet::Light, max_spot_atlas_slots> static_lights{};
    std::array<SpotAtlasTile, max_spot_atlas_slots> static_tiles{};
    std::array<std::uint8_t, max_spot_atlas_slots> static_slot_valid{};
    std::uint64_t static_scene_revision = 0;
    std::uint64_t static_caster_revision = 0;

    bool prepare_static_depth(VulkanContext& context, unsigned edge, VkFormat format);

    struct PartitionDraw {
        std::uint32_t order;
        std::uint32_t draw_index;
    };
    struct StaticRange {
        Bounds bounds;
        std::uint32_t draw_index, first_instance, instance_count, first_index, index_count;
    };
    std::vector<StaticRange> static_draws;
    std::vector<PartitionDraw> dynamic_draws;
    std::uint64_t partition_scene_revision = 0;
    std::uint64_t partition_caster_revision = 0;
    std::uint64_t partition_skinned_draw_revision = 0;

    struct RasterDraw {
        VkBuffer vertex, index;
        unsigned first, count;
        Bounds bounds;
        std::int32_t offset;
        unsigned source;
        VkDeviceSize vertex_base, index_base;
    };
    struct DynamicLayerDraw {
        std::uint32_t draw_pos;
        SpotRegion region;
    };
    std::vector<RasterDraw> raster_draws;
    std::vector<SpotDepthCache::Caster> casters;
    std::array<SpotReceiver, max_spot_atlas_slots> receivers{};
    std::vector<SpotDirtyRects> dirty_rects;
    std::vector<DynamicLayerDraw> layer_dynamic_draws;
    std::vector<std::uint8_t> stale_layers;
    std::vector<SpotCullTile> cull_tile_scratch;
    std::vector<unsigned> cull_slot_scratch;

    void reserve_scene(std::size_t draws, std::size_t instances) {
        static_draws.reserve(draws + instances / 64U);
        dynamic_draws.reserve(draws);
        raster_draws.reserve(instances);
        casters.reserve(instances);
        layer_dynamic_draws.reserve(instances);
    }
};

} // namespace nane
