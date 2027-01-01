#include "runtime_scene.hpp"
#include "spom_lod.hpp"
#include "bounds_hierarchy.hpp"
#include "camera_projection.hpp"
#include "model_lod.hpp"
#include "gpu_grass.hpp"
#include "asset_preparation.hpp"
#include "prepared_topology.hpp"
#include <filesystem>
#include <fstream>
#include <glm/gtc/matrix_transform.hpp>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace {
void expect(bool result, const char *message) {
    if (!result) {
        std::fprintf(stderr, "FAILED: %s\n", message);
        std::exit(1);
    }
}

void prepared_section_tests() {
    nane::PreparedModel entry;
    auto& model = entry.model.emplace();
    model.vertices = {{.position={0,0,0}}, {.position={1,0,0}}, {.position={0,1,0}}, {.position={0,0,1}}};
    model.indices = {0,2,1, 0,3,2, 0,1,3, 1,2,3};
    model.materials.resize(1);
    auto& part = model.submeshes.emplace_back();
    part.index_count = part.lod_count[0] = 12;
    auto draws = nane::prepare_model_draw_data(entry, {});
    const auto& shell = draws.sections.at(0);
    expect(shell.closed_shadow_shell && shell.geometry_bounds &&
           shell.geometry_bounds->center == glm::vec3(.5F) && draws.maximum == glm::vec3(1.F),
           "oriented closed shell and dimensions are ready before GPU publication");
    std::swap(model.indices[0], model.indices[1]);
    expect(!nane::prepare_model_draw_data(entry, {}).sections.at(0).closed_shadow_shell,
           "inconsistent face winding remains double-sided for shadows");
    std::swap(model.indices[0], model.indices[1]);
    model.materials[0].coverage = nane::material_coverage_two_sided_bit;
    expect(!nane::prepare_model_draw_data(entry, {}).sections.at(0).closed_shadow_shell,
           "authored two-sided coverage overrides topology");
    // This fixture below constructs synthetic shadow ranges by hand.
    draws.depth = {};
    draws.sections.resize(3);
    draws.sections[0].shadow = {12, 3, 0, 0};
    draws.sections[1].shadow = {15, 6, 0, 0};
    draws.sections[2].shadow = {21, 3, 0, 0};
    draws.shadow_indices = {1, 2, 3, 0, 2, 1, 0, 1, 3, 0, 3, 2};
    draws.fit_shadow_indices(model, 6);
    expect(draws.shadow_indices == std::vector<unsigned>({1, 2, 3, 0, 3, 2}) &&
           !draws.sections[1].shadow.count && draws.sections[2].shadow.first == 15,
           "a range can still fit after a larger skipped section");
}

void compact_depth_tests() {
    using namespace nane;
    PreparedModel entry;
    auto& model = entry.model.emplace();
    auto& material = model.materials.emplace_back();
    auto& part = model.submeshes.emplace_back();
    // Position 3 is a hard edge at the same coordinates as 0. Vertex 4
    // intentionally differs by a single ULP. The final vertex is unreferenced.
    model.vertices = {{.position={1,0,0}}, {.position={0,1,0}}, {.position={0,0,1}},
                      {.position={1,0,0}, .normal={-1,0,0}, .texcoord={1,1}},
                      {.position={std::nextafter(1.F, 2.F),0,0}}, {.position={8,8,8}}};
    model.indices = {0,1,2, 3,2,4, 1,3,4};
    const auto source = model.indices;
    part.index_count = part.lod_count[0] = 6;
    part.lod_first[1] = 6;
    part.lod_count[1] = 3;
    const auto check = [&](const PreparedDepthGeometry& stream, unsigned count) {
        expect(stream.positions == count && stream.bytes() % PreparedDepthGeometry::stride == 0,
               "welded position count and page alignment");
        for (std::size_t i = 0; i < model.indices.size(); ++i) {
            const auto word = stream.words.at(3ULL*count + (stream.narrow() ? i/2 : i));
            const auto vertex = stream.narrow() ? (word >> ((i%2)*16U)) & 65535U : word;
            expect(vertex < count && !std::memcmp(stream.words.data()+3ULL*vertex,
                model.vertices[model.indices[i]].position.data(), PreparedDepthGeometry::stride),
                "depth stream preserves every source position bit and original index range");
        }
    };
    auto stream = prepare_model_draw_data(entry, {.vertices=ModelVertexFormat::packed, .compact_depth=true}).depth;
    check(stream, 4);
    expect(stream.narrow() && stream.referenced == 5 && source == model.indices, "depth leaves material seams intact");
    stream.fit(stream.bytes());
    check(stream, 4);
    stream.fit(stream.bytes()-1);
    expect(!stream.bytes() && !stream.positions, "depth fallback releases a complete optional range");
    expect(!prepare_model_draw_data(entry, {}).depth.bytes(), "shared vertex reference mode");
    model.vertices[3].position[1] = -0.F;
    check(prepare_model_draw_data(entry, {.compact_depth=true}).depth, 5);
    model.vertices[3].position[1] = 0.F;

    // The first optional range is too large. Preserve the second one
    // starting in the high half of the last camera word, including its LOD mask.
    auto shortened = prepare_model_draw_data(entry, {.compact_depth=true});
    shortened.sections.resize(2);
    shortened.sections[0].shadow = {9,6,3};
    shortened.sections[1].shadow = {15,3,5};
    shortened.shadow_indices = {0,1,2, 2,1,0, 4,1,3};
    auto& packed = shortened.depth;
    packed.words.resize(packed.vertex_words() + packed.index_words(18));
    const auto start = packed.vertex_words();
    const auto camera_tail = packed.words.at(start+4) & 65535U;
    packed.words.at(start+7) = (3U << 16U) | 0U;
    packed.words.at(start+8) = 1U;
    shortened.fit_shadow_indices(model, 3);
    const auto& kept = shortened.sections[1].shadow;
    expect(!shortened.sections[0].shadow.count && kept.first == 9 && kept.count == 3 && kept.levels == 5 &&
           shortened.shadow_indices == std::vector<std::uint32_t>{4,1,3} &&
           packed.words.size() == start+6 && packed.words.at(start+4) == (camera_tail | (3U << 16U)) &&
           packed.words.at(start+5) == 1U, "odd 16-bit ranges preserve adjacent camera data on relocation");
    for (const auto bits : {material_coverage_alpha_mask_bit, material_grass_wind_bit}) {
        material.coverage = bits;
        expect(!prepare_model_draw_data(entry, {.compact_depth=true}).depth.bytes(), "coverage and wind retain original attributes");
    }
    material.coverage = material_coverage_two_sided_bit;
    model.skeleton.bones.resize(2);
    model.skin_vertices.resize(model.vertices.size());
    std::swap(model.indices[0], model.indices[3]);
    const auto posed = prepare_model_draw_data(entry, {.compact_depth=true}).depth;
    expect(posed.pose_vertices == model.vertices.size() && !posed.vertex_words() && posed.positions == 4,
           "pose stream keeps only indices for equal joints, weights and position");
    expect((posed.words.at(0) & 65535U) == 0 && (posed.words.at(1) >> 16U) == 0,
           "out-of-order skin indices never extend the dispatched prefix");
    model.skin_vertices[3].joints[0] = 1;
    const auto separate = prepare_model_draw_data(entry, {.compact_depth=true}).depth;
    expect(separate.positions == 5 && (separate.words.at(0) & 65535U) == 3,
           "equal bind positions on different joints must remain independent");
    model.skin_vertices[3].joints = {};
    model.skin_vertices[3].weights = {.5F, .5F, 0.F, 0.F};
    expect(prepare_model_draw_data(entry, {.compact_depth=true}).depth.positions == 5, "skin weights affect depth welding");
    entry.morphs.push_back(1);
    expect(!prepare_model_draw_data(entry, {.compact_depth=true}).depth.bytes(), "per-vertex morphs preserve skin identities");
    entry.morphs.clear();
    model.skeleton.bones.clear();
    model.skin_vertices.clear();
    for (const unsigned count : {65536U,65537U}) {
        model.vertices.resize(count);
        model.indices.resize((count+2)/3*3);
        for (unsigned i = 0; i < count; ++i) model.vertices[i].position = {float(i),1,2};
        for (unsigned i = 0; i < model.indices.size(); ++i) model.indices[i] = i%count;
        part.index_count = part.lod_count[0] = static_cast<unsigned>(model.indices.size());
        part.lod_count[1] = 0;
        const auto large = prepare_model_draw_data(entry, {.compact_depth=true}).depth;
        expect(large.narrow() == (count == 65536U), "16-bit depth includes index 65535 and widens without wrap");
        check(large, count);
    }
}

