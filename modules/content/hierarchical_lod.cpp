#include "hierarchical_lod.hpp"
#include "cluster_lod.hpp"
#include "packed_model_vertex.hpp"
#include <meshoptimizer.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace nane {
HlodShape prepare_hlod_shape(const CookedModelSubmesh& section,
        std::span<const std::uint32_t> indices, std::span<const CookedModelVertex> model,
        std::vector<std::uint32_t>& remap) {
    HlodShape out;
    if (model.size() > UINT32_MAX)
        throw std::invalid_argument("Invalid HLOD vertex stream");
    if (!section.index_count) return out;
    if (section.index_count > UINT32_MAX || section.first_index > indices.size() ||
        section.index_count > indices.size() - section.first_index)
        throw std::invalid_argument("Invalid HLOD primary range");
    const auto level = [&](unsigned i) {
        const auto first = i ? section.lod_first.at(i) : static_cast<unsigned>(section.first_index);
        const auto count = i ? section.lod_count.at(i) : static_cast<unsigned>(section.index_count);
        if (count % 3 || first > indices.size() || count > indices.size() - first)
            throw std::invalid_argument("Invalid HLOD section range");
        return indices.subspan(first, count);
    };
    // Stop at an intentional omission. The GPU also requires a nonempty
    // source draw, so hidden sections cannot reappear inside a group.
    for (unsigned i = 1; i < model_lod_count; ++i) {
        if (!std::isfinite(section.lod_error.at(i)) || section.lod_error.at(i) < 0.F) continue;
        if (!section.lod_count.at(i)) {
            if (section.lod_error.at(i) > 0.F) break;
            continue;
        }
        out.far_level = i;
    }
    // Equal ranges are common for trim and small props. Use the finest
    // equivalent threshold instead of introducing a fake projection error.
    const auto earliest = [&](unsigned lod) {
        while (lod && (lod == 1 || (section.lod_count.at(lod-1) &&
               std::isfinite(section.lod_error.at(lod-1)) && section.lod_error.at(lod-1) >= 0.F)) &&
               std::ranges::equal(level(lod), level(lod-1))) --lod;
        return lod;
    };
    out.far_level = earliest(out.far_level);
    out.middle_level = out.far_level;
    auto middle = level(out.far_level);
    auto far = middle;
    out.middle_error = out.far_error = out.far_level ? section.lod_error.at(out.far_level) : 0.F;
    for (auto index : middle)
        if (index >= model.size()) throw std::invalid_argument("Invalid HLOD vertex reference");

    // Once individual meshes have exhausted their own levels, a distant
    // group can use a cheaper surface. Lock open borders (including the
    // edges between materials) and carry all prior geometric error forward.
    // The camera ultimately decides whether that error is acceptable.
    std::vector<unsigned> simplified;
    if (middle.size() > 6) {
        constexpr std::array weights{.1F,.1F,.1F,.05F,.05F};
        const auto& first = model.front();
        simplified.resize(middle.size());
        float step{};
        const auto target = std::min<std::size_t>(middle.size()/6, cluster_leaf_triangles) * 3;
        const auto n = meshopt_simplifyWithAttributes(simplified.data(), middle.data(), middle.size(),
            first.position.data(), model.size(), sizeof(first), first.normal.data(), sizeof(first),
            weights.data(), weights.size(), nullptr, target, std::numeric_limits<float>::max(),
            meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute | meshopt_SimplifyLockBorder, &step);
        if (n && n < middle.size() && std::isfinite(step + out.middle_error)) {
            far = std::span{simplified}.first(n);
            out.far_error += step;
            // Never duplicate an unabridged large LOD0 just for the middle
            // cut. A coplanar simplification also replaces both ranges.
            if (!out.far_level || step == 0.F) {
                middle = far;
                out.middle_level = UINT32_MAX;
                out.middle_error = out.far_error;
            }
        }
    }
    const bool shared = middle.data() == far.data();
    if (middle.size() + (shared ? 0 : far.size()) > UINT32_MAX)
        throw std::length_error("HLOD index overflow");
    out.middle_count = static_cast<unsigned>(middle.size());
    out.far_first = shared ? 0U : out.middle_count;
    out.far_count = static_cast<unsigned>(far.size());
    remap.resize((model.size()+hlod_block_size-1) >> hlod_block_shift);
    out.indices.reserve(middle.size() + (shared ? 0 : far.size()));
    const auto append = [&](std::span<const unsigned> input) {
        for (const auto idx : input) {
            if (idx >= model.size()) throw std::invalid_argument("Invalid HLOD vertex reference");
            const auto block = idx >> hlod_block_shift;
            auto& slot = remap[block];
            if (!slot) {
                out.block_bases.push_back(block << hlod_block_shift);
                slot = static_cast<unsigned>(out.block_bases.size());
            }
            out.indices.push_back(((slot-1) << hlod_block_shift) | (idx & (hlod_block_size-1)));
            out.highest_vertex = std::max(out.highest_vertex, idx);
        }
    };
    append(middle);
    if (!shared) append(far);
    for (const auto base : out.block_bases) remap[base >> hlod_block_shift] = 0;
    return out;
}

