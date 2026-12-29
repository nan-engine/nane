#pragma once

#include "nane_snow_cover.hpp"
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <span>

namespace nane {
struct Precipitation {
    float snow{}, blizzard{}, rain{};
};

// Distance from the first sample, in units of the fine spacing. The central
// 192 cells retain contact detail. Each outer band doubles the spacing on
// that axis. The two directions are independent, so there are no T junctions.
struct WideSnowGrid {
    static constexpr int width = 385;
    static constexpr int count = width * width;
    static constexpr int middle = width / 2;
    static constexpr int extent = 384;
    static constexpr int offset(int index) noexcept {
        const int x = index - middle;
        const int r = x < 0 ? -x : x;
        const int d = r <= 96 ? r : r <= 144 ? 96 + 2*(r-96) : 192 + 4*(r-144);
        return extent + (x < 0 ? -d : d);
    }
    static float coordinate(float units) noexcept {
        const float x = units - extent;
        const float d = std::abs(x);
        const float r = d <= 96 ? d : d <= 192 ? 96 + (d-96)*.5F : 144 + (d-192)*.25F;
        return middle + std::copysign(r,x);
    }
};

// Optional finer centre for contact-heavy tiles. Reuse the wide strip and
// vertex allocation. At half spacing the physical extent stays unchanged.
struct ContactSnowGrid : WideSnowGrid {
    static constexpr int extent = 768;
    static constexpr int offset(int index) noexcept {
        const int x = index - middle;
        const int r = x < 0 ? -x : x;
        const int d = r <= 96 ? r : r <= 144 ? 96 + 2*(r-96) :
                      r <= 160 ? 192 + 4*(r-144) : r <= 176 ? 256 + 8*(r-160) : 384 + 24*(r-176);
        return extent + (x < 0 ? -d : d);
    }
    static float coordinate(float units) noexcept {
        const float x = units - extent;
        const float d = std::abs(x);
        const float r = d <= 96 ? d : d <= 192 ? 96 + (d-96)*.5F :
                        d <= 256 ? 144 + (d-192)*.25F : d <= 384 ? 160 + (d-256)*.125F : 176 + (d-384)/24.F;
        return middle + std::copysign(r,x);
    }
};

struct SnowLayers;
struct UniformSnowGrid;
struct SurfaceMesh;
struct SurfaceGeometry;
struct SurfaceCompute;
struct SnowGridClusters {
    const UniformSnowGrid* grid{};
    std::uint16_t stride{}, subdivisions{};
    unsigned capacity{};
    // The original ABI stored a 32-bit stride and left the upper bits zero.
    [[nodiscard]] constexpr unsigned factor() const noexcept { return subdivisions?subdivisions:3U; }
    static constexpr unsigned max_segments=24;
    static constexpr unsigned block=64;
    static constexpr unsigned capacity_limit(unsigned step,unsigned factor=3) noexcept {
        if (!step || block%step || !factor || factor>max_segments/step || step*factor<2) return 0;
        const auto side=step*factor+1;
        return std::min(65535U,(2U<<20)/(side*side));
    }
};
// A local, world-aligned bed for the existing snow draw. Rows run towards
// -Z. A partial update supplies complete rows of the current bed.
struct SnowTile {
    using Sample = SnowPrint;
    static constexpr int width = 257;
    static constexpr int count = width * width;
    glm::vec2 corner{};
    float spacing{};
    int first_row{};
    // Layer submissions borrow a descriptor instead of a grid span. Existing
    // callers always supply nonnegative rows and keep their binary layout.
    static constexpr int layer_update = -0x534E, mesh_update = -0x534D, compute_update = -0x534C, work_update = -0x534B;
    static constexpr int uniform_update = -0x534A, surface_update = -0x5349, cluster_update = -0x5348;
    static constexpr int geometry_update = -0x5347, topology_update = -0x5346;
    union {
        std::span<const Sample> samples{};
        const SnowLayers* layers;
        const UniformSnowGrid* uniform;
        const SurfaceMesh* surface;
        SnowGridClusters clusters;
        const SurfaceGeometry* geometry;
        const SurfaceCompute* topology;
    };
    bool wide{}; // WideSnowGrid, spacing is measured in the central band
    bool fine_center{}; // ContactSnowGrid, same dimensions as WideSnowGrid
    [[nodiscard]] bool valid() const noexcept {
        if (first_row == uniform_update) return uniform != nullptr;
        if (first_row == cluster_update) return clusters.grid && clusters.capacity>0 &&
            clusters.capacity<=SnowGridClusters::capacity_limit(clusters.stride,clusters.factor());
        if (first_row == surface_update) return surface != nullptr;
        if (first_row == geometry_update) return geometry != nullptr;
        if (first_row == topology_update) return topology != nullptr;
        if (first_row == layer_update || first_row == mesh_update || first_row == compute_update ||
            first_row == work_update) return layers != nullptr;
        const int n = wide ? WideSnowGrid::width : width;
        return samples.empty() || ((!fine_center || wide) && first_row >= 0 && first_row < n &&
            samples.size() <= (static_cast<std::size_t>(n)-first_row)*n &&
            samples.size()%n == 0 && spacing >= .02F && spacing <= .50F &&
            std::abs(corner.x) <= 100000.F && std::abs(corner.y) <= 100000.F);
    }
};

// Each independent grid runs left to right, then front to back, like
// SnowTile. Normals are unit length. The sign of Y permits closed shells.
// The two batches have independent lifetimes and upload revisions.
struct SnowPatch {
    static constexpr unsigned side = 7, count = side * side;
    static constexpr unsigned fixed_limit = 2048, moving_limit = 256;
    struct Vertex { glm::vec3 position; glm::vec2 normal_xz; bool downward{}; };
    std::array<Vertex, count> vertices;
};
// Optional replacement strip for a wide bed. Indices first address the
// unchanged grid, then the supplemental vertices. UINT32_MAX ends a strip.
// Borrow all three spans only until the synchronous set_snow_tile call.
struct SnowTopology {
    static constexpr unsigned vertex_limit = 48000, index_limit = 1024*1024;
    struct Vertex {
        glm::vec3 position;
        glm::vec2 normal_xz;
        std::uint8_t compaction{}, soil{};
    };
    std::span<const Vertex> extra{};
    std::span<const std::uint32_t> indices{};
};
// Borrowed input for the optional project snow_work.comp shader. The grid,
// fixed and moving packet revisions are independent. A patch workgroup
// produces one 7x7 vertex grid in the corresponding frame-local buffer.
struct SnowWork {
    static constexpr std::array<std::size_t,3> capacity{1536*1024,4*1024*1024,256*1024};
    std::array<std::span<const std::byte>,3> packets{};
    unsigned fixed{},moving{};
    bool update_contacts{};
};

// Borrowed until set_snow_tile returns (or until the next preview callback).
// Coordinates count vertices from the +X, -Z grid origin. Rows are tightly packed.
struct SnowRect {
    int x{}, z{}, width{}, height{};
    std::span<const SnowPrint> samples{};
};
struct UniformSnowGrid {
    static constexpr int max_width = 2049;
    glm::vec2 corner{};
    float spacing{};
    int width{};
    std::span<const SnowRect> rects{};
    // Optional project stages 4 and 5. Packet 0 and contact generation are unused.
    const SnowWork* work{};
    bool update_fixed{}, update_moving{};
    [[nodiscard]] SnowTile submission() const & noexcept {
        SnowTile tile{};
        tile.first_row = SnowTile::uniform_update;
        tile.uniform = this;
        return tile;
    }
    SnowTile submission() const && = delete;
    // Draw every stride-th sample on undisturbed ground. A nonzero detail
    // marks a sample for local subdivision, independent of camera distance.
    [[nodiscard]] SnowTile clustered_submission(unsigned stride,unsigned capacity,unsigned subdivisions=3) const & noexcept {
        const bool valid=capacity && capacity<=SnowGridClusters::capacity_limit(stride,subdivisions);
        return SnowTile{.first_row=SnowTile::cluster_update,
            .clusters={valid?this:nullptr,static_cast<std::uint16_t>(stride),
                       static_cast<std::uint16_t>(subdivisions),capacity}};
    }
    SnowTile clustered_submission(unsigned,unsigned,unsigned=3) const && = delete;
};

// Non-overlapping element ranges within the project's two per-frame pools.
// The shader writes local strip indices. The renderer supplies vertexOffset.
struct SurfaceAllocation {
    unsigned first_vertex{}, first_index{}, vertices{}, indices{};
    bool operator==(const SurfaceAllocation&) const = default;
};
static_assert(sizeof(SurfaceAllocation)==16);

// One project compute workgroup per changed block, in row-major order.
// See docs/ENGINE_GAMEPLAY_API.md for the surface_topology.comp.spv ABI.
struct SurfaceCompute {
    static constexpr unsigned vertex_limit=1U<<23, index_limit=1U<<25, block_limit=65535;
    UniformSnowGrid grid{};
    unsigned block{}, halo{}, vertices{}, indices{}; // cell side, input halo, total output capacities
    float bounds_margin{};
    std::array<unsigned,16> parameters{};
    // Empty selects equal shares on entry, and retains the layout on edits.
    std::span<const SurfaceAllocation> allocations{};
    [[nodiscard]] SnowTile submission() const & noexcept {
        return SnowTile{.first_row=SnowTile::topology_update,.topology=this};
    }
    SnowTile submission() const && = delete;
};

// Projects can also own the sampling, topology and vertex attributes entirely.
// The two signed 16-bit attributes reach the surface vertex shader as R16G16_SNORM.
struct SurfaceVertex {
    float position[3];
    std::int16_t normal_x, normal_z;
};
static_assert(sizeof(SurfaceVertex) == 16);
struct SurfaceVertexRange {
    unsigned first{};
    std::span<const SurfaceVertex> vertices{};
};
struct SurfaceMesh {
    static constexpr unsigned vertex_limit = UniformSnowGrid::max_width * UniformSnowGrid::max_width;
    static constexpr unsigned index_limit = 4 * vertex_limit;
    // Replace the whole mesh with vertices and strip indices (UINT32_MAX restarts).
    // For subsequent edits leave both empty and supply only the changed ranges.
    std::span<const SurfaceVertex> vertices{};
    std::span<const std::uint32_t> indices{};
    std::span<const SurfaceVertexRange> updates{};
    [[nodiscard]] SnowTile submission() const & noexcept {
        SnowTile tile{};
        tile.first_row = SnowTile::surface_update;
        tile.surface = this;
        return tile;
    }
    SnowTile submission() const && = delete;
};

// Project-owned topology. Slots are independent variable-size reservations,
// unrelated to sampling, space partitioning or camera distance. Indices are
// local to the slot. A project can supply any strip or triangle soup using
// UINT32_MAX separators, and can replace any slot without touching its peers.
struct SurfaceReservation {
    unsigned vertices{},indices{};
    float bounds_margin{}; // extra conservative extent for shader displacement
};
struct SurfaceChange {
    unsigned slot{};
    SurfaceMesh mesh{}; // both streams empty and no edits removes the slot
};
struct SurfaceGeometry {
    static constexpr unsigned slot_limit=65536;
    // A nonempty layout starts a new set. Omit it on incremental submissions.
    // A transaction may address each slot at most once. Spans are borrowed.
    std::span<const SurfaceReservation> layout{};
    std::span<const SurfaceChange> changes{};
    // Optional companion draws use the existing project work ABI.
    const SnowWork* work{};
    bool update_fixed{},update_moving{};
    glm::vec2 corner{};
    float spacing=1.F;
    [[nodiscard]] SnowTile submission() const & noexcept {
        return SnowTile{.first_row=SnowTile::geometry_update,.geometry=this};
    }
    SnowTile submission() const && = delete;
};

struct SnowLayers {
    SnowTile bed{};
    std::span<const SnowPatch> fixed{}, moving{};
    bool update_bed{}, update_fixed{}, update_moving{};
    const SnowTopology* topology{}; // optional, only read for mesh_update
    const SnowWork* work{}; // only read for work_update
    [[nodiscard]] SnowTile submission() const & noexcept {
        SnowTile result{};
        result.first_row = topology && update_bed ? SnowTile::mesh_update : SnowTile::layer_update;
        result.layers = this;
        return result;
    }
    SnowTile submission() const && = delete;
    // Request GPU meshing of a ContactSnowGrid. The tile owner keeps the
    // physical field and marks samples needing extra near-field detail.
    [[nodiscard]] SnowTile computed_submission() const & noexcept {
        auto result=submission();
        if (update_bed && !topology && bed.fine_center && !bed.samples.empty())
            result.first_row=SnowTile::compute_update;
        return result;
    }
    SnowTile computed_submission() const && = delete;
    [[nodiscard]] SnowTile work_submission() const & noexcept {
        auto result=submission();
        result.first_row=SnowTile::work_update;
        return result;
    }
    SnowTile work_submission() const && = delete;
};

// Project-owned std430 block at lighting binding 20. Both spans are copied
// synchronously. An omitted tail retains the previous tail at the same offset.
// Empty data clears the entire block and removes the optional snow tile.
struct SurfaceData {
    static constexpr std::size_t capacity = 1024U * 1024U;
    std::span<const std::byte> header{}, tail{};
    // One-based material channels morph_y / morph_xyz. Send the full snapshot
    // even for header-only updates. Empty streams also support weights alone.
    std::array<float, 4> morph_weights{1.F, 1.F, 1.F, 1.F};
    [[nodiscard]] bool valid() const noexcept {
        return std::ranges::all_of(morph_weights, [](float w) { return w >= 0.F && w <= 1.F; }) &&
               header.size() <= capacity && tail.size() <= capacity - header.size() &&
               header.size() % 4 == 0 && (!header.empty() || tail.empty());
    }
};
} // namespace nane
