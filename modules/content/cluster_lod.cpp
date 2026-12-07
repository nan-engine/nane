#include "cluster_lod.hpp"
#include "model_lod.hpp"
#include <meshoptimizer.h>
#include <glm/common.hpp>
#include <array>
#include <cmath>
#include <algorithm>
#include <limits>
#include <span>
#include <stdexcept>

namespace nane {
namespace {
constexpr unsigned leaf_triangles = 384;
constexpr std::size_t maximum_index_bytes = 512ULL << 20;

struct Builder {
    CookedModelAsset& model;
    const std::vector<unsigned>& position;
    const std::vector<unsigned>& first_use;
    const std::vector<unsigned>& last_use;
    std::vector<unsigned char>& locks;
    std::vector<unsigned char>& retained;
    std::vector<ClusterLodNode>& tree;
    bool lock_border;
    bool foliage;
    const CookedModelMaterial* crown_material; // Observer, owned by model for the duration of the build.
    const std::optional<CookedTextureAsset>& opacity;

    std::vector<unsigned> build(unsigned first, unsigned triangles) {
        const auto id = tree.size();
        tree.emplace_back();
        const unsigned leaves = (triangles + leaf_triangles - 1) / leaf_triangles;
        if (leaves == 1) {
            const std::span indices = std::span{model.indices}.subspan(first * 3ULL, triangles * 3ULL);
            glm::vec3 lo(std::numeric_limits<float>::max()), hi(-lo);
            for (const auto index : indices) {
                const auto& p = model.vertices[index].position;
                lo = glm::min(lo, glm::vec3(p[0], p[1], p[2]));
                hi = glm::max(hi, glm::vec3(p[0], p[1], p[2]));
            }
            tree[id] = {glm::vec4((lo + hi) * .5F, 0), glm::vec4((hi - lo) * .5F, 0),
                        first * 3, triangles * 3, static_cast<unsigned>(tree.size()), 1};
            return {indices.begin(), indices.end()};
        }
        const unsigned left_size = (leaves / 2) * leaf_triangles;
        auto input = build(first, left_size);
        const auto right_id = tree.size();
        auto right = build(first + left_size, triangles - left_size);
        input.insert(input.end(), right.begin(), right.end());
        const auto& a = tree[id + 1];
        const auto& b = tree[right_id];
        const glm::vec3 lo = glm::min(a.center_error - a.extent, b.center_error - b.extent);
        const glm::vec3 hi = glm::max(a.center_error + a.extent, b.center_error + b.extent);
        auto& node = tree[id];
        node = {glm::vec4((lo + hi) * .5F, std::max(a.center_error.w, b.center_error.w)),
                glm::vec4((hi - lo) * .5F, 0), 0, 0, static_cast<unsigned>(tree.size()), leaves};

        // All occurrences of a shared position agree, including UV and material seams.
        // Keeping the original boundary vertices lets adjacent nodes refine independently.
        bool touches_boundary = false;
        for (const auto index : input) {
            const auto p = position[index];
            locks[index] = first_use[p] < first || last_use[p] >= first + triangles
                ? meshopt_SimplifyVertex_Lock : 0;
            touches_boundary |= locks[index] != 0;
            retained[p] = 0;
        }
        const auto& vertex = model.vertices.front();
        constexpr std::array opaque_weights{.01F, .01F, .01F, .05F, .05F};
        constexpr std::array cutout_weights{.03F, .03F, .03F, .5F, .5F};
        const auto& weights = foliage ? cutout_weights : opaque_weights;
        float step_error = 0;
        std::vector<unsigned> proxy(input.size());
        const unsigned options = meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute |
            (foliage ? 0 : meshopt_SimplifyPermissive) |
            (lock_border ? meshopt_SimplifyLockBorder : 0);
        const auto simplify = [&](unsigned flags) {
            return meshopt_simplifyWithAttributes(proxy.data(), input.data(), input.size(),
                vertex.position.data(), position.size(), sizeof(vertex), vertex.normal.data(),
                sizeof(vertex), weights.data(), weights.size(), locks.data(), std::min(input.size(), std::size_t{leaf_triangles} * 3),
                std::numeric_limits<float>::max(), flags, &step_error);
        };
        auto count = simplify(options | (foliage ? meshopt_SimplifyPrune : 0));
        if (foliage && touches_boundary) {
            // Component pruning can discard an entire card even when one of its
            // vertices was locked for edge collapse. Keep cross-cut components.
            for (const auto index : std::span{proxy}.first(count)) retained[position[index]] = 1;
            if (std::ranges::any_of(input, [&](unsigned i) { return locks[i] && !retained[position[i]]; }))
                count = simplify(options);
        }
        if (count == 0 || count >= input.size() || !std::isfinite(step_error)) return input;
        proxy.resize(count);
        if (count > maximum_index_bytes / sizeof(unsigned) - model.indices.size())
            throw std::length_error("Cluster LOD index budget exceeded");
        node.first_index = static_cast<unsigned>(model.indices.size());
        node.index_count = static_cast<unsigned>(count);
        node.center_error.w += step_error;
        model.indices.insert(model.indices.end(), proxy.begin(), proxy.end());
        if (crown_material) {
            const auto budget = std::min(input.size() - count - 1, maximum_index_bytes / sizeof(unsigned) - model.indices.size());
            const float crown_error = append_cluster_crown(model, *crown_material, opacity,
                std::span{model.indices}.subspan(std::size_t{first} * 3, std::size_t{triangles} * 3),
                lo, hi, budget, count);
            node.center_error.w = std::max(node.center_error.w, crown_error);
            node.index_count = static_cast<unsigned>(model.indices.size() - node.first_index);
        }
        // Feed only original vertices to the parent simplifier and seam locks.
        return proxy;
    }
};
} // namespace

ClusterLodForest prepare_cluster_lod(CookedModelAsset& model, const std::filesystem::path& asset_root) {
    ClusterLodForest forest(model.submeshes.size());
    if (model.vertices.empty() || model.is_skinned()) throw std::invalid_argument("Cluster LOD requires static geometry");
    std::vector<unsigned> base;
    for (auto& part : model.submeshes) {
        if (!part.index_count || part.index_count % 3 || part.first_index > model.indices.size() ||
            part.index_count > model.indices.size() - part.first_index ||
            part.index_count > maximum_index_bytes / sizeof(unsigned) - base.size())
            throw std::invalid_argument("Invalid cluster LOD base range");
        const auto start = static_cast<unsigned>(base.size());
        const auto indices = std::span{model.indices}.subspan(part.first_index, part.index_count);
        base.insert(base.end(), indices.begin(), indices.end());
        part.first_index = start;
        part.lod_first = {start};
        part.lod_count = {static_cast<unsigned>(indices.size())};
        part.lod_error.fill(std::numeric_limits<float>::infinity());
        part.lod_error[0] = 0;
    }
    model.indices = std::move(base);
    optimize_model_geometry(model);
    const auto& v = model.vertices.front();
    std::vector<unsigned> position(model.vertices.size());
    meshopt_generatePositionRemap(position.data(), v.position.data(), position.size(), sizeof(v));
    std::vector<unsigned> first_use(position.size(), UINT32_MAX), last_use(position.size());
    for (const auto& part : model.submeshes) {
        auto indices = std::span{model.indices}.subspan(part.first_index, part.index_count);
        if (indices.size() > std::size_t{leaf_triangles} * 3)
            meshopt_spatialSortTriangles(indices.data(), indices.data(), indices.size(),
                                         v.position.data(), position.size(), sizeof(v));
        for (std::size_t i = 0; i < indices.size(); ++i) {
            const auto p = position[indices[i]];
            const auto tri = static_cast<unsigned>((part.first_index + i) / 3);
            first_use[p] = std::min(first_use[p], tri);
            last_use[p] = tri;
        }
    }
    std::vector<unsigned char> locks(position.size()), retained(position.size());
    for (std::size_t i = 0; i < forest.size(); ++i) {
        const auto& part = model.submeshes[i];
        const auto coverage = part.material_index < model.materials.size() ? model.materials[part.material_index].coverage : 0;
        const bool masked = (coverage & material_coverage_alpha_mask_bit) != 0;
        const auto* crown = masked && part.index_count > std::size_t{leaf_triangles} * 3 &&
            (model.vegetation || is_vegetation_material(model.materials[part.material_index].factors))
            ? &model.materials[part.material_index] : nullptr;
        const auto opacity = crown ? load_foliage_opacity(*crown, asset_root) : std::nullopt;
        Builder builder{model, position, first_use, last_use, locks, retained, forest[i],
                        (coverage & material_landscape_detail_bit) != 0, masked, crown, opacity};
        builder.build(static_cast<unsigned>(part.first_index / 3), static_cast<unsigned>(part.index_count / 3));
        if (part.material_index < model.materials.size()) {
            const auto& wind = model.materials[part.material_index].grass_wind;
            if (wind.enabled) for (auto& node : forest[i]) {
                node.extent.x += wind.bend;
                node.extent.z += wind.bend;
            }
        }
    }
    return forest;
}
} // namespace nane