void HlodTree::clear() {
    nodes.clear();
    source_leaves.clear();
    camera_order.clear();
    changed_nodes_.clear();
    changed_count_ = 0;
    loose = branches = 0;
    blocks.clear();
    indices.clear();
    sources = compacted_indices = 0;
}

void HlodTree::append(std::span<HlodMember> members, Page page) {
    if (members.size() < 2) return;
    const auto [batch, stride, max_buffer_bytes] = page;
    if ((stride != sizeof(CookedModelVertex) && stride != sizeof(PackedModelVertex)) ||
        members.size() > UINT32_MAX - sources || members.size()*2-1 > UINT32_MAX - nodes.size())
        throw std::length_error("Invalid HLOD vertex stride or member count");
    const auto max_blocks = std::min<std::uint64_t>((1ULL<<32) >> hlod_block_shift,
                                                   max_buffer_bytes/sizeof(HlodVertexBlock));
    const auto max_indices = std::min<std::uint64_t>(UINT32_MAX, max_buffer_bytes/sizeof(unsigned));
    auto num_blocks = blocks.size();
    auto num_indices = indices.size();
    auto compacted = std::uint64_t{compacted_indices};
    for (const auto& m : members) {
        if (!m.shape || m.source >= source_leaves.size() || source_leaves[m.source] != UINT32_MAX ||
            m.shape->block_bases.empty() || !m.vertex_address || m.vertex_address%sizeof(unsigned) ||
            m.vertex_bytes > UINT64_MAX - m.vertex_address || m.shape->highest_vertex >= m.vertex_bytes/stride ||
            m.source >= (1U<<31U) ||
            !m.shape->middle_count || !m.shape->far_count ||
            m.shape->middle_count > m.shape->indices.size() ||
            std::uint64_t{m.shape->far_first} + m.shape->far_count > m.shape->indices.size() ||
            !std::isfinite(m.middle_error) || !std::isfinite(m.far_error) ||
            m.middle_error < 0 || m.far_error < m.middle_error)
            throw std::invalid_argument("Invalid HLOD member");
        const auto n = m.shape->block_bases.size();
        if (num_blocks > max_blocks || n > max_blocks - num_blocks ||
            num_indices > max_indices || m.shape->indices.size() > max_indices - num_indices) return;
        num_blocks += n;
        num_indices += m.shape->indices.size();
        compacted += std::max(m.shape->middle_count, m.shape->far_count);
    }
    if (compacted > UINT32_MAX || num_blocks * sizeof(HlodVertexBlock) > max_buffer_bytes - num_indices * sizeof(unsigned)) return;
    const auto build = [&](auto& self, std::span<HlodMember> span, unsigned parent) -> void {
        glm::vec3 lo = span.front().bounds.center - span.front().bounds.extent;
        glm::vec3 hi = span.front().bounds.center + span.front().bounds.extent;
        float near_error = 0.F, far_error = 0.F;
        for (const auto& item : span) {
            lo = glm::min(lo, item.bounds.center - item.bounds.extent);
            hi = glm::max(hi, item.bounds.center + item.bounds.extent);
            near_error = std::max(near_error, item.middle_error);
            far_error = std::max(far_error, std::max(item.middle_error, item.far_error));
        }
        const auto node = static_cast<unsigned>(nodes.size());
        const glm::vec3 center = lo + (hi-lo)*.5F;
        const glm::vec3 box = glm::max(center-lo, hi-center);
        nodes.push_back({{center, near_error}, {box, far_error}, {},
                         {parent, UINT32_MAX, batch, static_cast<unsigned>(span.size())}});
        if (span.size() >= 2) {
            const unsigned axis = box.x > box.z ? unsigned(box.y > box.x) : (box.z >= box.y ? 2U : 1U);
            const auto half = span.size()/2;
            std::ranges::nth_element(span, span.begin() + static_cast<std::ptrdiff_t>(half),
                [axis](const auto& a, const auto& b) {
                    const auto x = a.bounds.center[axis], y = b.bounds.center[axis];
                    return x == y ? a.source < b.source : x < y;
                });
            self(self, span.first(half), node);
            const auto right = nodes.size();
            self(self, span.subspan(half), node);
            // Fit to the rounded child bounds to preserve containment on
            // maps with large world coordinates.
            for (auto child : {std::size_t{node}+1, right}) {
                const auto& sub = nodes[child];
                const auto extent = glm::abs(glm::vec3(sub.center_error)-center)+glm::vec3(sub.extent_error);
                nodes[node].extent_error = glm::vec4(glm::max(glm::vec3(nodes[node].extent_error), extent), far_error);
            }
        } else {
            const auto& item = span.front();
            const auto& shape = *item.shape;
            if (source_leaves[item.source] != UINT32_MAX) throw std::invalid_argument("Duplicate HLOD source");
            source_leaves[item.source] = node;
            // An exact authored range can be reused at the same camera LOD
            // even inside the hysteresis band. Generated cuts need an error test.
            const auto authored = shape.middle_level == UINT32_MAX ? 0U : shape.middle_level + 1U;
            nodes[node].links.y = authored | (item.clustered ? 0x80000000U : 0U);
            nodes[node].links.w = compacted_indices;
            const auto first = static_cast<unsigned>(indices.size());
            nodes[node].ranges = {first, shape.middle_count, first + shape.far_first, shape.far_count};
            const auto base = static_cast<unsigned>(blocks.size()) << hlod_block_shift;
            const auto source = item.source | (stride==sizeof(PackedModelVertex) ? 0x80000000U : 0U);
            for (const auto vertex : shape.block_bases) {
                if (vertex > shape.highest_vertex || (vertex & (hlod_block_size-1)))
                    throw std::invalid_argument("Invalid HLOD vertex block");
                blocks.push_back({item.vertex_address + std::uint64_t{vertex}*stride,source,item.material});
            }
            for (const auto index : shape.indices) {
                const auto block = index >> hlod_block_shift;
                if (block >= shape.block_bases.size() ||
                    shape.block_bases[block]+(index & (hlod_block_size-1)) > shape.highest_vertex)
                    throw std::invalid_argument("Invalid HLOD index");
                indices.push_back(base+index);
            }
        }
    };
    build(build, members, UINT32_MAX);
    compacted_indices = static_cast<unsigned>(compacted);
    sources += static_cast<unsigned>(members.size());
}

