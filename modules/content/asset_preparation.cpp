#include "asset_preparation.hpp"
#include "prepared_topology.hpp"
#include "asset_vfs.hpp"
#include "job_system.hpp"
#include "texture_compression.hpp"
#include "model_lod.hpp"
#include "gpu_grass.hpp"
#include <meshoptimizer.h>
#include <cstring>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <exception>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace nane {
namespace {
struct StringHash {
    using is_transparent = void;

    [[nodiscard]] std::size_t operator()(const std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
};

using TransparentStringSet =
    std::unordered_set<std::string, StringHash, std::equal_to<>>;
using TransparentStringIndexMap =
    std::unordered_map<std::string, std::size_t, StringHash, std::equal_to<>>;

[[nodiscard]] float srgb_to_linear_channel(const float c) noexcept {
    const float clamped = std::clamp(c, 0.0F, 1.0F);
    return clamped <= 0.04045F
        ? clamped / 12.92F
        : std::pow((clamped + 0.055F) / 1.055F, 2.4F);
}

[[nodiscard]] const std::array<float, 256>& srgb_to_linear_lut() noexcept {
    static const std::array<float, 256> lut = []() {
        std::array<float, 256> table{};
        for (std::size_t i = 0U; i < table.size(); ++i) {
            table[i] = srgb_to_linear_channel(static_cast<float>(i) / 255.0F);
        }
        return table;
    }();
    return lut;
}

void append_impostor_material(CookedModelAsset& model, const CookedModelSubmesh& part,
                              const SphericalImpostor& proxy, bool card) {
    CookedModelMaterial material{};
    material.name = part.name;
    material.base_color_texture = proxy.atlas;
    material.factors.base_color = glm::vec4(1);
    material.factors.roughness = 1.F;
    material.coverage = material_coverage_alpha_mask_bit | material_coverage_detail_aa_bit | (32768U << 16U);
    if (proxy.normal_depth && proxy.surface) {
        material.normal_texture = proxy.normal_depth;
        material.metallic_roughness_texture = proxy.surface;
        material.coverage |= material_impostor_lighting_bit | material_coverage_packed_ao_bit;
        material.factors.metallic = 1.F; // The surface atlas already contains final material factors.
        material.factors.model = MaterialModel::subsurface;
        material.factors.subsurface_profile = SubsurfaceProfile::foliage;
        material.factors.subsurface_strength = 1.F;
        const auto leaves = std::ranges::find_if(model.materials, [](const auto& source) {
            return source.factors.subsurface_profile == SubsurfaceProfile::foliage;
        });
        if (leaves != model.materials.end()) material.factors.ior = leaves->factors.ior;
    }
    if (card) material.coverage |= material_coverage_two_sided_bit;
    model.materials.push_back(std::move(material));
}

// Circumscribe the normalized source sphere. The atlas mask determines the visible silhouette.
void append_spherical_impostor(CookedModelAsset& model, ClusterLodForest& clusters) {
    const auto& proxy = *model.spherical_impostor;
    constexpr float phi = 1.618033989F;
    constexpr std::array<glm::vec3, spherical_impostor_vertex_count> points{{{-1,phi,0},{1,phi,0},{-1,-phi,0},{1,-phi,0},
        {0,-1,phi},{0,1,phi},{0,-1,-phi},{0,1,-phi},{phi,0,-1},{phi,0,1},{-phi,0,-1},{-phi,0,1}}};
    constexpr std::array<unsigned, 60> faces{0,11,5, 0,5,1, 0,1,7, 0,7,10, 0,10,11,
        1,5,9, 5,11,4, 11,10,2, 10,7,6, 7,1,8, 3,9,4, 3,4,2, 3,2,6, 3,6,8, 3,8,9,
        4,9,5, 2,4,11, 6,2,10, 8,6,7, 9,8,1};
    const auto first_vertex = static_cast<unsigned>(model.vertices.size());
    for (const auto point : points) {
        const auto unit = glm::normalize(point);
        const auto p = proxy.center + unit * 1.259F * proxy.radii;
        const auto n = glm::normalize(unit / proxy.radii);
        const auto t = glm::normalize(glm::cross(std::abs(n.y) < .9F ? glm::vec3(0,1,0) : glm::vec3(1,0,0), n));
        model.vertices.push_back({{p.x,p.y,p.z}, {n.x,n.y,n.z}, {}, {t.x,t.y,t.z,1}});
    }
    CookedModelSubmesh part{.first_index = model.indices.size(), .index_count = faces.size(),
        .material_index = static_cast<unsigned>(model.materials.size()), .name = "Spherical impostor"};
    part.lod_first[0] = static_cast<unsigned>(part.first_index);
    part.lod_count[0] = static_cast<unsigned>(part.index_count);
    part.lod_error.fill(std::numeric_limits<float>::infinity());
    part.lod_error[0] = 0.F;
    for (auto index : faces) model.indices.push_back(first_vertex + index);
    append_impostor_material(model,part,proxy,false);
    if (!clusters.empty()) clusters.emplace_back();
    model.submeshes.push_back(std::move(part));
}

void append_card(CookedModelAsset& model, ClusterLodForest& clusters, const ImpostorCard& card) {
    CookedModelSubmesh part{.first_index = model.indices.size(),
        .material_index = static_cast<unsigned>(model.materials.size()), .name = "Octahedral impostor"};
    // One-hot barycentrics in the unused position slot permit true triangle wireframe
    // without optional non-solid fill. UV is the vertex position in the rotating plane.
    const auto end = static_cast<unsigned>(card.points.size());
    const auto step = card.geometry == ImpostorGeometry::horizontal_strips ? 4U : end;
    for (unsigned first = 0; first<end; first+=step)
        for (unsigned i=first+1; i+1<first+step; ++i) {
            const std::array triangle{first,i+1,i};
            for (unsigned j=0; j<3; ++j) {
                const auto uv = card.points[triangle[j]];
                CookedModelVertex v{{}, {0,0,1}, {uv.x,uv.y}, {1,0,0,1}};
                v.position[j] = 1.F;
                model.indices.push_back(static_cast<unsigned>(model.vertices.size()));
                model.vertices.push_back(v);
            }
        }
    part.index_count = model.indices.size()-part.first_index;
    part.lod_first[0] = static_cast<unsigned>(part.first_index);
    part.lod_count[0] = static_cast<unsigned>(part.index_count);
    part.lod_error.fill(std::numeric_limits<float>::infinity());
    part.lod_error[0] = 0.F;
    append_impostor_material(model,part,{card.atlas,card.center,card.radii,card.normal_depth,card.surface},true);
    if (!clusters.empty()) clusters.emplace_back();
    model.submeshes.push_back(std::move(part));
}

// Derive the draw stream before sizing either the background upload or the
// synchronous staging batch. Animation and facial detail share this buffer.
// The validated model contract bounds every product below.
void prepare_fiber_indices(PreparedModel& out, const CookedModelAsset& model) {
    const auto& fx=model.tressfx;
    if (!fx.fibers && fx.attached.empty()) return;
    std::size_t count=fx.fibers?std::size_t(fx.guides)*6U*(fx.particles-1U):0U;
    for (const auto& binding : fx.bindings)
        for (const auto& band : binding.bands)
            if (band.rows) count+=std::size_t{band.strips()}*6U*(band.rows-1U);
    for (const auto& g : fx.attached) count+=std::size_t{g.guides}*6U*(g.particles-1U);
    std::vector<std::uint32_t> fiber_indices;
    fiber_indices.reserve(count);
    const auto strips=[&](std::uint32_t base,std::uint32_t guides,std::uint32_t knots,std::uint32_t group) {
        for (std::uint32_t guide=0;guide<guides;++guide) {
            const auto start = base + guide*2U*knots*group;
            for (std::uint32_t j=1;j<knots;++j) {
                const auto i = start+2U*(j-1U);
                fiber_indices.insert(fiber_indices.end(),{i,i+1,i+2,i+2,i+1,i+3});
            }
        }
    };
    if (fx.fibers) strips(fx.first_vertex,fx.guides,fx.particles,1U+fx.followers);
    for (const auto& binding : fx.bindings) {
        for (const auto& band : binding.bands) {
            for (std::uint32_t col=0;col<band.strips();++col) {
                auto a=binding.first_vertex+band.offset+2U*col;
                for (std::uint32_t row=1; row<band.rows; ++row) {
                    const auto b=a+band.stride;
                    fiber_indices.insert(fiber_indices.end(),{a,a+1,b,b,a+1,b+1});
                    a=b;
                }
            }
        }
    }
    for (const auto& g:fx.attached) strips(g.first_vertex,g.guides,g.particles,1U);
    assert(!fiber_indices.empty() && fiber_indices.size()==count);
    // Reuse a contiguous LOD0 run without uploading a second copy.
    const auto& part=model.submeshes.at(fx.guide_submesh);
    const auto indices=std::span(model.indices).subspan(part.first_index,part.index_count);
    const auto at=std::ranges::find(indices,fiber_indices.front());
    const auto offset=static_cast<std::size_t>(at-indices.begin());
    if (count<=indices.size()-offset && part.first_index+offset<=UINT32_MAX-count &&
        std::equal(fiber_indices.begin(),fiber_indices.end(),at))
        out.fiber_first_index=static_cast<std::uint32_t>(part.first_index+offset);
    else out.fiber_indices=std::move(fiber_indices);
}

[[nodiscard]] bool prepare_model_geometry(PreparedModel &result, CookedModelAsset &out_model, bool clustered,unsigned requested_lod) {
    CookedModelLoadOptions options;
    options.maximum_mesh_file_bytes = maximum_prepared_asset_bytes;
    auto loaded = requested_lod
        ? load_startup_geometry(result.root,result.path,options,result.morphs,result.entry_lod,requested_lod)
        : load_model_with_morphs(result.root, result.path, options, result.morphs);
    if (!loaded) {
        result.error = loaded.error().message;
        return false;
    }
    auto model = std::move(loaded).value();
    if (!model.prebaked_lods) {
        if (model.lods.empty()) {
            prepare_model_lods(model, result.root);
        } else {
            std::vector<CookedModelAsset> levels(model.lods.size());
            std::size_t geometry_bytes = model.vertices.size() * sizeof(CookedModelVertex) +
                                         model.indices.size() * sizeof(std::uint32_t);
            constexpr auto geometry_budget = maximum_prepared_asset_bytes - 512;
            for (std::size_t i = 0; i < levels.size(); ++i) {
                if (geometry_bytes > geometry_budget) {
                    result.error = "Authored LOD exceeds the 512 MiB upload budget";
                    return false;
                }
                const auto remaining = geometry_budget - geometry_bytes;
                auto lod_options = options;
                lod_options.maximum_mesh_file_bytes = remaining;
                lod_options.maximum_vertices = std::min<std::uint64_t>(
                    options.maximum_vertices, remaining / sizeof(CookedModelVertex));
                lod_options.maximum_indices = std::min<std::uint64_t>(
                    options.maximum_indices, remaining / sizeof(std::uint32_t));
                auto lod = load_cooked_model_asset(result.root, model.lods[i].model, lod_options);
                if (!lod) {
                    result.error = "Authored LOD: " + lod.error().message;
                    return false;
                }
                if (!lod->lods.empty()) {
                    result.error = "Authored LOD cannot reference further LODs";
                    return false;
                }
                geometry_bytes += lod->vertices.size() * sizeof(CookedModelVertex) +
                                  lod->indices.size() * sizeof(std::uint32_t);
                levels[i] = std::move(lod).value();
            }
            prepare_authored_model_lods(model, levels, geometry_budget, result.root);
        }
        if (result.morphs.empty()) optimize_model_geometry(model);
    } else if (!result.entry_lod && result.morphs.empty()) {
        result.index_lods = load_index_lods(result, model);
    }
    // The normal ladder owns streaming, impostors and shadows. A mounted
    // prepared model opts individual sections into the camera cut at cook time.
    if (clustered && !result.entry_lod && result.morphs.empty() && !model.is_skinned() && !model.tressfx.present()) {
        if (model.prebaked_lods && mounted_assets(result.root))
            static_cast<void>(load_cluster_topology(result, model));
        else
            result.clusters = prepare_cluster_lod(model, result.root);
    }
    if (model.is_skinned()) model.impostors.clear();
    for (const auto& card : model.impostors) append_card(model,result.clusters,card);
    if (model.spherical_impostor && !model.is_skinned()) append_spherical_impostor(model, result.clusters);
    else model.spherical_impostor.reset();
    // Rewrite only internal render requests. Asset IDs and user-facing references remain separate.
    if (const auto mount=mounted_assets(result.root)) {
        for (auto& material:model.materials) {
            for (auto& slot:{&material.base_color_texture,&material.normal_texture,&material.metallic_roughness_texture,
                            &material.emissive_texture,&material.displacement_texture,&material.landscape_detail_texture}) {
                if (!*slot) continue;
                const auto* metadata=mount->lookup(content_name(**slot));
                if (!metadata || metadata->kind!="meta" || metadata->dependencies.size()!=2) continue;
                const auto& alias=metadata->dependencies[1];
                const auto* other=mount->lookup(alias);
                if (!other || other->first_mip!=metadata->first_mip || other->dependencies.empty() || !alias.ends_with(".nanetexture.json")) continue;
                const auto* a=mount->lookup(metadata->dependencies.front());
                const auto* b=mount->lookup(other->dependencies.front());
                if (!a || !b || a->kind!="texture" || b->kind!="texture" || a->size!=b->size ||
                    !std::ranges::equal(a->blocks,b->blocks,{},&AssetBlock::trace_index,&AssetBlock::trace_index)) continue;
                *slot=std::filesystem::path(std::u8string(alias.begin(),alias.end()));
            }
        }
    }
    for (const auto &submesh : model.submeshes) {
        if (submesh.material_index < model.materials.size() &&
            model.materials[submesh.material_index].factors.model == MaterialModel::gpu_grass &&
            !validate_gpu_grass_submesh(model.vertices, model.indices, submesh, result.error)) {
            return false;
        }
    }
    constexpr std::size_t max_bytes = maximum_prepared_asset_bytes;
    if (model.vertices.size() > max_bytes / sizeof(CookedModelVertex)) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    std::size_t upload_bytes = model.vertices.size() * sizeof(CookedModelVertex);
    if (model.indices.size() > (max_bytes - upload_bytes) / sizeof(std::uint32_t)) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    upload_bytes += model.indices.size() * sizeof(std::uint32_t);
    if (model.skin_vertices.size() > (max_bytes - upload_bytes) / sizeof(CookedSkinVertex)) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    upload_bytes += model.skin_vertices.size() * sizeof(CookedSkinVertex);
    if (result.morphs.size() > max_bytes - upload_bytes) {
        result.error = "Morph data exceeds the prepared model upload budget";
        return false;
    }
    upload_bytes += result.morphs.size();
    if (model.tressfx.contact_bytes()>max_bytes-upload_bytes) {
        result.error = "Hair colliders exceed the prepared model upload budget";
        return false;
    }
    upload_bytes+=model.tressfx.contact_bytes();
    prepare_fiber_indices(result,model);
    if (result.fiber_indices.size() > (max_bytes - upload_bytes) / sizeof(std::uint32_t)) {
        result.error = "Hair indices exceed the prepared model upload budget";
        return false;
    }
    upload_bytes += result.fiber_indices.size()*sizeof(std::uint32_t);
    const std::size_t overhead = (model.skin_vertices.empty() ? 0ULL : 256ULL) +
                                 (result.fiber_indices.empty() ? 0ULL : 256ULL) + 512ULL;
    if (overhead > max_bytes - upload_bytes) {
        result.error = "Prepared mesh exceeds the 512 MiB upload budget";
        return false;
    }
    result.upload_bytes = upload_bytes + overhead;
    out_model = std::move(model);
    return true;
}

void prepare_optional_meshlets(PreparedModel& entry, const CookedModelAsset& model, MeshShaderMode mode) {
    // Keep the ordinary geometry and textures resident first. An optional topology cache
    // must not consume the space needed to stage an existing material.
    if (mode == MeshShaderMode::off || entry.upload_bytes >= maximum_prepared_asset_bytes - 256U) return;
    // A separately cooked meshlet cache describes the original ranges.
    if (entry.index_lods || !load_meshlet_topology(entry,model,mode))
        entry.meshlets = prepare_meshlets(model, mode, maximum_prepared_asset_bytes - entry.upload_bytes - 256U);
    if (!entry.meshlets.words.empty())
        entry.upload_bytes += entry.meshlets.words.size() * sizeof(std::uint32_t) + 256U;
}

[[nodiscard]] glm::vec3 compute_texture_average_linear(const CookedTextureAsset &texture) noexcept {
    if (texture.average_linear.has_value()) {
        const auto &avg = *texture.average_linear;
        return glm::vec3(avg[0], avg[1], avg[2]);
    }
    if (texture.pixel_format == CookedTexturePixelFormat::rgba8_unorm) {
        const auto &pixels = texture.pixels;
        if (pixels.size() >= 4U) {
            glm::vec3 sum(0.0F);
            const auto &lut = srgb_to_linear_lut();
            const bool is_srgb = texture.color_space == CookedTextureColorSpace::srgb;
            const auto count = std::min<std::size_t>(1024U, pixels.size() / 4U);
            for (std::size_t sample = 0U; sample < count; ++sample) {
                const auto offset = (sample * (pixels.size() / 4U) / count) * 4U;
                for (unsigned c = 0U; c < 3U; ++c) {
                    const std::uint8_t byte_val = pixels[offset + c];
                    sum[static_cast<int>(c)] += is_srgb
                        ? lut[byte_val]
                        : static_cast<float>(byte_val) / 255.0F;
                }
            }
            return sum / static_cast<float>(count);
        }
    }
    return glm::vec3(1.0F);
}

template <typename Fn>
void for_each_material_texture_request(const CookedModelMaterial &material, Fn &&fn) {
    const bool is_alpha_masked =
        (material.coverage & material_coverage_alpha_mask_bit) != 0U;
    const bool is_alpha_transparent =
        (material.coverage & material_coverage_transparent_mask) != 0U;
    const std::uint32_t packed_cutoff = material.coverage >> 16U;
    const float alpha_cutoff = is_alpha_masked
        ? ((packed_cutoff > 0U)
               ? (static_cast<float>(packed_cutoff) / 65535.0F)
               : 0.5F)
        : 0.0F;
    fn(material.base_color_texture,
       is_alpha_masked || is_alpha_transparent,
       alpha_cutoff);
    fn(material.normal_texture, false, 0.0F);
    fn(material.metallic_roughness_texture, false, 0.0F);
    fn(material.displacement_texture, false, 0.0F);
    fn(material.emissive_texture, false, 0.0F);
    fn(material.landscape_detail_texture, false, 0.0F);
}

} // namespace

void build_texture_mip_chain(
    const CookedTextureAsset &base,
    const float alpha_cutoff,
    PreparedTexture &entry,
    std::size_t &in_out_upload_bytes) {
    if (base.width <= 1U && base.height <= 1U) {
        return;
    }
    if (base.pixel_format != CookedTexturePixelFormat::rgba8_unorm || base.width == 0U || base.height == 0U ||
        base.width > std::numeric_limits<std::size_t>::max() / 4U / base.height) {
        return;
    }
    const std::size_t mip0_texels =
        static_cast<std::size_t>(base.width) * static_cast<std::size_t>(base.height);
    const std::size_t mip0_bytes = mip0_texels * 4U;
    if (mip0_texels == 0U ||
        base.pixels.size() != mip0_bytes ||
        (base.row_stride_bytes != 0U && base.row_stride_bytes != static_cast<std::size_t>(base.width) * 4U)) {
        return;
    }

    // Fast path: leave fully opaque textures (alpha == 255 everywhere) untouched
    // so GPU blit generation handles them without extra CPU work or staging.
    bool has_non_opaque_alpha = false;
    for (std::size_t i = 0U; i < mip0_texels; ++i) {
        if (base.pixels[i * 4U + 3U] < 255U) {
            has_non_opaque_alpha = true;
            break;
        }
    }
    if (!has_non_opaque_alpha) {
        return;
    }

    std::uint32_t mip_levels = 1U;
    for (std::uint32_t extent = std::max(base.width, base.height); extent > 1U; extent >>= 1U) {
        ++mip_levels;
    }
    if (mip_levels < 2U) {
        return;
    }

    std::size_t total_bytes = 0U;
    std::uint32_t lw = base.width;
    std::uint32_t lh = base.height;
    for (std::uint32_t lvl = 0U; lvl < mip_levels; ++lvl) {
        if (lw > (maximum_prepared_asset_bytes - total_bytes) / 4U / lh) {
            return;
        }
        const std::size_t level_bytes =
            static_cast<std::size_t>(lw) * static_cast<std::size_t>(lh) * 4U;
        total_bytes += level_bytes;
        lw = std::max(1U, lw >> 1U);
        lh = std::max(1U, lh >> 1U);
    }
    if (total_bytes < mip0_bytes) {
        return;
    }

    const std::size_t previous_extra_bytes =
        entry.mip_chain_rgba.size() > mip0_bytes
            ? (entry.mip_chain_rgba.size() - mip0_bytes)
            : 0U;
    const std::size_t extra_bytes = total_bytes - mip0_bytes;
    if (extra_bytes > previous_extra_bytes) {
        const std::size_t delta = extra_bytes - previous_extra_bytes;
        if (in_out_upload_bytes > maximum_prepared_asset_bytes ||
            delta > maximum_prepared_asset_bytes - in_out_upload_bytes) {
            return;
        }
        in_out_upload_bytes += delta;
    } else {
        in_out_upload_bytes -= std::min(in_out_upload_bytes, previous_extra_bytes - extra_bytes);
    }

    entry.mip_chain_rgba.resize(total_bytes);
    entry.mip_byte_offsets.clear();
    entry.mip_byte_offsets.reserve(mip_levels);
    entry.mip_byte_offsets.push_back(0U);
    std::copy(base.pixels.begin(), base.pixels.end(), entry.mip_chain_rgba.begin());

    std::size_t offset = mip0_bytes;
    visit_filtered_texture_mips(base, alpha_cutoff,
        [&](std::uint32_t, std::uint32_t, std::uint32_t, std::span<const std::uint8_t> texels) {
            entry.mip_byte_offsets.push_back(offset);
            std::copy(texels.begin(), texels.end(), entry.mip_chain_rgba.data() + offset);
            offset += texels.size();
        });
    assert(offset == total_bytes);
}

namespace {
// The owner keeps the immutable path snapshot alive for every model in the
// request. One lookup table replaces a full path scan for each material map.
using ResidentTexturePaths = std::unordered_set<std::string_view>;

PreparedModel prepare_one_model(std::filesystem::path root, std::string path,
    const ResidentTexturePaths& resident_textures, bool clustered, MeshShaderMode mesh_shaders, unsigned requested_lod) {
    PreparedModel result{.root = std::move(root), .path = std::move(path)};
    try {
        CookedModelAsset model{};
        if (!prepare_model_geometry(result, model, clustered,mesh_shaders==MeshShaderMode::off ? requested_lod : 0U)) {
            return result;
        }
        std::vector<float> texture_mip_cutoffs;
        TransparentStringIndexMap texture_indices;
        const auto texture = [&](const std::optional<std::filesystem::path> &reference,
                                 const bool build_mips_if_partial_alpha = false,
                                 const float alpha_cutoff = 0.0F) {
            if (!reference) {
                return;
            }
            const auto key = reference->lexically_normal().generic_string();
            if (resident_textures.contains(key)) return;
            const auto [found, inserted] = texture_indices.try_emplace(key, result.textures.size());
            if (!inserted) {
                const auto existing_index = found->second;
                auto& existing = result.textures[existing_index];
                const bool needs_upgrade =
                    build_mips_if_partial_alpha &&
                    (texture_mip_cutoffs[existing_index] < 0.0F ||
                     (alpha_cutoff > 0.0F && texture_mip_cutoffs[existing_index] <= 0.0F));
                if (existing.texture.has_value() && needs_upgrade) {
                    build_texture_mip_chain(
                        *existing.texture, alpha_cutoff, existing, result.upload_bytes);
                    texture_mip_cutoffs[existing_index] = alpha_cutoff;
                }
                return;
            }
            PreparedTexture entry{.path = key};
            CookedTextureLoadOptions texture_options;
            texture_options.maximum_decoded_bytes = std::min<std::size_t>(
                128ULL * 1024 * 1024, maximum_prepared_asset_bytes - result.upload_bytes);
            std::optional<TextureAlphaDistribution> alpha;
            auto decoded = load_cooked_texture_asset(result.root, *reference, texture_options,alpha,&entry.deferred);
            float applied_cutoff = -1.0F;
            if (!decoded) {
                entry.error = decoded.error().message;
            } else if (decoded->pixels.size() + 256 >
                       maximum_prepared_asset_bytes - result.upload_bytes) {
                entry.error = "Prepared textures exceed the 512 MiB upload budget";
            } else {
                result.upload_bytes += decoded->pixels.size() + 256;
                entry.average_linear = compute_texture_average_linear(*decoded);
                entry.alpha_distribution = alpha ? *alpha : texture_alpha_distribution(*decoded);
                entry.texture = std::move(decoded).value();
                if (build_mips_if_partial_alpha &&
                    entry.texture->pixel_format == CookedTexturePixelFormat::rgba8_unorm) {
                    build_texture_mip_chain(
                        *entry.texture, alpha_cutoff, entry, result.upload_bytes);
                    applied_cutoff = alpha_cutoff;
                }
            }
            result.textures.push_back(std::move(entry));
            texture_mip_cutoffs.push_back(applied_cutoff);
        };
        for (const auto &material : model.materials) {
            for_each_material_texture_request(material, texture);
        }
        prepare_optional_meshlets(result, model, mesh_shaders);
        result.model = std::move(model);
    } catch (const std::exception &e) {
        result.error = e.what();
    }
    return result;
}

} // namespace

PreparedModel prepare_model_asset(std::filesystem::path root, std::string path,
    const std::span<const std::string> resident_textures, bool clustered, MeshShaderMode mesh_shaders, unsigned requested_lod) {
    const ResidentTexturePaths resident(resident_textures.begin(), resident_textures.end());
    return prepare_one_model(std::move(root), std::move(path), resident, clustered, mesh_shaders, requested_lod);
}

BatchPreparedAssets prepare_model_assets_batch(
    const std::filesystem::path &root,
    const std::span<const std::string> model_paths,
    const std::span<const std::string> resident_textures, bool clustered, MeshShaderMode mesh_shaders) {
    BatchPreparedAssets batch{};
    if (model_paths.empty()) {
        return batch;
    }

    struct ModelTextureRequest {
        std::filesystem::path reference{};
        std::string key{};
        bool needs_mips = false;
        float alpha_cutoff = 0.0F;
    };

    batch.models.resize(model_paths.size());
    std::vector<std::vector<ModelTextureRequest>> per_model_tex_reqs(model_paths.size());

    // Pass 1: Parallel Geometry & LOD prep into disjoint per-model slots.
    parallel_for_jobs(model_paths.size(), [&](const std::size_t i) {
        PreparedModel &entry = batch.models[i];
        entry.root = root;
        entry.path = model_paths[i];
        try {
            CookedModelAsset model{};
            if (!prepare_model_geometry(entry, model, clustered,mesh_shaders==MeshShaderMode::off ? UINT32_MAX : 0U)) {
                return;
            }
            auto &reqs = per_model_tex_reqs[i];
            reqs.reserve(model.materials.size() * 2U);
            for (const auto &material : model.materials) {
                for_each_material_texture_request(
                    material,
                    [&reqs](const std::optional<std::filesystem::path> &reference,
                            const bool needs_mips,
                            const float alpha_cutoff) {
                        if (!reference) {
                            return;
                        }
                        reqs.push_back(ModelTextureRequest{
                            .reference = *reference,
                            .key = reference->lexically_normal().generic_string(),
                            .needs_mips = needs_mips,
                            .alpha_cutoff = alpha_cutoff,
                        });
                    });
            }
            prepare_optional_meshlets(entry, model, mesh_shaders);
            entry.model = std::move(model);
        } catch (const std::exception &e) {
            entry.model.reset();
            entry.error = e.what();
        }
    }, model_paths.size());

    // Pass 2: Deduplicate unique texture jobs across all valid models.
    TransparentStringSet resident_tex_set;
    resident_tex_set.reserve(resident_textures.size());
    for (const auto &tex_path : resident_textures) {
        resident_tex_set.insert(tex_path);
    }

    struct UniqueTextureJob {
        std::filesystem::path reference{};
        std::string key{};
        bool needs_mips = false;
        float alpha_cutoff = 0.0F;
    };
    std::vector<UniqueTextureJob> unique_jobs;
    TransparentStringIndexMap unique_job_map;
    for (std::size_t i = 0U; i < batch.models.size(); ++i) {
        if (!batch.models[i].model) {
            continue;
        }
        for (const auto &req : per_model_tex_reqs[i]) {
            const bool already_resident = resident_tex_set.contains(req.key);
            if (already_resident) {
                continue;
            }
            const auto [it, inserted] = unique_job_map.emplace(req.key, unique_jobs.size());
            if (inserted) {
                unique_jobs.push_back(UniqueTextureJob{
                    .reference = req.reference,
                    .key = req.key,
                    .needs_mips = req.needs_mips,
                    .alpha_cutoff = req.alpha_cutoff > 0.0F ? req.alpha_cutoff : 0.0F,
                });
            } else {
                UniqueTextureJob &job = unique_jobs[it->second];
                job.needs_mips = job.needs_mips || req.needs_mips;
                if (req.alpha_cutoff > 0.0F &&
                    (job.alpha_cutoff <= 0.0F || req.alpha_cutoff < job.alpha_cutoff)) {
                    job.alpha_cutoff = req.alpha_cutoff;
                }
            }
        }
    }

    // Decode each missing texture and prepare its filtered mip chain.
    std::vector<std::optional<PreparedTexture>> tex_results(unique_jobs.size());
    parallel_for_jobs(unique_jobs.size(), [&](const std::size_t j) {
        const UniqueTextureJob &job = unique_jobs[j];
        try {
            CookedTextureLoadOptions texture_options;
            texture_options.maximum_decoded_bytes =
                std::min<std::size_t>(128ULL * 1024 * 1024, maximum_prepared_asset_bytes);
            std::optional<TextureAlphaDistribution> alpha;
            PreparedTexture entry{.path = job.key};
            auto decoded = load_cooked_texture_asset(root, job.reference, texture_options,alpha,&entry.deferred);
            if (!decoded) {
                entry.error = decoded.error().message;
            } else if (decoded->pixels.size() > maximum_prepared_asset_bytes - 256U) {
                entry.error = "Prepared textures exceed the 512 MiB upload budget";
            } else {
                std::size_t tex_upload_bytes = decoded->pixels.size() + 256U;
                entry.average_linear = compute_texture_average_linear(*decoded);
                entry.alpha_distribution = alpha ? *alpha : texture_alpha_distribution(*decoded);
                entry.texture = std::move(decoded).value();
                if (job.needs_mips &&
                    entry.texture->pixel_format == CookedTexturePixelFormat::rgba8_unorm) {
                    build_texture_mip_chain(*entry.texture, job.alpha_cutoff, entry, tex_upload_bytes);
                }
            }
            tex_results[j] = std::move(entry);
        } catch (const std::exception &e) {
            tex_results[j] = PreparedTexture{.path = job.key, .error = e.what()};
        }
    }, model_paths.size());

    for (std::size_t j = 0U; j < unique_jobs.size(); ++j) {
        if (tex_results[j].has_value()) {
            batch.shared_textures.push_back(std::move(*tex_results[j]));
        }
    }

    return batch;
}
namespace {
// Reject sheets, inconsistent winding and non-manifold edges. The scratch
// list is reused across sections and never retained by the GPU upload.
bool closed_shadow_shell(const CookedModelAsset& model, std::span<const std::uint32_t> ids,
                         std::vector<std::uint64_t>& edges) {
    if (ids.size() < 12 || ids.size() > 262144 || ids.size() % 3) return false;
    edges.clear();
    edges.reserve(ids.size());
    double volume = 0;
    const auto position = [&](unsigned index) {
        const auto& xyz = model.vertices[index].position;
        return glm::dvec3{xyz[0],xyz[1],xyz[2]};
    };
    for (std::size_t i = 0; i < ids.size(); i += 3) {
        const auto a = position(ids[i]), b = position(ids[i+1]), c = position(ids[i+2]);
        volume += glm::dot(a, glm::cross(b,c));
        for (unsigned k=0;k<3;++k) {
            const auto x = ids[i+k], y = ids[i+(k+1)%3];
            // Cooked geometry is bounded well below 2^31 vertices.
            edges.push_back((std::uint64_t(std::min(x,y)) << 32) |
                (std::uint64_t(std::max(x,y)) << 1) | (x < y));
        }
    }
    if (!(volume > 1e-10) || edges.size()%2) return false;
    std::ranges::sort(edges);
    for (std::size_t i = 0; i < edges.size(); i += 2) {
        if ((edges[i] & 1U) || edges[i] + 1 != edges[i+1] || (i && edges[i-2] == edges[i])) return false;
    }
    return true;
}
} // namespace

bool ModelDrawOptions::skin_shadow(const PreparedModel& source) const noexcept {
    return skin_shadow_lod && !source.entry_lod && source.model && source.model->skinned_lods &&
           source.model->lods.empty() && source.model->is_skinned();
}

std::size_t ModelDrawOptions::shadow_index_limit(const PreparedModel& source) const noexcept {
    if (!source.model || (!spot_shadows && !skin_shadow(source))) return 0;
    // Optional light geometry scales with the model. It cannot displace
    // required geometry or textures from a single upload.
    const auto free = maximum_prepared_asset_bytes - std::min(source.upload_bytes, maximum_prepared_asset_bytes);
    return std::min(source.model->indices.size() / 5, free / sizeof(std::uint32_t));
}

void PreparedDrawData::fit_shadow_indices(const CookedModelAsset& model, std::size_t limit) {
    const auto base_count = model.indices.size();
    if (shadow_indices.size() <= limit) return;
    std::size_t used = 0;
    for (auto& part : sections) {
        auto& range = part.shadow;
        if (!range.count) continue;
        if (range.count > limit - used) {
            range = {};
            continue;
        }
        if (range.first < base_count) throw std::invalid_argument("Shadow range overlaps camera indices");
        const auto from = range.first - base_count;
        if (from < used || from > shadow_indices.size() || range.count > shadow_indices.size() - from)
            throw std::invalid_argument("Invalid prepared shadow range");
        if (from != used) {
            std::memmove(shadow_indices.data() + used, shadow_indices.data() + from, range.count * sizeof(std::uint32_t));
            if (depth.positions) {
                const std::size_t width = depth.narrow() ? 2U : 4U;
                const auto packed_indices = std::as_writable_bytes(std::span{depth.words}.subspan(depth.vertex_words()));
                if (base_count + from + range.count > packed_indices.size() / width)
                    throw std::invalid_argument("Invalid compact light index range");
                const auto src = packed_indices.subspan((base_count + from) * width, range.count * width);
                const auto dst = packed_indices.subspan((base_count + used) * width, src.size());
                std::memmove(dst.data(), src.data(), src.size());
            }
            range.first = static_cast<unsigned>(base_count + used);
        }
        used += range.count;
    }
    shadow_indices.resize(used);
    if (depth.positions)
        depth.words.resize(depth.vertex_words() + depth.index_words(base_count + used));
}

std::size_t PreparedDrawData::storage_bytes() const noexcept {
    auto bytes = packed.capacity() * sizeof(PackedModelVertex) + sections.capacity() * sizeof(PreparedSection);
    bytes += (shadow_indices.capacity() + depth.words.capacity()) * sizeof(std::uint32_t);
    for (const auto& section : sections) bytes += section.joint_bounds.capacity() * sizeof(PreparedJointBounds) + section.hlod.bytes();
    return bytes;
}

namespace {
// Compare every input to the position calculation bitwise. Do not use an
// epsilon or recompute positions: the colour pass can require depth EQUAL.
PreparedDepthGeometry prepare_depth_geometry(const CookedModelAsset& model,
                                             std::span<const std::uint32_t> light_indices) {
    PreparedDepthGeometry out;
    if (model.indices.empty() || model.indices.size() % 3) return out;
    constexpr auto stride = PreparedDepthGeometry::stride;
    static_assert(sizeof(CookedModelVertex::position) == stride && sizeof(unsigned) == 4);
    // prepare_model_draw_data validated all indices, and bounded both input
    // arrays by the upload arena before starting this worker-local remap.
    std::vector<unsigned> remap(model.vertices.size());
    const std::array<meshopt_Stream, 2> streams{{
        {model.vertices.front().position.data(), stride, sizeof(CookedModelVertex)},
        {model.skin_vertices.data(), sizeof(CookedSkinVertex), sizeof(CookedSkinVertex)}}};
    const bool pose = model.is_skinned();
    const auto n = meshopt_generateVertexRemapMulti(remap.data(), model.indices.data(),
        model.indices.size(), model.vertices.size(), streams.data(), pose ? streams.size() : 1U);
    if (!n || n > maximum_prepared_asset_bytes / stride) return {};
    out.positions = static_cast<std::uint32_t>(n);
    if (pose) out.pose_vertices = static_cast<unsigned>(model.vertices.size());
    const auto total = model.indices.size() + light_indices.size();
    const auto index_words = out.index_words(total);
    const auto vertex_words = out.vertex_words();
    if (index_words > maximum_prepared_asset_bytes / sizeof(unsigned) - vertex_words) return {};
    if (pose) {
        // The skin planner dispatches a prefix of the source vertices. Choose
        // the lowest matching source ID even if LODs visit them out of order.
        // This guarantees every replacement is already posed for this draw.
        std::vector<unsigned> first(n, UINT32_MAX);
        for (unsigned i = 0; i < remap.size(); ++i) {
            auto& id = remap[i];
            if (id == UINT32_MAX) continue;
            assert(id < n);
            auto& representative = first[id];
            if (representative == UINT32_MAX) representative = i;
            id = representative;
            ++out.referenced;
        }
        if (n == out.referenced && !out.narrow()) return {};
        out.words.resize(index_words);
    } else {
        out.words.resize(vertex_words + index_words);
        for (std::size_t i = 0; i < remap.size(); ++i) {
            const auto id = remap[i];
            if (id == UINT32_MAX) continue;
            assert(id < n);
            std::memcpy(std::span{out.words}.subspan(3ULL * id, 3).data(), model.vertices[i].position.data(), stride);
            ++out.referenced;
        }
    }
    const auto index = std::span{out.words}.subspan(vertex_words);
    // Light simplification selects a subset of the original indices. Its
    // first triangle can start in the high half of a packed index word.
    if (out.narrow()) {
        const auto id = [&](std::size_t i) {
            return remap[i < model.indices.size() ? model.indices[i] : light_indices[i - model.indices.size()]];
        };
        for (std::size_t i = 0; i < total; i += 2) {
            const auto low = id(i);
            const auto high = i+1 < total ? id(i+1) : 0U;
            assert(low <= UINT16_MAX && high <= UINT16_MAX);
            index[i/2] = low | (high << 16U);
        }
    } else {
        meshopt_remapIndexBuffer(index.data(), model.indices.data(), model.indices.size(), remap.data());
        if (!light_indices.empty())
            meshopt_remapIndexBuffer(index.subspan(model.indices.size()).data(), light_indices.data(),
                                     light_indices.size(), remap.data());
    }
    return out;
}
} // namespace

PreparedDrawData prepare_model_draw_data(const PreparedModel& prepared, ModelDrawOptions options) {
    PreparedDrawData data;
    if (!prepared.model) return data;
    const auto& model = *prepared.model;
    // Preview models may be supplied in memory without going through the
    // file loader. Validate their index domain before creating any spans.
    if (model.vertices.size() > maximum_prepared_asset_bytes / sizeof(CookedModelVertex) ||
        model.indices.size() > maximum_prepared_asset_bytes / sizeof(std::uint32_t) ||
        std::ranges::any_of(model.indices, [&](auto i) { return i >= model.vertices.size(); }))
        throw std::invalid_argument("Invalid vertex range for geometry preparation");
    if (!prepared.clusters.empty()) {
        if (prepared.clusters.size() != model.submeshes.size())
            throw std::invalid_argument("Cluster topology does not match the section table");
        for (std::size_t i = 0; i < prepared.clusters.size(); ++i)
            if (!prepared.clusters[i].empty())
                validate_cluster_tree(prepared.clusters[i], model.submeshes[i], model.indices.size());
    }
    const auto valid_range = [&](std::uint64_t first, std::uint64_t count) {
        return first <= model.indices.size() && count <= model.indices.size() - first;
    };
    glm::vec3 minimum(
        std::numeric_limits<float>::max());
    glm::vec3 maximum(
        std::numeric_limits<float>::lowest());
    // The enclosing shell is a rasterization surface, not part of model/physics bounds.
    auto original_vertices = model.vertices.size();
    const auto remove_proxy = [&](std::size_t count) {
        if (count > original_vertices) throw std::invalid_argument("Impostor exceeds its vertex range");
        original_vertices -= count;
    };
    if (model.spherical_impostor) remove_proxy(spherical_impostor_vertex_count);
    for (const auto& card : model.impostors) {
        if (card.points.size() < 3) throw std::invalid_argument("Missing impostor vertices");
        remove_proxy(card.geometry == ImpostorGeometry::horizontal_strips
            ? card.points.size()/4*6 : (card.points.size()-2)*3);
    }
    for (const CookedModelVertex& source : std::span(model.vertices).first(original_vertices)) {
        const glm::vec3 position{
            source.position[0U],
            source.position[1U],
            source.position[2U],
        };
        minimum = glm::min(minimum, position);
        maximum = glm::max(maximum, position);
    }

    if (prepared.entry_lod) {
        const auto& shape = model.collision.local_bounds;
        for (int axis = 0; axis < 3; ++axis) {
            const auto i = static_cast<std::size_t>(axis);
            minimum[axis] = shape.center.at(i) - shape.half_extents.at(i);
            maximum[axis] = shape.center.at(i) + shape.half_extents.at(i);
        }
    }
    data.minimum = minimum;
    data.maximum = maximum;
    if (options.vertices == ModelVertexFormat::packed) {
        data.packed.reserve(model.vertices.size());
        for (const auto& vertex : model.vertices) data.packed.push_back(pack_model_vertex(vertex));
    }

    const auto extent = maximum - minimum;
    const float largest = std::max({extent.x, extent.y, extent.z});
    const bool skin_shadow = options.skin_shadow(prepared);
    const bool spot_shadow = options.spot_shadows && (model.is_skinned() || largest <= 9.F);
    const auto budget = options.shadow_index_limit(prepared);
    const auto proxies = model.impostors.size() + std::size_t(model.spherical_impostor.has_value());
    if (proxies > model.submeshes.size()) throw std::invalid_argument("Missing impostor sections");
    std::vector<std::uint64_t> edges;
    std::vector<std::uint32_t> scratch;
    std::vector<std::uint32_t> hlod_remap;
    data.sections.reserve(model.submeshes.size());
    for (std::size_t submesh_index = 0; submesh_index < model.submeshes.size(); ++submesh_index) {
        const auto& source = model.submeshes[submesh_index];
        if (!valid_range(source.first_index, source.index_count))
            throw std::invalid_argument("Invalid primary draw range");
        for (std::size_t lod = 0; lod < model_lod_count; ++lod)
            if (!valid_range(source.lod_first[lod], source.lod_count[lod]))
                throw std::invalid_argument("Invalid draw LOD range");
        auto& section = data.sections.emplace_back();
        const auto& materials = model.materials;
        const bool assigned = source.material_index < materials.size();
        const auto coverage = assigned ? materials[source.material_index].coverage : 0U;
        const auto morph = assigned ? materials[source.material_index].morph : StaticMorph{};
        const auto material_type = assigned ? materials[source.material_index].factors.model : PbrMaterial{}.model;
        // When the cluster path owns the only nonempty level, the camera
        // can never select a group proxy for this section.
        const bool cluster_only = submesh_index < prepared.clusters.size() &&
            !prepared.clusters[submesh_index].empty() &&
            std::none_of(source.lod_count.begin()+1, source.lod_count.end(), [](unsigned n) { return n != 0; });
        if (options.hlod && !cluster_only && !prepared.entry_lod && !model.is_skinned() && !model.vegetation &&
            !model.tressfx.present() && !proxies && !morph.flags && material_type == MaterialModel::standard &&
            !(coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask |
                           material_grass_wind_bit | material_landscape_detail_bit | material_impostor_lighting_bit)) &&
            (!assigned || !materials[source.material_index].tessellation.enabled())) {
            section.hlod = prepare_hlod_shape(source, model.indices, model.vertices, hlod_remap);
        }
        if (!model.is_skinned() && !morph.flags &&
            !(coverage & (material_coverage_two_sided_bit | material_coverage_alpha_mask_bit |
                          material_coverage_transparent_mask))) {
            section.closed_shadow_shell = closed_shadow_shell(model,
                std::span{model.indices}.subspan(source.first_index, source.index_count), edges);
        }
        // Keep the vertex shader's flipped V and LOD0 bounds at every
        // distance so that fading stays stationary.
        glm::vec2 minimum_uv(std::numeric_limits<float>::max());
        glm::vec2 maximum_uv(std::numeric_limits<float>::lowest());
        const bool skinned_lods = model.skinned_lods && model.is_skinned();
        glm::vec3 lo(std::numeric_limits<float>::max()), hi(std::numeric_limits<float>::lowest());
        for (std::uint64_t i = source.first_index;
             i < source.first_index + source.index_count; ++i) {
            const auto& vertex = model.vertices[model.indices[static_cast<std::size_t>(i)]];
            if (skinned_lods) {
                const glm::vec3 p(vertex.position[0], vertex.position[1], vertex.position[2]);
                lo = glm::min(lo, p);
                hi = glm::max(hi, p);
            }
            const auto& uv = vertex.texcoord;
            const glm::vec2 coordinate(uv[0], 1.0F - uv[1]);
            minimum_uv = glm::min(minimum_uv, coordinate);
            maximum_uv = glm::max(maximum_uv, coordinate);
        }
        glm::vec4 lod_sphere{};
        std::array<std::uint32_t, model_lod_count> vertex_end{};
        if (skinned_lods && source.index_count) {
            if (prepared.entry_lod && submesh_index<model.collision.submesh_boxes.size()) {
                const auto& box = model.collision.submesh_boxes[submesh_index];
                for (int axis = 0; axis < 3; ++axis) {
                    const auto i = static_cast<std::size_t>(axis);
                    lo[axis] = box.center.at(i) - box.half_extents.at(i);
                    hi[axis] = box.center.at(i) + box.half_extents.at(i);
                }
            }
            lod_sphere = glm::vec4((lo + hi) * .5F, std::max(glm::length(hi - lo) * .5F, 1.e-5F));
            for (std::size_t lod = 0; lod < model_lod_count; ++lod) {
                const auto indices = std::span{model.indices}.subspan(source.lod_first[lod], source.lod_count[lod]);
                if (!indices.empty()) vertex_end[lod] = 1U + *std::ranges::max_element(indices);
            }
        }
        section.uv_bounds = glm::vec4(minimum_uv, maximum_uv);
        section.lod_sphere = lod_sphere;
        section.vertex_end = vertex_end;
        // Coarse light geometry only. Camera indices, coverage, and the
        // active skinned vertex prefix must remain valid independently.
        if ((skin_shadow || spot_shadow) && budget > data.shadow_indices.size() &&
            !morph.flags && source.index_count >= 2400 && source.index_count <= 3000000 &&
            submesh_index < model.submeshes.size() - proxies &&
            !(coverage & (material_coverage_alpha_mask_bit | material_coverage_transparent_mask)) &&
            material_type != MaterialModel::strand_hair && material_type != MaterialModel::gpu_grass) {
            const auto input = std::span{model.indices}.subspan(source.first_index, source.index_count);
            scratch.resize(input.size());
            constexpr float target_error = .018F;
            float relative_error = 0.F;
            const auto count = meshopt_simplifySloppy(scratch.data(), input.data(), input.size(),
                model.vertices.front().position.data(), model.vertices.size(), sizeof(CookedModelVertex),
                nullptr, std::clamp<std::size_t>(input.size() / 16U, 300U, 4800U), target_error, &relative_error);
            if (count >= 12 && count < input.size() && count <= budget - data.shadow_indices.size()) {
                const auto simplified = std::span{scratch}.first(count);
                ShadowIndexRange range{};
                if (skin_shadow && std::isfinite(relative_error) && largest > 0.F) {
                    const auto last = *std::ranges::max_element(simplified);
                    range.levels = skin_shadow_levels(static_cast<unsigned>(count), last, source.lod_count, vertex_end);
                    range.error = std::max(relative_error, target_error) * largest;
                }
                if (options.spot_shadows || range.levels) {
                    range.first = static_cast<unsigned>(model.indices.size() + data.shadow_indices.size());
                    range.count = static_cast<unsigned>(count);
                    section.shadow = range;
                    data.shadow_indices.insert(data.shadow_indices.end(), simplified.begin(), simplified.end());
                }
            }
        }
        auto& joint_bounds = section.joint_bounds;
        if ((!model.vegetation || morph.flags) && material_type != MaterialModel::gpu_grass &&
            !(coverage & material_grass_wind_bit)) {
            struct Range {
                glm::vec3 lo{std::numeric_limits<float>::max()}, hi{std::numeric_limits<float>::lowest()};
                void add(glm::vec3 p) { lo = glm::min(lo, p); hi = glm::max(hi, p); }
                Bounds bounds() const { return {(lo + hi) * .5F, (hi - lo) * .5F + glm::vec3(.0001F)}; }
            };
            Range part;
            std::vector<Range> influences(model.skeleton.bones.size());
            if (model.is_skinned() && (influences.empty() || model.skin_vertices.size() != model.vertices.size()))
                throw std::invalid_argument("Invalid skin ranges for geometry preparation");
            for (std::size_t lod = 0; lod < model_lod_count; ++lod) {
                if (lod && source.lod_first[lod] == source.lod_first[lod - 1] &&
                    source.lod_count[lod] == source.lod_count[lod - 1]) continue;
                for (const auto index : std::span{model.indices}.subspan(source.lod_first[lod], source.lod_count[lod])) {
                    const auto& pos = model.vertices[index].position;
                    const glm::vec3 p(pos[0], pos[1], pos[2]);
                    part.add(p);
                    if (morph.flags) {
                        const auto& vertex = model.vertices[index];
                        const float distance = vertex.texcoord[0];
                        if (morph.flags & StaticMorph::along_tangent) {
                            // Also cover SNORM quantization and normalization on packed uploads.
                            const glm::vec3 direction(vertex.tangent[0], vertex.tangent[1], vertex.tangent[2]);
                            const auto reach = glm::max(glm::abs(direction), glm::vec3(1)) * std::abs(distance);
                            part.add(p - reach);
                            part.add(p + reach);
                        } else {
                            part.add(p - glm::vec3(0, distance, 0));
                        }
                    }
                    if (!model.is_skinned()) continue;
                    const auto& skin = model.skin_vertices[index];
                    for (std::size_t k = 0; k < skin.weights.size(); ++k) {
                        if (skin.weights[k] > 0.F || k == 0U)
                            influences[std::min<std::size_t>(skin.joints[k], influences.size() - 1U)].add(p);
                    }
                }
            }
            if (part.lo.x <= part.hi.x) section.geometry_bounds = part.bounds();
            for (std::size_t j = 0; j < influences.size(); ++j)
                if (influences[j].lo.x <= influences[j].hi.x)
                    joint_bounds.push_back({static_cast<std::uint32_t>(j), influences[j].bounds()});
        }
    }
    // A single domain covers all levels and clusters, including sections
    // sharing indices. Coverage and deformation are checked again at draw time.
    if (options.compact_depth && prepared.morphs.empty() && !model.tressfx.present() &&
        std::ranges::any_of(model.submeshes, [&](const auto& part) {
            if (!part.index_count) return false;
            if (part.material_index >= model.materials.size()) return true;
            const auto& m = model.materials[part.material_index];
            return m.factors.model == MaterialModel::standard && !m.morph.flags &&
                !m.tessellation.enabled() && !(m.coverage & (material_coverage_alpha_mask_bit |
                  material_coverage_transparent_mask | material_grass_wind_bit | material_impostor_lighting_bit));
        })) data.depth = prepare_depth_geometry(model, data.shadow_indices);
    return data;
}

