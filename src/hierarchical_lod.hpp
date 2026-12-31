#pragma once

#include "cooked_model_asset.hpp"
#include "scene_visibility.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace nane {

// The high bits of an index address a block of the original model. The
// low bits select a vertex in that block. Repeated indices stay reusable
// by the post-transform cache. No position or material texture is copied.
inline constexpr unsigned hlod_block_shift = 8; // Matches hlod_vertex.glsl.
inline constexpr unsigned hlod_block_size = 1u << hlod_block_shift;
struct alignas(16) HlodVertexBlock {
    std::uint64_t address{};
    std::uint32_t source{}, material{};
};
static_assert(sizeof(HlodVertexBlock)==16);
struct HlodShape {
    std::vector<std::uint32_t> block_bases;
    std::uint32_t highest_vertex{};
    std::vector<std::uint32_t> indices;
    std::uint32_t middle_count{}, far_first{}, far_count{};
    std::uint32_t far_level{}, middle_level{}; // UINT32_MAX for a generated middle cut.
    float middle_error{}, far_error{};
    [[nodiscard]] std::size_t bytes() const noexcept {
        return (block_bases.capacity() + indices.capacity()) * sizeof(std::uint32_t);
    }
};

[[nodiscard]] HlodShape prepare_hlod_shape(const CookedModelSubmesh& section,
    std::span<const std::uint32_t> indices, std::span<const CookedModelVertex> model,
    std::vector<std::uint32_t>& remap);

struct HlodMember {
    Bounds bounds;
    float middle_error{}, far_error{};
    std::uint32_t source{}, material{};
    bool clustered{}; // LOD0 belongs to the finer cluster cut.
    // Observer. A scene build consumes these views before publishing draws.
    const HlodShape* shape{};
    // Device range owned by the resident geometry page of this asset.
    std::uint64_t vertex_address{}, vertex_bytes{};
};

// Matches hlod_select.glsl. Ancestors describe conservative error bounds.
// Each leaf has its own ranges so hidden members can be omitted by the GPU.
struct alignas(16) HlodNode {
    glm::vec4 center_error{}, extent_error{}; // w: middle and far errors in world units
    glm::uvec4 ranges{}; // middle start/count and far start/count
    glm::uvec4 links{};  // parent, leaf flags, descriptor page, output base or child count
};
static_assert(sizeof(HlodNode) == 64);

struct HlodTree {
    std::vector<HlodNode> nodes;
    // CPU lookup for detaching a moving source. A source without a
    // compatible rigid proxy has UINT32_MAX here.
    std::vector<std::uint32_t> source_leaves;
    // One lane per member, up to eight spatial branches per workgroup.
    // This does not limit the size of a selected ancestor.
    static constexpr unsigned branch_lanes = 16; // Matches hlod_select.glsl.
    static constexpr unsigned workgroup_size = 128;
    std::vector<std::uint32_t> camera_order;
    std::uint32_t loose{}, branches{};
    [[nodiscard]] std::uint32_t camera_groups() const noexcept {
        constexpr unsigned width = workgroup_size / branch_lanes;
        return (loose + workgroup_size-1) / workgroup_size + (branches + width-1) / width;
    }
    // Finalize the spatial order before the immutable geometry is uploaded.
    void plan_camera();
    std::vector<HlodVertexBlock> blocks;
    std::vector<std::uint32_t> indices;
    std::uint32_t sources{}, compacted_indices{};

    void clear();
    // Reorder compatible surfaces in space. Each call is one draw state.
    struct Page {
        std::uint32_t batch{}, vertex_stride{};
        std::uint64_t max_buffer_bytes{};
    };
    void append(std::span<HlodMember> members, Page page);
    // A source leaving the static set disables only its leaf and its ancestors.
    void detach(std::uint32_t source) noexcept;
    [[nodiscard]] std::span<const std::uint32_t> changes() const noexcept {
        return std::span{changed_nodes_}.first(changed_count_);
    }
private:
    // Each node can leave the static set once. Both in-flight slots consume
    // their own prefix without growing or clearing the list during a frame.
    std::vector<std::uint32_t> changed_nodes_;
    std::size_t changed_count_{};
};
} // namespace nane
