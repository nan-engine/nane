#pragma once

#include "spot_shadow_selection.hpp"
#include <glm/vec4.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>

namespace nane {

inline constexpr unsigned spot_atlas_min_tile = 128U;
inline constexpr unsigned spot_atlas_max_cells = 32U; // 32 * 128 = 4096

struct SpotAtlasTile {
    std::uint16_t x = 0;
    std::uint16_t y = 0;
    std::uint16_t size = 0;
    bool moving = false;
    std::uint8_t still_frames = 0;
    std::uint32_t light_index = 0;

    bool operator==(const SpotAtlasTile&) const = default;
    [[nodiscard]] bool same_rect(const SpotAtlasTile& other) const noexcept {
        return x == other.x && y == other.y && size == other.size;
    }
};

struct alignas(16) GpuSpotAtlasTile {
    // xy: UV offset in atlas, z: UV scale (size / atlas_edge), w: tile edge in pixels (0 = inactive)
    glm::vec4 rect_edge{};
};
static_assert(sizeof(GpuSpotAtlasTile) == 16U);

struct alignas(16) SpotAtlasUniforms {
    std::array<GpuSpotAtlasTile, max_spot_atlas_slots> tiles{};
};
static_assert(sizeof(SpotAtlasUniforms) == max_spot_atlas_slots * 16U);

[[nodiscard]] inline unsigned spot_atlas_edge_for_resolution(
    unsigned shadow_resolution, unsigned max_image_dim) noexcept {
    if (max_image_dim < 512U) return 0U;
    const unsigned target = shadow_resolution <= 1024U ? 2048U : 4096U;
    const unsigned clamped = std::min(max_image_dim, target);
    const unsigned pow2 = std::bit_floor(clamped);
    return pow2 >= 512U ? pow2 : 0U;
}

[[nodiscard]] inline float spot_projected_pixels(
    const SpotShadowSet::Light& light, glm::vec3 eye,
    float vertical_fov_degrees, float viewport_height) noexcept {
    const float range = light.position_range.w;
    if (!(range > 0.0F)) return 0.0F;
    const glm::vec3 mid = glm::vec3(light.position_range) + light.axis * (0.5F * range);
    const float diam = 2.0F * std::min(range, range * light.slope);
    const float dist = std::max(1.0F, glm::length(mid - eye) - 0.35F * range);
    const float tan_half_fov = std::tan(0.5F * glm::radians(std::clamp(vertical_fov_degrees, 10.0F, 150.0F)));
    return (diam * std::max(viewport_height, 1.0F)) / (2.0F * dist * std::max(tan_half_fov, 0.05F));
}

[[nodiscard]] inline unsigned choose_spot_tile_size(
    float projected_px, unsigned atlas_edge, unsigned previous_size = 0U) noexcept {
    const unsigned max_tile = atlas_edge >= 4096U ? 1024U : 512U;
    const auto base_tier = [&](float px) noexcept -> unsigned {
        if (px >= 720.0F) return std::min(1024U, max_tile);
        if (px >= 320.0F) return std::min(512U, max_tile);
        if (px >= 140.0F) return std::min(256U, max_tile);
        return spot_atlas_min_tile;
    };
    const unsigned raw = base_tier(projected_px);
    if (previous_size < spot_atlas_min_tile || previous_size > max_tile ||
        !std::has_single_bit(previous_size) || raw == previous_size) {
        return raw;
    }
    const auto upper_threshold = [](unsigned size) noexcept -> float {
        switch (size) {
        case 128U: return 140.0F;
        case 256U: return 320.0F;
        case 512U: return 720.0F;
        default: return 1.0e30F;
        }
    };
    const auto lower_threshold = [](unsigned size) noexcept -> float {
        switch (size) {
        case 1024U: return 720.0F;
        case 512U: return 320.0F;
        case 256U: return 140.0F;
        default: return 0.0F;
        }
    };
    if (raw > previous_size) {
        return projected_px > upper_threshold(previous_size) * 1.20F ? raw : previous_size;
    }
    return projected_px < lower_threshold(previous_size) * 0.80F ? raw : previous_size;
}

class SpotAtlasAllocator {
public:
    void reset() noexcept {
        previous_count_ = 0U;
        previous_atlas_edge_ = 0U;
        previous_lights_.count = 0U;
    }