void AssetPreparation::start() {
    if (worker_.joinable()) return;
    stopping_ = false;
    high_water_bytes_ = 0;
    worker_ = std::jthread([this] {
        for (;;) {
            Request request;
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this] { return stopping_ || next_.has_value(); });
                if (stopping_) return;
                request = std::move(*next_);
                next_.reset();
                accepting_.store(true, std::memory_order_release);
            }
            const ResidentTexturePaths resident(request.resident_textures.begin(), request.resident_textures.end());
            for (auto& source : request.sources) {
                PreparedModelUpload result;
                result.source = prepare_one_model(std::move(source.root), std::move(source.path),
                    resident, request.clustered, request.mesh_shaders, source.requested_lod);
                try {
                    result.draws = prepare_model_draw_data(result.source, request.draw_options);
                } catch (const std::exception& e) {
                    result.source.model.reset();
                    result.source.error = e.what();
                }
                // One complete model can exceed the queue watermark when its
                // packed representation coexists with the source. Admit it
                // alone and report its actual size instead of stalling forever.
                const auto bytes = result.source.upload_bytes + result.draws.storage_bytes() + sizeof(result);
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this,bytes] {
                    return stopping_ || results_.empty() || (ready_bytes_ < maximum_prepared_asset_bytes &&
                        bytes <= maximum_prepared_asset_bytes - ready_bytes_);
                });
                if (stopping_) return;
                ready_bytes_ += bytes;
                results_.push_back(std::move(result));
                ready_.store(true, std::memory_order_release);
            }
        }
    });
    accepting_.store(true, std::memory_order_release);
}