void HlodTree::plan_camera() {
    // Preserve draw order for ordinary instances. Each spatial strip owns
    // a consecutive run of leaves in the binary tree's preorder. The root
    // test can then discard the whole run before any instance is fetched.
    if (sources > source_leaves.size() || source_leaves.size() > UINT32_MAX/3U)
        throw std::length_error("Invalid HLOD camera size");
    changed_nodes_.resize(nodes.size());
    changed_count_ = 0;
    camera_order.clear();
    loose = static_cast<unsigned>(source_leaves.size()-sources);
    branches = 0;
    if (!sources) return;
    camera_order.reserve(std::size_t{loose} + 3ULL*sources);
    for (unsigned i=0; i<source_leaves.size(); ++i)
        if (source_leaves[i] == UINT32_MAX) camera_order.push_back(i);
    if (camera_order.size() != loose) throw std::logic_error("Invalid HLOD source count");
    const auto visit = [&](auto&& emit) {
        for (std::size_t i=0; i<nodes.size();) {
            const auto& links = nodes[i].links;
            if (links.y != UINT32_MAX || links.w < 2)
                throw std::logic_error("Missing HLOD branch");
            if (links.w > branch_lanes) { ++i; continue; }
            const auto end = i + 2ULL*links.w - 1U;
            if (end > nodes.size()) throw std::logic_error("Invalid HLOD branch span");
            emit(static_cast<unsigned>(i), static_cast<unsigned>(end));
            i = end;
        }
    };
    visit([&](unsigned, unsigned) { ++branches; });
    camera_order.resize(loose + 2ULL*branches);
    auto header = loose;
    visit([&](unsigned root, unsigned end) {
        camera_order[header++] = root;
        camera_order[header++] = static_cast<unsigned>(camera_order.size());
        for (unsigned j=root+1; j<end; ++j) {
            const auto& node = nodes[j];
            if (node.links.y == UINT32_MAX) continue;
            const auto block = indices.at(node.ranges.x) >> hlod_block_shift;
            const auto source = blocks.at(block).source & 0x7fffffffU;
            if (source_leaves.at(source) != j) throw std::logic_error("Invalid HLOD source mapping");
            camera_order.push_back(source);
            camera_order.push_back(j);
        }
    });
    if (camera_order.size() != loose + 2ULL*(std::size_t{branches} + sources))
        throw std::logic_error("Incomplete HLOD camera order");
}

void HlodTree::detach(const unsigned source) noexcept {
    if (source >= source_leaves.size()) return;
    const auto leaf = source_leaves[source];
    if (leaf == UINT32_MAX || changed_nodes_.size() != nodes.size()) return;
    for (auto id = leaf; id != UINT32_MAX; id = nodes[id].links.x) {
        auto& node = nodes[id];
        if (node.center_error.w < 0.F) break;
        node.center_error.w = -1.F;
        assert(changed_count_ < changed_nodes_.size());
        changed_nodes_[changed_count_++] = id;
    }
}
} // namespace nane
