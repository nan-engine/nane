#include "prepared_topology.hpp"
#include "model_lod.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace nane {
namespace {
using Word=std::uint32_t;
static_assert(std::endian::native==std::endian::little);
constexpr Word cluster_header=0x334c434eU,meshlet_header=0x324c4d4eU;
void check(bool valid) {
    if (!valid) throw std::runtime_error("Invalid prepared topology");
}
struct Encode {
    AssetBytes bytes;
    void word(Word value) {
        check(bytes.size()<=maximum_prepared_asset_bytes-4);
        auto n=bytes.size();
        bytes.resize(n+4);
        std::memcpy(bytes.data()+n,&value,4);
    }
    void count(std::size_t n) {
        check(n<=UINT32_MAX);
        word(static_cast<Word>(n));
    }
};
struct Decode {
    std::span<const std::uint8_t> bytes;
    Word word() {
        check(bytes.size()>=4);
        Word value{};
        std::memcpy(&value,bytes.data(),4);
        bytes=bytes.subspan(4);
        return value;
    }
    float number() {
        const float value=std::bit_cast<float>(word());
        check(std::isfinite(value));
        return value;
    }
    std::size_t count(std::size_t stride) {
        const auto size=word();
        check(size<=bytes.size()/stride);
        return size;
    }
};
AssetBytes find(const PreparedModel& entry,std::string_view suffix) {
    const auto mount=mounted_assets(entry.root);
    if (!mount) return {};
    const auto* item=mount->lookup(entry.path+std::string(suffix));
    return item ? mount->read_all(*item,maximum_prepared_asset_bytes) : AssetBytes{};
}
}
namespace {
constexpr Word index_lod_header = 0x31444c49U; // ILD1

bool primary_only(const CookedModelAsset& model) {
    if (!model.prebaked_lods || model.vertices.empty() || model.indices.empty() ||
        !model.lods.empty() || model.tressfx.present() || model.vegetation ||
        !model.occlusion_boxes.empty() || model.vertices.size() > UINT32_MAX ||
        model.indices.size() > UINT32_MAX || model.submeshes.size() >= UINT32_MAX) return false;
    for (const auto& part : model.submeshes) {
        if (part.lod_cull_error || part.index_count != part.lod_count[0] ||
            part.first_index != part.lod_first[0] || part.material_index >= model.materials.size()) return false;
        for (unsigned i = 1; i < model_lod_count; ++i)
            if (part.lod_count[i] || std::isfinite(part.lod_error[i])) return false;
    }
    return true;
}

bool ordinary_surface(const CookedModelMaterial& material) {
    return !(material.coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask)) &&
           !material.tessellation.enabled() && !material.morph.flags &&
           !material.grass_wind.enabled && material.factors.model != MaterialModel::gpu_grass &&
           material.factors.model != MaterialModel::strand_hair;
}

