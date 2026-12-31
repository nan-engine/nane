#pragma once

#include "scene_visibility.hpp"
#include "shadow_coverage.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <span>
#include <vector>

namespace nane {

// Wind deforms vertices but usually leaves the conservative instance box
// stationary. Spatially order only the shadow IDs. The scene, draw groups,
// instance buffers and per-instance LOD choices keep their original indices.
class ShadowSourcePages {
public:
    // One cache line of source IDs. A compute group processes the compact
    // stream across leaf boundaries, independent of this subdivision.
    static constexpr std::uint32_t page_width = 64 / sizeof(std::uint32_t);

    void clear() noexcept {
        ids_.clear();
        pages_.clear();
        owners_.clear();
        roots_.clear();
        selected_.clear();
        selected_count_ = 0;
        known_ = false;
    }

    // Only used when rebuilding the scene. A draw contributes one contiguous
    // run even after filtering, required by the shader's group reservation.
    void add_group(std::span<const Bounds> world, std::uint32_t first, std::uint32_t count,
                   bool cached = false) {
        if (count < page_width || first > world.size() || count > world.size() - first ||
            world.size() >= UINT32_MAX || ids_.size() > world.size() - count) return;
        if (owners_.empty()) {
            owners_.assign(world.size(), UINT32_MAX);
            ids_.reserve(world.size());
            roots_.reserve(world.size() / page_width);
            pages_.reserve(4 * world.size() / page_width + 1);
            selected_.reserve(2 * world.size() / page_width + 1);
        }
        if (owners_.size() != world.size()) return;
        for (auto i = first; i < first + count; ++i) {
            if (owners_[i] != UINT32_MAX || !valid(world[i])) return;
        }
        const auto begin = static_cast<std::uint32_t>(ids_.size());
        ids_.resize(ids_.size() + count);
        std::iota(ids_.begin() + begin, ids_.end(), first);
        // Prepare stationary groups here, too. The first motion can then
        // bring the group into the query without building a tree mid-frame.
        const auto root = static_cast<std::uint32_t>(pages_.size());
        partition(world, begin, count, UINT32_MAX);
        if (cached) pages_[root].cached = true;
        else roots_.push_back(root);
        known_ = false;
    }

    [[nodiscard]] bool contains(std::uint32_t source) const noexcept {
        return source < owners_.size() && owners_[source] != UINT32_MAX;
    }

    // A single runtime move makes just its page unconditional until the
    // next scene snapshot. The precise GPU test uses the current transform.
    void mark_moving(std::uint32_t source) noexcept {
        if (!contains(source)) return;
        // Keep the entire path open. Siblings of those ancestors retain
        // their own bounds and can still be skipped.
        for (auto i = owners_[source]; i != UINT32_MAX && !pages_[i].moving; i = pages_[i].parent) {
            auto& page = pages_[i];
            page.moving = true;
            if (page.cached) {
                // Every root owns at least page_width disjoint sources.
                assert(page.parent == UINT32_MAX && roots_.size() < roots_.capacity());
                roots_.push_back(i);
                page.cached = false;
            }
            known_ = false;
        }
    }

    // Match the exact receiver volumes sent to the GPU. For a disabled
    // volume the corresponding cascade needs full coverage. A changed view
    // need not modify the source buffer if it selects the same set of pages.
    [[nodiscard]] bool select(const std::array<ShadowCasterVolume, 4>& volumes) noexcept {
        if (roots_.empty() || (known_ && volumes == volumes_)) return false;
        volumes_ = volumes;
        known_ = true;
        // Nodes are in preorder. A rejected interior node skips all its
        // descendants. The new leaf list overwrites the old one in order.
        bool changed = false;
        std::size_t n = 0;
        for (const auto root : roots_) {
            const auto end = pages_[root].end;
            for (auto i = root; i < end;) {
                const auto& page = pages_[i];
                if (!page.moving && !page.unbounded && std::ranges::none_of(volumes, [&](const auto& volume) {
                        return volume.intersects(page.box.center, page.box.extent);
                    })) {
                    i = page.end;
                    continue;
                }
                if (page.count <= page_width) {
                    assert(n < selected_.size());
                    changed |= selected_[n] != i;
                    selected_[n++] = i;
                }
                ++i;
            }
        }
        changed |= n != selected_count_;
        selected_count_ = n;
        return changed;
    }

    void append(std::vector<std::uint32_t>& out) const {
        assert(out.capacity() - out.size() >= ids_.size());
        for (std::size_t i = 0; i < selected_count_; ++i) {
            const auto& page = pages_[selected_[i]];
            const auto begin = ids_.begin() + page.first;
            out.insert(out.end(), begin, begin + page.count);
        }
    }
    [[nodiscard]] std::size_t page_count() const noexcept { return selected_.size(); }

private:
    struct Page {
        Bounds box{};
        std::uint32_t first{}, count{}, parent{}, end{};
        bool unbounded{}, moving{}, cached{};
    };
    static bool valid(const Bounds& b) noexcept {
        for (int axis = 0; axis < 3; ++axis)
            if (!(b.extent[axis] >= 0.F) || !std::isfinite(std::abs(b.center[axis]) + b.extent[axis]))
                return false;
        return true;
    }

    void partition(std::span<const Bounds> world, std::uint32_t first, std::uint32_t count,
                   std::uint32_t parent) {
        auto lo = glm::vec3(std::numeric_limits<float>::max());
        auto hi = glm::vec3(std::numeric_limits<float>::lowest());
        for (auto i = first; i < first + count; ++i) {
            const auto& b = world[ids_[i]];
            lo = glm::min(lo, b.center - b.extent);
            hi = glm::max(hi, b.center + b.extent);
        }
        const auto center = lo * .5F + hi * .5F;
        // Round outwards for world coordinates and CPU/GPU dot-product rounding.
        const auto guard = 32.F * std::numeric_limits<float>::epsilon() *
                           (glm::vec3(1.F) + glm::max(glm::abs(lo), glm::abs(hi)));
        const Bounds box{center, glm::max(hi - center, center - lo) + guard};
        const auto index = static_cast<std::uint32_t>(pages_.size());
        pages_.push_back({box, first, count, parent, index + 1U, !valid(box)});
        if (count > page_width) {
            const auto extent = hi * .5F - lo * .5F;
            int axis = extent.y > extent.x ? 1 : 0;
            if (extent.z > extent[axis]) axis = 2;
            const auto left = count / 2U;
            const auto begin = ids_.begin() + first;
            std::nth_element(begin, begin + left, begin + count, [&](auto a, auto b) {
                const auto x = world[a].center[axis], y = world[b].center[axis];
                return x == y ? a < b : x < y;
            });
            partition(world, first, left, index);
            partition(world, first + left, count - left, index);
            pages_[index].end = static_cast<std::uint32_t>(pages_.size());
            return;
        }
        // Every leaf holds at least half a cache line. With one fewer
        // internal node than leaves, all node indices fit in a source ID.
        selected_.push_back(index); // Storage for one potential match, filled by select().
        for (auto i = first; i < first + count; ++i) owners_[ids_[i]] = index;
    }

    std::vector<std::uint32_t> ids_, owners_, roots_, selected_;
    std::size_t selected_count_{};
    std::vector<Page> pages_;
    std::array<ShadowCasterVolume, 4> volumes_{};
    bool known_{};
};
} // namespace nane