void prepared_shadow_tests() {
    nane::PreparedModel entry;
    auto& mesh = entry.model.emplace();
    // The grid spacing must be finer than the simplifier's error bound.
    constexpr unsigned width = 193;
    for (unsigned y = 0; y < width; ++y) {
        for (unsigned x = 0; x < width; ++x) {
            mesh.vertices.push_back({.position = {float(x) / (width-1), 0, float(y) / (width-1)}});
            if (x + 1 == width || y + 1 == width) continue;
            const auto i = y * width + x;
            mesh.indices.insert(mesh.indices.end(), {i, i + width, i + 1, i + 1, i + width, i + width + 1});
        }
    }
    const auto original = mesh.indices;
    const auto base = mesh.indices.size();
    mesh.submeshes.push_back({.index_count = base});
    mesh.materials.resize(1);
    mesh.submeshes.front().lod_count[0] = static_cast<unsigned>(base);
    entry.upload_bytes = mesh.vertices.size()*sizeof(nane::CookedModelVertex) + base*sizeof(unsigned) + 512;
    const nane::ModelDrawOptions light{.spot_shadows=true, .compact_depth=true};
    auto prepared = nane::prepare_model_draw_data(entry, light);
    const auto range = prepared.sections.at(0).shadow;
    expect(range.count >= 12 && range.first == base && prepared.shadow_indices.size() == range.count &&
           prepared.shadow_bytes() == range.count*sizeof(unsigned) && !range.levels &&
           mesh.indices == original && prepared.sections.front().geometry_bounds,
           "a small rigid caster gets a separate shadow range after the unchanged camera mesh");
    expect(prepared.depth.narrow() && prepared.depth.positions, "compact spot geometry prepared");
    for (std::size_t i = 0; i < range.count; ++i) {
        const auto slot = range.first + i;
        const auto word = prepared.depth.words.at(prepared.depth.positions*3ULL + slot/2);
        const auto v = (word >> (16*(slot%2))) & 65535U;
        expect(v < prepared.depth.positions && !std::memcmp(prepared.depth.words.data()+3ULL*v,
               mesh.vertices.at(prepared.shadow_indices[i]).position.data(), 12), "spot LOD positions match source");
    }
    expect(nane::prepare_model_draw_data(entry, {}).shadow_indices.empty(),
           "no separate indices without a shadow consumer");
    mesh.materials.front().coverage = nane::material_coverage_alpha_mask_bit;
    expect(nane::prepare_model_draw_data(entry, light).shadow_indices.empty(),
           "simplified shadows cannot replace alpha coverage");
    mesh.materials.front().coverage = 0U;
    entry.upload_bytes = nane::maximum_prepared_asset_bytes - 8;
    expect(nane::prepare_model_draw_data(entry, light).shadow_indices.empty(),
           "required upload data wins over optional light geometry");
    prepared.fit_shadow_indices(mesh, range.count - 1U);
    expect(prepared.depth.words.size() == 3ULL*prepared.depth.positions + prepared.depth.index_words(base),
           "discarded spot LOD releases its compact indices");
    expect(prepared.shadow_indices.empty() && !prepared.sections.front().shadow.count,
           "an incomplete shadow range is never published");
    mesh.submeshes.front().first_index = UINT64_MAX;
    bool rejected = false;
    try {
        (void)nane::prepare_model_draw_data(entry, light);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    expect(rejected, "in-memory preview ranges are checked before indexing");
}

void hierarchical_lod_tests() {
    using namespace nane;
    std::array<CookedModelVertex,4> vertices{};
    vertices[0].position = {0,0,0};
    vertices[1].position = {1,0,0};
    vertices[2].position = {0,1,0};
    vertices[3].position = {1,1,0};
    std::array<unsigned,12> indices{0,1,2,2,1,3,0,1,2,2,1,3};
    CookedModelSubmesh section{.index_count=6};
    section.lod_count[1] = 6;
    section.lod_first[1] = 6;
    section.lod_error[1] = .2F;
    std::vector<unsigned> remap;
    const auto prepare = [&] {
        return prepare_hlod_shape(section, indices, vertices, remap);
    };
    const auto shape = prepare();
    expect(shape.block_bases.size()==1 && shape.highest_vertex==3 && shape.far_level == 0 && shape.indices.size() == 6 &&
           shape.far_error == 0 && shape.far_count == 6, "HLOD identifies already identical levels");
    section.lod_error[2] = .5F;
    expect(prepare().far_level < 2, "HLOD never builds from an intentionally missing section");
    section.lod_error[2] = 0.F;
    section.lod_first[1] = UINT32_MAX;
    bool invalid = false;
    try { static_cast<void>(prepare()); } catch (const std::invalid_argument&) { invalid=true; }
    expect(invalid, "HLOD rejects invalid ranges before remapping");
    HlodTree tree;
    tree.source_leaves.assign(19,UINT32_MAX);
    std::vector<HlodMember> input;
    for (unsigned i=0; i<19; ++i) {
        const Bounds bounds{{float(i%5)*10.F,0,float(i)*3.F}, {1,2,1}};
        input.push_back({bounds, .01F, .1F, i, i+100, i==2, &shape, 4096ULL*(i+1), sizeof(vertices)});
    }
    const auto stride = static_cast<unsigned>(sizeof(vertices[0]));
    const auto reject_range = [&](std::uint64_t address, std::uint64_t bytes) {
        auto bad=input;
        bad.back().vertex_address=address;
        bad.back().vertex_bytes=bytes;
        bool rejected=false;
        try {tree.append(bad,{0,stride,UINT32_MAX});}
        catch (const std::invalid_argument&) {rejected=true;}
        expect(rejected && tree.nodes.empty() && tree.blocks.empty(),
               "HLOD rejects invalid device ranges before publication");
    };
    reject_range(0, sizeof(vertices));
    reject_range(UINT64_MAX-3, sizeof(vertices));
    reject_range(4096, sizeof(vertices)-1);
    std::array<CookedModelVertex,hlod_block_size*3+1> distant{};
    const std::array sparse{3U*hlod_block_size,0U,2U*hlod_block_size-1U};
    const auto sparse_shape = prepare_hlod_shape(CookedModelSubmesh{.index_count=3}, sparse, distant, remap);
    expect(sparse_shape.block_bases.size()==3 && sparse_shape.highest_vertex==sparse[0] &&
           std::ranges::all_of(remap, [](auto x){return x==0;}), "Sparse HLOD block compaction");
    for (unsigned i=0;i<sparse.size();++i) {
        const auto slot=sparse_shape.indices[i] >> hlod_block_shift;
        const auto offset=sparse_shape.indices[i] & (hlod_block_size-1);
        expect(sparse_shape.block_bases.at(slot)+offset==sparse[i], "Sparse address round trip");
    }
    tree.append(input,{0,stride,1});
    expect(tree.nodes.empty() && !tree.sources && tree.indices.empty(), "HLOD memory check is transactional");
    tree.append(std::span{input}.first(16),{0,stride,UINT32_MAX});
    tree.append(std::span{input}.last(3),{1,stride,UINT32_MAX});
    expect(tree.nodes.size()==36 && tree.source_leaves.size()==19 && tree.sources==19 && tree.compacted_indices==6*19 &&
           tree.indices.size()==6*19 && tree.blocks.size()==19,
           "HLOD parents reuse index storage across disjoint draw states");
    for (const auto& node : tree.nodes) {
        if (node.links.x == UINT32_MAX) continue;
        const auto& parent = tree.nodes[node.links.x];
        const glm::vec3 delta=glm::abs(glm::vec3(node.center_error)-glm::vec3(parent.center_error));
        expect(glm::all(glm::lessThanEqual(delta+glm::vec3(node.extent_error),glm::vec3(parent.extent_error))) &&
            parent.extent_error.w>=node.extent_error.w &&
            static_cast<std::uint64_t>(node.ranges.z)+node.ranges.w<=tree.indices.size(),
            "HLOD bounds, error and index containment");
    }
    for (unsigned i=0; i<19; ++i) {
        const auto& n=tree.nodes.at(tree.source_leaves.at(i));
        const auto& ref=tree.blocks.at(tree.indices[n.ranges.x] >> hlod_block_shift);
        expect(ref.address==4096ULL*(i+1) && ref.source==i && ref.material==i+100,
               "HLOD retains the source range after spatial sorting");
        expect(n.links.z==unsigned(i>=16) && n.links.w==(i<16 ? 0U : 16U*6U) &&
               (n.links.y>>31U)==unsigned(i==2) && (n.links.y & 0xffU)==1,
               "HLOD maps camera sources to their own command and cluster policy");
    }
    tree.source_leaves.resize(19+129, UINT32_MAX);
    tree.plan_camera();
    expect(tree.loose==129 && tree.branches==2 && tree.camera_groups()==3, "HLOD dispatch bounds");
    std::array<bool,19> visited{};
    for (unsigned i=0; i<tree.loose; ++i)
        expect(tree.camera_order.at(i)==i+19, "HLOD preserves ordinary draw order");
    for (unsigned i=0; i<tree.branches; ++i) {
        const auto root=tree.camera_order.at(tree.loose+2*i);
        const auto count=tree.nodes.at(root).links.w;
        auto start=tree.camera_order.at(tree.loose+2*i+1);
        expect(count<=tree.branch_lanes, "HLOD branch width");
        for (unsigned j=0; j<count; ++j) {
            const auto source=tree.camera_order.at(start++);
            const auto leaf=tree.camera_order.at(start++);
            expect(leaf>root && leaf<root+2*count-1 && tree.source_leaves.at(source)==leaf &&
                   !visited.at(source), "HLOD branch mapping");
            visited.at(source)=true;
        }
    }
    expect(std::ranges::all_of(visited, [](bool v){return v;}), "Incomplete HLOD dispatch");
    tree.detach(2);
    tree.detach(2);
    tree.detach(19);
    tree.detach(UINT32_MAX);
    expect(tree.changes().size()==5 && tree.nodes.front().center_error.w<0 && tree.nodes.back().center_error.w>=0,
           "HLOD detaches only one ancestor chain, once");
}

void cluster_lod_tests() {
    nane::CookedModelAsset terrain;
    terrain.materials.emplace_back().coverage = nane::material_landscape_detail_bit;
    constexpr unsigned width = 33;
    for (unsigned y = 0; y < width; ++y)
        for (unsigned x = 0; x < width; ++x)
            terrain.vertices.push_back({.position = {float(x), .1F * std::sin(float(x)), float(y)},
                                        .normal = {0, 1, 0}, .texcoord = {float(x), float(y)}});
    for (unsigned y = 0; y < width - 1; ++y) {
        for (unsigned x = 0; x < width - 1; ++x) {
            const auto i = y * width + x;
            terrain.indices.insert(terrain.indices.end(), {i, i + width, i + 1, i + 1, i + width, i + width + 1});
        }
    }
    const auto base = terrain.indices.size();
    terrain.submeshes.push_back({.index_count = base});
    // A prebaked asset may contain unreferenced coarse geometry after its base.
    terrain.indices.push_back(0); terrain.indices.push_back(1); terrain.indices.push_back(2);
    auto& source = terrain.submeshes[0];
    source.lod_count = {static_cast<unsigned>(base), 3};
    source.lod_first[1] = static_cast<unsigned>(base);
    source.lod_error[1] = 0.25F;
    const auto original = terrain;
    const auto leaves_at = original.indices.size();
    const auto forest = nane::prepare_cluster_lod(terrain);
    expect(std::ranges::equal(original.indices, std::span{terrain.indices}.first(leaves_at)) &&
           terrain.submeshes[0].lod_count == original.submeshes[0].lod_count &&
           terrain.submeshes[0].lod_first == original.submeshes[0].lod_first &&
           terrain.submeshes[0].lod_error == original.submeshes[0].lod_error,
           "Hybrid leaves all ordinary levels intact");
    const auto& tree = forest.at(0);
    expect(tree.size() > 3 && tree[0].end == tree.size() && tree[0].index_count < base && tree[0].index_count,
           "CLOD builds a simplified root from base geometry");
    std::vector<unsigned> coverage(base / 3);
    for (std::size_t i = 0; i < tree.size(); ++i) {
        const auto& node = tree[i];
        expect(node.end > i && node.end <= tree.size() && node.first_index + node.index_count <= terrain.indices.size(),
               "CLOD escape and index bounds");
        if (node.leaves == 1) {
            expect(node.end == i + 1 && node.first_index >= leaves_at &&
                   node.first_index + node.index_count <= leaves_at + base, "CLOD exact leaf geometry");
            for (unsigned t = node.first_index / 3; t < (node.first_index + node.index_count) / 3; ++t)
                ++coverage[t - leaves_at / 3];
            continue;
        }
        const auto& left = tree[i + 1];
        const auto& right = tree[left.end];
        expect(right.end == node.end && node.leaves == left.leaves + right.leaves &&
               node.center_error.w >= std::max(left.center_error.w, right.center_error.w),
               "CLOD mixed cuts cover disjoint children with monotone error");
    }
    expect(std::ranges::all_of(coverage, [](unsigned count) { return count == 1; }), "CLOD leaves cover LOD0 exactly once");
    std::vector<bool> in_root(terrain.vertices.size());
    for (auto i : std::span{terrain.indices}.subspan(tree[0].first_index, tree[0].index_count)) in_root[i] = true;
    for (std::size_t i = 0; i < terrain.vertices.size(); ++i) {
        const auto& p = terrain.vertices[i].position;
        if (p[0] == 0 || p[2] == 0 || p[0] == width-1 || p[2] == width-1)
            expect(in_root[i], "CLOD preserves every landscape tile seam vertex");
    }

    auto mixed = original;
    mixed.materials.emplace_back().tessellation.enabled_flag = 1U;
    mixed.submeshes.push_back({.first_index=base,.index_count=3,.material_index=1});
    const auto bytes = nane::bake_cluster_lods(mixed, {});
    expect(!bytes.empty() && nane::bake_cluster_lods(mixed, {}, {8192}).empty(), "per-project cook policy");
    auto stale = mixed;
    stale.vertices[0].position[0] += 1;
    nane::ClusterLodForest loaded;
    expect(!nane::apply_cluster_lods(stale, loaded, bytes) && loaded.empty() && stale.indices == mixed.indices,
           "stale supplement leaves the original model unchanged");
    auto damaged = bytes;
    damaged.back() ^= 1; // wrong leaf count would invalidate the draw capacity proof
    bool rejected = false;
    try { static_cast<void>(nane::apply_cluster_lods(mixed, loaded, damaged)); }
    catch (const std::runtime_error&) { rejected = true; }
    expect(rejected && loaded.empty() && mixed.indices == original.indices, "broken tree rejected atomically");
    mixed.indices.insert(mixed.indices.end(), {1,2,3}); // another prepared LOD may have arrived first
    expect(nane::apply_cluster_lods(mixed, loaded, bytes) && loaded.size() == 2 &&
           !loaded[0].empty() && loaded[1].empty() && loaded[0].front().first_index >= leaves_at + 3 &&
           mixed.submeshes[0].lod_first[1] == base && mixed.indices[leaves_at] == 1,
           "mounted hybrid tree and ordinary levels may share an asset");

    nane::PreparedModel preview;
    preview.model = mixed;
    const auto invalid_preview = [&] {
        try { static_cast<void>(nane::prepare_model_draw_data(preview, {})); }
        catch (const std::exception&) { return true; }
        return false;
    };
    preview.clusters = loaded;
    expect(!invalid_preview(), "valid mixed preview");
    preview.clusters[0].front().extent.x = 0.F;
    expect(invalid_preview(), "reject a parent that does not enclose its children");
    preview.clusters = loaded;
    preview.clusters[0].back().first_index = UINT32_MAX;
    expect(invalid_preview(), "reject out-of-bounds leaf indices");
    preview.clusters = loaded;
    preview.clusters[0][1].center_error.w = std::numeric_limits<float>::quiet_NaN();
    expect(invalid_preview(), "reject unordered cluster error");
    preview.clusters = loaded;
    preview.clusters.pop_back();
    expect(invalid_preview(), "reject incomplete cluster section tables");
}

void spom_lod_tests() {
    nane::MaterialTessellation relief{};
    expect(nane::spom_reach(relief) == 0.F, "disabled relief has no displacement");
    relief.enabled_flag = 1U;
    relief.displacement_scale = .002F;
    expect(nane::spom_reach(relief) == .001F, "centered relief extends by half its thickness");
    relief.displacement_center = 0.F;
    const float raised = nane::spom_reach(relief);
    relief.displacement_center = 1.F;
    expect(raised == relief.displacement_scale && nane::spom_reach(relief) == raised,
           "recesses and raised relief both retain their full reach");
    const auto weight = [raised](float distance) {
        return nane::spom_weight(raised * 1000.F / distance);
    };
    expect(weight(3.F) == 1.F && weight(4.F) == 1.F && weight(8.F) == 0.F && weight(40.F) == 0.F,
           "resolved relief stays intact and subpixel relief switches off");
    expect(weight(5.F) > weight(6.F) && weight(6.F) > weight(7.F) && nane::spom_weight(.375F) == .5F,
           "SPOM fades monotonically before switching pipelines");
    expect(nane::spom_weight(std::numeric_limits<float>::infinity()) == 1.F &&
           nane::spom_weight(std::numeric_limits<float>::quiet_NaN()) == 1.F,
           "uncertain projections retain full relief");
}

void lod_transform_scale_tests() {
    const auto bound = [](const glm::mat4 &matrix) {
        return nane::lod_transform_scale(
            {matrix[0][0], matrix[1][0], matrix[2][0], matrix[3][0]},
            {matrix[0][1], matrix[1][1], matrix[2][1], matrix[3][1]},
            {matrix[0][2], matrix[1][2], matrix[2][2], matrix[3][2]});
    };
    expect(bound(glm::mat4(0)) == 0, "collapsed transform has zero geometric error");
    const auto rotation = glm::rotate(glm::mat4(1), .73F, glm::normalize(glm::vec3(1, 2, 3)));
    for (const auto scale : {glm::vec3(1), glm::vec3(3), glm::vec3(-2, .5F, 4),
                             glm::vec3(0, 1, 2), glm::vec3(1.0e-8F), glm::vec3(1.0e8F)}) {
        auto matrix = glm::scale(rotation, scale);
        matrix[3] = glm::vec4(200, -5, 43, 1); // Translation cannot affect stretch.
        const double maximum = std::max({std::abs(double(scale.x)), std::abs(double(scale.y)),
                                          std::abs(double(scale.z))});
        const double result = bound(matrix);
        expect(result >= maximum && result <= maximum * 1.00001,
            "rotated and reflected TRS uses the largest axis scale without sqrt(3) inflation");
    }
    // Deterministic arbitrary matrices cover shear from composed parent TRS,
    // near singular transforms and reflections. Check actual transformed unit
    // directions in double precision, independently of the norm formula.
    std::uint32_t seed = 0x7931abcU;
    const auto random = [&seed]() {
        seed = seed * 1664525U + 1013904223U;
        return float(seed >> 8U) / float(0x00ffffffU) * 2.0F - 1.0F;
    };
    for (unsigned test = 0; test < 256; ++test) {
        glm::mat4 matrix(1);
        double frobenius_squared = 0;
        for (unsigned c = 0; c < 3; ++c) {
            for (unsigned r = 0; r < 3; ++r) {
                matrix[c][r] = random() * 10.0F;
                frobenius_squared += double(matrix[c][r]) * matrix[c][r];
            }
        }
        const double result = bound(matrix);
        expect(result <= std::sqrt(frobenius_squared) * 1.00001,
            "shear bound is no looser than padded Frobenius");
        for (unsigned direction = 0; direction < 128; ++direction) {
            const glm::dvec3 vector = glm::normalize(glm::dvec3(random(), random(), random()));
            expect(glm::length(glm::dmat3(matrix) * vector) <= result,
                "LOD error scale conservatively bounds sheared displacement");
        }
    }
    auto overflow = glm::mat4(1);
    overflow[0][0] = std::numeric_limits<float>::max();
    expect(std::isinf(bound(overflow)), "unrepresentable stretch retains full detail");
}

void bounds_hierarchy_tests() {
    constexpr std::size_t capacity = 4096;
    nane::BoundsHierarchy hierarchy;
    const auto projection = nane::camera_projection(16.0F / 9.0F, .1F, 500.0F);
    const nane::ViewFrustum default_frustum(projection);
    std::array<std::uint8_t, 3> failure_mask{};
    expect(!hierarchy.query(default_frustum, failure_mask) &&
               std::ranges::all_of(failure_mask, [](auto value) { return value == 1; }),
           "unbuilt hierarchy fails with a fully visible fallback mask");
    expect(hierarchy.build({}) && hierarchy.refit({}) && hierarchy.query(default_frustum, {}) &&
               hierarchy.valid() && hierarchy.size() == 0 && hierarchy.node_count() == 0,
           "empty hierarchy is safe without allocation or capacity preparation");
    expect(hierarchy.prepare_capacity(capacity) && hierarchy.capacity() == capacity,
           "hierarchy prepares bounded storage explicitly");
    const auto reserved = hierarchy.reserved_bytes();
    expect(hierarchy.prepare_capacity(8) && hierarchy.reserved_bytes() == reserved &&
               hierarchy.capacity() == capacity,
           "smaller capacity requests preserve prepared storage");

    std::vector<nane::Bounds> bounds;
    bounds.reserve(capacity);
    std::uint32_t random_state = 0x3A91E742U;
    const auto random = [&random_state](float low, float high) {
        random_state = random_state * 1664525U + 1013904223U;
        return low + (high - low) * static_cast<float>(random_state >> 8) / 16777216.0F;
    };
    for (std::size_t i = 0; i < capacity; ++i) {
        nane::Bounds bound{{random(-800, 800), random(-150, 150), random(-700, 100)},
                          {random(0, 20), random(0, 15), random(0, 20)}};
        if (i % 11 == 0) {
            // Coincident centroids, overlapping and enclosing objects defeat
            // assumptions that source order already provides spatial separation.
            bound = {{0, 0, -12}, glm::vec3(static_cast<float>(i % 37))};
        } else if (i % 13 == 0) {
            bound = {{random(-.2F, .2F), random(-.2F, .2F), random(-.12F, .02F)},
                      {random(0, .1F), random(0, .1F), random(0, .1F)}};
        } else if (i % 17 == 0) {
            bound = nane::transform_bounds({{1, -2, 3}, {2, 4, 1}},
                {1, 2, -.3F, bound.center.x}, {0, -2, .7F, bound.center.y},
                {-.2F, .6F, 3, bound.center.z});
        }
        bounds.push_back(bound);
    }
    // Finite inputs whose float c +/- extent or plane products can overflow.
    // Parent pruning must preserve even the scalar predicate's NaN retention.
    const auto huge = std::numeric_limits<float>::max();
    bounds[5] = {{huge, 0, -huge}, {huge, 1, huge}};
    bounds[6] = {{1.0e30F, -1.0e30F, -1.0e30F}, {1.0e23F, 1, 1}};
    bounds[7] = {{1, 0, -2}, {std::numeric_limits<float>::denorm_min(), 0, 0}};

    std::array<glm::mat4, 8> cameras{};
    cameras[0] = projection;
    cameras[1] = projection * glm::lookAt(glm::vec3(13, 4, 12), glm::vec3(-3, 1, -40), glm::vec3(0, 1, 0));
    cameras[2] = projection * glm::lookAt(glm::vec3(-60, 90, -30), glm::vec3(0, 0, -120), glm::vec3(0, 1, 0));
    cameras[3] = nane::camera_projection(.75F, .01F, 1200.0F);
    cameras[3][1][1] *= -1;
    cameras[4] = projection;
    cameras[4][2][0] += .001F;
    cameras[4][2][1] -= .002F;
    cameras[5] = glm::mat4(0.0F);
    cameras[6] = projection;
    cameras[6][0][0] = std::numeric_limits<float>::quiet_NaN();
    cameras[7] = glm::mat4(huge);

    std::vector<std::uint8_t> mask(capacity, 0xA5);
    const auto matches_scalar = [&](std::span<const nane::Bounds> source, const glm::mat4& vp) {
        std::fill(mask.begin(), mask.end(), std::uint8_t{0xA5});
        const auto output = std::span(mask).first(source.size());
        const nane::ViewFrustum frustum(vp);
        expect(hierarchy.query(frustum, output), "valid hierarchy query succeeds");
        for (std::size_t i = 0; i < source.size(); ++i) {
            expect(output[i] == (frustum.intersects(source[i]) ? 1U : 0U),
                   "hierarchy writes the exact scalar visibility mask in source order");
        }
    };
    for (const std::size_t count : {0U, 1U, 7U, 8U, 9U, 16U, 17U, 63U, 64U, 65U, 4096U}) {
        const auto source = std::span<const nane::Bounds>(bounds).first(count);
        expect(hierarchy.build(source) && hierarchy.size() == count &&
                   hierarchy.reserved_bytes() == reserved,
               "build uses prepared capacity at leaf and balanced-tree boundaries");
        unsigned depth_bound = 0;
        std::size_t width = nane::BoundsHierarchy::leaf_capacity;
        while (width < count) { width *= 2; ++depth_bound; }
        expect(hierarchy.maximum_depth() <= depth_bound &&
                   hierarchy.node_count() <= (count == 0 ? 0 : 2 * count - 1),
               "median hierarchy stays balanced and bounded even for coincident centroids");
        std::array<bool, capacity> seen{};
        for (const auto source_index : hierarchy.source_indices()) {
            expect(source_index < count && !seen[source_index],
                   "hierarchy source indices remain a duplicate-free permutation");
            seen[source_index] = true;
        }
        expect(hierarchy.source_indices().size() == count,
               "hierarchy includes every source exactly once");
        for (const auto& camera : cameras) matches_scalar(source, camera);
    }
    const std::vector<std::uint32_t> original_indices(hierarchy.source_indices().begin(),
                                                      hierarchy.source_indices().end());
    const auto original_nodes = hierarchy.node_count();
    const auto original_depth = hierarchy.maximum_depth();
    expect(hierarchy.build(bounds) && std::ranges::equal(original_indices, hierarchy.source_indices()),
           "rebuilding identical input uses deterministic centroid and source-index ties");
    for (unsigned step = 0; step < 3; ++step) {
        for (std::size_t i = 8; i < bounds.size(); ++i) {
            bounds[i].center += glm::vec3(random(-60, 60), random(-10, 10), random(-30, 30));
            bounds[i].extent *= random(.6F, 1.4F);
        }
        expect(hierarchy.refit(bounds) && hierarchy.node_count() == original_nodes &&
                   hierarchy.maximum_depth() == original_depth &&
                   std::ranges::equal(original_indices, hierarchy.source_indices()),
               "refit updates moved bounds without rebuilding topology or source identities");
        for (const auto& camera : cameras) matches_scalar(bounds, camera);
        expect(hierarchy.reserved_bytes() == reserved,
               "refit and query retain every prepared allocation capacity");
    }

    // Narrow, oblique slabs near large coordinates stress cancellation in the
    // scalar float predicate. A geometric-only parent test is insufficient here.
    auto slab = glm::mat4(0.0F);
    slab[0][0] = .731237F;
    slab[1][0] = -.391237F;
    slab[2][0] = .192731F;
    slab[3][0] = -1.0e12F;
    for (std::size_t i = 0; i < bounds.size(); ++i) {
        const float y = random(-1.0e18F, 1.0e18F);
        const float z = random(-1.0e18F, 1.0e18F);
        const float x = -(slab[1][0] * y + slab[2][0] * z + slab[3][0]) / slab[0][0];
        const auto direction = i % 2 ? std::numeric_limits<float>::infinity()
                                     : -std::numeric_limits<float>::infinity();
        bounds[i] = {{std::nextafter(x, direction), y, z}, glm::vec3(random(0, 1.0e10F))};
    }
    expect(hierarchy.build(bounds), "oblique boundary stress fixture builds");
    matches_scalar(bounds, slab);

    nane::BoundsHierarchy moved(std::move(hierarchy));
    expect(moved.valid() && moved.size() == capacity && moved.reserved_bytes() == reserved &&
               !hierarchy.valid() && hierarchy.capacity() == 0 &&
               !hierarchy.build(std::span<const nane::Bounds>(bounds).first(1)),
           "move transfers prepared ownership without leaving allocating moved-from hot paths");
    hierarchy = std::move(moved);
    expect(!hierarchy.prepare_capacity(std::numeric_limits<std::size_t>::max()) && hierarchy.valid(),
           "unsupported capacity is rejected without damaging the existing tree");
    matches_scalar(bounds, slab);
    failure_mask.fill(0xA5);
    expect(!hierarchy.query(default_frustum, failure_mask) &&
               std::ranges::all_of(failure_mask, [](auto value) { return value == 1; }),
           "wrong-sized output fails and overwrites its entire range with visible");
    expect(!hierarchy.refit(std::span<const nane::Bounds>(bounds).first(8)) && !hierarchy.valid(),
           "source-count-changing refit invalidates stale hierarchy state");

    const std::array<nane::Bounds, 4> invalid{{
        {{std::numeric_limits<float>::quiet_NaN(), 0, -1}, {1, 1, 1}},
        {{0, 0, -std::numeric_limits<float>::infinity()}, {1, 1, 1}},
        {{0, 0, -1}, {1, std::numeric_limits<float>::infinity(), 1}},
        {{0, 0, -1}, {1, -1, 1}}
    }};
    for (const auto& bad : invalid) {
        const std::array source{bad};
        expect(!hierarchy.build(source) && !hierarchy.valid() &&
                   !hierarchy.query(default_frustum, failure_mask) &&
                   std::ranges::all_of(failure_mask, [](auto value) { return value == 1; }),
               "invalid bounds fail explicitly and cannot silently false-cull");
        const std::array<nane::Bounds, 1> valid{{{{0, 0, -5}, {1, 1, 1}}}};
        expect(hierarchy.build(valid) && !hierarchy.refit(source) && !hierarchy.valid(),
               "invalid refit cannot leave queryable stale bounds");
    }
    nane::BoundsHierarchy limited;
    expect(limited.prepare_capacity(8) &&
               !limited.build(std::span<const nane::Bounds>(bounds).first(9)) && !limited.valid(),
           "oversized build fails before any unprepared allocation");
    std::array<std::uint8_t, 8> small_mask{};
    expect(limited.build(std::span<const nane::Bounds>(bounds).first(8)) &&
               limited.prepare_capacity(16) && limited.valid() && limited.size() == 8 &&
               limited.query(nane::ViewFrustum(slab), small_mask),
           "cold capacity growth preserves an already built hierarchy");
    for (std::size_t i = 0; i < small_mask.size(); ++i) {
        expect(small_mask[i] == (nane::ViewFrustum(slab).intersects(bounds[i]) ? 1U : 0U),
               "capacity growth retains exact source bounds and query results");
    }
    expect(hierarchy.build({}) && hierarchy.query(default_frustum, {}) &&
               hierarchy.reserved_bytes() == reserved,
           "empty rebuild resets populated state while retaining bounded storage");
}

void authored_lod_tests() {
    nane::CookedModelAsset base;
    base.materials = {{.name = "metal"}, {.name = "detail"}};
    base.vertices.resize(4);
    base.vertices[0].normal = {0, 1, 0};
    base.vertices[0].texcoord = {.25F, .75F};
    base.vertices[0].tangent = {1, 0, 0, -1};
    base.indices = {0, 1, 2, 1, 2, 3, 0, 2, 3};
    base.submeshes = {{.first_index = 0, .index_count = 3, .material_index = 0},
                      {.first_index = 3, .index_count = 3, .material_index = 1},
                      {.first_index = 6, .index_count = 3, .material_index = 0}};
    base.lods = {{"lod1.naneasset.json", .05F}, {"lod2.naneasset.json", .2F}};
    std::array<nane::CookedModelAsset, 2> levels;
    // Reverse material order in LOD1; omit the detail material in LOD2.
    levels[0].materials = {{.name = "detail"}, {.name = "metal"}};
    levels[0].vertices = base.vertices;
    levels[0].vertices[0].position = {0, .05F, 0};
    levels[0].indices = {0, 2, 3, 0, 1, 2};
    levels[0].submeshes = {{.index_count = 3, .material_index = 0},
                           {.first_index = 3, .index_count = 3, .material_index = 1}};
    levels[1].materials = {{.name = "metal"}};
    levels[1].vertices = base.vertices;
    levels[1].indices = {1, 2, 3};
    levels[1].submeshes = {{.index_count = 3}};
    auto prepared = base;
    nane::prepare_authored_model_lods(prepared, levels, 4096);
    expect(prepared.vertices.size() < 12 && prepared.indices.size() == 21 &&
               prepared.submeshes.size() == 2, "authored geometry aggregates per material");
    const auto &metal = prepared.submeshes[0];
    const auto &detail = prepared.submeshes[1];
    expect(metal.lod_count == std::array<std::uint32_t, nane::model_lod_count>{6, 3, 3, 3} && metal.lod_error[3] > metal.lod_error[2] &&
               detail.lod_count == std::array<std::uint32_t, nane::model_lod_count>{3, 3, 0, 0} && std::isfinite(detail.lod_error[3]),
           "legacy authored assets receive a fourth LOD while preserving intentional material removal");
    const auto &shifted = prepared.vertices[prepared.indices[metal.lod_first[1]]];
    expect(shifted.position[1] == .05F &&
               prepared.vertices[prepared.indices[metal.lod_first[2]]].position == levels[1].vertices[1].position &&
               prepared.vertices[prepared.indices[detail.lod_first[1]+1]].position == levels[0].vertices[2].position,
           "authored LOD maps material names and preserves indexed positions after lossless sharing");
    expect(shifted.normal == base.vertices[0].normal &&
               shifted.texcoord == base.vertices[0].texcoord && shifted.tangent == base.vertices[0].tangent,
           "shared authored vertices preserve normal, UV and tangent seams exactly");
    const auto removed_level = nane::select_lod(detail.lod_error, 1, 1000, 500, 0);
    expect(removed_level >= 2 && detail.lod_count[removed_level] == 0,
           "finite error selects authored removal using existing pixel criterion");
    for (const auto &mesh : prepared.submeshes) {
        for (unsigned level = 0; level < nane::model_lod_count; ++level) {
            expect(mesh.lod_first[level] + mesh.lod_count[level] <= prepared.indices.size(),
                   "every runtime authored range remains inside combined index buffer");
        }
    }
    const auto rejects = [&](auto invalid_base, const auto &invalid_levels, std::size_t budget) {
        try {
            nane::prepare_authored_model_lods(invalid_base, invalid_levels, budget);
        } catch (const std::exception &) {
            return true;
        }
        return false;
    };
    expect(rejects(base, levels, 64), "authored combined upload budget is enforced");
    {
        auto four_level = base;
        four_level.lods.push_back({"lod3.naneasset.json", .4F});
        const std::array full_chain{levels[0], levels[1], levels[1]};
        nane::prepare_authored_model_lods(four_level, full_chain, 4096);
        expect(four_level.submeshes[0].lod_count == std::array<std::uint32_t, nane::model_lod_count>{6,3,3,3} &&
                   four_level.submeshes[0].lod_error[3] == .4F,
               "explicit LOD0..LOD3 chain loads all four authored ranges");
    }
    {
        auto plant = base;
        plant.vegetation = true;
        nane::prepare_authored_model_lods(plant, levels, 4096);
        expect(plant.submeshes[0].lod_count.back() == 3 && plant.submeshes[1].lod_count.back() == 0 &&
               plant.submeshes[0].lod_error.back() > plant.submeshes[0].lod_error[3],
               "authored vegetation keeps material removal and extends the artist's chain to LOD5");
        auto old_cook = base;
        old_cook.vegetation = true;
        old_cook.metadata_relative_path = "plant.naneasset.json";
        auto cooked_levels = levels;
        for (std::size_t i = 0; i < levels.size(); ++i) {
            old_cook.lods[i].model = "plant_LOD" + std::to_string(i + 1U) + ".naneasset.json";
            for (auto& part : cooked_levels[i].submeshes) part.authored_geometric_error = 0.1F;
        }
        nane::prepare_authored_model_lods(old_cook, cooked_levels, 4096);
        expect(old_cook.submeshes.size() == base.submeshes.size() && old_cook.submeshes[1].lod_count.back() == 3,
               "old cooker chain recovers a missing far section from source-quality vegetation");
    }
    auto bad_levels = levels;
    bad_levels[1].materials[0].name = "unknown";
    expect(rejects(base, bad_levels, 4096), "unknown LOD material is rejected");
    bad_levels = levels;
    bad_levels[0].materials[1].name = "detail";
    expect(rejects(base, bad_levels, 4096), "ambiguous LOD material is rejected");
    bad_levels = levels;
    bad_levels[1].indices[0] = 99;
    expect(rejects(base, bad_levels, 4096), "out of bounds LOD index is rejected");
    bad_levels = levels;
    bad_levels[1].lods = base.lods;
    expect(rejects(base, bad_levels, 4096), "nested authored LOD is rejected without recursion");
    base.lods[1].geometric_error = .01F;
    expect(rejects(base, levels, 4096), "decreasing authored error is rejected");
}
} // namespace
void geometry_optimization_tests() {
    nane::CookedModelAsset mesh;
    // Two triangles share positions but one has an authored UV seam. Include
    // exact duplicates and an unused vertex to exercise lossless remapping.
    for (unsigned i = 0; i < 7; ++i) {
        nane::CookedModelVertex v{};
        v.position = {float(i % 3), float(i % 2), 0.0F};
        v.normal = {0, 0, 1};
        v.tangent = {1, 0, 0, 1};
        mesh.vertices.push_back(v);
    }
    mesh.vertices[3] = mesh.vertices[0];
    mesh.vertices[4] = mesh.vertices[1];
    mesh.vertices[5] = mesh.vertices[2];
    mesh.vertices[5].texcoord = {0.5F, 0.75F};
    mesh.indices = {0, 1, 2, 3, 4, 5, 3, 4, 5};
    nane::CookedModelSubmesh part{};
    part.index_count = 6;
    part.lod_first = {0, 6, 6, 6};
    part.lod_count = {6, 3, 3, 3};
    part.lod_error = {0, 0.1F, 0.2F, 0.3F};
    mesh.submeshes.push_back(part);
    const auto original = mesh;
    nane::optimize_model_geometry(mesh);
    expect(mesh.vertices.size() == 4, "geometry optimization shares only identical attribute tuples");
    expect(mesh.indices.size() == original.indices.size() && mesh.submeshes[0].lod_error == part.lod_error &&
        mesh.submeshes[0].lod_count == part.lod_count && mesh.submeshes[0].lod_first == part.lod_first,
        "geometry optimization preserves all LOD errors and draw ranges");
    for (std::size_t i = 0; i < mesh.indices.size(); ++i) {
        // This tiny fixture retains triangle order; the comparison checks every
        // attribute, including winding, rather than just bounding boxes.
        const auto &before = original.vertices[original.indices[i]];
        const auto &after = mesh.vertices[mesh.indices[i]];
        expect(before.position == after.position && before.normal == after.normal &&
            before.texcoord == after.texcoord && before.tangent == after.tangent,
            "geometry optimization preserves indexed surface attributes");
    }
    expect(mesh.indices[6] == 0 && mesh.indices[7] == 1 && mesh.indices[8] == 2,
        "coarsest LOD vertices occupy the first contiguous fetch range");
    auto invalid = original;
    invalid.indices[0] = 100;
    bool rejected = false;
    try { nane::optimize_model_geometry(invalid); } catch (const std::invalid_argument &) { rejected = true; }
    expect(rejected, "geometry optimization rejects out-of-bounds vertices");
}