// A material edit or vertex reordering must not attach obsolete triangles.
// These are the decoded streams shared by Dev and Ship, independent of paths.
template<class T> std::uint64_t stream_id(const std::vector<T>& items) {
    const auto bytes = std::as_bytes(std::span{items});
    return bytes.empty() ? 0 : asset_hash({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
}
auto lod_sources(const CookedModelAsset& model) {
    std::vector<Word> parts;
    parts.reserve(model.submeshes.size() * 4);
    for (const auto& p : model.submeshes) {
        parts.push_back(p.lod_first[0]);
        parts.push_back(p.lod_count[0]);
        parts.push_back(p.material_index);
        parts.push_back(ordinary_surface(model.materials[p.material_index]));
    }
    return std::array{stream_id(model.vertices), stream_id(model.indices), stream_id(model.skin_vertices),
                      stream_id(parts)};
}
}

AssetBytes bake_index_lods(const CookedModelAsset& model, const std::filesystem::path& root,
                           const IndexLodPolicy& policy) {
    if (!primary_only(model)) return {};
    check(policy.min_reduction >= 0.F && policy.min_reduction < 1.F && policy.min_error[0] == 0.F);
    for (unsigned i = 1; i < model_lod_count; ++i)
        check(std::isfinite(policy.min_error[i]) && policy.min_error[i] >= policy.min_error[i - 1]);
    CookedModelAsset work = model;
    work.generate_lods = true;
    work.prebaked_lods = false;
    work.skinned_lods = model.is_skinned();
    prepare_model_lods(work, root, ModelLodUvPolicy::preserve_mapping);
    check(work.vertices.size() == model.vertices.size() && work.submeshes.size() == model.submeshes.size());
    Encode out;
    out.word(index_lod_header);
    for (auto id : lod_sources(model)) {
        out.word(static_cast<Word>(id));
        out.word(static_cast<Word>(id >> 32));
    }
    const auto header_size = out.bytes.size();
    const bool narrow = model.vertices.size() <= UINT16_MAX + 1U;
    for (std::size_t i = 0; i < work.submeshes.size(); ++i) {
        const auto& part = work.submeshes[i];
        if (!ordinary_surface(model.materials[part.material_index])) continue;
        auto previous = part.lod_count[0];
        for (unsigned level = 1; level < model_lod_count; ++level) {
            const auto count = part.lod_count[level];
            if (!count || count >= previous ||
                double(previous - count) < double(policy.min_reduction) * previous) continue;
            const auto error = std::max(part.lod_error[level], policy.min_error[level]);
            check(error > 0.F && std::isfinite(error));
            out.count(i);
            out.word(level);
            out.word(count);
            out.word(std::bit_cast<Word>(error));
            const auto ids = std::span{work.indices}.subspan(part.lod_first[level], count);
            if (narrow) {
                for (std::size_t j = 0; j < ids.size(); j += 2)
                    out.word(ids[j] | (j + 1 < ids.size() ? ids[j + 1] << 16U : 0U));
            } else {
                for (auto index : ids) out.word(index);
            }
            previous = count;
        }
    }
    if (out.bytes.size() == header_size) return {};
    return std::move(out.bytes);
}

bool apply_index_lods(CookedModelAsset& model, std::span<const std::uint8_t> data) {
    if (data.empty() || !primary_only(model)) return false;
    Decode in{data};
    check(in.word() == index_lod_header);
    for (auto id : lod_sources(model)) {
        const auto low = in.word();
        const auto high = in.word();
        if ((low | (std::uint64_t{high} << 32U)) != id) return false;
    }
    // Validate all runs before exposing any of them. A section may only
    // refer to vertices it already used at level zero, even on a shared mesh.
    struct Run { Word part, level, count; float error; };
    std::vector<Run> runs;
    std::vector<Word> indices;
    std::vector<Word> owner(model.vertices.size(), UINT32_MAX);
    const bool narrow = model.vertices.size() <= UINT16_MAX + 1U;
    const auto vertex_bytes = model.vertices.size() * sizeof(CookedModelVertex);
    if (vertex_bytes >= maximum_prepared_asset_bytes) return false;
    const auto capacity = (maximum_prepared_asset_bytes - vertex_bytes) / sizeof(Word);
    if (model.indices.size() > capacity) return false;
    while (!in.bytes.empty()) {
        const Run run{in.word(), in.word(), in.word(), in.number()};
        check(run.part < model.submeshes.size() && run.level && run.level < model_lod_count &&
              run.count && run.count % 3 == 0 && run.error > 0.F);
        const auto& source = model.submeshes[run.part];
        if (runs.empty() || runs.back().part != run.part) {
            check((runs.empty() || runs.back().part < run.part) && run.count < source.index_count &&
                  ordinary_surface(model.materials[source.material_index]));
            check(source.first_index <= model.indices.size() &&
                  source.index_count <= model.indices.size() - source.first_index);
            for (auto id : std::span{model.indices}.subspan(source.first_index, source.index_count)) {
                check(id < owner.size());
                owner[id] = run.part;
            }
        } else {
            check(runs.back().level < run.level && runs.back().count > run.count &&
                  runs.back().error <= run.error);
        }
        check(run.count <= capacity - model.indices.size() - indices.size() &&
              run.count <= in.bytes.size() / (narrow ? 2U : 4U));
        Word pair = 0;
        for (Word j = 0; j < run.count; ++j) {
            if (!narrow || !(j & 1U)) pair = in.word();
            const auto id = !narrow ? pair : (j & 1U) ? pair >> 16U : pair & 0xffffU;
            check(id < owner.size() && owner[id] == run.part);
            indices.push_back(id);
        }
        runs.push_back(run);
    }
    check(!runs.empty());
    auto cursor = static_cast<Word>(model.indices.size());
    model.indices.insert(model.indices.end(), indices.begin(), indices.end());
    for (const auto& run : runs) {
        auto& part = model.submeshes[run.part];
        part.lod_count[run.level] = run.count;
        part.lod_first[run.level] = cursor;
        part.lod_error[run.level] = run.error;
        cursor += run.count;
    }
    model.skinned_lods = model.is_skinned();
    return true;
}

bool load_index_lods(const PreparedModel& entry, CookedModelAsset& model) {
    if (!primary_only(model)) return false;
    const auto mount = mounted_assets(entry.root);
    if (!mount) return false;
    const auto* item = mount->lookup(entry.path + std::string(index_lod_suffix));
    if (!item) return false;
    check(item->kind == "lod_indices");
    return apply_index_lods(model, mount->read_all(*item, maximum_prepared_asset_bytes));
}

namespace {
// A separately published LOD ladder can append more indices. Bind the tree
// to the original vertices and the actual LOD0 of each material, not that tail.
auto cluster_sources(const CookedModelAsset& model) {
    std::vector<Word> parts{static_cast<Word>(model.vegetation)};
    for (const auto& part : model.submeshes) {
        check(part.material_index < model.materials.size() && part.first_index <= model.indices.size() &&
              part.index_count <= model.indices.size() - part.first_index && part.index_count <= UINT32_MAX);
        const auto& m = model.materials[part.material_index];
        const auto bytes = std::as_bytes(std::span{model.indices}.subspan(part.first_index, part.index_count));
        const auto id = asset_hash({reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()});
        parts.insert(parts.end(), {part.material_index, static_cast<Word>(part.index_count),
            static_cast<Word>(id), static_cast<Word>(id >> 32), static_cast<Word>(cluster_lod_surface(m)),
            m.coverage & (material_coverage_alpha_mask_bit | material_landscape_detail_bit),
            std::bit_cast<Word>(m.grass_wind.enabled ? m.grass_wind.bend : 0.F)});
    }
    return std::array{stream_id(model.vertices), stream_id(parts)};
}

} // namespace

// The shader reserves one command per leaf. A proxy and its descendants
// must never both be selected, including for off-axis projections.
void validate_cluster_tree(std::span<const ClusterLodNode> tree, const CookedModelSubmesh& part,
                           std::size_t index_count) {
    check(!tree.empty() && tree[0].end == tree.size() && tree[0].leaves > 1);
    const auto encloses = [](const ClusterLodNode& parent, const ClusterLodNode& child) {
        for (int k = 0; k < 3; ++k) {
            const double center = parent.center_error[k], radius = parent.extent[k];
            const double slack = 8. * std::numeric_limits<float>::epsilon() * (1. + std::abs(center) + radius);
            if (std::abs(center - child.center_error[k]) + child.extent[k] > radius + slack) return false;
        }
        return true;
    };
    std::size_t covered = 0, first_leaf = 0;
    for (std::size_t i = 0; i < tree.size(); ++i) {
        const auto& n = tree[i];
        for (int k = 0; k < 4; ++k)
            check(std::isfinite(n.center_error[k]) && std::isfinite(n.extent[k]));
        check(n.end > i && n.end <= tree.size() && n.center_error.w >= 0.F &&
              n.extent.x >= 0.F && n.extent.y >= 0.F && n.extent.z >= 0.F);
        check(n.first_index % 3 == 0 && n.index_count % 3 == 0 && n.first_index <= index_count &&
              n.index_count <= index_count - n.first_index);
        if (n.leaves == 1) {
            if (!covered) first_leaf = n.first_index;
            check(n.end == i + 1 && n.index_count && n.center_error.w == 0.F &&
                  n.first_index == first_leaf + covered);
            covered += n.index_count;
        } else {
            check(n.leaves > 1 && n.leaves <= tree.size() && i + 1 < n.end);
            const auto& left = tree[i + 1];
            check(left.end > i + 1 && left.end < n.end);
            const auto& right = tree[left.end];
            check(right.end == n.end && std::uint64_t(left.leaves) + right.leaves == n.leaves &&
                  n.center_error.w >= left.center_error.w && n.center_error.w >= right.center_error.w &&
                  encloses(n, left) && encloses(n, right));
        }
    }
    check(covered == part.index_count);
}

AssetBytes bake_cluster_lods(const CookedModelAsset& source, const std::filesystem::path& root,
                             ClusterLodBuild policy) {
    if (source.is_skinned() || source.tressfx.present()) return {};
    auto model = source;
    const auto forest = prepare_cluster_lod(model, root, policy);
    if (forest.empty()) return {};
    Encode out;
    out.word(cluster_header);
    for (auto id : cluster_sources(source)) {
        out.word(static_cast<Word>(id));
        out.word(static_cast<Word>(id >> 32));
    }
    // Only generated foliage crowns can add vertices.
    out.count(model.vertices.size() - source.vertices.size());
    for (auto& v : std::span{model.vertices}.subspan(source.vertices.size()))
        for (auto word : std::bit_cast<std::array<Word, sizeof(v) / sizeof(Word)>>(v)) out.word(word);
    out.count(model.indices.size() - source.indices.size());
    for (auto index : std::span{model.indices}.subspan(source.indices.size())) out.word(index);
    out.count(forest.size());
    for (const auto& tree : forest) {
        out.count(tree.size());
        for (const auto& node : tree) {
            for (int i = 0; i < 4; ++i) out.word(std::bit_cast<Word>(node.center_error[i]));
            for (int i = 0; i < 4; ++i) out.word(std::bit_cast<Word>(node.extent[i]));
            out.count(node.index_count ? node.first_index - source.indices.size() : 0);
            out.word(node.index_count);
            out.word(node.end);
            out.word(node.leaves);
        }
    }
    return std::move(out.bytes);
}

bool apply_cluster_lods(CookedModelAsset& model, ClusterLodForest& forest,
                        std::span<const std::uint8_t> data) {
    if (data.empty() || model.is_skinned() || model.tressfx.present() || !forest.empty()) return false;
    Decode in{data};
    if (in.word() != cluster_header) return false;
    for (auto id : cluster_sources(model)) {
        const auto low = in.word();
        const auto high = in.word();
        if ((low | (std::uint64_t{high} << 32U)) != id) return false;
    }
    const auto extra = in.count(sizeof(CookedModelVertex));
    constexpr auto capacity = maximum_prepared_asset_bytes - 512U;
    if (model.vertices.size() + extra > capacity / sizeof(CookedModelVertex)) return false;
    const auto vertex_count = model.vertices.size() + extra;
    std::vector<CookedModelVertex> vertices(extra);
    for (auto& v : vertices) {
        std::array<float, sizeof(v) / sizeof(float)> values{};
        for (auto& value : values) value = in.number();
        v = std::bit_cast<CookedModelVertex>(values);
    }
    const auto added = in.count(sizeof(Word));
    check(added && added % 3 == 0);
    if (model.indices.size() + added > (capacity - vertex_count * sizeof(CookedModelVertex)) / sizeof(Word))
        return false;
    std::vector<Word> indices(added);
    for (auto& index : indices) {
        index = in.word();
        check(index < vertex_count);
    }
    check(in.word() == model.submeshes.size());
    ClusterLodForest decoded(model.submeshes.size());
    bool any = false;
    for (std::size_t i = 0; i < decoded.size(); ++i) {
        auto& tree = decoded[i];
        tree.resize(in.count(sizeof(ClusterLodNode)));
        if (tree.empty()) continue;
        const auto& part = model.submeshes[i];
        check(cluster_lod_surface(model.materials[part.material_index]));
        for (auto& node : tree) {
            for (int k = 0; k < 4; ++k) node.center_error[k] = in.number();
            for (int k = 0; k < 4; ++k) node.extent[k] = in.number();
            const auto start = in.word();
            node.index_count = in.word();
            node.end = in.word();
            node.leaves = in.word();
            check(start % 3 == 0 && start <= added && node.index_count <= added - start && node.index_count % 3 == 0);
            node.first_index = static_cast<Word>(model.indices.size() + start);
        }
        validate_cluster_tree(tree, part, model.indices.size() + added);
        any = true;
    }
    check(any && in.bytes.empty());
    model.vertices.reserve(vertex_count);
    model.indices.reserve(model.indices.size() + added);
    model.vertices.insert(model.vertices.end(), vertices.begin(), vertices.end());
    model.indices.insert(model.indices.end(), indices.begin(), indices.end());
    forest = std::move(decoded);
    return true;
}

bool load_cluster_topology(PreparedModel& entry, CookedModelAsset& model) {
    const auto mount = mounted_assets(entry.root);
    if (!mount) return false;
    const auto* item = mount->lookup(entry.path + std::string(cluster_lod_suffix));
    if (!item) return false;
    check(item->kind == "clusters");
    return apply_cluster_lods(model, entry.clusters, mount->read_all(*item, maximum_prepared_asset_bytes));
}

AssetBytes bake_topology(CookedModelAsset& model,const std::filesystem::path& root,bool clusters,
                         MeshShaderMode mode, ClusterLodBuild policy) {
    if (model.is_skinned()) return {};
    if (clusters) return bake_cluster_lods(model, root, policy);
    Encode out;
    if (mode!=MeshShaderMode::off) {
        if (!model.impostors.empty() || model.spherical_impostor) return {};
        auto meshlets=prepare_meshlets(model,mode,maximum_prepared_asset_bytes);
        out.word(meshlet_header);
        out.word(static_cast<Word>(mode));
        out.word(meshlets.terrain?1:0);
        out.count(meshlets.words.size());
        for (auto word:meshlets.words) out.word(word);
        out.count(meshlets.submeshes.size());
        for (const auto& part:meshlets.submeshes) for (auto range:part) {
            out.word(range.first_word);out.word(range.count);
        }
    }
    return std::move(out.bytes);
}
bool load_meshlet_topology(PreparedModel& entry,const CookedModelAsset& model,MeshShaderMode mode) {
    const auto bytes=find(entry,".nanemeshlets");
    if (bytes.empty()) return false;
    Decode in{bytes};
    check(in.word()==meshlet_header);
    if (in.word()!=static_cast<Word>(mode)) return false;
    PreparedMeshlets output;
    output.terrain=in.word()!=0;
    const auto count=in.count(4);
    if (count>(maximum_prepared_asset_bytes-entry.upload_bytes-256U)/4) return true;
    auto& words=output.words;
    words.resize(count);
    for (auto& word:words) word=in.word();
    const auto parts=in.count(model_lod_count*8);
    check(parts==model.submeshes.size() || (!parts && !count));
    output.submeshes.resize(parts);
    for (auto& part:output.submeshes) for (auto& range:part) {
        range.first_word=in.word();range.count=in.word();
        check(range.first_word<=count && range.count<=(count-range.first_word)/8);
        for (std::size_t i=0;i<range.count;++i) {
            const auto p=range.first_word+8*i;
            const auto v=words[p],t=words[p+1],vc=words[p+2],tc=words[p+3];
            check(v && v<=count && vc<=64 && vc<=count-v && t<=count && tc<=96 && tc<=count-t);
            for (Word k=0;k<vc;++k) check(words[std::size_t{v}+k]<model.vertices.size());
            for (Word k=0;k<tc;++k) for (unsigned shift:{0U,8U,16U}) check(((words[std::size_t{t}+k]>>shift)&255U)<vc);
            for (unsigned k=4;k<8;++k) check(std::isfinite(std::bit_cast<float>(words[p+k])));
        }
    }
    check(in.bytes.empty());
    entry.meshlets=std::move(output);
    return true;
}
}