    unsigned allocate(SpotShadowSet& spots, unsigned atlas_edge, glm::vec3 eye,
                      float fov_deg, float viewport_height,
                      std::span<SpotAtlasTile> out_tiles) noexcept {
        const unsigned cells = std::min(spot_atlas_max_cells, atlas_edge / spot_atlas_min_tile);
        const unsigned max_count = static_cast<unsigned>(
            std::min<std::size_t>({spots.count, out_tiles.size(), max_spot_atlas_slots, cells * cells}));
        if (max_count == 0U || atlas_edge < spot_atlas_min_tile) {
            spots.count = 0U;
            previous_count_ = 0U;
            previous_lights_.count = 0U;
            previous_atlas_edge_ = atlas_edge;
            return 0U;
        }
        std::array<std::uint32_t, spot_atlas_max_cells> occupancy{};

        const auto block_free = [&](unsigned cx, unsigned cy, unsigned k) noexcept -> bool {
            if (cx + k > cells || cy + k > cells) return false;
            const std::uint32_t mask = (k >= 32U ? ~std::uint32_t{0} : ((std::uint32_t{1} << k) - 1U)) << cx;
            for (unsigned y = cy; y < cy + k; ++y) {
                if ((occupancy[y] & mask) != 0U) return false;
            }
            return true;
        };
        const auto block_mark = [&](unsigned cx, unsigned cy, unsigned k) noexcept {
            const std::uint32_t mask = (k >= 32U ? ~std::uint32_t{0} : ((std::uint32_t{1} << k) - 1U)) << cx;
            for (unsigned y = cy; y < cy + k; ++y) {
                occupancy[y] |= mask;
            }
        };

        const auto find_previous = [&](unsigned light_index) noexcept -> int {
            for (unsigned i = 0U; i < previous_count_; ++i) {
                if (previous_[i].light_index == light_index) return static_cast<int>(i);
            }
            return -1;
        };

        struct Request {
            unsigned desired_size = 0U;
            bool moving = false;
            std::uint8_t still_frames = 2U;
            bool placed = false;
            SpotAtlasTile tile{};
        };
        std::array<Request, max_spot_atlas_slots> reqs{};
        std::array<unsigned, max_spot_atlas_slots> pending{};
        unsigned pending_count = 0U;

        const bool same_atlas = (atlas_edge == previous_atlas_edge_);

        // Budget at least one cell for each selected light. Reduce the largest
        // requests first, breaking ties in reverse selection order.
        unsigned requested_cells = 0U;
        for (unsigned i = 0U; i < max_count; ++i) {
            const auto& light = spots.lights[i];
            auto& r = reqs[i];
            r.tile.light_index = light.index;

            const int prev_idx = find_previous(light.index);
            unsigned prev_size = 0U;
            if (prev_idx >= 0) {
                const auto& prev_tile = previous_[static_cast<std::size_t>(prev_idx)];
                const auto& prev_light = previous_lights_.lights[static_cast<std::size_t>(prev_idx)];
                prev_size = prev_tile.size;
                if (!light.same_projection(prev_light)) {
                    r.moving = true;
                    r.still_frames = 0U;
                } else {
                    r.still_frames = static_cast<std::uint8_t>(std::min<unsigned>(prev_tile.still_frames + 1U, 4U));
                    r.moving = r.still_frames < 2U;
                }
            } else {
                r.moving = false;
                r.still_frames = 2U;
            }
            r.tile.moving = r.moving;
            r.tile.still_frames = r.still_frames;

            const float proj_px = spot_projected_pixels(light, eye, fov_deg, viewport_height);
            r.desired_size = choose_spot_tile_size(proj_px, atlas_edge, same_atlas ? prev_size : 0U);

            const unsigned side = r.desired_size / spot_atlas_min_tile;
            requested_cells += side * side;
        }
        for (unsigned tier = 1024U; tier > spot_atlas_min_tile && requested_cells > cells * cells; tier >>= 1U) {
            const unsigned side = tier / spot_atlas_min_tile;
            for (unsigned i = max_count; i > 0U && requested_cells > cells * cells; --i) {
                auto& size = reqs[i - 1U].desired_size;
                if (size != tier) continue;
                size >>= 1U;
                requested_cells -= 3U * side * side / 4U;
            }
        }

        // Retain unchanged rectangles before filling holes with pending requests.
        for (unsigned i = 0U; i < max_count; ++i) {
            auto& r = reqs[i];
            const int prev_idx = find_previous(r.tile.light_index);
            if (same_atlas && prev_idx >= 0) {
                const auto& prev_tile = previous_[static_cast<std::size_t>(prev_idx)];
                const unsigned k = prev_tile.size / spot_atlas_min_tile;
                const unsigned cx = prev_tile.x / spot_atlas_min_tile;
                const unsigned cy = prev_tile.y / spot_atlas_min_tile;
                if (prev_tile.size == r.desired_size && k > 0U &&
                    (prev_tile.x % spot_atlas_min_tile) == 0U &&
                    (prev_tile.y % spot_atlas_min_tile) == 0U &&
                    block_free(cx, cy, k)) {
                    block_mark(cx, cy, k);
                    r.tile.x = prev_tile.x;
                    r.tile.y = prev_tile.y;
                    r.tile.size = prev_tile.size;
                    r.placed = true;
                    continue;
                }
            }
            pending[pending_count++] = i;
        }

        std::sort(pending.begin(), pending.begin() + pending_count, [&](unsigned a, unsigned b) noexcept {
            const unsigned sa = reqs[a].desired_size, sb = reqs[b].desired_size;
            return sa != sb ? sa > sb : a < b;
        });

        for (unsigned p = 0U; p < pending_count; ++p) {
            auto& r = reqs[pending[p]];
            for (unsigned size = r.desired_size; size >= spot_atlas_min_tile; size >>= 1U) {
                const unsigned k = size / spot_atlas_min_tile;
                bool found = false;
                for (unsigned cy = 0U; cy + k <= cells && !found; cy += k) {
                    for (unsigned cx = 0U; cx + k <= cells; cx += k) {
                        if (block_free(cx, cy, k)) {
                            block_mark(cx, cy, k);
                            r.tile.x = static_cast<std::uint16_t>(cx * spot_atlas_min_tile);
                            r.tile.y = static_cast<std::uint16_t>(cy * spot_atlas_min_tile);
                            r.tile.size = static_cast<std::uint16_t>(size);
                            r.placed = true;
                            found = true;
                            break;
                        }
                    }
                }
                if (found) break;
            }
        }

        // Compact placed lights in original priority order so spots.count == allocated_count.
        unsigned out_count = 0U;
        for (unsigned i = 0U; i < max_count; ++i) {
            if (!reqs[i].placed) continue;
            spots.lights[out_count] = spots.lights[i];
            out_tiles[out_count] = reqs[i].tile;
            previous_[out_count] = reqs[i].tile;
            previous_lights_.lights[out_count] = spots.lights[out_count];
            ++out_count;
        }
        spots.count = out_count;
        previous_count_ = out_count;
        previous_lights_.count = out_count;
        previous_atlas_edge_ = atlas_edge;
        return out_count;
    }

private:
    std::array<SpotAtlasTile, max_spot_atlas_slots> previous_{};
    SpotShadowSet previous_lights_{};
    unsigned previous_count_ = 0U;
    unsigned previous_atlas_edge_ = 0U;
};

} // namespace nane