int main() {
    prepared_section_tests();
    compact_depth_tests();
    prepared_shadow_tests();
    hierarchical_lod_tests();
    cluster_lod_tests();
    lod_transform_scale_tests();
    spom_lod_tests();
    {
        nane::CookedModelAsset grass;
        grass.materials.emplace_back().factors.model = nane::MaterialModel::gpu_grass;
        for (unsigned blade = 0; blade < 32; ++blade) {
            for (unsigned corner = 0; corner < 3; ++corner) {
                const float height = corner == 1 ? 1.0F : 0.0F;
                const auto sample = nane::evaluate_gpu_grass_blade(blade, float(corner) * .5F, height);
                nane::CookedModelVertex vertex{};
                vertex.position = {sample.position.x, sample.position.y, sample.position.z};
                vertex.texcoord = nane::encode_gpu_grass_uv(blade, static_cast<nane::GpuGrassCorner>(corner), height);
                grass.indices.push_back(static_cast<unsigned>(grass.vertices.size()));
                grass.vertices.push_back(vertex);
            }
        }
        grass.submeshes.push_back({.index_count = 96});
        nane::prepare_model_lods(grass);
        nane::optimize_model_geometry(grass);
        std::string error;
        expect(grass.submeshes[0].lod_count == std::array<std::uint32_t, nane::model_lod_count>{96,96,96,96,96,96} &&
            nane::validate_gpu_grass_submesh(grass.vertices, grass.indices, grass.submeshes[0], error),
            "generic LOD preparation preserves procedural grass encoding across remapping");
    }
    geometry_optimization_tests();
    bounds_hierarchy_tests();
    authored_lod_tests();
    auto vp = nane::camera_projection(16.0F / 9.0F, 0.1F, 100.0F);
    vp[1][1] *= -1;
    const nane::ViewFrustum frustum(vp);
    const auto centered = nane::lod_projection({{0, 0, -10}, {1, 1, 1}}, vp, {1920, 1080});
    const auto off_axis = nane::lod_projection({{8, 0, -10}, {1, 1, 1}}, vp, {1920, 1080});
    expect(centered.nearest_depth == 9 && off_axis.pixels > centered.pixels,
           "LOD accounts for off-axis perspective magnification");
    expect(nane::lod_projection({{0, 0, 0}, {1, 1, 1}}, vp, {1920, 1080}).nearest_depth == 0,
           "near crossing forces LOD0");
    expect(frustum.intersects({{0, 0, -5}, {1, 1, 1}}), "inside frustum");
    {
        nane::ViewFrustum covered(vp);
        expect(!covered.clip_to_opaque_quad({-1,-1,-5},{2,0,0},{0,2,0},vp,{}),
               "an incomplete screen cover leaves the far plane intact");
        expect(!covered.clip_to_opaque_quad({-20,-20,2},{40,0,0},{0,40,0},vp,{}),
               "a panel behind the camera cannot occlude");
        expect(!covered.clip_to_opaque_quad({-20,-20,-.001F},{40,0,0},{0,40,0},vp,{}),
               "a panel clipped by the near plane cannot occlude");
        expect(covered.clip_to_opaque_quad({-20,-20,-5},{40,0,0},{0,40,0},vp,{}),
               "a solid panel across all viewport rays limits camera visibility");
        expect(!covered.intersects({{0,0,-7},{9,9,.4F}}) && covered.intersects({{0,0,-5},{1,1,.2F}}) &&
               covered.intersects({{0,0,-3},{.5F,.5F,.5F}}),
               "discard only geometry entirely beyond the opaque panel");
        expect(!covered.clip_to_opaque_quad({-40,-40,-10},{80,0,0},{0,80,0},vp,{}),
               "a farther panel cannot reopen a closed frustum");
        nane::ViewFrustum underside(vp);
        expect(underside.clip_to_opaque_quad({20,-20,-5},{-40,0,0},{0,40,0},vp,{}) &&
               !underside.intersects({{0,0,-7},{1,1,.2F}}), "opposite panel winding works from below");
    }
    expect(!frustum.intersects({{100, 0, -5}, {1, 1, 1}}), "outside side plane");
    expect(!frustum.intersects({{0, 0, 5}, {1, 1, 1}}), "behind camera");
    expect(!frustum.intersects({{0, 0, -102}, {.1F, .1F, .1F}}), "beyond reverse-Z far plane");
    expect(!frustum.intersects({{0, 0, -.02F}, {.001F, .001F, .001F}}),
           "before reverse-Z near plane");
    expect(frustum.intersects({{0, 0, 0}, {2, 2, 2}}), "near crossing is retained");
    const auto transformed =
        nane::transform_bounds({{0, 0, 0}, {1, 2, 3}}, {1, 2, 0, 4}, {0, -2, 0, 5}, {0, 0, 3, 6});
    expect(transformed.extent == glm::vec3(5, 4, 9) && transformed.center == glm::vec3(4, 5, 6),
           "bounds support shear and negative scale");
    const auto ray_hit = nane::ray_bounds_intersection(
        {0, 0, 0}, {0, 0, -1}, {{0, 0, -5}, {1, 2, 1}});
    expect(ray_hit && std::abs(*ray_hit - 4.0F) < 0.0001F,
           "editor picking ray returns nearest bounds entry");
    expect(!nane::ray_bounds_intersection(
               {3, 0, 0}, {0, 0, -1}, {{0, 0, -5}, {1, 2, 1}}),
           "parallel picking ray rejects a missed bounds slab");
    const auto inside_hit = nane::ray_bounds_intersection(
        {0, 0, -5}, {1, 0, 0}, {{0, 0, -5}, {1, 2, 1}});
    expect(inside_hit && *inside_hit == 0.0F,
           "picking from inside bounds starts at zero distance");
    nane::OcclusionGrid grid;
    const glm::vec2 guard = glm::vec2(2) / glm::vec2(1920, 1080);
    grid.clear();
    expect(!grid.occluded({{0, 0, -10}, {.1F, .1F, .1F}}, vp, guard), "empty grid retains objects");
    expect(!grid.has_coverage(), "empty reverse-Z grid has no coverage");
    grid.add_box(nane::bounds_corners({{0, 0, -5}, {2, 2, 1}}), vp, guard);
    expect(grid.has_coverage(), "reverse-Z occluder covers cells");
    expect(grid.occluded({{0, 0, -10}, {.1F, .1F, .1F}}, vp, guard),
           "fully hidden object is rejected");
    expect(!grid.occluded({{0, 0, -2}, {.1F, .1F, .1F}}, vp, guard),
           "object in front remains visible");
    expect(!grid.occluded({{3, 0, -6}, {2, 2, 1}}, vp, guard),
           "partial silhouette remains visible");
    expect(!grid.occluded({{0, 0, 0}, {1, 1, 1}}, vp, guard),
           "near plane crossing remains visible");
    expect(!grid.occluded({{0, 0, -.1F}, {.001F, .001F, .02F}}, vp, guard),
           "positive-w near clipping remains conservative");
    grid.clear();
    grid.add_box(nane::bounds_corners({{0, 0, 0}, {2, 2, 2}}), vp, guard);
    expect(!grid.occluded({{0, 0, -10}, {.1F, .1F, .1F}}, vp, guard),
           "near clipped occluder is not approximated");
    grid.clear();
    grid.add_box(nane::bounds_corners({{-3, 0, -5}, {1, 2, 1}}), vp, guard);
    grid.add_box(nane::bounds_corners({{3, 0, -5}, {1, 2, 1}}), vp, guard);
    expect(!grid.occluded({{0, 0, -10}, {.1F, .1F, .1F}}, vp, guard), "gaps remain visible");
    nane::RuntimeTransforms transforms;
    const nane::SceneNodeId id{42, 1};
    nane::TransformRows a, b;
    b.x.w = 2;
    expect(transforms.set(id, a), "bind runtime node");
    expect(!transforms.runtime_driven(id) && transforms.mark_runtime_driven(id) &&
           !transforms.mark_runtime_driven(id) && transforms.runtime_driven(id),
           "first gameplay binding is distinct from first movement");
    transforms.commit();
    expect(transforms.set(id, b), "move runtime node");
    expect(transforms.previous(id) == a && transforms.current(id) == b,
           "history belongs to last submission");
    const auto revision = transforms.revision();
    transforms.commit();
    expect(transforms.previous(id) == b && transforms.revision() > revision,
           "settle one-shot movement");
    const auto settled = transforms.revision();
    transforms.commit();
    expect(transforms.revision() == settled, "static frame is unchanged");
    auto snapped_transform = b;
    snapped_transform.y.w = -3;
    expect(transforms.set(id, snapped_transform) && transforms.moving(),
           "second movement is pending");
    const auto pre_snap_revision = transforms.revision();
    transforms.snap_history();
    expect(transforms.previous(id) == snapped_transform &&
               transforms.current(id) == snapped_transform &&
               !transforms.moving() && transforms.revision() > pre_snap_revision,
           "history snap removes stale motion after a temporal reset");
    expect(transforms.set({42, 2}, a) && !transforms.contains(id),
           "reused slot invalidates stale handle");
    expect(transforms.previous({42, 2}) == a && !transforms.runtime_driven({42, 2}) &&
           !transforms.mark_runtime_driven(id), "new object has no inherited motion or owner");
    expect(!transforms.set({nane::max_scene_nodes, 1}, a), "out of range handle rejected");
    transforms.begin_snapshot();
    expect(!transforms.contains({42, 2}), "removed node is not active");
    expect(transforms.set({42, 2}, a) && transforms.contains({42, 2}), "retained node rebinds");
    const std::array errors{0.0F, .01F, .03F, .08F};
    expect(nane::select_lod(errors, 1, 100, 500, 0) == 3 && nane::select_lod(errors, 1, 35, 500, 0) == 2, "distant object selects reduced mesh");
    expect(nane::select_lod(errors, 1, 5, 500, 0) == 0, "coarsening has margin");
    expect(nane::select_lod(errors, 1, 5, 500, 1) == 1, "hysteresis retains within budget");
    expect(nane::select_lod(errors, 1, 4, 500, 1) == 0, "refinement respects error budget");
    nane::SceneDocument scene;
    auto parent = scene.create_node("parent", nane::SceneNodeKind::folder);
    auto child = scene.create_node("child", nane::SceneNodeKind::cube, parent);
    std::vector<nane::SceneGpuInstance> cubes;
    std::vector<nane::SceneModelInstance> models;
    std::vector<nane::ScenePunctualLight> lights;
    static_cast<void>(scene.build_render_view(cubes, models, lights));
    expect(scene.last_transform_updates() == 2, "initial world transforms");
    static_cast<void>(scene.build_render_view(cubes, models, lights));
    expect(scene.last_transform_updates() == 0, "unchanged world transforms are cached");
    scene.node(parent)->get().transform.translation.x = 5;
    static_cast<void>(scene.build_render_view(cubes, models, lights));
    expect(scene.last_transform_updates() == 2 && cubes[0].model_row_0.w == 5,
           "parent dirtiness reaches child");
    scene.node(child)->get().material.roughness = .4F;
    static_cast<void>(scene.build_render_view(cubes, models, lights));
    expect(scene.last_transform_updates() == 0, "material change does not recompute matrices");
    expect(scene.reparent(child, {}), "reparent succeeds");
    static_cast<void>(scene.build_render_view(cubes, models, lights));
    expect(cubes[0].model_row_0.w == 0, "reparent invalidates cached world transform");
    {
        nane::SceneDocument stamped_a;
        const std::uint64_t id_a = stamped_a.instance_id();
        expect(id_a != 0U, "SceneDocument instance_id is non-zero");
        const nane::SceneDocument stamped_copy(stamped_a);
        const std::uint64_t id_copy = stamped_copy.instance_id();
        expect(id_copy > id_a, "copy-constructed SceneDocument receives fresh instance_id");
        nane::SceneDocument stamped_moved(std::move(stamped_a));
        const std::uint64_t id_moved = stamped_moved.instance_id();
        expect(id_moved > id_copy, "move-constructed SceneDocument receives fresh instance_id");
        nane::SceneDocument stamped_b;
        const std::uint64_t id_b_before = stamped_b.instance_id();
        stamped_b = stamped_copy;
        expect(stamped_b.instance_id() > id_b_before,
               "copy-assigned SceneDocument receives fresh instance_id");
        const std::uint64_t id_b_after_copy = stamped_b.instance_id();
        stamped_b = std::move(stamped_moved);
        expect(stamped_b.instance_id() > id_b_after_copy,
               "move-assigned SceneDocument receives fresh instance_id");

        nane::SceneDocument world_doc;
        const auto wp = world_doc.create_node("world_parent", nane::SceneNodeKind::folder);
        const auto wc = world_doc.create_node("world_child", nane::SceneNodeKind::cube, wp);
        world_doc.node(wp)->get().transform.translation = {2.0F, 3.0F, -1.0F};
        world_doc.node(wp)->get().transform.rotation_degrees = {0.0F, 90.0F, 0.0F};
        world_doc.node(wc)->get().transform.translation = {0.0F, 0.0F, 4.0F};
        std::vector<nane::SceneWorldNode> wn_uncached;
        std::vector<nane::SceneWorldNode> wn_cached;
        std::vector<std::uint32_t> scratch;
        world_doc.build_world_nodes(wn_uncached, scratch);
        expect(world_doc.last_transform_updates() == 0U && wn_uncached.size() == 2U,
               "build_world_nodes does not mutate Slot update counter before build_render_view");
        static_cast<void>(world_doc.build_render_view(cubes, models, lights));
        expect(world_doc.last_transform_updates() == 2U,
               "build_render_view still detects both initial transforms after build_world_nodes");
        world_doc.build_world_nodes(wn_cached, scratch);
        expect(world_doc.last_transform_updates() == 2U && wn_cached.size() == wn_uncached.size(),
               "build_world_nodes preserves last_transform_updates on cached path");
        for (std::size_t wi = 0U; wi < wn_uncached.size(); ++wi) {
            expect(wn_cached[wi].id == wn_uncached[wi].id &&
                   wn_cached[wi].world_visible == wn_uncached[wi].world_visible &&
                   wn_cached[wi].world_matrix == wn_uncached[wi].world_matrix,
                   "cached build_world_nodes matches uncached slow path");
        }
        world_doc.node(wp)->get().transform.translation.x = 10.0F;
        world_doc.node(wc)->get().visible = false;
        world_doc.build_world_nodes(wn_cached, scratch);
        expect(std::abs(wn_cached[0].world_matrix[3][0] - 10.0F) < 1.0e-4F &&
               std::abs(wn_cached[1].world_matrix[3][0] - 14.0F) < 1.0e-4F &&
               wn_cached[0].world_visible &&
               !wn_cached[1].world_visible,
               "build_world_nodes reflects dirty ancestor transform and child visibility prior to build_render_view");
        expect(world_doc.reparent(wc, {}), "world_doc reparent succeeds");
        world_doc.build_world_nodes(wn_cached, scratch);
        expect(wn_cached[1].world_matrix[3][0] == 0.0F && wn_cached[1].world_matrix[3][2] == 4.0F,
               "build_world_nodes reflects reparent prior to build_render_view");
    }
    {
        nane::CookedModelAsset groom;
        groom.skinned_lods = true;
        groom.generate_lods = true;
        groom.materials.emplace_back().factors.model = nane::MaterialModel::strand_hair;
        for (unsigned strand = 0; strand < 384; ++strand) {
            const auto root = static_cast<unsigned>(groom.vertices.size());
            for (unsigned j = 0; j <= 6; ++j) {
                for (unsigned edge = 0; edge < 2; ++edge) {
                    groom.vertices.push_back({.position = {float(strand) * .001F + float(edge) * .0002F,
                                                          float(j) * .01F, 0.F},
                                              .texcoord = {float(edge), float(j) / 6.F}});
                    groom.skin_vertices.push_back({.joints = {static_cast<std::uint16_t>(strand % 17U)}});
                }
                if (j) {
                    const auto edge = root + (j - 1U) * 2U;
                    groom.indices.insert(groom.indices.end(), {edge, edge + 1U, edge + 2U, edge + 2U, edge + 1U, edge + 3U});
                }
            }
        }
        groom.submeshes.push_back({.index_count = groom.indices.size()});
        const auto high_indices = groom.indices;
        const auto high_vertices = groom.vertices;
        nane::prepare_model_lods(groom);
        const auto& part = groom.submeshes.front();
        expect(std::equal(high_indices.begin(), high_indices.end(), groom.indices.begin()) &&
               part.lod_count[0] == high_indices.size(), "portrait keeps the authored ribbon geometry");
        for (std::size_t i = 0; i < high_vertices.size(); ++i)
            expect(high_vertices[i].position == groom.vertices[i].position, "LOD0 width stays unchanged");
        expect(groom.skin_vertices.size() == groom.vertices.size(), "all coarse ribbon edges have skin weights");
        for (unsigned lod = 1; lod < nane::model_lod_count; ++lod) {
            expect(part.lod_count[lod] && part.lod_count[lod] < part.lod_count[lod - 1] &&
                   part.lod_error[lod] > part.lod_error[lod - 1], "graded strand reduction");
            for (std::size_t i = part.lod_first[lod]; i < part.lod_first[lod] + part.lod_count[lod]; i += 6U) {
                const auto left = groom.indices[i], right = groom.indices[i+1], tip = groom.indices[i+2];
                const float x = (groom.vertices[left].position[0] + groom.vertices[right].position[0]) * .5F;
                const auto strand = static_cast<unsigned>(std::lround((x - .0001F) * 1000.F));
                expect(groom.skin_vertices[left].joints[0] == strand % 17U &&
                       groom.skin_vertices[right] == groom.skin_vertices[left] &&
                       groom.skin_vertices[tip] == groom.skin_vertices[left], "coarse strand stays on its original joint");
                expect(groom.vertices[right].position[0] - groom.vertices[left].position[0] > .0003F,
                       "coarse ribbon compensates coverage around its centerline");
            }
        }
        expect(part.lod_count[1] < part.lod_count[0] / 10 && part.lod_count.back() <= 12,
               "distant groom does not retain every follicle");
    }
    nane::CookedModelAsset model;
    constexpr unsigned side = 24;
    for (unsigned y = 0; y <= side; ++y) {
        for (unsigned x = 0; x <= side; ++x) {
            nane::CookedModelVertex v;
            v.position = {float(x), 0, float(y)};
            v.normal = {0, 1, 0};
            v.texcoord = {float(x) / side, float(y) / side};
            model.vertices.push_back(v);
        }
    }
    for (unsigned y = 0; y < side; ++y) {
        for (unsigned x = 0; x < side; ++x) {
            const unsigned v0 = y * (side + 1) + x, v1 = v0 + 1, c = v0 + side + 1, d = c + 1;
            for (auto i : {v0, c, v1, v1, c, d}) {
                model.indices.push_back(i);
            }
        }
    }
    const auto original_indices = model.indices;
    model.submeshes.push_back({.index_count = model.indices.size()});
    {
        auto source_quality = model;
        source_quality.generate_lods = false;
        const auto vertices = source_quality.vertices;
        nane::prepare_model_lods(source_quality);
        expect(source_quality.indices == original_indices && source_quality.vertices.size() == vertices.size(),
               "source-quality asset preserves every original triangle");
        const auto& source_mesh = source_quality.submeshes.front();
        expect(source_mesh.lod_count[0] == original_indices.size() && source_mesh.lod_count[1] == 0 &&
                   source_mesh.lod_count[2] == 0 && source_mesh.lod_count[3] == 0,
               "source-quality asset never selects pruned foliage LODs");
    }
    nane::prepare_model_lods(model);
    const auto &mesh = model.submeshes.front();
    expect(std::equal(original_indices.begin(), original_indices.end(), model.indices.begin()),
           "LOD0 is preserved exactly");
    expect(mesh.lod_count[1] > 0 && mesh.lod_count[1] < mesh.lod_count[0] &&
               mesh.lod_count[2] < mesh.lod_count[1] && mesh.lod_count[3] > 0 && mesh.lod_count[3] < mesh.lod_count[2],
           "LOD simplification reduces triangles");
    for (unsigned level = 1; level < nane::model_lod_count; ++level) {
        expect(std::isfinite(mesh.lod_error[level]) && mesh.lod_error[level] >= 0,
               "finite geometric error");
        for (unsigned i = 0; i < mesh.lod_count[level]; ++i) {
            expect(model.indices[mesh.lod_first[level] + i] < model.vertices.size(),
                   "LOD index stays in vertex buffer");
        }
    }
    {
        nane::CookedModelAsset foliage;
        for (unsigned card = 0; card < 64; ++card) {
            const float ox = static_cast<float>(card % 8U) * 0.6F;
            const float oy = static_cast<float>(card / 8U) * 0.6F;
            const float oz = static_cast<float>(card) * 0.02F;
            const auto base_v = static_cast<std::uint32_t>(foliage.vertices.size());
            for (unsigned corner = 0; corner < 4; ++corner) {
                nane::CookedModelVertex v;
                const float u = static_cast<float>(corner & 1U);
                const float t = static_cast<float>((corner >> 1U) & 1U);
                v.position = {ox + u * 0.35F, oy + t * 0.35F, oz};
                v.normal = {0.0F, 0.0F, 1.0F};
                v.texcoord = {u, t};
                foliage.vertices.push_back(v);
            }
            for (const auto idx : {base_v, base_v + 1U, base_v + 2U, base_v + 2U, base_v + 1U, base_v + 3U}) {
                foliage.indices.push_back(idx);
            }
        }
        const auto foliage_lod0 = foliage.indices;
        foliage.materials.push_back({.coverage = 1U});
        foliage.submeshes.push_back({.index_count = foliage.indices.size(), .material_index = 0U});
        nane::prepare_model_lods(foliage);
        const auto &cards = foliage.submeshes.front();
        expect(std::equal(foliage_lod0.begin(), foliage_lod0.end(), foliage.indices.begin()),
               "foliage LOD0 preserves disconnected alpha-masked cards bit-exact");
        expect(cards.lod_count[0] >= cards.lod_count[1] && cards.lod_count[1] >= cards.lod_count[2] &&
                   cards.lod_count[2] >= cards.lod_count[3] && cards.lod_count[3] > 0U,
               "all foliage LOD ranges stay valid even at the minimum card topology");
        for (unsigned level = 1; level < nane::model_lod_count; ++level) {
            std::array<bool,64> surviving{};
            for (unsigned i = 0; i < cards.lod_count[level]; ++i)
                surviving[foliage.indices[cards.lod_first[level]+i]/4] = true;
            expect(std::ranges::all_of(surviving, [](bool present) { return present; }),
                   "foliage LOD never removes disconnected leaf islands");
            expect(std::isfinite(cards.lod_error[level]) && cards.lod_error[level] > cards.lod_error[level - 1],
                   "foliage geometric errors remain finite and strictly increasing");
        }
        expect(cards.lod_error[3] < 0.03F,
               "foliage silhouette error stays decoupled from UV-attribute simplification weights");

        nane::CookedModelAsset tall_tree;
        tall_tree.materials.push_back({.name = "Bark", .coverage = 0U});
        tall_tree.materials.push_back({.name = "Needles", .coverage = 1U});
        // Opaque cylindrical trunk with a 0..1 UV seam spanning 20 m height.
        constexpr unsigned rings = 10U;
        constexpr unsigned sectors = 12U;
        for (unsigned r = 0; r <= rings; ++r) {
            const float y = static_cast<float>(r) * 2.0F;
            const float radius = 0.35F * (1.0F - 0.6F * static_cast<float>(r) / static_cast<float>(rings));
            for (unsigned s = 0; s <= sectors; ++s) {
                const float u = static_cast<float>(s) / static_cast<float>(sectors);
                const float angle = u * 6.2831853F;
                nane::CookedModelVertex v{};
                v.position = {std::cos(angle) * radius, y, std::sin(angle) * radius};
                v.normal = {std::cos(angle), 0.0F, std::sin(angle)};
                v.texcoord = {u, y * 0.25F};
                tall_tree.vertices.push_back(v);
            }
        }
        for (unsigned r = 0; r < rings; ++r) {
            for (unsigned s = 0; s < sectors; ++s) {
                const auto i0 = r * (sectors + 1U) + s;
                const auto i1 = i0 + 1U;
                const auto i2 = i0 + (sectors + 1U);
                const auto i3 = i2 + 1U;
                for (const auto idx : {i0, i2, i1, i1, i2, i3}) {
                    tall_tree.indices.push_back(idx);
                }
            }
        }
        const auto trunk_index_count = tall_tree.indices.size();
        for (unsigned card = 0; card < 32U; ++card) {
            const float y = 6.0F + static_cast<float>(card) * 0.4F;
            const auto base_v = static_cast<std::uint32_t>(tall_tree.vertices.size());
            for (unsigned corner = 0; corner < 4U; ++corner) {
                const float u = static_cast<float>(corner & 1U);
                const float t = static_cast<float>((corner >> 1U) & 1U);
                nane::CookedModelVertex v{};
                v.position = {(u - 0.5F) * 2.4F, y + t * 0.8F, (t - 0.5F) * 2.4F};
                v.normal = {0.0F, 1.0F, 0.0F};
                v.texcoord = {u, t};
                tall_tree.vertices.push_back(v);
            }
            for (const auto idx : {base_v, base_v + 1U, base_v + 2U, base_v + 2U, base_v + 1U, base_v + 3U}) {
                tall_tree.indices.push_back(idx);
            }
        }
        tall_tree.submeshes.push_back({.first_index = 0U, .index_count = trunk_index_count, .material_index = 0U, .name = "Bark"});
        tall_tree.submeshes.push_back({.first_index = trunk_index_count, .index_count = tall_tree.indices.size() - trunk_index_count, .material_index = 1U, .name = "Needles"});
        auto authored_base = tall_tree;
        nane::prepare_model_lods(tall_tree);
        expect(tall_tree.submeshes[0].lod_error[3] < 0.30F &&
                   tall_tree.submeshes[1].lod_error[3] < 0.10F,
               "tall UV-seamed trunk and foliage cards keep bounded meter-scale LOD errors");

        // Authored LODs preserve independent per-submesh geometric errors when present.
        authored_base.lods = {{"lod1.naneasset.json", 0.02F}, {"lod2.naneasset.json", 0.05F}, {"lod3.naneasset.json", 0.09F}};
        std::vector<nane::CookedModelAsset> authored_levels(3, authored_base);
        for (std::size_t lvl = 0; lvl < 3U; ++lvl) {
            authored_levels[lvl].lods.clear();
            authored_levels[lvl].submeshes[0].authored_geometric_error = 0.04F * static_cast<float>(lvl + 1U);
            authored_levels[lvl].submeshes[1].authored_geometric_error = 0.015F * static_cast<float>(lvl + 1U);
        }
        nane::prepare_authored_model_lods(authored_base, authored_levels, 16ULL * 1024ULL * 1024ULL);
        expect(std::abs(authored_base.submeshes[0].lod_error[3] - 0.12F) < 1.0e-5F &&
                   std::abs(authored_base.submeshes[1].lod_error[3] - 0.045F) < 1.0e-5F,
               "authored LOD preparation preserves per-submesh geometric error");

        // Dense micro-card foliage crowns (>= 512 disconnected cards) decimate cleanly
        // across LOD1..LOD3 while keeping LOD0 bit-exact and staying within LOD0 AABB.
        nane::CookedModelAsset micro_crown;
        micro_crown.materials.push_back({.name = "PineNeedles", .coverage = 1U});
        for (unsigned card = 0U; card < 600U; ++card) {
            const float cx = static_cast<float>(card % 10U) * 0.8F - 3.6F;
            const float cy = 2.0F + static_cast<float>(card / 30U) * 0.9F;
            const float cz = static_cast<float>((card / 10U) % 3U) * 1.4F - 1.4F;
            const auto base_v = static_cast<std::uint32_t>(micro_crown.vertices.size());
            for (unsigned corner = 0U; corner < 4U; ++corner) {
                const float u = static_cast<float>(corner & 1U);
                const float t = static_cast<float>((corner >> 1U) & 1U);
                nane::CookedModelVertex v{};
                v.position = {cx + (u - 0.5F) * 0.3F, cy + (t - 0.5F) * 0.3F, cz};
                v.normal = {0.0F, 0.0F, 1.0F};
                v.texcoord = {u, t};
                micro_crown.vertices.push_back(v);
            }
            for (const auto idx :
                 {base_v, base_v + 1U, base_v + 2U, base_v + 2U, base_v + 1U, base_v + 3U}) {
                micro_crown.indices.push_back(idx);
            }
        }
        micro_crown.submeshes.push_back({
            .first_index = 0U,
            .index_count = micro_crown.indices.size(),
            .material_index = 0U,
            .name = "PineNeedles",
        });
        const auto micro_lod0_indices = micro_crown.indices;
        const auto micro_lod0_vertices = micro_crown.vertices;
        auto dense_crown = micro_crown;
        dense_crown.vegetation = true;
        dense_crown.materials[0].coverage |= 32768U << 16U;
        for (unsigned i = 0; i < dense_crown.vertices.size(); ++i) {
            auto& p = dense_crown.vertices[i].position;
            // Two leafy lobes with open sky in the middle.
            p[0] = p[0] * 0.35F + (p[0] < 0 ? -1.0F : 1.0F);
            p[1] = p[1] * 0.22F + ((i % 4) < 2 ? -0.20F : 0.20F);
            p[2] *= 0.2F;
        }
        {
            auto masked = dense_crown;
            nane::CookedTextureAsset opacity;
            opacity.width = opacity.height = 8; opacity.row_stride_bytes = 32;
            opacity.pixels.assign(8*8*4,255);
            for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 4; ++x)
                opacity.pixels[(8*y+x)*4+3] = 0;
            const auto original = masked.indices;
            const auto start = masked.vertices.size();
            const float error = nane::append_cluster_crown(masked,masked.materials[0],opacity,original,
                {-3.F,0.F,-.5F},{3.F,6.F,.5F},480,0);
            expect(error > 0 && masked.vertices.size() > start, "masked crown retains coverage clumps");
            for (std::size_t i = start; i+2 < masked.vertices.size(); i+=3) {
                const auto a = masked.vertices[i].texcoord, b = masked.vertices[i+1].texcoord, c = masked.vertices[i+2].texcoord;
                const float area = std::abs((b[0]-a[0])*(c[1]-a[1])-(c[0]-a[0])*(b[1]-a[1]));
                expect(area == 1.F,"each crown face retains a complete cutout chart including transparent texels");
            }
        }
        auto transparent_crown = dense_crown;
        transparent_crown.materials[0].factors.base_color.a = 0;
        {
            auto cluster_model = dense_crown;
            auto holes = transparent_crown;
            const auto full_tree = nane::prepare_cluster_lod(cluster_model).front();
            const auto empty_tree = nane::prepare_cluster_lod(holes).front();
            expect(full_tree.size() == empty_tree.size(), "CLOD opacity leaves the spatial partition intact");
            unsigned filled_nodes = 0;
            for (std::size_t i = 0; i < full_tree.size(); ++i) {
                const auto& node = full_tree[i];
                const auto added = node.index_count - empty_tree[i].index_count;
                if (node.leaves == 1) expect(!added, "Full-detail CLOD leaves keep their source triangles");
                if (added) ++filled_nodes;
                for (unsigned j = 0; j < added; j += 3) {
                    const auto first = node.first_index + j;
                    const auto side = [&](unsigned offset) {
                        return cluster_model.vertices[cluster_model.indices[first + offset]].position[0] < 0;
                    };
                    expect(side(0) == side(1) && side(0) == side(2), "Cluster crowns preserve the open gap between lobes");
                }
            }
            expect(filled_nodes > 0, "Only alpha-covered source foliage builds cluster crown interiors");
        }
        nane::prepare_model_lods(transparent_crown);
        nane::prepare_model_lods(dense_crown);
        const auto& dense = dense_crown.submeshes.front();
        expect(dense.lod_count.back() > transparent_crown.submeshes.front().lod_count.back(),
               "coarse foliage clumps require opaque source leaves");
        float previous_area = 0;
        for (unsigned level = 2; level < nane::model_lod_count; ++level) {
            float core_area = 0;
            for (unsigned i = 0; i < dense.lod_count[level]; i += 3) {
                const auto first = dense.lod_first[level] + i;
                const auto& a = dense_crown.vertices[dense_crown.indices[first]];
                const auto& b = dense_crown.vertices[dense_crown.indices[first+1]];
                const auto& c = dense_crown.vertices[dense_crown.indices[first+2]];
                if (a.texcoord != b.texcoord || a.texcoord != c.texcoord) continue;
                expect((a.position[0] < 0) == (b.position[0] < 0) &&
                       (a.position[0] < 0) == (c.position[0] < 0),
                       "coarse crown retains the gap between separate lobes");
                core_area += std::abs((b.position[0]-a.position[0])*(c.position[1]-a.position[1]) -
                                      (b.position[1]-a.position[1])*(c.position[0]-a.position[0]));
            }
            expect(core_area > previous_area && dense.lod_count[level] < dense.lod_count[level-1],
                   "projected leaf clumps grow as crown triangle count falls");
            previous_area = core_area;
        }
        std::array<float, 3U> crown_min{
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::max(),
        };
        std::array<float, 3U> crown_max{
            std::numeric_limits<float>::lowest(),
            std::numeric_limits<float>::lowest(),
            std::numeric_limits<float>::lowest(),
        };
        for (const auto& v : micro_lod0_vertices) {
            for (std::size_t axis = 0U; axis < 3U; ++axis) {
                crown_min[axis] = std::min(crown_min[axis], v.position[axis]);
                crown_max[axis] = std::max(crown_max[axis], v.position[axis]);
            }
        }
        nane::prepare_model_lods(micro_crown);
        const auto& crown_mesh = micro_crown.submeshes.front();
        expect(std::equal(
                   micro_lod0_indices.begin(), micro_lod0_indices.end(),
                   micro_crown.indices.begin()) &&
                   std::equal(
                       micro_lod0_vertices.begin(), micro_lod0_vertices.end(),
                       micro_crown.vertices.begin(),
                       [](const nane::CookedModelVertex& a, const nane::CookedModelVertex& b) {
                           return a.position == b.position && a.texcoord == b.texcoord;
                       }),
               "micro-card foliage LOD0 keeps original vertices and indices bit-exact");
        expect(crown_mesh.lod_count[0] > crown_mesh.lod_count[1] &&
                   crown_mesh.lod_count[1] > crown_mesh.lod_count[2] &&
                   crown_mesh.lod_count[2] > crown_mesh.lod_count[3] &&
                   crown_mesh.lod_count[3] > crown_mesh.lod_count[4] &&
                   crown_mesh.lod_count[4] > crown_mesh.lod_count[5] && crown_mesh.lod_count[5] > 0U &&
                   crown_mesh.lod_count[1] <= static_cast<std::uint32_t>(micro_lod0_indices.size() * 0.40) &&
                   crown_mesh.lod_count[2] <= static_cast<std::uint32_t>(micro_lod0_indices.size() * 0.16) &&
                   crown_mesh.lod_count[3] <= static_cast<std::uint32_t>(micro_lod0_indices.size() * 0.08),
               "micro-card foliage achieves progressive multi-level triangle reduction");
        expect(std::isfinite(crown_mesh.lod_error[3]) &&
                   crown_mesh.lod_error[1] > 0.0F &&
                   crown_mesh.lod_error[2] > crown_mesh.lod_error[1] &&
                   crown_mesh.lod_error[3] > crown_mesh.lod_error[2] &&
                   crown_mesh.lod_error[3] < 0.08F,
               "micro-card foliage LOD errors stay finite, increasing, and meter-bounded");
        for (const auto& v : micro_crown.vertices) {
            for (std::size_t axis = 0U; axis < 3U; ++axis) {
                expect(v.position[axis] >= crown_min[axis] - 1.0e-5F &&
                           v.position[axis] <= crown_max[axis] + 1.0e-5F,
                       "micro-card LOD scaling stays strictly inside LOD0 bounds");
            }
        }
    }
    {
        nane::CookedModelAsset tuft;
        tuft.materials.emplace_back().factors.subsurface_profile = nane::SubsurfaceProfile::foliage;
        for (unsigned blade = 0; blade < 32; ++blade) {
            const float x = static_cast<float>(blade) * 0.1F;
            const auto first = static_cast<std::uint32_t>(tuft.vertices.size());
            for (const auto [dx, y] : std::array<std::pair<float, float>, 5>{
                     {{-0.005F, 0}, {0.005F, 0}, {-0.003F, 0.15F}, {0.003F, 0.15F}, {0, 0.25F}}}) {
                tuft.vertices.push_back({.position = {x + dx, y, 0}});
            }
            for (const unsigned corner : {0, 1, 2, 1, 3, 2, 2, 3, 4})
                tuft.indices.push_back(first + corner);
        }
        tuft.submeshes.push_back({.index_count = tuft.indices.size()});
        nane::prepare_model_lods(tuft);
        const auto& part = tuft.submeshes.front();
        const auto area = [&](std::size_t level) {
            float sum = 0;
            for (unsigned i = 0; i < part.lod_count[level]; i += 3) {
                const auto first = part.lod_first[level] + i;
                const auto& a = tuft.vertices[tuft.indices[first]].position;
                const auto& b = tuft.vertices[tuft.indices[first + 1]].position;
                const auto& c = tuft.vertices[tuft.indices[first + 2]].position;
                sum += 0.5F * std::abs((b[0]-a[0])*(c[1]-a[1]) - (c[0]-a[0])*(b[1]-a[1]));
            }
            return sum;
        };
        const float base_area = area(0);
        for (std::size_t level = 1; level < nane::model_lod_count; ++level) {
            expect(part.lod_count[level] < part.lod_count[level - 1] &&
                   part.lod_count[level] % 9 == 0, "grass LOD retains complete three-triangle blades");
            expect(area(level) > 0.85F * base_area && area(level) < 1.01F * base_area,
                   "grass LOD preserves the projected area of the original tuft");
        }
    }
    {
        const auto root = std::filesystem::temp_directory_path() /
            ("nane-resident-texture-" + std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
        expect(std::filesystem::create_directory(root), "create owned resident-texture fixture");
        std::filesystem::create_directory(root / "materials");
        std::filesystem::create_directory(root / "textures");
        const auto write_text = [](const auto& path, const char* text) {
            std::ofstream stream(path, std::ios::binary);
            stream << text;
        };
        write_text(root / "triangle.naneasset.json", R"({"schema":"nane.asset","version":1,"kind":"model","name":"triangle","mesh":"triangle.nanemesh","geometry":{"vertex_count":3,"index_count":3,"index_type":"uint32","primitive":"triangles","vertex_stride":48},"materials":["materials/shared.nanematerial.json"],"submeshes":[{"name":"triangle","first_index":0,"index_count":3,"material_index":0,"material":"materials/shared.nanematerial.json"}]})");
        const auto write_material = [&](bool masked) {
            std::ofstream stream(root / "materials/shared.nanematerial.json");
            stream << R"({"schema":"nane.asset","version":1,"kind":"material","name":"shared","pbr":{"base_color":[1,1,1,1],"metallic":0,"roughness":0.7,"ambient_occlusion":1},"textures":{"base_color":"textures/shared.nanetexture.json"},"alpha_mode":")"
                   << (masked ? "mask" : "opaque") << R"("})";
        };
        write_material(false);
        write_text(root / "textures/shared.nanetexture.json", R"({"schema":"nane.asset","version":1,"kind":"texture","name":"shared","source":"textures/missing.png","usage":"base_color","color_space":"srgb"})");
        {
            std::ofstream stream(root / "triangle.nanemesh", std::ios::binary);
            stream.write("VCRMESH\0", 8);
            const auto u32 = [&](std::uint32_t value) { stream.write(reinterpret_cast<const char*>(&value),4); };
            const auto u64 = [&](std::uint64_t value) { stream.write(reinterpret_cast<const char*>(&value),8); };
            u32(1); u32(48); u64(3); u64(3); u32(1); u32(0);
            u64(0); u64(3); u32(0); u32(0);
            std::array<nane::CookedModelVertex,3> vertices{};
            vertices[0].position = {-1,0,0}; vertices[1].position = {1,0,0}; vertices[2].position = {0,1,0};
            for (auto& vertex : vertices) { vertex.normal = {0,0,1}; vertex.tangent = {1,0,0,1}; }
            stream.write(reinterpret_cast<const char*>(vertices.data()),sizeof(vertices));
            u32(0); u32(1); u32(2);
        }
        {
            nane::CookedModelAsset forest;
            forest.vegetation = true;
            forest.vertices.resize(225);
            for (unsigned i = 0; i < 225; ++i) forest.indices.push_back(i);
            auto& part = forest.submeshes.emplace_back();
            part.lod_count[0] = part.lod_count[1] = static_cast<unsigned>(forest.indices.size());
            const auto meshlets = nane::prepare_meshlets(forest, nane::MeshShaderMode::vegetation, 8192);
            bool matches = meshlets.submeshes.size() == 1 && !meshlets.words.empty();
            std::vector<unsigned> decoded;
            if (matches) {
                const auto ranges = meshlets.submeshes[0];
                matches = ranges[0].count > 1 && ranges[0].first_word == ranges[1].first_word &&
                          ranges[0].count == ranges[1].count && !ranges[2].count;
                for (unsigned m = 0; m < ranges[0].count; ++m) {
                    const auto* h = meshlets.words.data() + ranges[0].first_word + m * 8;
                    matches &= h[2] <= 64 && h[3] <= 96;
                    for (unsigned t = 0; t < h[3]; ++t) {
                        const auto tri = meshlets.words.at(h[1] + t);
                        for (unsigned j = 0; j < 3; ++j)
                            decoded.push_back(meshlets.words.at(h[0] + ((tri >> (8*j)) & 255U)));
                    }
                }
            }
            expect(matches && decoded == forest.indices, "meshlets preserve triangle order and reuse identical LOD ranges");
            expect(nane::prepare_meshlets(forest, nane::MeshShaderMode::terrain, 8192).words.empty() &&
                   nane::prepare_meshlets(forest, nane::MeshShaderMode::on, 32).words.empty(),
                   "unselected vegetation and over-budget meshlets fall back to indexed geometry");
        }
        const std::vector<std::string> resident{"textures/shared.nanetexture.json"};
        const auto first = nane::prepare_model_asset(root, "triangle.naneasset.json");
        expect(first.model && first.textures.size() == 1 && !first.textures[0].error.empty(),
               "nonresident texture still attempts decode and reports missing image");
        const auto reused = nane::prepare_model_asset(root, "triangle.naneasset.json", resident);
        expect(reused.model && reused.textures.empty(), "resident opaque texture is not decoded twice");
        write_material(true);
        const auto alpha = nane::prepare_model_asset(root, "triangle.naneasset.json", resident);
        expect(alpha.model && alpha.textures.empty(), "resident masked texture reuses uploaded coverage");
        write_material(false);
        nane::AssetPreparation resident_worker;
        resident_worker.start();
        auto owned_snapshot = resident;
        expect(resident_worker.request({{root, "triangle.naneasset.json"}}, owned_snapshot, false,
                                       nane::MeshShaderMode::off, {nane::ModelVertexFormat::packed}), "queue resident-texture snapshot");
        owned_snapshot.clear();
        std::vector<nane::PreparedModelUpload> result;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (result.empty() && std::chrono::steady_clock::now() < until) {
            result = resident_worker.poll();
            if (result.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        expect(result.size() == 1 && result.front().source.model && result.front().source.textures.empty(),
               "worker owns resident snapshot after caller clears it");
        if (result.size() == 1 && result.front().source.model) {
            const auto& upload = result.front();
            const auto& original = *upload.source.model;
            const auto& draws = upload.draws;
            bool matches = draws.packed.size() == original.vertices.size() && !draws.packed.empty();
            for (std::size_t i = 0; matches && i < draws.packed.size(); ++i) {
                const auto packed = nane::pack_model_vertex(original.vertices[i]);
                const auto& actual = draws.packed[i];
                matches = packed.position == actual.position && packed.texcoord == actual.texcoord &&
                          packed.tangent == actual.tangent && packed.normal == actual.normal;
            }
            expect(matches && resident_worker.high_water_bytes() >=
                   upload.source.upload_bytes + draws.storage_bytes() + sizeof(upload),
                   "queue owns and charges the exact packed vertex stream");
            const auto floats = nane::prepare_model_draw_data(upload.source, {nane::ModelVertexFormat::float32});
            expect(floats.packed.empty() && draws.sections.size() == 1 && floats.sections.size() == 1 &&
                   !draws.sections.front().closed_shadow_shell && draws.sections.front().geometry_bounds &&
                   draws.sections.front().uv_bounds == floats.sections.front().uv_bounds &&
                   floats.minimum == draws.minimum && floats.maximum == draws.maximum,
                   "float32 needs no duplicate vertex stream and retains the same open section");
        }
        resident_worker.stop();
        std::filesystem::remove_all(root);
    }
    nane::AssetPreparation worker;
    worker.start();
    constexpr unsigned jobs = 41;
    const auto missing = [](unsigned index) { return "missing-" + std::to_string(index) + ".naneasset.json"; };
    std::vector<nane::AssetPreparation::Source> paths;
    for (unsigned i = 0; i < jobs; ++i) paths.push_back({std::filesystem::current_path(),missing(i)});
    expect(worker.accepting() && worker.request(std::move(paths)), "queue a list of model preparations");
    unsigned completed = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    bool second = false;
    while (completed < jobs+1 && std::chrono::steady_clock::now() < deadline) {
        if (!second && worker.accepting()) {
            second = worker.request({{std::filesystem::current_path(),missing(jobs)}});
        }
        const auto results = worker.poll();
        for (const auto& result : results) {
            expect(!result.source.model && !result.source.error.empty() && result.source.path == missing(completed),
                   "successive request lists retain FIFO order, including failures");
            ++completed;
        }
        if (results.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    expect(second && completed == jobs+1 && worker.high_water_bytes() >= sizeof(nane::PreparedModel) &&
           worker.high_water_bytes() <= nane::maximum_prepared_asset_bytes, "bounded ready bytes");
    worker.stop();
    expect(!worker.accepting() && worker.poll().empty(), "no completed work after stop");
    worker.start();
    expect(worker.request({{std::filesystem::current_path(), "cancel.naneasset.json"}}), "restart worker");
    worker.stop();
    worker.stop();
    std::puts("Runtime history, conservative visibility and LOD tests passed.");
}