void AssetPreparation::stop() noexcept {
    if (!worker_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        accepting_.store(false, std::memory_order_release);
    }
    wake_.notify_one();
    worker_.join();
    next_.reset();
    results_.clear();
    ready_.store(false, std::memory_order_relaxed);
    ready_bytes_ = 0;
}

bool AssetPreparation::request(std::vector<Source> sources, std::vector<std::string> resident_textures,
                               bool clustered, MeshShaderMode mesh_shaders, ModelDrawOptions draw_options) {
    if (sources.empty()) return false;
    {
        std::lock_guard lock(mutex_);
        if (stopping_ || !worker_.joinable() || next_) return false;
        next_.emplace(Request{std::move(sources), std::move(resident_textures), clustered, mesh_shaders, draw_options});
        accepting_.store(false, std::memory_order_release);
    }
    wake_.notify_one();
    return true;
}

std::vector<PreparedModelUpload> AssetPreparation::poll() {
    if (!ready_.load(std::memory_order_acquire)) return {};
    std::vector<PreparedModelUpload> result;
    {
        std::lock_guard lock(mutex_);
        result.swap(results_);
        high_water_bytes_ = std::max(high_water_bytes_, ready_bytes_);
        ready_bytes_ = 0;
        ready_.store(false, std::memory_order_relaxed);
    }
    wake_.notify_one();
    return result;
}
} // namespace nane
