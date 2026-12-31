#include "cluster_lod.hpp"
#include "asset_preparation.hpp"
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
// The transfer arena is shared by the base mesh and its optional hierarchy.
std::size_t free_geometry_bytes(const CookedModelAsset& model) noexcept {
    constexpr auto capacity = maximum_prepared_asset_bytes - 512U;
    if (model.vertices.size() > capacity / sizeof(CookedModelVertex)) return 0;
    const auto bytes = capacity - model.vertices.size() * sizeof(CookedModelVertex);
    return model.indices.size() <= bytes / sizeof(unsigned) ? bytes - model.indices.size() * sizeof(unsigned) : 0;
}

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
        // A shallow ridge can carry a sharp specular highlight. Penalize
        // normal changes alongside position before accumulating node error.
        constexpr std::array opaque_weights{.1F, .1F, .1F, .05F, .05F};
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
        if (count > free_geometry_bytes(model) / sizeof(unsigned) ||
            !std::isfinite(node.center_error.w + step_error)) return input;
        node.first_index = static_cast<unsigned>(model.indices.size());
        node.index_count = static_cast<unsigned>(count);
        node.center_error.w += step_error;
        model.indices.insert(model.indices.end(), proxy.begin(), proxy.end());
        if (crown_material) {
            // A cutout interior needs at most one new vertex per index.
            const auto budget = std::min(input.size() - count - 1,
                free_geometry_bytes(model) / (sizeof(CookedModelVertex) + sizeof(unsigned)));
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

bool cluster_lod_surface(const CookedModelMaterial& m) noexcept {
    return !m.tessellation.enabled() && !m.morph.flags && m.factors.model != MaterialModel::gpu_grass &&
           m.factors.model != MaterialModel::strand_hair && !(m.coverage & material_coverage_transparent_mask);
}

ClusterLodForest prepare_cluster_lod(CookedModelAsset& model, const std::filesystem::path& asset_root,
                                     ClusterLodBuild policy) {
    if (model.vertices.empty() || model.is_skinned() || model.tressfx.present()) return {};
    if (model.indices.size() > UINT32_MAX || model.indices.size() % 3 || model.vertices.size() > UINT32_MAX)
        throw std::invalid_argument("Invalid cluster LOD geometry");

    // Unselected sections still lock coincident seams. No other material may
    // simplify a shared boundary out from under an ordinary indexed draw.
    std::vector<unsigned> first(model.submeshes.size(), UINT32_MAX);
    const auto original = model.indices.size();
    const auto capacity = original + free_geometry_bytes(model) / sizeof(unsigned);
    auto next = original;
    for (std::size_t i = 0; i < first.size(); ++i) {
        const auto& part = model.submeshes[i];
        if (part.index_count % 3 || part.first_index % 3 || part.first_index > original ||
            part.index_count > original - part.first_index || part.material_index >= model.materials.size())
            throw std::invalid_argument("Invalid cluster LOD base range");
        const auto& m = model.materials[part.material_index];
        if (part.index_count / 3 <= leaf_triangles || part.index_count / 3 < policy.minimum_triangles ||
            !cluster_lod_surface(m) || (!policy.include_masked && (m.coverage & material_coverage_alpha_mask_bit)))
            continue;
        if (part.index_count > capacity - next) continue;
        first[i] = static_cast<unsigned>(next);
        next += part.index_count;
    }
    if (next == original) return {};
    model.indices.resize(next);
    const auto& v = model.vertices.front();
    std::vector<unsigned> position(model.vertices.size());
    meshopt_generatePositionRemap(position.data(), v.position.data(), position.size(), sizeof(v));
    std::vector<unsigned> first_use(position.size(), UINT32_MAX), last_use(position.size());
    for (std::size_t i = 0; i < first.size(); ++i) {
        const auto& part = model.submeshes[i];
        auto indices = std::span{model.indices}.subspan(part.first_index, part.index_count);
        if (std::ranges::any_of(indices, [&](auto index) { return index >= position.size(); }))
            throw std::invalid_argument("Invalid cluster LOD vertex");
        if (first[i] != UINT32_MAX) {
            auto leaves = std::span{model.indices}.subspan(first[i], part.index_count);
            meshopt_spatialSortTriangles(leaves.data(), indices.data(), indices.size(),
                                         v.position.data(), position.size(), sizeof(v));
            indices = leaves;
        }
        const auto start = first[i] == UINT32_MAX ? part.first_index : first[i];
        for (std::size_t j = 0; j < indices.size(); ++j) {
            const auto p = position[indices[j]];
            const auto tri = static_cast<unsigned>((start + j) / 3);
            first_use[p] = std::min(first_use[p], tri);
            last_use[p] = std::max(last_use[p], tri);
        }
    }

    ClusterLodForest forest(model.submeshes.size());
    std::vector<unsigned char> locks(position.size()), retained(position.size());
    for (std::size_t i = 0; i < forest.size(); ++i) {
        if (first[i] == UINT32_MAX) continue;
        const auto& part = model.submeshes[i];
        const auto& material = model.materials[part.material_index];
        const auto coverage = material.coverage;
        const bool masked = (coverage & material_coverage_alpha_mask_bit) != 0;
        const auto* crown = masked && (model.vegetation || is_vegetation_material(material.factors))
            ? &material : nullptr;
        const auto opacity = crown ? load_foliage_opacity(*crown, asset_root) : std::nullopt;
        Builder builder{model, position, first_use, last_use, locks, retained, forest[i],
                        (coverage & material_landscape_detail_bit) != 0, masked, crown, opacity};
        builder.build(first[i] / 3, static_cast<unsigned>(part.index_count / 3));
        const auto& wind = material.grass_wind;
        if (wind.enabled) for (auto& node : forest[i]) {
            node.extent.x += wind.bend;
            node.extent.z += wind.bend;
        }
    }

    // Sorting by position can evict shared vertices. Optimize each emitted run
    // independently, with scratch space proportional to its own vertex set.
    std::vector<unsigned> local(model.vertices.size(), UINT32_MAX), ids, compact;
    for (const auto& tree : forest) for (const auto& node : tree) {
        if (!node.index_count || model.vertices.size() != position.size()) continue;
        auto run = std::span{model.indices}.subspan(node.first_index, node.index_count);
        ids.clear();
        compact.clear();
        for (auto index : run) {
            if (local[index] == UINT32_MAX) {
                local[index] = static_cast<unsigned>(ids.size());
                ids.push_back(index);
            }
            compact.push_back(local[index]);
        }
        meshopt_optimizeVertexCache(run.data(), compact.data(), compact.size(), ids.size());
        for (auto& index : run) index = ids[index];
        for (auto index : ids) local[index] = UINT32_MAX;
    }
    return forest;
}
} // namespace nane
