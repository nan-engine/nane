#include "prepared_topology.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace nane {
namespace {
using Word=std::uint32_t;
static_assert(std::endian::native==std::endian::little);
constexpr Word cluster_header=0x324c434eU,meshlet_header=0x324c4d4eU;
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
std::string_view tuple(const CookedModelVertex& v) {
    return {reinterpret_cast<const char*>(&v),sizeof v};
}
AssetBytes find(const PreparedModel& entry,std::string_view suffix) {
    const auto mount=mounted_assets(entry.root);
    if (!mount) return {};
    const auto* item=mount->lookup(entry.path+std::string(suffix));
    return item ? mount->read_all(*item,maximum_prepared_asset_bytes) : AssetBytes{};
}
}
AssetBytes bake_topology(CookedModelAsset& model,const std::filesystem::path& root,bool clusters,MeshShaderMode mode) {
    if (model.is_skinned()) return {};
    Encode out;
    if (clusters) {
        if (std::ranges::any_of(model.materials,[](const auto& m){
                return m.tessellation.enabled() || m.factors.model==MaterialModel::gpu_grass ||
                       (m.coverage&material_coverage_transparent_mask)!=0;
            })) return {};
        // Preserve exact vertex tuples at seams. A remap is smaller than a
        // second vertex stream and leaves the indexed fallback byte-identical.
        const auto vertices=model.vertices;
        auto forest=prepare_cluster_lod(model,root);
        std::unordered_map<std::string_view,Word> remap;
        remap.reserve(vertices.size());
        for (Word i=0;i<vertices.size();++i) remap.try_emplace(tuple(vertices[i]),i);
        out.word(cluster_header);
        out.count(model.vertices.size());
        for (const auto& v:model.vertices) out.word(remap.at(tuple(v)));
        out.count(model.indices.size());
        for (auto index:model.indices) out.word(index);
        out.count(forest.size());
        for (const auto& tree:forest) {
            out.count(tree.size());
            for (const auto& node:tree) {
                for (int i=0;i<4;++i) out.word(std::bit_cast<Word>(node.center_error[i]));
                for (int i=0;i<4;++i) out.word(std::bit_cast<Word>(node.extent[i]));
                out.word(node.first_index);out.word(node.index_count);out.word(node.end);out.word(node.leaves);
            }
        }
    } else if (mode!=MeshShaderMode::off) {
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
bool load_cluster_topology(PreparedModel& entry,CookedModelAsset& model) {
    const auto bytes=find(entry,".nanecluster");
    if (bytes.empty()) return false;
    Decode in{bytes};
    check(in.word()==cluster_header);
    const auto count=in.count(4);
    check(count && count<=model.vertices.size());
    std::vector<CookedModelVertex> vertices;
    vertices.reserve(count);
    for (std::size_t i=0;i<count;++i) vertices.push_back(model.vertices.at(in.word()));
    const auto indices=in.count(4);
    check(indices && indices%3==0 && indices<=maximum_prepared_asset_bytes/4);
    model.indices.resize(indices);
    for (auto& index:model.indices) {
        index=in.word();
        check(index<count);
    }
    model.vertices=std::move(vertices);
    check(in.word()==model.submeshes.size());
    entry.clusters.resize(model.submeshes.size());
    std::size_t first=0;
    for (std::size_t i=0;i<model.submeshes.size();++i) {
        auto& part=model.submeshes[i];
        check(part.index_count<=indices-first);
        part.first_index=first;
        part.lod_first={static_cast<Word>(first)};
        part.lod_count={static_cast<Word>(part.index_count)};
        part.lod_error.fill(std::numeric_limits<float>::infinity());
        part.lod_error[0]=0;
        first+=part.index_count;
        auto& tree=entry.clusters[i];
        tree.resize(in.count(48));
        check(!tree.empty());
        for (std::size_t j=0;j<tree.size();++j) {
            auto& node=tree[j];
            for (int k=0;k<4;++k) node.center_error[k]=in.number();
            for (int k=0;k<4;++k) node.extent[k]=in.number();
            node.first_index=in.word();node.index_count=in.word();node.end=in.word();node.leaves=in.word();
            check(node.first_index<=indices && node.index_count<=indices-node.first_index && node.index_count%3==0);
            check(node.end>j && node.end<=tree.size() && node.leaves>0 && node.leaves<=tree.size());
        }
        check(tree.front().end==tree.size());
    }
    check(in.bytes.empty());
    return true;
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
            for (Word k=0;k<vc;++k) check(words[v+k]<model.vertices.size());
            for (Word k=0;k<tc;++k) for (unsigned shift:{0U,8U,16U}) check(((words[t+k]>>shift)&255U)<vc);
            for (unsigned k=4;k<8;++k) check(std::isfinite(std::bit_cast<float>(words[p+k])));
        }
    }
    check(in.bytes.empty());
    entry.meshlets=std::move(output);
    return true;
}
}
