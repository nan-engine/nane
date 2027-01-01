#include "asset_preparation.hpp"
#include "asset_vfs.hpp"
#include "camera_projection.hpp"
#include "cooked_model_asset.hpp"
#include "exposure.hpp"
#include "fly_camera.hpp"
#include "packed_model_vertex.hpp"
#include "png_encoder.hpp"
#include "renderer.hpp"
#include "light_emitter.hpp"
#include "fatal.hpp"
#include "scene_document.hpp"
#include "skeletal_animation.hpp"

#include <SDL3/SDL.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

using Json = nlohmann::json;

struct SdlLifetime final {
    SdlLifetime() {
        if (!SDL_Init(SDL_INIT_VIDEO)) {
            nane::fatal(SDL_GetError());
        }
    }
    ~SdlLifetime() noexcept {
        SDL_Quit();
    }
    SdlLifetime(const SdlLifetime&) = delete;
    SdlLifetime& operator=(const SdlLifetime&) = delete;
};

struct WindowDeleter final {
    void operator()(SDL_Window* const window) const noexcept {
        if (window != nullptr) {
            SDL_DestroyWindow(window);
        }
    }
};

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        std::error_code error;
        const std::filesystem::path base = std::filesystem::temp_directory_path(error);
        if (error) {
            return;
        }
        const auto token = std::chrono::steady_clock::now().time_since_epoch().count();
        for (std::size_t attempt = 0U; attempt < 128U; ++attempt) {
            const std::filesystem::path candidate =
                base / ("nane_renderer_skinning_tests_" + std::to_string(token) + "_" +
                        std::to_string(attempt));
            if (std::filesystem::create_directory(candidate, error)) {
                path_ = candidate;
                return;
            }
            if (error) {
                return;
            }
        }
    }

    ~TemporaryDirectory() noexcept {
        if (!path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(path_, ignored);
        }
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept {
        return path_;
    }

private:
    std::filesystem::path path_{};
};

void require(const bool condition, const std::string_view message) {
    if (!condition) {
        throw std::runtime_error("Assertion failed: " + std::string(message));
    }
}

void append_u32(std::vector<std::byte>& output, const std::uint32_t value) {
    for (std::uint32_t shift = 0U; shift < 32U; shift += 8U) {
        output.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    }
}

void append_u64(std::vector<std::byte>& output, const std::uint64_t value) {
    append_u32(output, static_cast<std::uint32_t>(value));
    append_u32(output, static_cast<std::uint32_t>(value >> 32U));
}

void append_f32(std::vector<std::byte>& output, const float value) {
    append_u32(output, std::bit_cast<std::uint32_t>(value));
}

struct TestVertex {
    std::array<float, 3U> position{};
    std::array<float, 3U> normal{};
    std::array<float, 2U> texcoord{};
    std::array<float, 4U> tangent{};
};

struct TestSubmesh {
    std::uint64_t first_index = 0U;
    std::uint64_t index_count = 0U;
    std::uint32_t material_index = 0U;
};

[[nodiscard]] std::vector<std::byte> make_mesh_bytes(
    const std::span<const TestVertex> vertices,
    const std::span<const std::uint32_t> indices,
    const std::span<const TestSubmesh> submeshes) {
    std::vector<std::byte> output;
    constexpr std::array<char, 8U> magic{'V', 'C', 'R', 'M', 'E', 'S', 'H', '\0'};
    for (const char ch : magic) {
        output.push_back(static_cast<std::byte>(ch));
    }
    append_u32(output, nane::cooked_mesh_binary_version);
    append_u32(output, nane::cooked_mesh_vertex_stride);
    append_u64(output, vertices.size());
    append_u64(output, indices.size());
    append_u32(output, static_cast<std::uint32_t>(submeshes.size()));
    append_u32(output, 0U);
    for (const TestSubmesh& submesh : submeshes) {
        append_u64(output, submesh.first_index);
        append_u64(output, submesh.index_count);
        append_u32(output, submesh.material_index);
        append_u32(output, 0U);
    }
    for (const TestVertex& vertex : vertices) {
        for (const float value : vertex.position) append_f32(output, value);
        for (const float value : vertex.normal) append_f32(output, value);
        for (const float value : vertex.texcoord) append_f32(output, value);
        for (const float value : vertex.tangent) append_f32(output, value);
    }
    for (const std::uint32_t index : indices) {
        append_u32(output, index);
    }
    return output;
}

[[nodiscard]] bool write_bytes(
    const std::filesystem::path& path,
    const std::span<const std::byte> bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(
        reinterpret_cast<const char*>(bytes.data()),
        static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(output);
}

[[nodiscard]] bool write_json(const std::filesystem::path& path, const Json& json) {
    const std::string text = json.dump(2);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(output);
}

void add_quad_patch(
    std::vector<TestVertex>& vertices,
    std::vector<std::uint32_t>& indices,
    std::vector<nane::CookedSkinVertex>& skin_vertices,
    const float half_extent,
    const float z_offset,
    const std::uint16_t bone_index) {
    const std::uint32_t base_vertex = static_cast<std::uint32_t>(vertices.size());
    constexpr std::uint32_t grid = 4U;
    for (std::uint32_t row = 0U; row <= grid; ++row) {
        const float v = static_cast<float>(row) / static_cast<float>(grid);
        const float y = -half_extent + 2.0F * half_extent * v;
        for (std::uint32_t col = 0U; col <= grid; ++col) {
            const float u = static_cast<float>(col) / static_cast<float>(grid);
            const float x = -half_extent + 2.0F * half_extent * u;
            vertices.push_back(TestVertex{
                .position = {x, y, z_offset},
                .normal = {0.0F, 0.0F, 1.0F},
                .texcoord = {u, v},
                .tangent = {1.0F, 0.0F, 0.0F, 1.0F},
            });
            nane::CookedSkinVertex sv{};
            sv.joints = {bone_index, 0U, 0U, 0U};
            sv.weights = {1.0F, 0.0F, 0.0F, 0.0F};
            skin_vertices.push_back(sv);
        }
    }
    const std::uint32_t stride = grid + 1U;
    for (std::uint32_t row = 0U; row < grid; ++row) {
        for (std::uint32_t col = 0U; col < grid; ++col) {
            const std::uint32_t i00 = base_vertex + row * stride + col;
            const std::uint32_t i10 = i00 + 1U;
            const std::uint32_t i01 = i00 + stride;
            const std::uint32_t i11 = i01 + 1U;
            indices.push_back(i00);
            indices.push_back(i10);
            indices.push_back(i11);
            indices.push_back(i00);
            indices.push_back(i11);
            indices.push_back(i01);
        }
    }
}

void write_skinned_hero_asset(
    const std::filesystem::path& asset_root,
    std::uint32_t& out_vertex_count) {
    const std::filesystem::path dir = asset_root / "hero";
    std::filesystem::create_directories(dir / "mesh");
    std::filesystem::create_directories(dir / "materials");

    std::vector<TestVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<nane::CookedSkinVertex> skin_vertices;
    // Patch 0 (25 verts, 96 indices) on bone 0 ("root"), Patch 1 (25 verts, 96 indices) on bone 1 ("limb").
    // Total 50 vertices / 192 indices (>= 96 so prepare_model_lods generates distinct multi-LOD chains).
    add_quad_patch(vertices, indices, skin_vertices, 0.15F, 0.0F, 0U);
    add_quad_patch(vertices, indices, skin_vertices, 0.85F, 0.05F, 1U);
    out_vertex_count = static_cast<std::uint32_t>(vertices.size());

    const std::array<TestSubmesh, 1U> submeshes{{
        TestSubmesh{
            .first_index = 0U,
            .index_count = indices.size(),
            .material_index = 0U,
        },
    }};

    nane::CookedSkeletonAsset skeleton{};
    skeleton.root_motion_bone_index = 0;
    skeleton.bones.push_back(nane::SkeletonBone{
        .name = "root",
        .parent_index = -1,
        .inverse_bind_matrix = glm::mat4(1.0F),
    });
    skeleton.bones.push_back(nane::SkeletonBone{
        .name = "limb",
        .parent_index = 0,
        .inverse_bind_matrix = glm::mat4(1.0F),
    });

    std::string skin_err;
    const bool skin_ok =
        nane::write_cooked_skin_file(dir / "hero.naneskin", skeleton, skin_vertices, skin_err);
    require(skin_ok, "write_cooked_skin_file succeeds: " + skin_err);

    require(
        write_bytes(dir / "mesh" / "hero.nanemesh", make_mesh_bytes(vertices, indices, submeshes)),
        "write hero.nanemesh");

    const Json material{
        {"schema", "nane.asset"},
        {"version", 1U},
        {"kind", "material"},
        {"name", "HeroRed"},
        {"double_sided", true},
        {"pbr",
         {
             {"base_color", {1.0F, 0.06F, 0.04F, 1.0F}},
             {"metallic", 0.0F},
             {"roughness", 0.5F},
             {"ambient_occlusion", 1.0F},
         }},
        {"textures", Json::object()},
    };
    require(
        write_json(dir / "materials" / "0_painted.nanematerial.json", material),
        "write hero material");

    // Deliberately omit authored "lods" so prepare_model_lods preserves skinning data
    // AND generates multi-LOD lod_count[0..3] > 0.
    const Json metadata{
        {"schema", "nane.asset"},
        {"version", 1U},
        {"kind", "model"},
        {"name", "hero"},
        {"mesh", "mesh/hero.nanemesh"},
        {"skeleton", "hero.naneskin"},
        {"geometry",
         {
             {"vertex_count", vertices.size()},
             {"index_count", indices.size()},
             {"index_type", "uint32"},
             {"primitive", "triangles"},
             {"vertex_stride", nane::cooked_mesh_vertex_stride},
         }},
        {"materials", {"materials/0_painted.nanematerial.json"}},
        {"submeshes",
         {
             {
                 {"name", "hero_submesh"},
                 {"first_index", 0U},
                 {"index_count", indices.size()},
                 {"material_index", 0U},
                 {"material", "materials/0_painted.nanematerial.json"},
             },
         }},
    };
    require(write_json(dir / "hero.naneasset.json", metadata), "write hero.naneasset.json");
    Json studio = metadata;
    studio["skinned_lods"] = true;
    studio["detail_aa"] = "coverage";
    require(write_json(dir / "studio.naneasset.json", studio), "write studio skinned fixture");
    auto relief = material;
    const std::array<std::uint8_t, 16> texels{0,0,0,255, 255,255,255,255, 128,128,128,255, 32,32,32,255};
    const auto height = nane::encode_png_rgba(texels, 2, 2);
    require(height && write_bytes(dir/"height.png", std::as_bytes(std::span{height.bytes})), "skinned height map");
    require(write_json(dir/"height.nanetexture.json",
        {{"schema","nane.asset"}, {"version",1}, {"kind","texture"}, {"name","Height"},
         {"usage","displacement"}, {"source","height.png"}, {"color_space","linear"}, {"decode","deferred"}}),
        "skinned height texture");
    relief["textures"]["displacement"] = "height.nanetexture.json";
    relief["alpha_mode"] = "mask";
    relief["spom"] = {{"displacement_scale",.02F}, {"displacement_center",.5F}};
    const char* material_path = "materials/relief.nanematerial.json";
    require(write_json(dir/material_path, relief), "skinned relief material");
    auto displaced = studio;
    displaced["materials"][0] = material_path;
    displaced["submeshes"][0]["material"] = material_path;
    require(write_json(dir/"relief.naneasset.json", displaced), "skinned relief fixture");


    // A bound plait, an eight-particle guide, and a follower. The guide
    // group has seven idle lanes, which must still reach every barrier.
    auto hair_material=material;
    hair_material["pbr"]["model"]="strand_hair";
    require(write_json(dir/"materials"/"hair.nanematerial.json",hair_material),"write hair material");
    auto hair=metadata;
    hair["generate_lods"]=false;
    hair["materials"][0]="materials/hair.nanematerial.json";
    hair["submeshes"][0]["material"]=hair["materials"][0];
    hair["mesh"]="mesh/hair.nanemesh";
    std::vector<TestVertex> strips;
    std::vector<std::uint32_t> tris;
    for (unsigned i=0;i<3;++i) {
        const unsigned rows=i?8U:9U;
        for (unsigned j=0;j<rows;++j) {
            const auto k=static_cast<std::uint32_t>(strips.size());
            const float v=float(j)/float(rows-1);
            for (unsigned q=0;q<2;++q) {
                const float x=.11F*(float(q)-.5F)+.12F*(float(i)-1);
                strips.push_back({{x,.4F-.8F*v,.01F*float(i)},{0,0,1},{float(q),v},{0,-1,0,1}});
            }
            if (j) tris.insert(tris.end(),{k-2,k-1,k,k,k-1,k+1});
        }
    }
    const std::array parts{TestSubmesh{0,tris.size(),0}};
    require(write_bytes(dir/"mesh"/"hair.nanemesh",make_mesh_bytes(strips,tris,parts)),"write TressFX strips");
    hair["geometry"]["index_count"]=tris.size();
    hair["submeshes"][0]["index_count"]=tris.size();
    hair["tressfx"]={{"version",1},{"first_vertex",18},{"guides",1},{"followers",1},
                     {"wind",10},{"distance",30}};
    const auto load_hair=[&](const Json& doc) {
        require(write_json(dir/"hair.naneasset.json",doc),"write hair fixture");
        return nane::load_cooked_model_asset(asset_root,"hero/hair.naneasset.json");
    };
    const auto single=load_hair(hair);
    require(single && single->tressfx.guides==1 && single->tressfx.history_vertices()==16,
            "a single TressFX strip group loads");
    auto dense=hair;
    dense["tressfx"].update(Json{{"version",3},{"particles",16},{"followers",0}});
    const auto sampled=load_hair(dense);
    require(sampled && sampled->tressfx.history_vertices()==32U,"TressFX v3 extended sampling");
    dense["tressfx"]["contacts"]=Json::array({{{"vertex",4},{"radius",.054F},{"inset",.05F}}});
    const auto anchored=load_hair(dense);
    require(anchored && anchored->tressfx.contact_bytes()==12 && anchored->tressfx.contacts.front().vertex==4,
            "TressFX sphere follows an independent skinned vertex");
    const Json invalid_contacts{{"vertex",18},{"radius",.007F},{"inset",-.03F}};
    for (const auto& [field,value]:invalid_contacts.items()) {
        auto invalid=dense;
        invalid["tressfx"]["contacts"][0][field]=value;
        require(!load_hair(invalid),"reject invalid collider "+field);
    }
    auto crowded=dense;
    for (int k=0;k<32;++k) crowded["tressfx"]["contacts"].push_back(dense["tressfx"]["contacts"][0]);
    require(!load_hair(crowded),"TressFX contact limit");
    for (const int samples:{0,4,15,17,32,64}) {
        dense["tressfx"]["particles"]=samples;
        require(!load_hair(dense),"invalid sampling or truncated strip must be rejected");
    }
    const Json bad{{"version",3},{"guides",0},{"first_vertex",19},{"followers",2},
                   {"damping",-1},{"wind",33},{"gravity",4},{"stiffness",2},{"clearance",.05F}};
    for (const auto& [k,v]:bad.items()) {
        auto invalid=hair;
        invalid["tressfx"][k]=v;
        require(!load_hair(invalid),"reject bad TressFX "+k);
    }
    auto wrong=metadata;
    wrong["generate_lods"]=false;
    wrong["tressfx"]=hair["tressfx"];
    require(!load_hair(wrong),"TressFX cannot deform non-hair surfaces");
    auto mixed=hair;
    auto& fx=mixed.at("tressfx");
    fx.update(Json{{"version",3},{"particles",8}});
    fx["attached"]=Json::array({{{"first_vertex",0},{"particles",9},{"guides",1},{"fibers",3},{"radius",.00004F}}});
    const auto with_face=load_hair(mixed);
    require(with_face && with_face->tressfx.attached_fibers()==3 && with_face->tressfx.history_vertices()==16,
            "attached hair does not add history to the dynamic strips");
    const Json bad_attached{{"first_vertex",1},{"guides",0},{"particles",1},{"fibers",9},{"radius",-1}};
    for (const auto& [k,v]:bad_attached.items()) {
        auto invalid=mixed;
        invalid["tressfx"]["attached"][0][k]=v;
        require(!load_hair(invalid),"reject invalid attached strip "+k);
    }
    fx.update(Json{{"first_vertex",0},{"guides",0},{"followers",0},{"fiber_distance",16},{"fibers",0}});
    fx["attached"].push_back({{"first_vertex",18},{"particles",8},{"guides",2},{"fibers",5},{"radius",.00003F}});
    const auto attached=load_hair(mixed);
    require(attached && attached->tressfx.attached_fibers()==13 && !attached->tressfx.history_vertices(),
            "expression-driven hair can render without simulated scalp hair");
    require(write_json(dir/"attached.naneasset.json",mixed),"write facial fixture");
    fx["attached"][1]["first_vertex"]=17;
    require(!load_hair(mixed),"reject overlapping facial strips");
    hair["tressfx"]["version"]=2;
    require(!load_hair(hair),"TressFX v2 requires attachment spans");
    hair["tressfx"]["bindings"]=Json::array({{{"first_vertex",0},{"vertex_count",18},{"guide",0}}});
    const Json bad_binding{{"first_vertex",18},{"vertex_count",19},{"guide",1}};
    for (const auto& [k,v]:bad_binding.items()) {
        auto invalid=hair;
        invalid["tressfx"]["bindings"][0][k]=v;
        require(!load_hair(invalid),"reject bad attachment "+k);
    }
    auto overlapping=hair;
    overlapping["tressfx"]["bindings"].push_back(hair["tressfx"]["bindings"][0]);
    require(!load_hair(overlapping),"attachments cannot share output vertices");
    const auto plait=load_hair(hair);
    require(plait && plait->tressfx.bindings.size()==1 && plait->tressfx.rest_begin()==0,
            "TressFX plait binding loads");
    hair["tressfx"]["fibers"]=6;
    require(!load_hair(hair),"old TressFX files cannot silently enable strand detail");
    hair["tressfx"].update(Json{{"version",3},{"particles",8},{"fiber_distance",16}});
    auto& bands=hair["tressfx"]["bindings"][0]["bands"];
    for (unsigned int i=0; i<3; ++i)
        bands.push_back({{"offset",i*6U},{"rows",2},{"stride",3}});
    const Json bad_ring{{"rows",1},{"stride",4},{"offset",5}};
    for (const auto& [k,v]:bad_ring.items()) {
        auto invalid=hair;
        invalid["tressfx"]["bindings"][0]["bands"][1][k]=v;
        require(!load_hair(invalid),"reject invalid plait ring "+k);
    }
    for (const Json& value : {Json::array(),Json::array({bands[0]}),Json(42)}) {
        auto invalid=hair;
        invalid["tressfx"]["bindings"][0]["bands"]=value;
        require(!load_hair(invalid),"reject incomplete plait surfaces");
    }
    const Json bad_fiber{{"fibers",33},{"fiber_radius",0},{"fiber_distance",21}};
    for (const auto& [k,v]:bad_fiber.items()) {
        auto invalid=hair;
        invalid["tressfx"][k]=v;
        require(!load_hair(invalid),"reject bad TressFX fiber parameter "+k);
    }
    const auto decorated=load_hair(hair);
    require(decorated && decorated->tressfx.fibers==6 && decorated->tressfx.guide_submesh==0 &&
            decorated->tressfx.fiber_strips()==4 && decorated->tressfx.fiber_count()==6 &&
            decorated->tressfx.history_vertices()==16U,"generated fibers use the strip material without extra history");
    auto crossed=hair;
    crossed["tressfx"]["contacts"]=dense["tressfx"]["contacts"];
    require(!load_hair(crossed),"reject a TressFX collider driven by a bound plait");
    require(bool(load_hair(hair)),"restore valid plait");
    const auto upload=nane::prepare_model_asset(asset_root,"hero/hair.naneasset.json");
    // Seven segments of the driver and one per lobe need independent
    // indices. Even full-width vertices must fit in a fresh staging arena.
    require(upload.model && upload.fiber_indices.size()==60 && upload.fiber_first_index==0,
            "TressFX draw stream must be prepared before upload");
    const auto bytes=upload.model->vertices.size()*sizeof(nane::CookedModelVertex)+
        (upload.model->indices.size()+upload.fiber_indices.size())*sizeof(std::uint32_t)+
        upload.model->skin_vertices.size()*sizeof(nane::CookedSkinVertex);
    require(upload.upload_bytes>=bytes+4*256U,"TressFX staging must include every aligned buffer");
    const auto reuse=nane::prepare_model_asset(asset_root,"hero/attached.naneasset.json");
    require(reuse.model && reuse.fiber_indices.empty() && reuse.fiber_first_index==0,
            "contiguous skinned facial hair reuses the LOD0 stream");

    skeleton.bones.push_back(nane::SkeletonBone{
        .name = "morph:raise", .parent_index = -1, .inverse_bind_matrix = glm::mat4(1.0F)});
    require(nane::write_cooked_skin_file(dir / "face.naneskin", skeleton, skin_vertices, skin_err),
            "write morph palette");
    Json face = metadata;
    face["skeleton"] = "face.naneskin";
    face["generate_lods"] = false;
    face["morphs"] = "face.nanemorph";
    require(write_json(dir / "face.naneasset.json", face), "write morph metadata");
    std::vector<std::byte> deltas;
    append_u32(deltas, 0x31524d4eU);
    append_u32(deltas, out_vertex_count);
    append_u32(deltas, 1U);
    append_u32(deltas, 2U);
    for (std::uint32_t v = 0U; v < out_vertex_count; ++v) {
        append_u32(deltas, 0x3e000000U); // Two half floats, X=0 and Y=1.5.
        append_u32(deltas, 0U);
        append_u32(deltas, 0U);
    }
    std::vector<std::uint8_t> payload;
    const auto load = [&] {
        require(write_bytes(dir / "face.nanemorph", deltas), "write morph deltas");
        return nane::load_model_with_morphs(asset_root, "hero/face.naneasset.json", {}, payload);
    };
    deltas[12] = std::byte{1};
    require(!load(), "a limb cannot serve as a morph control");
    deltas[12] = std::byte{2};
    deltas.back() = std::byte{0x7c};
    require(!load(), "infinite normal rejected");
    deltas.pop_back();
    require(!load(), "truncated targets rejected");
    deltas.push_back(std::byte{0});
    require(load() && payload.size() == deltas.size(), "valid targets loaded after malformed ones");
}

[[nodiscard]] nane::TransformRows make_rows(
    const glm::vec3 translation,
    const glm::vec3 scale = glm::vec3(1.0F)) noexcept {
    return nane::TransformRows{
        .x = glm::vec4(scale.x, 0.0F, 0.0F, translation.x),
        .y = glm::vec4(0.0F, scale.y, 0.0F, translation.y),
        .z = glm::vec4(0.0F, 0.0F, scale.z, translation.z),
    };
}

[[nodiscard]] std::uint64_t sum_green_dominance(
    const nane::ScreenshotCapture& shot,
    const std::uint32_t x0,
    const std::uint32_t y0,
    const std::uint32_t x1,
    const std::uint32_t y1) noexcept {
    std::uint64_t total = 0U;
    const std::uint32_t cx1 = std::min(x1, shot.width);
    const std::uint32_t cy1 = std::min(y1, shot.height);
    for (std::uint32_t y = y0; y < cy1; ++y) {
        for (std::uint32_t x = x0; x < cx1; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * shot.width + x) * 4U;
            const int r = static_cast<int>(shot.rgba[idx + 0U]);
            const int g = static_cast<int>(shot.rgba[idx + 1U]);
            const int b = static_cast<int>(shot.rgba[idx + 2U]);
            const int dom = g - std::max(r, b);
            if (dom > 12) {
                total += static_cast<std::uint64_t>(dom);
            }
        }
    }
    return total;
}

[[nodiscard]] std::uint64_t sum_red_dominance(
    const nane::ScreenshotCapture& shot,
    const std::uint32_t x0,
    const std::uint32_t y0,
    const std::uint32_t x1,
    const std::uint32_t y1) noexcept {
    std::uint64_t total = 0U;
    const std::uint32_t cx1 = std::min(x1, shot.width);
    const std::uint32_t cy1 = std::min(y1, shot.height);
    for (std::uint32_t y = y0; y < cy1; ++y) {
        for (std::uint32_t x = x0; x < cx1; ++x) {
            const std::size_t idx = (static_cast<std::size_t>(y) * shot.width + x) * 4U;
            const int r = static_cast<int>(shot.rgba[idx + 0U]);
            const int g = static_cast<int>(shot.rgba[idx + 1U]);
            const int b = static_cast<int>(shot.rgba[idx + 2U]);
            const int dom = r - std::max(g, b);
            if (dom > 12) {
                total += static_cast<std::uint64_t>(dom);
            }
        }
    }
    return total;
}

// Two near copies, one far copy and small, independently batched sections
// share the same asset. Exercise both frame slots and both LOD streams.
int run_hlod() {
    using namespace nane;
    TemporaryDirectory temp;
    const auto& root = temp.path();
    require(!root.empty(), "HLOD fixture directory");
    // With no authored ladder, simplify an interior grid. Open boundaries
    // and the placement-dependent material must remain pixel exact.
    constexpr unsigned width=16;
    std::vector<TestVertex> vertices;
    std::vector<unsigned> indices;
    for (unsigned y=0; y<=width; ++y) for (unsigned x=0; x<=width; ++x) {
        float u=float(x)/width, v=float(y)/width;
        vertices.push_back({{.8F*u-.4F,.8F*v-.4F,0},{0,0,1},{u,v},{1,0,0,1}});
        if (x<width && y<width) {
            const auto i=y*(width+1)+x, j=i+width+1;
            indices.insert(indices.end(),{i,i+1,j,j,i+1,j+1});
        }
    }
    const std::vector<TestSubmesh> parts{{0,indices.size(),0}};
    require(write_bytes(root/"panel.nanemesh",make_mesh_bytes(vertices,indices,parts)), "HLOD mesh");
    std::array<std::string,8> keys;
    std::array<SceneModelInstance,8> models;
    for (unsigned i = 0; i < models.size(); ++i) {
        const auto id = std::to_string(i);
        const auto mat = id + ".nanematerial.json";
        const auto key = id + ".naneasset.json";
        require(write_json(root/mat, {{"schema","nane.asset"},{"version",1},
            {"kind","material"},{"name",id},{"double_sided",true},{"textures",Json::object()},
            {"pbr",{{"base_color",{.1F*i,.9F-.1F*i,.3F,1.F}},{"metallic",0},{"roughness",.8F},{"ambient_occlusion",1}}}}),
            "HLOD material");
        const Json part{{"name",id},{"first_index",0},{"index_count",indices.size()},{"material_index",0},{"material",mat}};
        require(write_json(root/key, {{"schema","nane.asset"},{"version",1},{"kind","model"},
            {"name",id},{"mesh","panel.nanemesh"},{"generate_lods",false},{"materials",{mat}},
            {"submeshes",{part}},{"geometry",{{"vertex_count",vertices.size()},{"index_count",indices.size()},
                {"index_type","uint32"},{"primitive","triangles"},{"vertex_stride",cooked_mesh_vertex_stride}}}}),
            "HLOD model");
        keys[i] = key;
        models[i].asset_path = keys[i];
        models[i].id = {i+1,1};
        models[i].model_row_0.w = float(i % 4) - 1.5F;
        models[i].model_row_1.w = float(i / 4) - .5F;
    }
    SdlLifetime sdl;
    std::unique_ptr<SDL_Window,WindowDeleter> window(SDL_CreateWindow("Static HLOD",960,640,
        Renderer::window_flags()|SDL_WINDOW_HIDDEN));
    require(bool(window), SDL_GetError());
    Renderer renderer;
    renderer.initialize(window.get(),true,PresentPreference::immediate,RunMode::scene,64,64,
        {.method=AntiAliasingMethod::off},true,false,true,{.dynamic=false,.voxel_gi=false,.cycle=false},
        RenderFixture::none,ModelVertexFormat::packed,{},false,default_scene_draw_capacity,MeshShaderMode::off);
    if (!renderer.hlod_supported()) {
        renderer.shutdown();
        return 77;
    }
    require(renderer.set_depth_prepass(DepthPrepass::full),"HLOD full depth");
    VisibilitySettings settings{.occlusion=false,.lod=true,.dynamic_shadows=false,
        .backend=VisibilitySettings::Backend::gpu,.hlod_pixels=2048.F};
    renderer.set_visibility_settings(settings);
    std::string error;
    const SceneRenderView scene{.models=models,.revision=2,.diagnostic_hud=false};
    if (!renderer.update_editor_scene(scene,root,error)) throw std::runtime_error(error);
    const auto capture = [&](bool enabled, float pixels, bool binned, float shift = 0.F) {
        settings.hlod = enabled;
        settings.hlod_pixels = pixels;
        settings.coarse_front_to_back = binned;
        renderer.set_visibility_settings(settings);
        const auto view = glm::lookAt(glm::vec3(shift,0,5),glm::vec3(shift,0,0),glm::vec3(0,1,0));
        for (unsigned frame=0;frame<16;++frame) {
            SDL_PumpEvents();
            if (frame==5) require(renderer.request_screenshot(), "HLOD screenshot");
            FrameTimings timing{};
            if (!renderer.draw_frame(timing,view,nullptr)) continue;
            if (auto shot=renderer.take_completed_screenshot()) {
                require(bool(*shot),shot->error);
                const auto vis = renderer.visibility_statistics();
                std::cout << "HLOD " << enabled << " px " << pixels << " candidates " << vis.hlod_candidates
                    << " nodes " << vis.hlod_nodes << " sources " << vis.hlod_sources << " draws " << vis.hlod_draws
                    << " parents " << vis.hlod_parents << " triangles " << vis.triangles << " visible " << vis.visible << std::endl;
                require(shift > 10.F ? vis.visible == 0 :
                        shift ? vis.visible > 0 && vis.visible < models.size() : vis.visible == models.size(),
                        "HLOD source visibility");
                require(vis.triangles + vis.hlod_input_triangles == vis.visible * indices.size()/3 + vis.hlod_triangles,
                        "HLOD lost or doubled geometry");
                return std::pair{std::move(shot->rgba),vis};
            }
        }
        throw std::runtime_error("HLOD timeout");
    };
    const auto direct = capture(false,2048.F,false);
    const auto root_cut = capture(true,2048.F,false);
    require(!direct.second.hlod_active && root_cut.second.hlod_active &&
            root_cut.second.hlod_geometry_bytes && root_cut.second.hlod_frame_bytes, "HLOD activation and memory");
    require(root_cut.second.hlod_sources == 8 && root_cut.second.hlod_draws == 1 &&
            root_cut.second.hlod_parents == 1 && root_cut.second.hlod_nodes == 15, "HLOD hierarchy not used");
    require(root_cut.second.hlod_triangles < root_cut.second.hlod_input_triangles &&
            root_cut.second.triangles < direct.second.triangles, "HLOD must simplify the grid");
    require(root_cut.first == direct.first, "HLOD changed instance material or position");
    const auto near = capture(true,1.F,true);
    require(near.first == direct.first && !near.second.hlod_draws, "HLOD near representation");
    for (bool binned : {false,true}) {
        const auto hidden = capture(true,2048.F,binned,50.F);
        require(hidden.second.hlod_culled_sources == models.size() && !hidden.second.hlod_draws &&
                !hidden.second.hlod_sources && hidden.first == capture(false,2048.F,binned,50.F).first,
                "Offscreen branch must skip source classification and clear previous draws");
    }
    const auto partial = capture(true,2048.F,true,4.F);
    const auto clipped = capture(false,2048.F,true,4.F);
    require(partial.second.hlod_sources == clipped.second.visible && partial.second.hlod_draws == 1 &&
            partial.first == clipped.first, "partial visibility must retain only contributing surfaces");
    auto rows = TransformRows{models[0].model_row_0,models[0].model_row_1,models[0].model_row_2};
    rows.y.w -= .65F;
    require(renderer.set_runtime_transform(models[0].id,rows), "HLOD promote one member");
    const auto moved = capture(true,2048.F,true);
    require(moved.second.hlod_sources == 7 && moved.second.hlod_draws == 1 && moved.second.hlod_parents == 2,
            "HLOD motion affected unrelated groups");
    require(moved.first != direct.first && moved.first == capture(false,2048.F,true).first, "stale HLOD member");
    require(renderer.set_depth_prepass(DepthPrepass::off), "HLOD direct color");
    const auto color = capture(true,2048.F,false);
    require(color.second.hlod_sources == 7 && color.first == capture(false,2048.F,false).first,
            "HLOD direct color changed");
    renderer.shutdown();
    return 0;
}

int run_hybrid_lod() {
    using namespace nane;
    TemporaryDirectory temp;
    const auto& root = temp.path();
    require(!root.empty(), "hybrid fixture directory");
    std::vector<TestVertex> vertices;
    std::vector<unsigned> indices;
    std::vector<TestSubmesh> parts;
    Json names = Json::array();
    const auto panel = [&](unsigned width, float left, float bottom, float size) {
        const auto base = static_cast<unsigned>(vertices.size());
        for (unsigned y = 0; y <= width; ++y) for (unsigned x = 0; x <= width; ++x) {
            const auto u = float(x)/width, v = float(y)/width;
            vertices.push_back({{left+u*size,bottom+v*size,0}, {0,0,1}, {u,v}, {1,0,0,1}});
        }
        const auto count = 6U * width * width;
        parts.push_back({indices.size(),count,0});
        names.push_back({{"name",std::to_string(base)},{"first_index",indices.size()},
                         {"index_count",count},{"material_index",0},{"material","hybrid.nanematerial.json"}});
        for (unsigned y = 0; y < width; ++y) for (unsigned x = 0; x < width; ++x) {
            const auto a = base + y * (width + 1) + x;
            const auto b = a + width + 1;
            indices.insert(indices.end(), {a,a+1,b,b,a+1,b+1});
        }
    };
    constexpr unsigned side = 128, small = 8;
    panel(side,-.75F,-.75F,1.5F);
    for (unsigned i = 0; i < small; ++i) panel(1,-.75F + .19F*i, .8F, .15F);
    const std::string key = "hybrid.naneasset.json";
    require(write_json(root/"hybrid.nanematerial.json", {{"schema","nane.asset"},{"version",1},
        {"kind","material"},{"name","grid"},{"double_sided",true},{"textures",Json::object()},
        {"pbr",{{"base_color",{.8F,.2F,.4F,1.F}},{"metallic",0},{"roughness",.8F},{"ambient_occlusion",1}}}}),
        "hybrid material");
    require(write_bytes(root/"hybrid.nanemesh",make_mesh_bytes(vertices,indices,parts)), "hybrid mesh");
    require(write_json(root/key, {{"schema","nane.asset"},{"version",1},{"kind","model"},
        {"name","grid"},{"mesh","hybrid.nanemesh"},{"generate_lods",false},{"materials",{"hybrid.nanematerial.json"}},
        {"submeshes",names},{"geometry",{{"vertex_count",vertices.size()},{"index_count",indices.size()},
            {"index_type","uint32"},{"primitive","triangles"},{"vertex_stride",cooked_mesh_vertex_stride}}}}),
        "hybrid model");
    auto prepared = prepare_model_asset(root,key);
    require(prepared.model.has_value(),prepared.error);
    auto& model = *prepared.model;
    auto& fine = model.submeshes.front();
    const auto old_size = model.indices.size();
    fine.lod_first[1] = static_cast<unsigned>(old_size);
    fine.lod_count[1] = 6;
    fine.lod_error[1] = .04F;
    for (const auto& p : std::array{glm::vec2{0,0},glm::vec2{1,0},glm::vec2{0,1},
                                   glm::vec2{0,1},glm::vec2{1,0},glm::vec2{1,1}}) {
        const auto corner = std::ranges::find_if(model.vertices, [&](const auto& v) {
            return v.position[0] == p.x*1.5F-.75F && v.position[1] == p.y*1.5F-.75F;
        });
        require(corner != model.vertices.end(),"missing coarse corner");
        model.indices.push_back(static_cast<unsigned>(corner - model.vertices.begin()));
    }
    prepared.clusters = prepare_cluster_lod(model);
    prepared.upload_bytes += (model.indices.size() - old_size) * sizeof(unsigned);
    require(prepared.clusters.size() == parts.size() && prepared.clusters[0].size() > 64 &&
            prepared.clusters[1].empty(), "hybrid cook did not preserve mixed sections");

    SdlLifetime sdl;
    std::unique_ptr<SDL_Window,WindowDeleter> window(SDL_CreateWindow("Hybrid geometry",960,640,
        Renderer::window_flags()|SDL_WINDOW_HIDDEN));
    require(bool(window), SDL_GetError());
    const auto view = glm::lookAt(glm::vec3(0,0,4),glm::vec3(0),glm::vec3(0,1,0));
    std::array<SceneModelInstance,3> models;
    for (unsigned i = 0; i < models.size(); ++i) {
        models[i].id = {i+1,1};
        models[i].asset_path = key;
    }
    models[0].model_row_0.w = -1.F;
    models[1].model_row_0.w = 1.F;
    models[2].model_row_2.w = -100.F;
    Renderer renderer;
    renderer.initialize(window.get(),true,PresentPreference::immediate,RunMode::scene,64,64,
        {.method=AntiAliasingMethod::off},true,false,true,{.dynamic=false,.voxel_gi=false,.cycle=false},
        RenderFixture::none,ModelVertexFormat::packed,{},true,default_scene_draw_capacity,MeshShaderMode::off);
    if (!renderer.cluster_lod_supported()) {
        renderer.shutdown();
        return 77;
    }
    require(renderer.set_depth_prepass(DepthPrepass::full),"full prepass");
    std::string error;
    require(renderer.replace_editor_preview_model(prepared,error),error);
    const auto capture = [&](unsigned revision, bool ordered, bool lod, unsigned near_count,
                              float offset = 0.F, bool batched = true) {
        renderer.set_visibility_settings({.occlusion=false,.lod=lod,.dynamic_shadows=false,
            .backend=VisibilitySettings::Backend::gpu,.coarse_front_to_back=ordered});
        models[0].model_row_0.w = -1.F + offset;
        models[1].model_row_0.w = near_count == 2 ? 1.F : 1000.F;
        const SceneRenderView scene{.models=models,.revision=revision,.diagnostic_hud=false};
        if (!renderer.update_editor_scene(scene,root,error)) throw std::runtime_error(error);
        for (unsigned frame = 0; frame < 16; ++frame) {
            SDL_PumpEvents();
            if (frame == 6) require(renderer.request_screenshot(),"hybrid capture");
            FrameTimings timing{};
            auto camera = frame == 2 || frame == 3 ? glm::translate(view,glm::vec3(1000,0,0)) : view;
            if (!renderer.draw_frame(timing,camera,nullptr)) continue;
            if (auto shot = renderer.take_completed_screenshot()) {
                require(bool(*shot),shot->error);
                const auto vis = renderer.visibility_statistics();
                const auto batches = renderer.mesh_shader_stats();
                std::cout << "Hybrid near " << near_count << " LOD " << lod << " ordered " << ordered
                          << " groups " << vis.cluster_groups << " batched " << batches.static_groups
                          << " cut " << vis.clusters << " coarse " << vis.cluster_coarse_draws
                          << " triangles " << vis.triangles << " original " << vis.cluster_input_triangles
                          << " selected " << vis.cluster_triangles << " bytes " << vis.cluster_command_bytes << '\n';
                require(vis.cluster_groups == 1 && !vis.cluster_fallbacks &&
                        batches.static_groups == (batched ? 2 * (small + 1) : 0U) &&
                        batches.static_batches == (batched ? 2U : 0U), "mixed packet membership");
                require(renderer.coarse_depth_order_active() == ordered, "hybrid depth order");
                if (offset == 0.F) require(vis.visible == (near_count+1) * (small+1), "lost ordinary or hybrid instance");
                const unsigned expected = (vis.visible - near_count - 1) * 2;
                if (lod) {
                    require(vis.cluster_instances == near_count && vis.cluster_coarse_draws == 1 &&
                            vis.cluster_input_triangles == near_count * 2 * side * side &&
                            vis.cluster_triangles > 0 && vis.cluster_triangles < vis.cluster_input_triangles,
                            "hybrid must keep the far copy on ordinary LOD1");
                    require(vis.triangles == expected + vis.cluster_triangles + 2, "hybrid triangle accounting");
                } else {
                    require(!vis.cluster_instances && !vis.clusters &&
                            vis.triangles == expected + (near_count+1) * 2 * side * side, "disabled LOD must be exact");
                }
                return std::pair{std::move(shot->rgba),vis};
            }
        }
        throw std::runtime_error("hybrid capture timeout");
    };
    const auto full = capture(2,false,false,2);
    const auto pair = capture(3,false,true,2);
    const auto ordered = capture(4,true,true,2);
    const auto single = capture(5,true,true,1);
    require(pair.second.clusters == single.second.clusters && pair.second.cluster_triangles == 2*single.second.cluster_triangles &&
            pair.second.cluster_command_bytes == single.second.cluster_command_bytes, "repeated cuts must stay instanced");
    require(pair.first == ordered.first && !pair.first.empty(), "binned hybrid draw changed the image");
    require(full.first.size() == pair.first.size() && single.first != pair.first, "blank or stale hybrid frame");
    std::size_t changed = 0;
    for (std::size_t i = 0; i < pair.first.size(); i += 4)
        if (!std::equal(pair.first.begin()+i,pair.first.begin()+i+3,full.first.begin()+i)) ++changed;
    std::cout << "Hybrid changed pixels " << changed << '\n';
    require(changed < 64, "missing coverage on flat hybrid surface");

    // Force a cut spanning multiple 64-node tiles. One branch lacks a proxy
    // and the opposite branch must descend all the way to the original leaves.
    auto& tree = prepared.clusters[0];
    const auto right = tree[1].end;
    tree[1].index_count = 0;
    for (unsigned i = 0; i < tree.size(); ++i) {
        auto& n = tree[i];
        if (n.leaves > 1) n.center_error.w = i >= right || n.leaves > 4 ? 1.F : 0.F;
    }
    require(renderer.replace_editor_preview_model(prepared,error),error);
    const auto refined = capture(6,false,true,2);
    const auto refined_single = capture(7,true,true,1);
    require(refined.second.clusters > tree[right].leaves &&
            refined.second.cluster_leaves >= tree[right].leaves &&
            refined.second.clusters == refined_single.second.clusters &&
            refined.second.cluster_triangles == 2 * refined_single.second.cluster_triangles,
            "mixed tree must share one cut across repeated instances");
    require(refined.first == pair.first && refined_single.first == single.first,
            "mixed cluster cut changed planar coverage");
    renderer.set_vertical_fov_degrees(60.F);
    const auto clipped = capture(8,false,true,1,4.5F);
    require(clipped.second.clusters > 0 && clipped.second.clusters < refined_single.second.clusters,
            "partially offscreen mesh must only emit visible nodes");
    renderer.shutdown();

    // The same cut must work when a project has no companion shader or
    // batching is explicitly disabled. Exercise the direct multi-draw path.
    auto* env = SDL_GetEnvironment();
    require(SDL_SetEnvironmentVariable(env,"NANE_STATIC_BATCHES","0",true), SDL_GetError());
    renderer.initialize(window.get(),true,PresentPreference::immediate,RunMode::scene,64,64,
        {.method=AntiAliasingMethod::off},true,false,true,{.dynamic=false,.voxel_gi=false,.cycle=false},
        RenderFixture::none,ModelVertexFormat::packed,{},true,default_scene_draw_capacity,MeshShaderMode::off);
    require(renderer.set_depth_prepass(DepthPrepass::full),"direct full prepass");
    require(renderer.replace_editor_preview_model(prepared,error),error);
    renderer.set_vertical_fov_degrees(camera_vertical_fov);
    const auto direct = capture(9,true,true,2,0.F,false);
    require(direct.first == refined.first, "direct and mixed camera packets disagree");
    renderer.shutdown();
    return 0;
}

// Opt-in workload. Keep the number of sections independent of the number of
// instances, and keep the full surface on screen with no overlapping tiles.
int run_dense_batches() {
    using namespace nane;
    constexpr unsigned columns = 12, rows = 8, assets = 24;
    constexpr unsigned tiles_x = 32, tiles_y = 24, quads_x = 9, quads_y = 8;
    constexpr unsigned sections = tiles_x * tiles_y;
    constexpr unsigned vertices_per_section = (quads_x + 1) * (quads_y + 1);
    constexpr unsigned indices_per_section = 6 * quads_x * quads_y;
    constexpr unsigned instances = columns * rows * sections;
    constexpr std::uint64_t triangles = std::uint64_t{instances} * indices_per_section / 3;
    constexpr auto geometry_bytes = std::uint64_t{assets} * sections *
        (vertices_per_section * sizeof(PackedModelVertex) + indices_per_section * sizeof(std::uint32_t));
    static_assert((columns * rows) % assets == 0 && geometry_bytes > (64U << 20U) && triangles > 10'000'000);
    TemporaryDirectory temp;
    require(!temp.path().empty(), "dense batch fixture directory");
    std::vector<TestVertex> vertices;
    std::vector<unsigned> indices;
    std::vector<TestSubmesh> parts;
    Json names = Json::array();
    vertices.reserve(sections * vertices_per_section);
    indices.reserve(sections * indices_per_section);
    for (unsigned part = 0; part < sections; ++part) {
        const auto base = static_cast<unsigned>(vertices.size());
        for (unsigned y = 0; y <= quads_y; ++y) {
            for (unsigned x = 0; x <= quads_x; ++x) {
                const float u = float((part % tiles_x) * quads_x + x) / (tiles_x * quads_x);
                const float v = float((part / tiles_x) * quads_y + y) / (tiles_y * quads_y);
                vertices.push_back({{u - .5F,v - .5F,0}, {0,0,1}, {u,v}, {1,0,0,1}});
            }
        }
        parts.push_back({indices.size(),indices_per_section,0});
        names.push_back({{"name",std::to_string(part)},{"first_index",indices.size()},
                         {"index_count",indices_per_section},{"material_index",0},{"material","panel.nanematerial.json"}});
        for (unsigned y = 0; y < quads_y; ++y) {
            for (unsigned x = 0; x < quads_x; ++x) {
                const unsigned a = base + y * (quads_x + 1) + x;
                const unsigned b = a + quads_x + 1;
                indices.insert(indices.end(), {a,a+1,b,b,a+1,b+1});
            }
        }
    }
    const auto mesh = make_mesh_bytes(vertices, indices, parts);
    std::array<std::string,assets> paths;
    for (unsigned i = 0; i < assets; ++i) {
        const auto name = std::to_string(i);
        const auto dir = temp.path() / name;
        std::filesystem::create_directory(dir);
        paths[i] = name + "/panel.naneasset.json";
        const float tint = float(i+1)/assets;
        require(write_json(dir/"panel.nanematerial.json", {{"schema","nane.asset"},{"version",1},
            {"kind","material"},{"name",name},{"double_sided",true},{"textures",Json::object()},
            {"pbr",{{"base_color",{tint,1.F-tint,.4F,1.F}},{"metallic",0},{"roughness",.8F},{"ambient_occlusion",1}}}}),
            "dense material");
        require(write_bytes(dir/"panel.nanemesh",mesh), "dense mesh");
        require(write_json(temp.path()/paths[i], {{"schema","nane.asset"},{"version",1},{"kind","model"},
            {"name",name},{"mesh","panel.nanemesh"},{"generate_lods",false},{"materials",{"panel.nanematerial.json"}},
            {"submeshes",names},{"geometry",{{"vertex_count",vertices.size()},{"index_count",indices.size()},
                {"index_type","uint32"},{"primitive","triangles"},{"vertex_stride",cooked_mesh_vertex_stride}}}}),
            "dense model");
    }
    // Cross both the packed/unpacked histogram boundary and bit 16 of
    // the command index. Vary distance without changing projected tile size.
    constexpr std::array<unsigned,assets> copies{1,2,15,16,17,2,2,2,2,2,2,2,2,2,2,2,2,3,3,3,3,3,3,3};
    std::array<SceneModelInstance,columns*rows> models;
    constexpr float step = 3.6F / rows;
    unsigned instance = 0;
    for (unsigned asset = 0; asset < assets; ++asset) {
        for (unsigned copy = 0; copy < copies[asset]; ++copy, ++instance) {
            require(instance < models.size(), "too many dense copies");
            auto& model = models[instance];
            model.id = {instance+1,1};
            model.asset_path = paths[asset];
            const float scale = .25F * float(1U << (instance % 7));
            model.model_row_0.x = model.model_row_1.y = step * .98F * scale;
            model.model_row_0.w = (float(instance%columns) + .5F - .5F * columns) * step * scale;
            model.model_row_1.w = (float(instance/columns) + .5F - .5F * rows) * step * scale;
            model.model_row_2.w = 4.F * (1.F - scale);
        }
    }
    require(instance == models.size(), "missing dense copies");
    const SceneRenderView scene{.models=models,.revision=2,.diagnostic_hud=false};
    const std::array<std::string,2> layers{"red/pane.naneasset.json","blue/pane.naneasset.json"};
    for (unsigned index = 0; index < layers.size(); ++index) {
        const auto path = temp.path()/layers[index];
        const auto dir = path.parent_path();
        std::filesystem::create_directory(dir);
        const auto tint = float(index);
        require(write_json(dir/"pane.nanematerial.json", {{"schema","nane.asset"},{"version",1},
            {"kind","material"},{"name","film"},{"alpha_mode","blend"},{"double_sided",true},{"textures",Json::object()},
            {"pbr",{{"base_color",{1.F-tint,.05F,tint,.5F}},{"metallic",0},{"roughness",.8F},{"ambient_occlusion",1}}}}),
            "transparent material");
        const std::array<TestVertex,4> pane{{
            {{-1,-1,0},{0,0,1},{0,0},{1,0,0,1}}, {{1,-1,0},{0,0,1},{1,0},{1,0,0,1}},
            {{-1,1,0},{0,0,1},{0,1},{1,0,0,1}}, {{1,1,0},{0,0,1},{1,1},{1,0,0,1}}}};
        require(write_bytes(dir/"pane.nanemesh",make_mesh_bytes(pane,std::array{0U,1U,2U,2U,1U,3U},
            std::array{TestSubmesh{0,6,0}})), "transparent mesh");
        require(write_json(path, {{"schema","nane.asset"},{"version",1},{"kind","model"},
            {"name","pane"},{"mesh","pane.nanemesh"},{"generate_lods",false},{"materials",{"pane.nanematerial.json"}},
            {"submeshes",Json::array({{{"name","pane"},{"first_index",0},{"index_count",6},
                {"material_index",0},{"material","pane.nanematerial.json"}}})},
            {"geometry",{{"vertex_count",4},{"index_count",6},{"index_type","uint32"},
                {"primitive","triangles"},{"vertex_stride",cooked_mesh_vertex_stride}}}}), "transparent model");
    }
    SdlLifetime sdl;
    std::unique_ptr<SDL_Window,WindowDeleter> window(SDL_CreateWindow("Dense geometry",960,640,
        Renderer::window_flags()|SDL_WINDOW_HIDDEN));
    require(bool(window), SDL_GetError());
    const auto view = glm::lookAt(glm::vec3(0,0,4),glm::vec3(0),glm::vec3(0,1,0));
    struct Capture { std::vector<std::uint8_t> rgba; MeshShaderStats stats; };
    const auto render = [&](bool batch) {
        auto* env = SDL_GetEnvironment();
        require(batch ? SDL_UnsetEnvironmentVariable(env,"NANE_STATIC_BATCHES")
                      : SDL_SetEnvironmentVariable(env,"NANE_STATIC_BATCHES","0",true), SDL_GetError());
        Renderer renderer;
        renderer.initialize(window.get(),true,PresentPreference::immediate,RunMode::scene,64,64,
            {.method=AntiAliasingMethod::off},true,false,true,{.dynamic=false,.voxel_gi=false,.cycle=false},
            RenderFixture::none,ModelVertexFormat::packed,{},false,default_scene_draw_capacity,MeshShaderMode::off);
        require(renderer.set_depth_prepass(DepthPrepass::off), "disable dense depth prepass");
        std::string error;
        if (!renderer.update_editor_scene(scene,temp.path(),error)) throw std::runtime_error(error);
        const auto capture_view = [&](bool ordered) {
            renderer.set_visibility_settings({.occlusion=false,.lod=false,.dynamic_shadows=false,
                .backend=VisibilitySettings::Backend::gpu,.coarse_front_to_back=ordered});
            Capture capture{};
            for (unsigned frame = 0; frame < 16; ++frame) {
                SDL_PumpEvents();
                if (frame == 5) require(renderer.request_screenshot(), "dense capture request");
                FrameTimings timing{};
                // Both frame slots must discard previous counts when the camera
                // leaves the model set and when it returns.
                const auto camera = frame == 1 || frame == 2
                    ? glm::translate(view,glm::vec3(1000.F,0,0)) : view;
                if (!renderer.draw_frame(timing,camera,nullptr)) continue;
                if (auto shot = renderer.take_completed_screenshot()) {
                    require(bool(*shot),shot->error);
                    capture.rgba = std::move(shot->rgba);
                    capture.stats = renderer.mesh_shader_stats();
                    break;
                }
            }
            const auto vis = renderer.visibility_statistics();
            require(renderer.coarse_depth_order_active() == ordered, "requested depth order was disabled");
            std::cout << "Dense " << (batch ? "auto" : "direct") << " ordered " << ordered
                      << " geometry_bytes " << geometry_bytes
                      << " groups " << vis.model_groups << " visible " << vis.visible << " triangles " << vis.triangles
                      << " grouped " << capture.stats.static_groups << " batches " << capture.stats.static_batches << '\n';
            require(vis.model_groups == assets * sections && vis.visible == instances &&
                    vis.triangles == triangles, "dense geometry lost sections or instances");
            require(!capture.rgba.empty(), "dense capture timeout");
            std::size_t covered = 0;
            for (std::size_t i = 0; i < capture.rgba.size(); i += 4) {
                if (!std::equal(capture.rgba.begin(), capture.rgba.begin()+3, capture.rgba.begin()+i)) ++covered;
            }
            require(covered > capture.rgba.size()/16, "empty dense image");
            return capture;
        };
        const auto capture = capture_view(false);
        if (batch) {
            require(capture_view(true).rgba == capture.rgba, "coarse depth order changed the image");
            require(capture_view(false).rgba == capture.rgba, "stale counters after depth order toggle");
            // A blue pane lies between two red instances of the same mesh.
            // Adding offscreen opaque sections must preserve the blend order.
            const auto compose = [&](bool background, float blue_z, unsigned revision) {
                std::vector<SceneModelInstance> panels(background ? 9U : 3U);
                for (unsigned j = 0; j < panels.size(); ++j) {
                    panels[j].id = {j+1,1};
                    if (j < 3) {
                        panels[j].asset_path = layers[j % 2];
                        panels[j].model_row_2.w = j == 1 ? blue_z : float(j) - 1.F;
                    } else {
                        panels[j].asset_path = paths[j - 3];
                        panels[j].model_row_0.w = 1000.F;
                    }
                }
                const SceneRenderView overlay{.models=panels,.revision=revision,.diagnostic_hud=false};
                if (!renderer.update_editor_scene(overlay,temp.path(),error)) throw std::runtime_error(error);
                for (unsigned frame = 0; frame < 16; ++frame) {
                    SDL_PumpEvents();
                    if (frame == 4) require(renderer.request_screenshot(), "transparent capture request");
                    FrameTimings timing{};
                    if (!renderer.draw_frame(timing,view,nullptr)) continue;
                    if (auto shot = renderer.take_completed_screenshot()) {
                        require(bool(*shot),shot->error);
                        std::cout << "Overlay groups " << renderer.visibility_statistics().model_groups << '\n';
                        return std::move(shot->rgba);
                    }
                }
                throw std::runtime_error("transparent capture timeout");
            };
            const auto layered = compose(false,0.F,3);
            const auto in_front = compose(false,1.5F,4);
            const auto size = renderer.surface_extent();
            const auto middle = 4ULL * (std::size_t{size.height/2} * size.width + size.width/2);
            require(middle + 3 <= layered.size() && layered.size() == in_front.size() &&
                    !std::equal(layered.begin()+middle,layered.begin()+middle+3,in_front.begin()+middle),
                    "layers must affect the center pixel");
            require(compose(true,0.F,5) == layered, "opaque scene size changed the blend order");
        }
        renderer.shutdown();
        return capture;
    };
    const auto direct = render(false);
    const auto compact = render(true);
    if (!compact.stats.static_groups) return 77;
    require(!direct.stats.static_groups && compact.stats.static_groups == assets * sections &&
            compact.stats.static_batches > 256, "all dense sections should use packets");
    require(direct.rgba == compact.rgba, "dense batching changed the image");
    std::cout << "Dense matching RGBA bytes " << direct.rgba.size() << '\n';
    return 0;
}

// An optional profile project must contain the SDK's compiled diagnostic
// fragments. Use the real model loader and keep the final material at center.
int run_material_pages(const std::filesystem::path& profile_assets, bool hlod = false) {
    using namespace nane;
    constexpr unsigned columns = 65, rows = 64, count = columns * rows;
    constexpr unsigned center = rows / 2 * columns + columns / 2;
    constexpr unsigned width = 640, height = 640;
    TemporaryDirectory temp;
    require(!temp.path().empty(), "material page fixture directory");
    const auto& root = temp.path();
    const auto image = [&](const char* name, std::array<std::uint8_t,4> pixel) {
        const auto png = encode_png_rgba(pixel,1,1);
        require(png && write_bytes(root/name,std::as_bytes(std::span{png.bytes})), "page source");
    };
    image("red.png",{240,12,10,255});
    image("green.png",{8,240,10,255});
    std::vector<TestVertex> vertices;
    std::vector<unsigned> indices;
    std::vector<TestSubmesh> parts;
    Json materials = Json::array(), sections = Json::array();
    std::string last;
    for (unsigned i = 0; i < count; ++i) {
        const auto id = std::to_string(i);
        last = id + ".nanetexture.json";
        const auto name = id + ".nanematerial.json";
        require(write_json(root/last,{{"schema","nane.asset"},{"version",1},{"kind","texture"},
            {"name",id},{"source",i+1==count ? "green.png" : "red.png"},{"usage","base_color"},
            {"color_space","srgb"},{"decode","deferred"}}), "page texture");
        require(write_json(root/name,{{"schema","nane.asset"},{"version",1},{"kind","material"},
            {"name",id},{"double_sided",true},{"textures",{{"base_color",last}}},
            {"pbr",{{"base_color",{1,1,1,1}},{"metallic",0},{"roughness",.8F},{"ambient_occlusion",1}}}}),
            "page material");
        materials.push_back(name);
        sections.push_back({{"name",id},{"first_index",indices.size()},{"index_count",6},
                            {"material_index",i},{"material",name}});
        parts.push_back({indices.size(),6,i});
        const auto cell = (i + center + 1U) % count;
        const auto base = static_cast<unsigned>(vertices.size());
        for (unsigned corner = 0; corner < 4; ++corner) {
            const float u = float(corner & 1U), v = float(corner >> 1U);
            const float x = float(cell % columns) - float(columns/2) + .98F * (u - .5F);
            const float y = float(cell / columns) - float(rows/2) + .98F * (v - .5F);
            vertices.push_back({{x*.055F,y*.055F,0},{0,0,1},{u,v},{1,0,0,1}});
        }
        indices.insert(indices.end(),{base,base+1,base+2,base+2,base+1,base+3});
    }
    const std::string model_path = "pages.naneasset.json";
    require(write_bytes(root/"pages.nanemesh",make_mesh_bytes(vertices,indices,parts)), "page mesh");
    require(write_json(root/model_path, {{"schema","nane.asset"},{"version",1},{"kind","model"},
        {"name","pages"},{"mesh","pages.nanemesh"},{"generate_lods",false},{"materials",materials},
        {"submeshes",sections},{"geometry",{{"vertex_count",vertices.size()},{"index_count",indices.size()},
            {"index_type","uint32"},{"primitive","triangles"},{"vertex_stride",cooked_mesh_vertex_stride}}}}),
        "page model");
    const auto prepared = prepare_model_asset(root,model_path);
    require(prepared.model.has_value(), prepared.error);
    require(prepared.model->submeshes.size() == count && prepared.textures.size() == count,
            "model loader dropped page materials");
    const auto mount = profile_assets.empty() ? nullptr : AssetVfs::legacy(root);
    SdlLifetime sdl;
    std::unique_ptr<SDL_Window,WindowDeleter> window(SDL_CreateWindow("Material pages",width,height,
        Renderer::window_flags()|SDL_WINDOW_HIDDEN));
    require(bool(window), SDL_GetError());
    const auto view = glm::lookAt(glm::vec3(0,0,4),glm::vec3(0),glm::vec3(0,1,0));
    std::array<SceneModelInstance,1> models;
    models[0].asset_path = model_path;
    models[0].id = {1,1};
    const SceneRenderView scene{.models=models,.revision=2,.diagnostic_hud=false};
    const auto render = [&](bool batch) {
        auto* env = SDL_GetEnvironment();
        require(SDL_SetEnvironmentVariable(env,"NANE_STATIC_BATCHES",batch ? "1" : "0",true), SDL_GetError());
        if (mount) require(SDL_SetEnvironmentVariable(env,"NANE_PROFILE_MIPS","1",true), SDL_GetError());
        Renderer renderer;
        renderer.initialize(window.get(),true,PresentPreference::immediate,RunMode::scene,64,64,
            {.method=AntiAliasingMethod::off},true,false,true,{.dynamic=false,.voxel_gi=false,.cycle=false},
            RenderFixture::none,ModelVertexFormat::packed,{},false,default_scene_draw_capacity,MeshShaderMode::off,
            {},std::nullopt,profile_assets);
        require(renderer.set_depth_prepass(DepthPrepass::off), "page depth");
        renderer.set_visibility_settings({.occlusion=false,.lod=hlod,.dynamic_shadows=false,
            .backend=VisibilitySettings::Backend::gpu,.coarse_front_to_back=batch,.hlod_pixels=hlod ? 2048.F : 0.F});
        std::string error;
        require(renderer.replace_editor_preview_model(prepared,error), error);
        require(renderer.update_editor_scene(scene,root,error), error);
        require(renderer.resident_editor_texture_count() == count && renderer.resident_material_binding_count() == count,
                "material or texture slot loss");
        std::vector<std::uint8_t> pixels;
        renderer.begin_content_profile();
        for (unsigned i = 0; i < 14; ++i) {
            SDL_PumpEvents();
            if (i == 5) require(renderer.request_screenshot(), "page capture");
            if (i == 8) renderer.freeze_content_profile();
            FrameTimings timing{};
            if (renderer.draw_frame(timing,view,nullptr)) {
                if (auto shot = renderer.take_completed_screenshot()) {
                    require(bool(*shot),shot->error);
                    pixels = std::move(shot->rgba);
                }
            }
        }
        constexpr std::size_t middle = (height / 2U * width + width / 2U) * 4U;
        require(pixels.size() == width * height * 4U && pixels[middle+1] > pixels[middle] + 20,
                "last texture is not green at the center");
        const auto stats = renderer.mesh_shader_stats();
        std::cout << "Material pages " << (batch ? "indexed" : "direct") << " textures "
                  << renderer.resident_editor_texture_count() << " materials " << renderer.resident_material_binding_count()
                  << " groups " << stats.static_groups << " batches " << stats.static_batches
                  << " center " << int(pixels[middle]) << ',' << int(pixels[middle+1]) << ',' << int(pixels[middle+2]) << '\n';
        require(stats.static_groups == (batch ? count : 0U), "commands missing from material pages");
        if (hlod && batch) {
            const auto& v = renderer.visibility_statistics();
            std::cout << "HLOD material pages " << v.hlod_sources << " -> " << v.hlod_draws << std::endl;
            require(v.hlod_sources == count && v.hlod_draws > 1 && v.hlod_draws < v.hlod_sources &&
                v.hlod_triangles == 2U * count, "missing HLOD material pages");
        }
        if (mount) {
            const auto coverage = renderer.confirm_content(*mount);
            std::cout << "Reported LOD0 " << coverage.lod_draws[0] << " ordered "
                      << renderer.coarse_depth_order_active() << '\n';
            require(coverage.lod_draws[0] == count && renderer.coarse_depth_order_active() == batch,
                    "incomplete camera LOD masks");
            const auto found = coverage.texture_levels.find(last);
            const auto sampled = std::ranges::count_if(coverage.texture_levels,[](const auto& p){return p.second & 1U;});
            std::cout << "Material mip samples " << sampled << " of " << count << '\n';
            require(found != coverage.texture_levels.end() && (found->second & 1U) && sampled == count,
                    "feedback missing from high material slots");
        }
        renderer.shutdown();
        return pixels;
    };
    const auto direct = render(false);
    require(render(true) == direct, "descriptor page changed color");
    std::cout << "Material pages matching RGBA bytes " << direct.size() << '\n';
    return 0;
}

int run_surface_batches(const std::filesystem::path& shaders) {
    using namespace nane;
    TemporaryDirectory temp;
    require(!temp.path().empty(), "surface batch fixture directory");
    // Two instances per mesh. Exercise identical bindings, different layers,
    // different textures and more unique bindings than fit on a descriptor page.
    std::array<std::vector<std::string>, 4> paths;
    const std::array<TestVertex, 4> vertices{{
        {{-.45F,-.45F,0}, {0,0,1}, {0,0}, {1,0,0,1}}, {{.45F,-.45F,0}, {0,0,1}, {1,0}, {1,0,0,1}},
        {{-.45F,.45F,0}, {0,0,1}, {0,1}, {1,0,0,1}}, {{.45F,.45F,0}, {0,0,1}, {1,1}, {1,0,0,1}}}};
    const auto mesh = make_mesh_bytes(vertices, std::array{0U,1U,2U,2U,1U,3U}, std::array{TestSubmesh{0,6,0}});
    for (unsigned kind = 0; kind < paths.size(); ++kind) {
        paths[kind].resize(kind == 3 ? 324U : 4U);
        for (unsigned i = 0; i < paths[kind].size(); ++i) {
            const auto name = std::to_string(kind) + "_" + std::to_string(i);
            const auto dir = temp.path() / name;
            std::filesystem::create_directory(dir);
            paths[kind][i] = name + "/panel.naneasset.json";
            Json material{{"schema","nane.asset"},{"version",1},{"kind","material"},{"name",name},
                {"double_sided",true},{"surface_layer",kind == 0 ? 1U : i%4},{"textures",Json::object()},
                {"pbr",{{"base_color",{.95F,.95F,.95F,1.F}},{"metallic",0},{"roughness",.8F},{"ambient_occlusion",1}}}};
            if (kind >= 2) {
                const auto c = static_cast<std::uint8_t>(48 + (48 * i) % 199);
                const auto g = static_cast<std::uint8_t>(32 + (i / 199) * 192);
                const auto png = encode_png_rgba(std::array<std::uint8_t,4>{c,g,c,255},1,1);
                require(png && write_bytes(dir/"map.png",std::as_bytes(std::span{png.bytes})), "batch texture");
                require(write_json(dir/"map.nanetexture.json", {{"schema","nane.asset"},{"version",1},
                    {"kind","texture"},{"name",name},{"source","map.png"},{"usage","base_color"},
                    {"color_space","srgb"},{"decode","deferred"}}), "batch texture metadata");
                material["textures"]["base_color"] = "map.nanetexture.json";
            }
            require(write_json(dir/"panel.nanematerial.json", material), "batch material");
            require(write_bytes(dir/"panel.nanemesh", mesh), "batch mesh");
            require(write_json(temp.path()/paths[kind][i], {{"schema","nane.asset"},{"version",1},
                {"kind","model"},{"name",name},{"mesh","panel.nanemesh"},{"materials",{"panel.nanematerial.json"}},
                {"submeshes",Json::array({{{"name","panel"},{"first_index",0},{"index_count",6},
                    {"material_index",0},{"material","panel.nanematerial.json"}}})},
                {"geometry",{{"vertex_count",4},{"index_count",6},{"index_type","uint32"},
                    {"primitive","triangles"},{"vertex_stride",cooked_mesh_vertex_stride}}}}), "batch asset");
        }
    }
    std::uint32_t hero_vertices = 0;
    write_skinned_hero_asset(temp.path(),hero_vertices);
    SdlLifetime sdl;
    std::unique_ptr<SDL_Window,WindowDeleter> window(SDL_CreateWindow("Surface batches",480,320,
        Renderer::window_flags()|SDL_WINDOW_HIDDEN));
    require(bool(window), SDL_GetError());
    struct Result {
        std::vector<std::uint8_t> pixels;
        MeshShaderStats stats;
        std::vector<std::uint8_t> promoted;
        LightingStatistics light{};
        std::vector<std::uint8_t> moving_view;
    };
    const auto render = [&](const std::filesystem::path& family, const char* mode, bool streamed = false) {
        auto* env = SDL_GetEnvironment();
        require(mode ? SDL_SetEnvironmentVariable(env,"NANE_STATIC_BATCHES",mode,true)
                     : SDL_UnsetEnvironmentVariable(env,"NANE_STATIC_BATCHES"), SDL_GetError());
        const bool check_feedback = mode && std::string_view(mode) == "geometry";
        if (check_feedback)
            require(SDL_SetEnvironmentVariable(env, "NANE_PROFILE_CONTENT", "1", true), SDL_GetError());
        Renderer renderer;
        renderer.initialize(window.get(),true,PresentPreference::immediate,RunMode::scene,64,64,
            {.method=AntiAliasingMethod::off},true,false,true,{.dynamic=true,.voxel_gi=false,.cycle=false,.hour=15.0},
            RenderFixture::none,ModelVertexFormat::packed,{},false,default_scene_draw_capacity,MeshShaderMode::off,family);
        const bool compact = !mode || std::string_view(mode) != "0";
        renderer.set_visibility_settings({.backend=VisibilitySettings::Backend::gpu, .compact_depth=compact});
        require(renderer.set_depth_prepass(DepthPrepass::off), "disable depth prepass");
        renderer.set_lighting_paused(true);
        const auto view = glm::lookAt(glm::vec3(0,0,4),glm::vec3(0),glm::vec3(0,1,0));
        std::array<Result,4> results;
        if (streamed) renderer.enable_async_assets();
        for (unsigned k = streamed ? 3U : 0U; k < paths.size(); ++k) {
            std::vector<SceneModelInstance> models(2 * paths[k].size());
            const unsigned columns = k == 3 ? 36 : 4;
            const float step = 4.F / float(columns);
            for (unsigned i = 0; i < models.size(); ++i) {
                models[i].asset_path = paths[k][i % paths[k].size()];
                models[i].id = {i+1,1};
                models[i].model_row_0.x = models[i].model_row_1.y = step;
                models[i].model_row_0.w = (float(i%columns) + .5F) * step - 2.F;
                models[i].model_row_1.w = (float(i/columns) + .5F - .5F * float(models.size()/columns)) * step;
            }
            SceneRenderView scene{.models=models,.revision=k+2,.sky_visible=true,.sun_visible=true,.diagnostic_hud=false};
            std::string error;
            if (streamed) {
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                unsigned published = 0;
                bool loaded = renderer.update_editor_scene(scene,temp.path(),error);
                require(!loaded && error.empty() && renderer.assets_pending(), "queue surface models");
                while (renderer.assets_pending() && std::chrono::steady_clock::now() < deadline) {
                    SDL_PumpEvents();
                    if (renderer.poll_assets()) {
                        ++published;
                        loaded = renderer.update_editor_scene(scene,temp.path(),error);
                        require(error.empty(),error);
                    }
                    FrameTimings timing{};
                    static_cast<void>(renderer.draw_frame(timing,view,nullptr));
                }
                require(loaded && !renderer.assets_pending() && published > 0, "streamed models complete");
                std::cout << "Streamed " << paths[k].size() << " models in " << published << " publications\n";
            } else if (!renderer.update_editor_scene(scene,temp.path(),error)) {
                throw std::runtime_error(error);
            }
            bool compact_sun = false;
            for (unsigned n = 0; n < 20; ++n) {
                SDL_PumpEvents();
                if (n == 6) require(renderer.request_screenshot(), "batch capture request");
                FrameTimings timing{};
                if (!renderer.draw_frame(timing,view,nullptr)) continue;
                compact_sun |= renderer.mesh_shader_stats().depth.sun_batches != 0;
                if (auto shot = renderer.take_completed_screenshot()) {
                    require(bool(*shot),shot->error);
                    results[k] = {std::move(shot->rgba),renderer.mesh_shader_stats()};
                    break;
                }
            }
            require(!results[k].pixels.empty(), "batch capture timeout");
            if (k == 3) {
                require(renderer.set_depth_prepass(DepthPrepass::full), "enable position-only prepass");
                bool compared = false;
                for (unsigned n = 0; n < 16 && !compared; ++n) {
                    SDL_PumpEvents();
                    if (n == 3) require(renderer.request_screenshot(), "position depth capture request");
                    FrameTimings timing{};
                    if (!renderer.draw_frame(timing, view, nullptr)) continue;
                    if (auto shot = renderer.take_completed_screenshot()) {
                        require(bool(*shot), shot->error);
                        require(shot->rgba == results[k].pixels, "depth equality changed opaque color");
                        compared = true;
                    }
                }
                require(compared, "position depth capture timeout");
                const auto depth = renderer.mesh_shader_stats().depth;
                std::cout << "Depth stream " << depth.models << " models " << depth.bytes << " bytes "
                          << depth.camera_groups << " camera groups " << depth.camera_batches
                          << " camera packets, sun packets " << compact_sun << '\n';
                if (!compact)
                    require(!depth.bytes && !depth.camera_groups && !compact_sun, "shared mode has no compact streams");
                if (family.empty() && renderer.mesh_shader_stats().static_batches) {
                    require(depth.models && depth.bytes && depth.camera_batches && depth.camera_groups,
                            "camera packets did not bind welded depth geometry");
                    if (renderer.lighting_statistics().shadow_batch_calls)
                        require(compact_sun, "sun packets did not bind welded depth geometry");
                }
                if (compact && compact_sun && family.empty()) {
                    auto settings = renderer.visibility_settings();
                    for (bool enabled : {false, true}) {
                        settings.compact_depth = enabled;
                        renderer.set_visibility_settings(settings);
                        bool sun_selected = false;
                        for (unsigned frame = 0; frame < 4; ++frame) {
                            FrameTimings timing{};
                            if (!renderer.draw_frame(timing, view, nullptr)) continue;
                            sun_selected |= renderer.mesh_shader_stats().depth.sun_batches != 0;
                        }
                        require(sun_selected == enabled, "resident sun packet switch");
                        require(bool(renderer.mesh_shader_stats().depth.camera_batches) == enabled,
                                "resident camera packet switch");
                        require(!renderer.editor_scene_needs_sync(), "a packet switch cannot rebuild the scene");
                    }
                }
                // Both referenced groups have two instances. One motion promotes
                // both instances and must leave all the other buildings cached.
                const auto move = [&](unsigned index, float z) {
                    const auto& m = models[index];
                    auto rows = TransformRows{m.model_row_0, m.model_row_1, m.model_row_2};
                    rows.z.w = z;
                    require(renderer.set_runtime_transform(m.id, rows), "promote a sun packet member");
                };
                for (unsigned n = 0; n < 18; ++n) {
                    SDL_PumpEvents();
                    if (n < 10) move(0, .15F + .06F * float(n));
                    if (n == 5) move(64, .3F);
                    if (n == 11) require(renderer.request_screenshot(), "cache capture request");
                    FrameTimings timing{};
                    if (!renderer.draw_frame(timing,view,nullptr)) continue;
                    if (auto shot = renderer.take_completed_screenshot()) {
                        require(bool(*shot), shot->error);
                        results[k].promoted = std::move(shot->rgba);
                        break;
                    }
                }
                require(!results[k].promoted.empty() && results[k].promoted != results[k].pixels,
                        "two moving groups change the image");
                const auto& light = renderer.lighting_statistics();
                results[k].light = light;
                std::cout << "Sun groups " << light.shadow_work_groups << "/" << light.shadow_scene_groups
                          << " sources " << light.shadow_work_sources << "/" << light.shadow_scene_sources
                          << " compact " << light.shadow_compact_updates << " batches " << light.shadow_batch_calls << '\n';
                if (light.shadow_compact_updates) {
                    require(light.shadow_work_groups == 4 && light.shadow_work_sources == 4 &&
                            light.shadow_scene_groups == paths[k].size() + 2 && light.shadow_scene_sources == models.size(),
                            "sun cache keeps two moving groups plus the builtin slots");
                }
            }
            if (k == 3 && !streamed && mode && family.filename() == "full") {
                // The animated scene builds Hi-Z between stationary and moving
                // depth. Exercise the split on every frame, including a head
                // promotion, without a visible skeleton changing the picture.
                auto& actor = models.emplace_back();
                actor.id = {static_cast<unsigned>(models.size()),1};
                actor.model_row_0.w = 500.F;
                actor.asset_path = "hero/hero.naneasset.json";
                scene.models = models;
                ++scene.revision;
                require(renderer.update_editor_scene(scene,temp.path(),error),error);
                renderer.set_skinned_model_pose(actor.id,actor.asset_path,
                    std::array<glm::mat4,2>{glm::mat4(1.F),glm::mat4(1.F)});
                require(renderer.skinning_active_node_count() == 1, "animated depth fixture");
                unsigned before = 0, after = 0, dispatches = 0;
                for (unsigned n = 0; n < 18; ++n) {
                    SDL_PumpEvents();
                    if (n == 5) {
                        const auto& m = models.front();
                        auto rows = TransformRows{m.model_row_0,m.model_row_1,m.model_row_2};
                        rows.z.w = 1.F;
                        require(renderer.set_runtime_transform(m.id,rows), "move a depth packet member");
                    }
                    if (n == 9) require(renderer.request_screenshot(), "moving camera capture");
                    FrameTimings timing{};
                    const auto camera = glm::translate(view,glm::vec3(-.005F*float(n),0,0));
                    if (!renderer.draw_frame(timing,camera,nullptr)) continue;
                    const auto stats = renderer.mesh_shader_stats();
                    dispatches += stats.hiz_dispatches;
                    if (n == 4) before = stats.static_groups;
                    if (n == 9) after = stats.static_groups;
                    if (auto shot = renderer.take_completed_screenshot()) {
                        require(bool(*shot), shot->error);
                        results[k].moving_view = std::move(shot->rgba);
                        break;
                    }
                }
                std::cout << "Moving view " << mode << " Hi-Z " << dispatches << " before "
                          << before << " promoted " << after << '\n';
                require(!results[k].moving_view.empty(), "missing moving view");
                if (mode[0] != '0' && dispatches) {
                    const auto expected = paths[k].size() + results[k].stats.static_groups;
                    require(before == expected && after >= before - 64 && after <= before,
                            "split depth discarded unaffected packets");
                }
            }
            if (streamed) {
                constexpr std::size_t compact_bytes = 4 * PreparedDepthGeometry::stride + 6 * sizeof(std::uint16_t);
                constexpr std::size_t panel_bytes = sizeof(PackedModelVertex)*4 + sizeof(std::uint32_t)*6 + compact_bytes;
                const auto bytes = renderer.editor_model_gpu_bytes();
                require(renderer.mesh_shader_stats().depth.bytes == paths[k].size()*compact_bytes,
                        "streaming accounts for XYZ and welded 16-bit index ranges");
                require(bytes == paths[k].size()*panel_bytes, "resident stream geometry accounting");
                const auto changed = std::span<const std::string>{paths[k]};
                require(renderer.refresh_editor_assets(temp.path(),changed.first(1),error) == 1 && error.empty(),
                        "replace one streamed model");
                const auto partial = renderer.editor_model_gpu_bytes();
                require(partial == bytes + panel_bytes, "remaining models keep their shared page charged");
                require(renderer.refresh_editor_assets(temp.path(),changed.subspan(1),error) == changed.size()-1 &&
                        error.empty(), "replace the remaining streamed models");
                require(renderer.editor_model_gpu_bytes() == bytes, "last replacement releases the shared page");
                require(renderer.mesh_shader_stats().depth.bytes == paths[k].size()*compact_bytes,
                        "refresh retires compact streams with their source model");
                std::cout << "Resident geometry " << bytes << " partial " << partial << " retired "
                          << renderer.editor_model_gpu_bytes() << " bytes\n";
            }
            std::cout << "Surface " << family.filename() << " mode " << (mode ? mode : "auto") << " case " << k
                      << " groups " << results[k].stats.static_groups << " batches " << results[k].stats.static_batches << '\n';
        }
        if (check_feedback) {
            const auto mount = AssetVfs::legacy(temp.path());
            std::array<SceneModelInstance, 3> panels;
            for (unsigned j = 0; j < panels.size(); ++j) {
                panels[j].asset_path = paths[0][j];
                panels[j].id = {j+1, 1};
            }
            panels[1].model_row_1.w = 4.F;     // Above the camera frustum, in a sun cascade.
            panels[2].model_row_0.w = 10000.F; // Neither camera nor sun.
            SceneRenderView scene{.models=panels,.revision=80,.sky_visible=true,.sun_visible=true,.diagnostic_hud=false};
            std::string error;
            require(renderer.update_editor_scene(scene, temp.path(), error), error);
            for (const bool sun : {true, false}) {
                if (!sun) {
                    panels[1].model_row_1.w = 10000.F;
                    ++scene.revision;
                    require(renderer.update_editor_scene(scene, temp.path(), error), error);
                }
                renderer.set_visibility_settings({.occlusion=false,.lod=false,.dynamic_shadows=true,
                    .backend=VisibilitySettings::Backend::gpu,.coarse_front_to_back=!sun});
                renderer.begin_content_profile();
                for (unsigned n = 0; n < 10; ++n) {
                    SDL_PumpEvents();
                    if (n == 5) renderer.freeze_content_profile();
                    FrameTimings timing{};
                    (void)renderer.draw_frame(timing, view, nullptr);
                }
                const auto seen = renderer.confirm_content(*mount);
                const auto level = [&](unsigned j) {
                    const auto it = seen.model_levels.find(paths[0][j]);
                    return it != seen.model_levels.end() ? it->second : 0U;
                };
                std::cout << "LOD feedback " << sun << " visible " << renderer.visibility_statistics().visible
                          << " masks " << level(0) << ',' << level(1) << ',' << level(2) << '\n';
                require(seen.cutoff && seen.completed >= seen.cutoff && renderer.visibility_statistics().visible == 1 &&
                        level(0) == 1 && level(1) == unsigned(sun) && level(2) == 0,
                        "incorrect visible, shadow-only or culled LOD mask");
            }
            require(SDL_UnsetEnvironmentVariable(env, "NANE_PROFILE_CONTENT"), SDL_GetError());
        }
        renderer.shutdown();
        return results;
    };
    const auto stock = render({}, "1");
    if (std::ranges::none_of(stock, [](const auto& test) { return test.stats.static_groups; })) return 77;
    const auto reference = render(shaders/"full", "0");
    const auto legacy = render(shaders/"legacy", nullptr);
    const auto partial = render(shaders/"partial", "1");
    const auto full = render(shaders/"full", "1");
    const auto geometry = render(shaders/"full", "geometry");
    const auto shared = render(shaders/"full", "shared");
    const auto automatic = render(shaders/"full", nullptr);
    const auto streamed = render(shaders/"full", nullptr, true);
    for (const auto* mode : {&geometry, &shared, &full})
        require(reference.back().moving_view == mode->back().moving_view,
                "split batched depth changed a moving view");
    require(streamed.back().stats.static_groups == full.back().stats.static_groups &&
            streamed.back().stats.static_batches == full.back().stats.static_batches,
            "streamed geometry should use the same packets as a cold load");
    require(streamed.back().pixels == reference.back().pixels &&
            streamed.back().promoted == reference.back().promoted,
            "streaming changed project surface or shadow coverage");
    for (unsigned k = 0; k < paths.size(); ++k) {
        require(!reference[k].stats.static_groups && reference[k].pixels != stock[k].pixels, "surface changes image");
        require(legacy[k].stats.static_groups == (k == 0 ? 4U : 0U), "legacy descriptor compatibility");
        require(geometry[k].stats.static_groups == (k == 0 ? 4U : 0U), "geometry without material descriptors");
        const auto shared_count = k < 2 ? stock[k].stats.static_groups : 0U;
        require(shared[k].stats.static_groups == shared_count, "shared maps without sampled image arrays");
        require(partial[k].stats.static_groups == shared_count, "missing indexed texture companion");
        const auto expected = stock[k].stats.static_groups;
        require(automatic[k].stats.static_groups == (k == 2 ? 0U : expected), "automatic batch policy");
        require(full[k].stats.static_groups == expected &&
                full[k].stats.static_batches == (expected+63)/64, "batch compaction");
        for (const auto* result : {&legacy[k], &partial[k], &full[k], &geometry[k], &shared[k], &automatic[k]}) {
            require(result->pixels == reference[k].pixels, "surface batch changed the image");
            require(result->promoted == reference[k].promoted, "moving packet member changed cached depth");
        }
        if (k == 3 && reference[k].light.shadow_scene_groups) {
            require(!reference[k].light.shadow_batch_calls && full[k].light.shadow_batch_calls &&
                    full[k].light.shadow_batch_groups > full[k].light.shadow_batch_calls,
                    "full shadow updates use counted indirect packets");
        }
    }
    return 0;
}

// Compare the live instanced draw (including its cached shadows) against
// independently baked reference positions with the same ordinary material.
void run_static_morph(bool mesh, bool temporal, bool cpu, bool object_fade = false) {
    using namespace nane;
    TemporaryDirectory temp;
    require(!temp.path().empty(), "morph fixture directory");
    const auto fixture = [&](const std::string& name, float w, bool live) {
        const auto path = temp.path() / name;
        std::filesystem::create_directory(path);
        std::vector<TestVertex> vertices;
        std::vector<unsigned> indices;
        std::vector<TestSubmesh> parts;
        Json materials = Json::array(), submeshes = Json::array();
        for (unsigned i = 0; i < 3; ++i) {
            const auto file = std::to_string(i) + ".nanematerial.json";
            Json material{{"schema","nane.asset"},{"version",1},{"kind","material"},{"name",name+std::to_string(i)},
                {"double_sided",true},{"textures",Json::object()},
                {"pbr",{{"base_color",{.95F,.035F,.02F,1.F}},{"metallic",0},{"roughness",.8F},
                         {"ambient_occlusion",1.F}}}};
            if (live && i < 2) {
                material[i ? "morph_xyz" : "morph_y"] = i ? 4 : 1;
                material["morph_hide_zero"] = true;
                material["morph_value"] = i ? 6 : 0;
            }
            require(write_json(path / file, material), "morph material");
            materials.push_back(file);
            parts.push_back({indices.size(),6,i});
            submeshes.push_back({{"name",file},{"first_index",indices.size()},{"index_count",6},
                                 {"material_index",i},{"material",file}});
            const auto first = static_cast<unsigned>(vertices.size());
            for (unsigned k=0; k<4; ++k) {
                const float u = float(k&1U), v = float(k>>1U);
                const float x = -1.45F + float(i) + .8F*u;
                const float y = 1.6F*v;
                // The second panel expands horizontally. The third never moves.
                vertices.push_back({{x - (i==1 ? .8F*u*(1-w) : 0.F), i==0 ? y*w : y, 0.F},
                    {0,0,1}, {i==1 ? .8F*u : y,v}, {1,0,0,1}});
            }
            for (unsigned j : {0U,1U,2U,2U,1U,3U}) indices.push_back(first+j);
        }
        require(write_bytes(path/"test.nanemesh", make_mesh_bytes(vertices,indices,parts)), "morph mesh");
        Json metadata{{"schema","nane.asset"},{"version",1},
            {"kind","model"},{"name",name},{"vegetation",live && !mesh},{"mesh","test.nanemesh"},{"materials",materials},{"submeshes",submeshes},
            {"geometry",{{"vertex_count",vertices.size()},{"index_count",indices.size()},
                         {"index_type","uint32"},{"primitive","triangles"},{"vertex_stride",cooked_mesh_vertex_stride}}}};
        require(write_json(path/"test.naneasset.json", metadata), "morph metadata");
        if (live && object_fade) {
            // Keep two morphed sections and drop the third in all five coarse
            // levels. Its silhouette directly measures complementary coverage.
            metadata["vegetation"] = false;
            auto coarse = metadata;
            coarse["mesh"] = "coarse.nanemesh";
            coarse["geometry"]["index_count"] = 12;
            coarse["geometry"]["vertex_count"] = 8;
            coarse["submeshes"].erase(2);
            coarse["materials"].erase(2);
            require(write_bytes(path/"coarse.nanemesh", make_mesh_bytes(std::span(vertices).first(8),
                std::span(indices).first(12),std::span(parts).first(2))),"coarse mesh");
            for (unsigned level=1; level<model_lod_count; ++level) {
                const auto file = "lod"+std::to_string(level)+".naneasset.json";
                require(write_json(path/file,coarse),"coarse level");
                metadata["lods"].push_back({{"model","live/"+file},{"geometric_error",level==1 ? .024F : .1F*level}});
            }
            require(write_json(path/"fade.naneasset.json",metadata),"six authored levels");
        } else if (live) {
            // Identical geometry in independent index ranges isolates the
            // instance mapping from any change in the authored silhouette.
            require(write_json(path/"low.naneasset.json",metadata),"morph LOD");
            metadata["lods"] = Json::array({
                {{"model","live/test.naneasset.json"},{"geometric_error",.01}},
                {{"model","live/low.naneasset.json"},{"geometric_error",.02}}});
            require(write_json(path/"grid.naneasset.json",metadata),"morph LOD chain");
        }
    };
    fixture("live",1,true);
    fixture("half",.5F,false);
    fixture("full",1,false);
    fixture("zero",0,false);
    SdlLifetime sdl;
    std::unique_ptr<SDL_Window,WindowDeleter> window(SDL_CreateWindow("Static morph",480,320,
        Renderer::window_flags()|SDL_WINDOW_HIDDEN));
    require(bool(window), SDL_GetError());
    Renderer renderer;
    renderer.initialize(window.get(), true, PresentPreference::immediate, RunMode::scene,64,64,
        {.method=temporal ? AntiAliasingMethod::smaa : AntiAliasingMethod::off, .smaa_mode=SmaaMode::t2x},
        true,false,true,{.dynamic=true,.voxel_gi=false,.cycle=false,.cascade_cache=true,.hour=15.0},
        RenderFixture::none,mesh ? ModelVertexFormat::packed : ModelVertexFormat::float32,{},false,
        default_scene_draw_capacity,mesh ? MeshShaderMode::on : MeshShaderMode::off);
    renderer.set_visibility_settings({.backend=cpu ? VisibilitySettings::Backend::cpu : VisibilitySettings::Backend::gpu,
                                      .compact_depth=true});
    require(renderer.set_depth_prepass(DepthPrepass::full),"full depth prepass");
    renderer.set_lighting_paused(true);
    const auto view = glm::lookAt(glm::vec3(0,3,6),glm::vec3(0,.6F,0),glm::vec3(0,1,0));
    std::array<SceneModelInstance,2> models{};
    std::array<ScenePunctualLight,2> lights{};
    for (unsigned i=0; i<lights.size(); ++i) {
        lights[i].id={i+3,1};
        const glm::vec3 source(i ? 2.F : -2.F, 3.F, -2.F);
        const auto transform=glm::inverse(glm::lookAt(source,glm::vec3(source.x,0,0),glm::vec3(0,1,0)));
        require(make_gpu_punctual_light({.intensity_candela=220.F,.range=9.F,.inner_cone_degrees=35.F,
            .outer_cone_degrees=55.F,.cast_shadows=true,.scattering_percent=0},
            i ? PunctualLightType::spot : PunctualLightType::point,transform,lights[i].gpu),"shadow light");
    }
    SceneRenderView scene{.models=models,.local_lights=lights,.revision=5,.has_ground=true,.sky_visible=true,.sun_visible=true,.diagnostic_hud=false};
    scene.ground.model_row_0.x = scene.ground.model_row_2.z = 30.F;
    scene.ground.material.base_color = glm::vec4(.6F,.6F,.6F,1.F);
    const auto load = [&](std::string_view path, std::string_view right = {}) {
        for (unsigned i=0; i<models.size(); ++i) {
            models[i].asset_path=i && !right.empty() ? right : path;
            models[i].id={i+1,1};
            models[i].model_row_0.w=i ? 1.6F : -1.6F;
        }
        ++scene.revision;
        std::string error;
        if (!renderer.update_editor_scene(scene,temp.path(),error)) throw std::runtime_error(error);
    };
    unsigned compact_point = 0, compact_spot = 0;
    const auto capture = [&](float weight) {
        require(renderer.set_surface_data({.morph_weights={weight,1,1,weight}}),"submit morph");
        for (unsigned n=0; n<20; ++n) {
            SDL_PumpEvents();
            if (n==8) require(renderer.request_screenshot(),"morph capture request");
            FrameTimings timing{};
            if (!renderer.draw_frame(timing,view,nullptr)) continue;
            const auto depth = renderer.mesh_shader_stats().depth;
            compact_point += depth.point_groups;
            compact_spot += depth.spot_groups;
            if (auto shot=renderer.take_completed_screenshot()) {
                require(bool(*shot),shot->error);
                // Compare the same SMAA T2x jitter phase even when the readback
                // becomes available after an odd number of frames.
                if (temporal && (n % 2 == 0))
                    require(renderer.draw_frame(timing,view,nullptr),"align temporal phase");
                return std::move(shot->rgba);
            }
        }
        throw std::runtime_error("morph capture timed out");
    };
    const auto difference = [](const auto& a, const auto& b) {
        require(!a.empty() && a.size()==b.size(),"image sizes");
        unsigned count=0;
        for (std::size_t i=0; i<a.size(); i+=4)
            if (std::abs(int(a[i])-int(b[i]))>8 || std::abs(int(a[i+1])-int(b[i+1]))>8 ||
                std::abs(int(a[i+2])-int(b[i+2]))>8) ++count;
        return count;
    };
    if (object_fade) {
        using Clock = std::chrono::steady_clock;
        const auto camera = [](float z) {
            return glm::lookAt(glm::vec3(0,.8F,z),glm::vec3(0,.8F,0),glm::vec3(0,1,0));
        };
        const auto close = camera(5.F), distant = camera(18.F);
        const auto frame = [&](const auto& at) {
            SDL_PumpEvents();
            FrameTimings t{};
            require(renderer.draw_frame(t,at,nullptr),"LOD frame");
        };
        const auto render = [&](const auto& at, double seconds) {
            const auto start = Clock::now();
            for (int i=0; i<6 || std::chrono::duration<double>(Clock::now()-start).count()<seconds; ++i)
                frame(at);
        };
        const auto coverage = [&](const auto& at) {
            require(renderer.request_screenshot(),"LOD screenshot");
            for (int i=0; i<10; ++i) {
                frame(at);
                if (auto shot=renderer.take_completed_screenshot()) {
                    require(bool(*shot),shot->error);
                    std::array<unsigned,2> pixels{};
                    for (std::size_t p=0; p<shot->rgba.size(); p+=4)
                        if (shot->rgba[p]>shot->rgba[p+1]+35 && shot->rgba[p]>shot->rgba[p+2]+35)
                            ++pixels[(p/4)%480>=240];
                    return pixels;
                }
            }
            throw std::runtime_error("LOD capture timeout");
        };
        const auto verify = [&](unsigned fine, unsigned coarse, unsigned triangles) {
            const auto stats=renderer.visibility_statistics();
            std::cout<<"LOD0/1 "<<stats.lod_instances[0]<<"/"<<stats.lod_instances[1]
                     <<" triangles "<<stats.triangles<<" visible "<<stats.visible<<std::endl;
            require(stats.visible==6 && stats.lod_instances[0]==fine && stats.lod_instances[1]==coarse &&
                    stats.triangles==triangles,"unique sources, paired LODs and empty section counts");
        };
        scene.has_ground=false;
        scene.local_lights={};
        scene.sky_visible=false;
        for (unsigned pass=0; pass<4; ++pass) {
            const bool local=pass<2;
            const bool both=pass==3;
            auto settings=renderer.visibility_settings();
            settings.occlusion_threshold=1;
            settings.coarse_front_to_back=pass%2!=0;
            renderer.set_visibility_settings(settings);
            const auto global = pass==1 || both ? LodFadePattern::bayer8 : LodFadePattern::off;
            require(renderer.set_lod_fade(global,both ? .4F : .05F),"scene fade");
            models[0].lod=local ? ObjectLod{.fade=pass ? LodFadePattern::bayer4 : LodFadePattern::bayer8,
                                            .fade_seconds=.4F} : ObjectLod{};
            models[1].lod=pass==1 ? ObjectLod{.fade=LodFadePattern::off} : ObjectLod{};
            load("live/fade.naneasset.json");
            require(renderer.set_surface_data({.morph_weights={.75F,1,1,.8F}}),"fade morph weights");
            render(close,0);
            require(renderer.gpu_visibility_active()!=cpu,"requested LOD backend");
            verify(6,0,12);
            const auto full=coverage(close);
            render(distant,.16);
            const auto out=coverage(distant);
            if (!cpu && (local || both))
                require(renderer.mesh_shader_stats().hiz_dispatches>0,"refresh Hi-Z during fade");
            verify(local ? 3 : both ? 6 : 0,6,local ? 14 : both ? 20 : 8);
            const auto shadows=renderer.lighting_statistics().shadow_passes;
            render(distant,.32);
            const auto far_pixels=coverage(distant);
            verify(0,6,8);
            require(renderer.lighting_statistics().shadow_passes==shadows,"fade reuses settled shadow maps");
            if (!cpu) require(!renderer.mesh_shader_stats().hiz_dispatches,"reuse settled Hi-Z");
            render(close,.16);
            const auto back=coverage(close);
            verify(6,local ? 3 : both ? 6 : 0,local ? 16 : both ? 20 : 12);
            render(close,.32);
            verify(6,0,12);
            std::cout<<"red pixels left/right at distance "<<out[0]<<"/"<<out[1]<<" settled "
                     <<far_pixels[0]<<"/"<<far_pixels[1]<<" returning "<<back[0]<<"/"<<back[1]
                     <<" settled "<<full[0]<<"/"<<full[1]<<std::endl;
            if (local) {
                require(out[0]>far_pixels[0]+30 && out[1]==far_pixels[1],"only left panel fades out");
                require(back[0]+200<full[0] && back[1]==full[1],"only left panel fades back in");
            }
            require(coverage(close)==full,"stable color and depth after round trip");
        }
        require(renderer.wait_idle(),"LOD completion");
        return;
    }
    load("live/test.naneasset.json");
    require(!renderer.set_surface_data({.morph_weights={-1,1,1,1}}),"reject invalid weight");
    const auto full=capture(1);
    const auto before=renderer.lighting_statistics().shadow_passes;
    const auto zero=capture(0), half=capture(.5F), again=capture(1);
    require(renderer.lighting_statistics().shadow_passes>=before+3,"shadow refresh on each morph change");
    const auto stable=renderer.lighting_statistics().shadow_passes;
    (void)capture(1);
    require(renderer.lighting_statistics().shadow_passes==stable,"unchanged morph reuses cascades");
    const auto stats=renderer.mesh_shader_stats();
    std::cout<<"Morph GPU "<<renderer.device_info().name<<" validation "<<renderer.device_info().validation
             <<" mesh enabled "<<stats.enabled<<" mesh draws "<<stats.draw_commands<<" tasks "<<stats.tasks<<" temporal "<<temporal
             <<" depth "<<to_token(renderer.depth_prepass_actual())<<" changed "<<difference(full,half)
             <<" / "<<difference(half,zero)<<" repeat "<<difference(full,again)<<std::endl;
    require(!stats.enabled || stats.draw_commands>0,"mesh pipeline exercised when supported");
    require(difference(full,half)>1000 && difference(half,zero)>1000,"continuous morph changes coverage");
    require(renderer.depth_prepass_actual()==DepthPrepass::full,"depth prepass active");
    // Same model, channel weights and draw. Bind both ends of the index
    // range and keep unrelated material values independent of geometry.
    std::array<float,7> left{.5F,0,0,0,0,0,.5F}, right{-1.F,0,0,0,0,0,0};
    std::array<EntityMaterialParameters,2> entries{{
        {.entity=models[0].id,.values=left}, {.entity=models[1].id,.values=right}}};
    require(renderer.set_entity_materials({entries,1}),"add morph multipliers");
    const auto split=capture(1);
    const auto unchanged=renderer.lighting_statistics().shadow_passes;
    require(unchanged>stable,"factor-only update refreshes shadows");
    left[1]=.25F;
    std::swap(entries[0],entries[1]);
    require(renderer.set_entity_materials({entries,2}),"reorder and change unrelated parameter");
    const auto reordered=capture(1);
    require(renderer.lighting_statistics().shadow_passes==unchanged,"reuse shadows after unrelated update");
    left[0]=left[6]=3.F;
    right[0]=right[6]=1.F;
    require(renderer.set_entity_materials({entries,3}),"change both factors");
    const auto saturated=capture(.5F);
    require(renderer.set_entity_materials({std::span{entries}.first(1),4}),"remove left entry");
    const auto removed=capture(.5F);
    right[0]=right[6]=0.F;
    require(renderer.set_entity_materials({entries,5}),"re-add and hide");
    const auto hidden=capture(.5F);
    require(renderer.set_entity_materials({}),"clear morph factors");
    const auto cleared=capture(.5F);
    entries[0].entity.generation++;
    entries[1].values={};
    require(renderer.set_entity_materials({entries,6}),"short array and stale generation");
    const auto fallback=capture(.5F);
    load("half/test.naneasset.json","zero/test.naneasset.json");
    const auto split_error=difference(split,capture(1));
    load("full/test.naneasset.json","half/test.naneasset.json");
    const auto saturated_error=difference(saturated,capture(1));
    load("full/test.naneasset.json","zero/test.naneasset.json");
    const auto hidden_error=difference(hidden,capture(1));
    load("full/test.naneasset.json");
    const auto full_reference = capture(0);
    const auto full_error=difference(full,full_reference);
    if (!mesh && !temporal) {
        std::cout << "Rigid point groups " << compact_point << " spot groups " << compact_spot << '\n';
        require(compact_point && compact_spot, "both kinds of local light used the compact vertex stream");
        auto settings = renderer.visibility_settings();
        settings.compact_depth = false;
        renderer.set_visibility_settings(settings);
        load("full/test.naneasset.json");
        compact_point = compact_spot = 0;
        require(full_reference == capture(0), "compact camera and light geometry changes rigid coverage");
        require(!compact_point && !compact_spot && !renderer.mesh_shader_stats().depth.camera_groups,
                "shared geometry toggle preserved a compact binding");
        settings.compact_depth = true;
        renderer.set_visibility_settings(settings);
    }
    load("half/test.naneasset.json");
    const auto half_error=difference(half,capture(1));
    load("zero/test.naneasset.json");
    const auto zero_error=difference(zero,capture(1));
    std::cout<<"Baked reference pixel differences "<<zero_error<<" / "<<half_error<<" / "<<full_error<<std::endl;
    const unsigned tolerance=temporal ? 300U : 30U;
    const auto reset_error=std::max({difference(removed,half),difference(cleared,half),difference(fallback,half)});
    std::cout<<"Instance differences split "<<split_error<<" saturated "<<saturated_error
             <<" hidden "<<hidden_error<<" reset "<<reset_error<<" reordered "<<difference(split,reordered)<<std::endl;
    require(std::max({split_error,saturated_error,hidden_error,reset_error,difference(split,reordered)})<tolerance,
            "per-entity morphs and resets match baked references");
    require(std::max({full_error,half_error,zero_error,difference(full,again)})<tolerance,
            "morph color, depth and shadows match baked references");
    const auto option_enabled = [](const char* name) {
        const auto* value = SDL_getenv(name);
        return !value || std::string_view(value) != "0";
    };
    if (!mesh && !temporal && !cpu && option_enabled("NANE_STATIC_SHADOWS") &&
        option_enabled("NANE_SUN_SHADOW_CROP")) {
        // The right-hand model starts outside the light volumes. Warm both
        // frame slots, move it to the reference pose and change the morph
        // weights on consecutive frames. The camera does not move.
        std::array<SceneModelInstance,256> spread{};
        for (unsigned i = 0; i < spread.size(); ++i) {
            auto& m = spread[i];
            m.id = {i + 10U, 1};
            m.asset_path = "live/test.naneasset.json";
            m.model_row_0.w = i ? 4096.F + float(i) * 4.F : models[0].model_row_0.w;
        }
        auto distant = scene;
        distant.models = spread;
        distant.revision = ++scene.revision;
        std::string error;
        require(renderer.set_entity_materials({}), "reset instance weights");
        if (!renderer.update_editor_scene(distant,temp.path(),error)) throw std::runtime_error(error);
        const auto cycle = [&]() {
            for (unsigned i = 0; i < 8; ++i) {
                const float w = i % 2 ? .5F : 1.F;
                require(renderer.set_surface_data({.morph_weights={w,1,1,w}}), "animate both shadow slots");
                SDL_PumpEvents();
                FrameTimings t{};
                require(renderer.draw_frame(t,view,nullptr), "shadow page refresh");
            }
            return renderer.lighting_statistics();
        };
        const auto outside = cycle();
        const auto single = capture(1);
        const auto& m = spread.back();
        auto rows = TransformRows{m.model_row_0, m.model_row_1, m.model_row_2};
        rows.x.w = models[1].model_row_0.w;
        require(renderer.set_runtime_transform(m.id,rows), "move a rejected shadow caster");
        const auto inside = cycle();
        const auto pair = capture(1);
        std::cout << "Shadow pages " << outside.shadow_work_sources << " -> " << inside.shadow_work_sources
                  << " of " << inside.shadow_scene_sources << ", compact " << inside.shadow_compact_updates
                  << ", differing pixels " << difference(full,pair)
                  << ", exact RGBA " << (full == pair) << std::endl;
        require(outside.shadow_compact_updates && inside.shadow_compact_updates > outside.shadow_compact_updates &&
                outside.shadow_work_sources < inside.shadow_work_sources &&
                inside.shadow_work_sources < spread.size() && inside.shadow_work_sources < inside.shadow_scene_sources,
                "cached shadows select only the relevant leaves, including the newly moved caster");
        require(difference(single,pair) > 1000 && difference(full,pair) < tolerance,
                "a moved instance and its shadow match the unpartitioned reference");

        // Replacing both live atlases must also retire the sampled rigid cache.
        // Exercise the replacement descriptor on both slots before returning.
        const auto original = renderer.lighting_settings();
        auto smaller = original;
        smaller.shadow_resolution = 1024U;
        require(renderer.set_lighting_settings(smaller), "shrink cached sun atlas");
        const auto resized = cycle();
        require(renderer.shadow_resolution() == smaller.shadow_resolution &&
                resized.shadow_compact_updates > inside.shadow_compact_updates, "republish cached shadow depth");
        require(renderer.set_lighting_settings(original), "restore cached sun atlas size");
        (void)cycle();
        require(renderer.shadow_resolution() == original.shadow_resolution &&
                difference(pair, capture(1)) < tolerance, "restored atlas preserves caster depth");
        rows.x.w = m.model_row_0.w;
        require(renderer.set_runtime_transform(m.id, rows), "move caster back outside");
        (void)cycle();
        require(difference(single, capture(1)) < tolerance, "no residual shadow after caster leaves");
    }
    if (!mesh && !temporal && !cpu) {
        constexpr unsigned count = 20000;
        std::vector<SceneModelInstance> grid(count);
        std::vector<EntityMaterialParameters> overrides(count);
        std::vector<std::array<float,7>> factors(count);
        for (unsigned i=0; i<count; ++i) {
            auto& model = grid[i];
            model.id = {i, 1};
            model.asset_path = "live/grid.naneasset.json";
            model.model_row_0 = {.012F,0,0,(float(i%200)-99.5F)*.039F};
            model.model_row_1 = {0,.018F,0,(float(i/200)-49.5F)*.035F+.6F};
            factors[i][0] = factors[i][6] = float(i%17)/16.F;
            overrides[i] = {.entity=model.id,.values=factors[i]};
        }
        scene.models = grid;
        scene.local_lights = {};
        scene.has_ground = false;
        ++scene.revision;
        std::string error;
        if (!renderer.update_editor_scene(scene,temp.path(),error)) throw std::runtime_error(error);
        require(renderer.set_entity_materials({overrides,1}),"large morph snapshot");
        const auto modulated = capture(1);
        const auto vis = renderer.visibility_statistics();
        std::cout<<"Morph grid "<<count<<" nodes, "<<vis.visible<<" visible parts, "
                 <<vis.model_groups<<" groups, "<<vis.lod_instances[0]<<" in LOD0"<<std::endl;
        require(vis.lod_instances[0] < vis.visible,"grid exercises coarse LODs");
        require(vis.visible == count*3,"all instanced submeshes visible");
        require(renderer.set_entity_materials({}),"clear large morph snapshot");
        require(difference(modulated,capture(1))>1000,"large snapshot changes coverage");
        scene.models = models;
        scene.local_lights = lights;
        scene.has_ground = true;
    }
    // A restarted module may submit the very same revision and node handles.
    // Exercise cache retirement with async streaming enabled and both slots in use.
    load("live/test.naneasset.json");
    left[0]=left[6]=.5F;
    entries[0]={.entity=models[0].id,.base_color={.1F,1.F,1.F},.values=left};
    entries[1]={.entity=models[1].id,.values=right};
    require(renderer.set_entity_materials({entries,7}),"pre-reload overrides");
    const auto tinted=capture(1);
    require(difference(split,tinted)>100,"material tint changes visible pixels");
    renderer.enable_async_assets();
    renderer.reset_editor_asset_cache();
    SceneDocument document;
    std::string reload_error;
    if (!renderer.load_play_scene(document,scene,temp.path(),reload_error)) throw std::runtime_error(reload_error);
    require(!renderer.assets_pending(),"session reload returns with resident models");
    require(renderer.set_entity_materials({entries,7}),"reapply overrides after reload");
    const auto shadows=renderer.lighting_statistics().shadow_passes;
    const auto restored=capture(1);
    require(renderer.lighting_statistics().shadow_passes>shadows,"reloaded scene refreshes shadows");
    require(difference(tinted,restored)<tolerance,"reloaded materials, morphs and shadows match");
    require(renderer.wait_idle(),"morph completion");
}

void run() {
    TemporaryDirectory temp_assets;
    require(!temp_assets.path().empty(), "temporary asset directory created");

    std::uint32_t hero_vertex_count = 0U;
    write_skinned_hero_asset(temp_assets.path(), hero_vertex_count);
    require(hero_vertex_count == 50U, "hero asset has 50 vertices");

    SdlLifetime sdl;
    std::unique_ptr<SDL_Window, WindowDeleter> window(SDL_CreateWindow(
        "Renderer Skinning Regression Test",
        320,
        240,
        nane::Renderer::window_flags() | SDL_WINDOW_HIDDEN));
    require(window != nullptr, std::string("SDL_CreateWindow failed: ") + SDL_GetError());

    nane::Renderer renderer;

    const nane::LightingSettings lighting{
        .dynamic = true,
        .voxel_gi = false,
        .cycle = false,
        .hour = 14.0,
    };
    renderer.initialize(
        window.get(), nane::default_validation_enabled,
        nane::PresentPreference::immediate,
        nane::RunMode::scene,
        64U,
        64U,
        nane::AntiAliasingSettings{.method = nane::AntiAliasingMethod::off},
        true,
        false,
        true,
        lighting);
    require(renderer.set_local_light_backend(nane::LocalLightBackend::forward),
            "set forward local light backend");
    require(renderer.set_exposure_settings(nane::ExposureSettings{}),
            "set fixed exposure settings");

    const nane::FlyCamera camera(
        glm::vec3(0.0F, 0.0F, 0.0F),
        -1.57079632679F,
        0.0F);
    glm::mat4 view_matrix = camera.view_matrix();

    auto pump_events = [&renderer]() {
        SDL_Event event{};
        while (SDL_PollEvent(&event)) {
            if (event.type == SDL_EVENT_WINDOW_RESIZED ||
                event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED) {
                renderer.request_resize();
            }
        }
    };

    auto render_frames = [&](const std::size_t count) {
        std::size_t drawn = 0U;
        for (std::size_t attempt = 0U; attempt < count + 8U && drawn < count; ++attempt) {
            pump_events();
            nane::FrameTimings timings{};
            if (renderer.draw_frame(timings, view_matrix, nullptr)) {
                ++drawn;
            }
        }
        require(drawn == count, "rendered requested frame count");
    };

    if (renderer.output_extent().width == 0U || renderer.output_extent().height == 0U) {
        SDL_ShowWindow(window.get());
        pump_events();
        renderer.request_resize();
        render_frames(2U);
    }
    require(renderer.output_extent().width > 0U && renderer.output_extent().height > 0U,
            "swapchain output extent is non-zero");

    auto capture_frame = [&]() {
        require(renderer.request_screenshot(), "request_screenshot");
        for (std::size_t attempt = 0U; attempt < 8U; ++attempt) {
            pump_events();
            nane::FrameTimings timings{};
            static_cast<void>(renderer.draw_frame(timings, view_matrix, nullptr));
            if (auto shot = renderer.take_completed_screenshot()) {
                require(static_cast<bool>(*shot), "screenshot capture succeeded: " + shot->error);
                return *shot;
            }
        }
        throw std::runtime_error("Timed out waiting for completed screenshot");
    };

    // Build authored scene.
    nane::SceneDocument doc;
    static_cast<void>(doc.create_node("Sky", nane::SceneNodeKind::environment));
    static_cast<void>(doc.create_node("Sun", nane::SceneNodeKind::directional_light));

    const nane::SceneNodeId key_light = doc.create_node("KeyLight", nane::SceneNodeKind::point_light);
    if (auto node = doc.node(key_light)) {
        node->get().transform.translation = glm::vec3(0.0F, 0.0F, -1.5F);
        node->get().light = nane::PunctualLight{
            .color = glm::vec3(1.0F, 1.0F, 1.0F),
            .intensity_candela = 800.0F,
            .range = 30.0F,
        };
    }

    const nane::SceneNodeId ground = doc.create_node("Ground", nane::SceneNodeKind::ground);
    if (auto node = doc.node(ground)) {
        node->get().transform.translation = glm::vec3(0.0F, -10.0F, -10.0F);
        node->get().transform.scale = glm::vec3(20.0F, 1.0F, 20.0F);
        node->get().material.base_color = glm::vec4(0.08F, 0.08F, 0.1F, 1.0F);
        node->get().material.roughness = 0.9F;
    }

    const glm::vec3 mover_t0_pos(-3.0F, 1.8F, -6.0F);
    const glm::vec3 mover_scale(0.9F, 0.9F, 0.9F);
    const nane::SceneNodeId mover = doc.create_node("Mover", nane::SceneNodeKind::cube);
    if (auto node = doc.node(mover)) {
        node->get().transform.translation = mover_t0_pos;
        node->get().transform.scale = mover_scale;
        node->get().material = nane::PbrMaterial{
            .base_color = glm::vec4(0.04F, 1.0F, 0.04F, 1.0F),
            .metallic = 0.0F,
            .roughness = 0.5F,
            .ambient_occlusion = 1.0F,
        };
    }

    auto add_character = [&](std::string name, const glm::vec3 pos) {
        const nane::SceneNodeId id = doc.create_node(std::move(name), nane::SceneNodeKind::model);
        if (auto node = doc.node(id)) {
            node->get().asset_path = "hero/hero.naneasset.json";
            node->get().transform.translation = pos;
        }
        return id;
    };

    const nane::SceneNodeId char_0 = add_character("Char0", glm::vec3(-1.4F, 0.0F, -6.0F));
    const nane::SceneNodeId char_1 = add_character("Char1", glm::vec3(+1.4F, 0.0F, -6.0F));
    const nane::SceneNodeId char_2 = add_character("Char2", glm::vec3(0.0F, -2.2F, -25.0F));

    std::vector<nane::SceneGpuInstance> cube_instances;
    std::vector<nane::SceneModelInstance> model_instances;
    std::vector<nane::ScenePunctualLight> light_instances;
    const nane::SceneRenderView authored_view =
        doc.build_render_view(cube_instances, model_instances, light_instances);

    const nane::TransformRows t0 = make_rows(mover_t0_pos, mover_scale);
    const nane::TransformRows t1 = make_rows(glm::vec3(-3.0F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t2 = make_rows(glm::vec3(+3.0F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t2b = make_rows(glm::vec3(+2.8F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t3 = make_rows(glm::vec3(0.0F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t4 = make_rows(glm::vec3(-2.2F, 1.8F, -6.0F), mover_scale);
    const nane::TransformRows t5 = make_rows(glm::vec3(+2.2F, 1.8F, -6.0F), mover_scale);

    const auto make_pose = [](const glm::vec3 limb_offset) {
        return std::array<glm::mat4, 2U>{
            glm::mat4(1.0F),
            glm::translate(glm::mat4(1.0F), limb_offset),
        };
    };

    std::vector<nane::VisibilitySettings::Backend> backends{
        nane::VisibilitySettings::Backend::cpu,
    };
    if (renderer.gpu_visibility_available()) {
        backends.push_back(nane::VisibilitySettings::Backend::gpu);
    } else {
        std::cout << "Warning: GPU visibility not supported on this device; running CPU backend only.\n";
    }

    for (const nane::VisibilitySettings::Backend backend : backends) {
        const bool is_gpu = backend == nane::VisibilitySettings::Backend::gpu;
        std::cout << "Testing visibility backend: " << (is_gpu ? "gpu" : "cpu") << '\n';

        renderer.clear_skinned_model_poses();
        renderer.invalidate_editor_scene();

        nane::VisibilitySettings vis{};
        vis.frustum = true;
        vis.occlusion = is_gpu;
        vis.lod = true;
        vis.dynamic_shadows = true;
        vis.backend = backend;
        vis.coarse_front_to_back = true;
        vis.compact_depth = true;
        renderer.set_visibility_settings(vis);

        std::string scene_err;
        const bool scene_ok =
            renderer.update_editor_scene(authored_view, temp_assets.path(), scene_err);
        require(scene_ok, "update_editor_scene succeeds: " + scene_err);
        require(!renderer.editor_scene_needs_sync(), "editor_scene_needs_sync is false");

        render_frames(3U);
        require(std::string_view(renderer.visibility_backend()) == (is_gpu ? "gpu" : "cpu"),
                "visibility_backend matches requested backend");

        // A. Pre-pose static LOD state & baseline screenshot.
        {
            const auto d2 = renderer.inspect_rendered_node(char_2);
            require(d2.has_model_draw && !d2.uses_skinned_pool && d2.draw_vertex_offset == 0,
                    "pre-pose char_2 is unskinned with offset 0");
            if (is_gpu) {
                require(d2.has_visibility_group && d2.group_force_lod0 == 0U &&
                            d2.group_lod_counts[1] > 0U && d2.indirect_index_counts[1] > 0U,
                        "pre-pose GPU visibility group has multi-LOD chains for char_2");
            }
            require(renderer.set_runtime_transform(mover, t1), "pre-pose set_runtime_transform(mover, t1)");
            render_frames(2U);
            const auto dm = renderer.inspect_rendered_node(mover);
            require(dm.in_runtime_transforms && dm.in_scene_packet && dm.packet_current == t1,
                    "pre-pose mover packet_current == t1");
        }
        const nane::ScreenshotCapture shot_t1 = capture_frame();

        // B. First skin activation on 3 instances + independent poses + live rigid transform T2.
        const auto pose_up = make_pose(glm::vec3(0.0F, +1.5F, 0.0F));
        const auto pose_down = make_pose(glm::vec3(0.0F, -1.5F, 0.0F));
        const auto pose_side = make_pose(glm::vec3(+0.8F, 0.0F, 0.0F));
        renderer.set_skinned_model_pose(char_0, "hero/hero.naneasset.json", pose_up);
        renderer.set_skinned_model_pose(char_1, "hero/hero.naneasset.json", pose_down);
        renderer.set_skinned_model_pose(char_2, "hero/hero.naneasset.json", pose_side);

        // Must preserve runtime_transforms_ and editor_scene_revision_!
        require(!renderer.editor_scene_needs_sync(),
                "skin activation must not trigger full editor_scene_needs_sync");
        require(renderer.set_runtime_transform(mover, t2),
                "set_runtime_transform(mover, t2) succeeds immediately after first skinning");

        render_frames(4U);
        require(renderer.skinning_active_node_count() == 3U, "3 skinned slots active");

        const auto dm_t2 = renderer.inspect_rendered_node(mover);
        require(dm_t2.in_runtime_transforms && dm_t2.in_scene_packet &&
                    dm_t2.packet_current == t2 && dm_t2.packet_previous == t2,
                "mover packet_current and packet_previous converged to T2");

        const auto d0_b = renderer.inspect_rendered_node(char_0);
        const auto d1_b = renderer.inspect_rendered_node(char_1);
        const auto d2_b = renderer.inspect_rendered_node(char_2);
        require(d0_b.uses_skinned_pool && d0_b.draw_vertex_offset == 0,
                "char_0 uses skinned pool offset 0");
        require(d1_b.uses_skinned_pool &&
                    d1_b.draw_vertex_offset == static_cast<std::int32_t>(hero_vertex_count),
                "char_1 uses skinned pool offset 50");
        require(d2_b.uses_skinned_pool &&
                    d2_b.draw_vertex_offset == static_cast<std::int32_t>(hero_vertex_count * 2U),
                "char_2 uses skinned pool offset 100");
        if (is_gpu) {
            const std::array<nane::Renderer::RenderedNodeDiagnostics, 3U> diags{d0_b, d1_b, d2_b};
            for (std::size_t idx = 0U; idx < diags.size(); ++idx) {
                const auto expected_offset =
                    static_cast<std::int32_t>(idx * hero_vertex_count);
                require(diags[idx].has_visibility_group &&
                            diags[idx].group_vertex_offset == expected_offset &&
                            diags[idx].indirect_vertex_offsets[0] == expected_offset &&
                            diags[idx].group_force_lod0 == 1U &&
                            diags[idx].group_lod_counts[1] == 0U &&
                            diags[idx].group_lod_counts[2] == 0U &&
                            diags[idx].group_lod_counts[3] == 0U &&
                            diags[idx].indirect_index_counts[1] == 0U &&
                            diags[idx].indirect_index_counts[2] == 0U &&
                            diags[idx].indirect_index_counts[3] == 0U,
                        "GPU visibility group & indirect commands match skinned LOD0-only slot");
            }
            const auto stats = renderer.visibility_statistics();
            require(stats.lod_instances[1] == 0U && stats.lod_instances[2] == 0U &&
                        stats.lod_instances[3] == 0U,
                    "skinned models never fall into LOD > 0 in GPU visibility stats");
        }

        const nane::ScreenshotCapture shot_t2 = capture_frame();
        {
            require(renderer.mesh_shader_stats().depth.skin_bytes > 0, "pose topology prepared");
            const auto previous = renderer.depth_prepass();
            require(renderer.set_depth_prepass(nane::DepthPrepass::full), "enable pose depth");
            auto settings = renderer.visibility_settings();
            settings.compact_depth = false;
            renderer.set_visibility_settings(settings);
            require(!renderer.editor_scene_needs_sync(), "depth switch must preserve the live scene");
            render_frames(3U);
            const auto reference = capture_frame();
            require(!renderer.mesh_shader_stats().depth.skin_camera_groups, "shared pose geometry");
            settings.compact_depth = true;
            renderer.set_visibility_settings(settings);
            require(!renderer.editor_scene_needs_sync(), "restore pose stream without reloading models");
            render_frames(1U);
            const auto pose_depth = renderer.mesh_shader_stats().depth;
            std::cout << "Pose depth groups " << pose_depth.skin_camera_groups << " camera "
                      << pose_depth.skin_sun_groups << " sun, bytes " << pose_depth.skin_bytes << '\n';
            require(pose_depth.skin_camera_groups >= 3, "pose indices cover all three vertex offsets");
            require(pose_depth.skin_sun_groups, "pose indices reach the sun pass");
            render_frames(2U);
            require(reference.rgba == capture_frame().rgba, "compact pose depth changes rendered pixels");
            require(renderer.inspect_rendered_node(mover).packet_current == t2, "depth toggles preserve runtime motion");
            require(renderer.set_depth_prepass(previous), "restore prepass after pose test");
        }
        const std::uint32_t w = shot_t2.width;
        const std::uint32_t h = shot_t2.height;
        require(shot_t1.width == w && shot_t1.height == h, "matching screenshot extents");

        const std::uint64_t t1_green_left = sum_green_dominance(shot_t1, 0U, 0U, w / 3U, h / 2U);
        const std::uint64_t t1_green_right =
            sum_green_dominance(shot_t1, (2U * w) / 3U, 0U, w, h / 2U);
        const std::uint64_t t2_green_left = sum_green_dominance(shot_t2, 0U, 0U, w / 3U, h / 2U);
        const std::uint64_t t2_green_right =
            sum_green_dominance(shot_t2, (2U * w) / 3U, 0U, w, h / 2U);
        require(t1_green_left > 5000U && t1_green_right < t1_green_left / 10U,
                "shot_t1 renders mover in upper-left");
        require(t2_green_right > 5000U && t2_green_left < t2_green_right / 10U,
                "shot_t2 renders mover in upper-right after skinning activation");

        const std::uint64_t c0_red_upper =
            sum_red_dominance(shot_t2, (w * 25U) / 100U, 0U, (w * 46U) / 100U, h / 2U);
        const std::uint64_t c0_red_lower =
            sum_red_dominance(shot_t2, (w * 25U) / 100U, h / 2U, (w * 46U) / 100U, h);
        const std::uint64_t c1_red_upper =
            sum_red_dominance(shot_t2, (w * 54U) / 100U, 0U, (w * 75U) / 100U, h / 2U);
        const std::uint64_t c1_red_lower =
            sum_red_dominance(shot_t2, (w * 54U) / 100U, h / 2U, (w * 75U) / 100U, h);
        require(c0_red_upper > 5000U && c0_red_upper > c0_red_lower * 4U,
                "char_0 limb shifted upward (+Y) in rendered pixels");
        require(c1_red_lower > 5000U && c1_red_lower > c1_red_upper * 4U,
                "char_1 limb shifted downward (-Y) using its own skinned vertex offset");

        // C. Steady-state pose animation across 2+ frames without revision churn.
        const std::uint64_t skin_rev_before = renderer.skinned_draw_revision();
        const std::uint64_t gpu_rev_before = renderer.gpu_scene_revision();
        for (int step = 0; step < 3; ++step) {
            const float delta = 0.05F * static_cast<float>(step + 1);
            renderer.set_skinned_model_pose(
                char_0, "hero/hero.naneasset.json", make_pose(glm::vec3(0.0F, 1.5F - delta, 0.0F)));
            renderer.set_skinned_model_pose(
                char_1, "hero/hero.naneasset.json", make_pose(glm::vec3(0.0F, -1.5F + delta, 0.0F)));
            require(renderer.set_runtime_transform(mover, t2b),
                    "steady-state runtime transform update succeeds");
            render_frames(1U);
        }
        require(renderer.skinned_draw_revision() == skin_rev_before,
                "steady-state pose updates do not bump skinned_draw_revision");
        require(renderer.gpu_scene_revision() == gpu_rev_before,
                "steady-state pose updates do not bump gpu_scene_revision");

        // D. Middle slot removal & compaction (char_1 removed -> char_2 compacts 100 -> 50).
        renderer.remove_skinned_model_pose(char_1);
        require(renderer.set_runtime_transform(mover, t3),
                "set_runtime_transform(mover, t3) succeeds after remove_skinned_model_pose");
        render_frames(3U);

        require(renderer.skinning_active_node_count() == 2U, "2 skinned slots remain after removal");
        require(renderer.inspect_rendered_node(mover).packet_current == t3,
                "mover packet_current == t3 after compaction");
        const auto d0_d = renderer.inspect_rendered_node(char_0);
        const auto d1_d = renderer.inspect_rendered_node(char_1);
        const auto d2_d = renderer.inspect_rendered_node(char_2);
        require(d0_d.uses_skinned_pool && d0_d.draw_vertex_offset == 0,
                "char_0 remains at offset 0");
        require(!d1_d.uses_skinned_pool && d1_d.draw_vertex_offset == 0,
                "removed char_1 reverts to unskinned pool");
        require(d2_d.uses_skinned_pool &&
                    d2_d.draw_vertex_offset == static_cast<std::int32_t>(hero_vertex_count),
                "char_2 compacts from offset 100 to 50");
        if (is_gpu) {
            require(d1_d.group_force_lod0 == 0U && d1_d.group_lod_counts[1] > 0U &&
                        d1_d.indirect_index_counts[1] > 0U,
                    "removed char_1 restores multi-LOD GPU visibility group");
            require(d2_d.group_vertex_offset == static_cast<std::int32_t>(hero_vertex_count) &&
                        d2_d.indirect_vertex_offsets[0] ==
                            static_cast<std::int32_t>(hero_vertex_count) &&
                        d2_d.group_force_lod0 == 1U,
                    "compacted char_2 updates GPU visibility group and indirect baseVertex to 50");
        }

        // E. Pause / Resume.
        render_frames(3U);
        const auto dm_pause = renderer.inspect_rendered_node(mover);
        require(dm_pause.packet_current == t3 && dm_pause.packet_previous == t3,
                "pause preserves live transform T3 instead of snapping to authored T0");

        require(renderer.set_runtime_transform(mover, t4), "resume set_runtime_transform(mover, t4)");
        renderer.set_skinned_model_pose(char_0, "hero/hero.naneasset.json", pose_up);
        renderer.set_skinned_model_pose(char_2, "hero/hero.naneasset.json", pose_side);
        render_frames(2U);
        require(renderer.inspect_rendered_node(mover).packet_current == t4,
                "resume advances mover to T4");

        // F. clear_skinned_model_poses vs Editor Stop (invalidate_editor_scene).
        renderer.clear_skinned_model_poses();
        require(renderer.skinning_active_node_count() == 0U,
                "clear_skinned_model_poses clears all active slots");
        require(renderer.set_runtime_transform(mover, t5),
                "clear_skinned_model_poses preserves runtime transforms for T5");
        render_frames(2U);
        require(renderer.inspect_rendered_node(mover).packet_current == t5,
                "mover renders T5 after clear_skinned_model_poses");
        for (const nane::SceneNodeId cid : {char_0, char_1, char_2}) {
            const auto dc = renderer.inspect_rendered_node(cid);
            require(!dc.uses_skinned_pool && dc.draw_vertex_offset == 0,
                    "cleared character draws revert to unskinned offset 0");
            if (is_gpu) {
                require(dc.group_force_lod0 == 0U && dc.group_vertex_offset == 0,
                        "cleared character GPU group reverts to unskinned");
            }
        }

        renderer.invalidate_editor_scene();
        require(renderer.editor_scene_needs_sync(),
                "invalidate_editor_scene sets editor_scene_needs_sync");
        std::string stop_err;
        const bool stop_ok =
            renderer.update_editor_scene(authored_view, temp_assets.path(), stop_err);
        require(stop_ok, "editor Stop rebuilds authored scene: " + stop_err);
        render_frames(2U);
        require(renderer.inspect_rendered_node(mover).packet_current == t0,
                "editor Stop restores authored transform T0");

        auto preview = nane::prepare_model_asset(temp_assets.path(), std::string(doc.node(char_2)->get().asset_path));
        require(preview.model.has_value(), "prepare studio model before touching resident resources");
        preview.textures.emplace_back().error = "missing preview texture";
        require(!renderer.replace_editor_preview_model(preview, stop_err) &&
                    stop_err.find("missing preview texture") != std::string::npos &&
                    renderer.inspect_rendered_node(char_2).has_model_draw,
                "an incomplete preview keeps the current scene drawable");
        preview.textures.pop_back();
        require(renderer.replace_editor_preview_model(preview, stop_err), "upload prepared preview: " + stop_err);
        require(renderer.update_editor_scene(authored_view, temp_assets.path(), stop_err),
                "restore authored instances using the prepared preview: " + stop_err);
        render_frames(2U);
        require(renderer.inspect_rendered_node(char_2).has_model_draw, "prepared preview binds to the scene");

        renderer.reset_editor_asset_cache();
        render_frames(3U);
        require(renderer.editor_scene_needs_sync() && renderer.instance_count() == 0U &&
                    renderer.triangle_count() == 0U && !renderer.inspect_rendered_node(char_2).has_model_draw,
                "cache reset leaves a drawable empty scene until the next submission");
        require(renderer.update_editor_scene(authored_view, temp_assets.path(), stop_err),
                "resubmit the same authored revision after cache reset: " + stop_err);
        render_frames(2U);
        require(renderer.inspect_rendered_node(char_2).has_model_draw,
                "the model renders again after the assets are reloaded");
    }

    if (renderer.gpu_visibility_available()) {
        constexpr std::string_view model_path = "hero/studio.naneasset.json";
        doc.node(char_2)->get().asset_path = model_path;
        doc.mark_content_changed();
        const auto studio_view = doc.build_render_view(cube_instances, model_instances, light_instances);
        std::string error;
        require(renderer.update_editor_scene(studio_view, temp_assets.path(), error), "load studio LOD fixture: " + error);
        const auto pose = make_pose(glm::vec3(0.0F, 0.2F, 0.0F));
        renderer.set_skinned_model_pose(char_2, model_path, pose);
        render_frames(3U);
        const auto diag = renderer.inspect_rendered_node(char_2);
        require(diag.uses_skinned_pool && diag.has_visibility_group && !diag.group_force_lod0 &&
                diag.indirect_index_counts.back() > 0U &&
                diag.indirect_vertex_offsets.back() == diag.draw_vertex_offset,
                "studio character has a skinned LOD5 indirect draw with the current pose offset");
        renderer.clear_skinned_model_poses();

        constexpr std::string_view displaced = "hero/relief.naneasset.json";
        doc.node(char_2)->get().asset_path = displaced;
        doc.mark_content_changed();
        const auto surface = doc.build_render_view(cube_instances, model_instances, light_instances);
        require(renderer.update_editor_scene(surface, temp_assets.path(), error), "load skinned relief: " + error);
        renderer.set_skinned_model_pose(char_2, displaced, pose);
        const std::array lamp{nane::RuntimePointLight{.position={0.F,-2.F,-24.F}, .range=6.F}};
        require(renderer.set_runtime_lights(lamp, 1.F), "shadow cube near a distant skinned surface");
        render_frames(3U);
        const auto distant = renderer.inspect_rendered_node(char_2);
        const auto* mode = SDL_getenv("NANE_SPOM_LOD");
        const bool automatic = !mode || std::string_view(mode) != "0";
        require(distant.uses_skinned_pool && distant.has_visibility_group &&
                    (automatic ? !distant.group_force_lod0 && distant.indirect_index_counts.back() > 0U &&
                                     distant.indirect_vertex_offsets.back() == distant.draw_vertex_offset &&
                                     distant.camera_spom_weight == 0.F
                               : distant.group_force_lod0 && distant.camera_spom_weight == 1.F),
                "masked skinned relief exposes authored far ranges and flattens in the camera only");
        require(renderer.set_runtime_transform(char_2, make_rows({0.F,0.F,-2.F})), "approach skinned relief");
        render_frames(3U);
        require(renderer.inspect_rendered_node(char_2).camera_spom_weight == 1.F, "restore portrait relief");
        require(renderer.set_runtime_lights({}, 1.F), "clear skinned relief light");
        renderer.clear_skinned_model_poses();
        doc.node(char_2)->get().asset_path = model_path;
        doc.mark_content_changed();
    }

    // Opposite scalar weights must move independent instances in opposite directions.
    {
        constexpr std::string_view path = "hero/face.naneasset.json";
        doc.node(char_0)->get().asset_path = path;
        doc.node(char_1)->get().asset_path = path;
        doc.mark_content_changed();
        const auto view = doc.build_render_view(cube_instances, model_instances, light_instances);
        std::string error;
        require(renderer.update_editor_scene(view, temp_assets.path(), error), "load morph fixture: " + error);
        const auto morph = [](const float weight) {
            return std::array{glm::mat4(1.F), glm::mat4(1.F),
                glm::translate(glm::mat4(1.F), glm::vec3(weight, 0.F, 0.F))};
        };
        renderer.set_skinned_model_pose(char_0, path, morph(1.F));
        renderer.set_skinned_model_pose(char_1, path, morph(-1.F));
        render_frames(3U);
        const auto shot = capture_frame();
        const auto half = shot.height / 2U;
        const auto above = [&](unsigned x) {
            return sum_red_dominance(shot, shot.width*x/100U, 0U, shot.width*(x+21)/100U, half);
        };
        const auto below = [&](unsigned x) {
            return sum_red_dominance(shot, shot.width*x/100U, half, shot.width*(x+21)/100U, shot.height);
        };
        require(above(25) > 5000U && above(25) > below(25)*4U, "positive morph moves left patch up");
        require(below(54) > 5000U && below(54) > above(54)*4U, "negative morph moves right patch down");
        renderer.clear_skinned_model_poses();
    }

    {
        constexpr std::string_view path="hero/hair.naneasset.json";
        doc.node(char_0)->get().asset_path=path;
        doc.node(char_1)->get().asset_path=path;
        doc.mark_content_changed();
        const auto view=doc.build_render_view(cube_instances,model_instances,light_instances);
        std::string error;
        require(renderer.update_editor_scene(view,temp_assets.path(),error),"load TressFX fixtures: "+error);
        const auto pose=make_pose(glm::vec3(0.F));
        renderer.set_skinned_model_pose(char_0,path,pose);
        renderer.set_skinned_model_pose(char_1,path,pose);
        render_frames(5U);
        const auto left=renderer.inspect_rendered_node(char_0);
        const auto right=renderer.inspect_rendered_node(char_1);
        const char* setting=SDL_getenv("NANE_TRESSFX");
        const bool disabled=setting && std::string_view(setting)=="0";
        require(left.uses_skinned_pool && right.uses_skinned_pool &&
                right.draw_vertex_offset-left.draw_vertex_offset==(disabled?50:66),
                "pair of TressFX instances reserve disjoint motion history");
        using nane::HairMode;
        const auto original_hair = renderer.hair_render_settings();
        const auto original_counts = renderer.hair_draw_stats();
        require(!renderer.set_hair_render_settings({HairMode::full,-.25F}) &&
                !renderer.set_hair_render_settings({HairMode::mesh,1.1F}) &&
                !renderer.set_hair_render_settings({static_cast<HairMode>(255),1.F}) &&
                renderer.hair_render_settings()==original_hair,"reject invalid hair controls atomically");
        require(renderer.set_hair_render_settings({HairMode::mesh}),"switch off hair without reloading");
        render_frames(4U);
        require(!renderer.hair_draw_stats().guides && !renderer.hair_draw_stats().fibers,
                "baked view skips hair simulation and all fine hairs");
        require(renderer.set_hair_render_settings({HairMode::motion})==!disabled,
                "respect startup simulation capability");
        render_frames(4U);
        require(renderer.hair_draw_stats().guides==(disabled?0U:2U) &&
                renderer.hair_draw_stats().fibers==0,"restore motion on frozen skeletons");
        if (original_hair.mode==HairMode::full) {
            require(renderer.set_hair_render_settings({HairMode::full,.5F}),"switch fiber budget");
            render_frames(3U);
            require(original_counts.fibers>0 && renderer.hair_draw_stats().fibers*2==original_counts.fibers,
                    "halve the actual child instance count with no asset upload");
        } else {
            require(!renderer.set_hair_render_settings({HairMode::full}),"honor disabled hair resources");
        }
        require(renderer.set_hair_render_settings(original_hair),"restore original hair controls");
        render_frames(3U);
        require(renderer.inspect_rendered_node(char_1).draw_vertex_offset==right.draw_vertex_offset &&
                renderer.hair_draw_stats().fibers==original_counts.fibers,
                "quality switches preserve allocations and draw counts");
        // Move the scene node while its bone palette stays frozen, then
        // cross the simulation distance and return to a fresh history.
        auto turn=make_rows(glm::vec3(1.4F,0.F,-6.F));
        require(renderer.set_runtime_transform(char_1,turn),"prime hair node transform");
        render_frames(2U);
        turn.x={.9998F,-.02F,0.F,1.415F};
        turn.y={.02F,.9998F,0.F,0.F};
        require(renderer.set_runtime_transform(char_1,turn),"move hair node");
        render_frames(2U);
        require(renderer.set_runtime_transform(char_1,make_rows({1.4F,0.F,-38.F})),"far hair");
        render_frames(3U);
        require(renderer.set_runtime_transform(char_1,turn),"near hair");
        render_frames(3U);
        renderer.remove_skinned_model_pose(char_0);
        renderer.set_skinned_model_pose(char_1,path,make_pose(glm::vec3(.1F,0,0)));
        render_frames(4U);
        require(renderer.inspect_rendered_node(char_1).draw_vertex_offset==0,
                "TressFX history is rebuilt after palette compaction");
        renderer.clear_skinned_model_poses();
        constexpr std::string_view attached="hero/attached.naneasset.json";
        doc.node(char_0)->get().asset_path=attached;
        doc.node(char_1)->get().asset_path=attached;
        doc.mark_content_changed();
        require(renderer.update_editor_scene(doc.build_render_view(cube_instances,model_instances,light_instances),
                                             temp_assets.path(),error),"load attached fibres: "+error);
        renderer.set_skinned_model_pose(char_0,attached,pose);
        renderer.set_skinned_model_pose(char_1,attached,pose);
        render_frames(4U);
        require(renderer.inspect_rendered_node(char_1).draw_vertex_offset==50,
                "facial strips keep both palettes adjacent without a history allocation");
        if (original_hair.mode==HairMode::full) {
            // Each actor has one strip with three fibers and two with five.
            // At 50% the pair of five-fiber strips must split into 3 + 2.
            require(renderer.hair_draw_stats().fibers==26,"two independent 13-fiber faces");
            for (const auto& [fraction,total] : std::array{
                    std::pair{.5F,14U}, std::pair{.25F,6U}, std::pair{.08F,2U},
                    std::pair{0.F,0U}, std::pair{1.F,26U}}) {
                require(renderer.set_hair_render_settings({HairMode::full,fraction}),"scale facial hair");
                render_frames(3U);
                require(renderer.hair_draw_stats().fibers==total,"round fiber budget once per actor");
            }
        }
        renderer.clear_skinned_model_poses();
    }

    // G. Forward transparent dielectric glass blending (no Bayer screen-door checkerboard).
    {
        const auto write_quad_model = [&](const std::string_view model_name,
                                          const std::string_view material_name,
                                          const float half_extent,
                                          const std::array<float, 4U>& base_color,
                                          const float roughness,
                                          const std::string_view alpha_mode,
                                          const bool is_glass,
                                          const bool double_sided) {
            const std::filesystem::path dir = temp_assets.path() / model_name;
            std::filesystem::create_directories(dir / "mesh");
            std::filesystem::create_directories(dir / "materials");

            std::vector<TestVertex> vertices;
            std::vector<std::uint32_t> indices;
            std::vector<nane::CookedSkinVertex> unused_skin;
            add_quad_patch(vertices, indices, unused_skin, half_extent, 0.0F, 0U);
            const std::array<TestSubmesh, 1U> submeshes{{
                TestSubmesh{
                    .first_index = 0U,
                    .index_count = indices.size(),
                    .material_index = 0U,
                },
            }};
            require(
                write_bytes(dir / "mesh" / "quad.nanemesh", make_mesh_bytes(vertices, indices, submeshes)),
                "write static quad nanemesh");

            Json material{
                {"schema", "nane.asset"},
                {"version", 1U},
                {"kind", "material"},
                {"name", material_name},
                {"alpha_mode", alpha_mode},
                {"glass", is_glass},
                {"double_sided", double_sided},
                {"pbr",
                 {
                     {"base_color", {base_color[0], base_color[1], base_color[2], base_color[3]}},
                     {"metallic", 0.0F},
                     {"roughness", roughness},
                     {"ambient_occlusion", 1.0F},
                 }},
                {"textures", Json::object()},
            };
            if (alpha_mode=="mask") {
                // A green perforated sheet over red. White texels to one
                // side of the aperture enter the shell at depth zero.
                constexpr std::uint32_t size=64;
                for (const bool height:{false,true}) {
                    const std::string usage=height?"displacement":"base_color";
                    std::vector<std::uint8_t> pixels(size*size*4,255);
                    for (std::uint32_t y=0;y<size;++y) for (std::uint32_t x=0;x<size;++x) {
                        const auto offset=4*(y*size+x);
                        if (height) pixels[offset]=x<32?255:16;
                        else if (x>=24 && x<40) pixels[offset+3]=148;
                    }
                    const auto png=nane::encode_png_rgba(pixels,size,size);
                    require(png && write_bytes(dir/(usage+".png"),std::as_bytes(std::span(png.bytes))),
                            "write SPOM test pixels");
                    const auto ref=usage+".nanetexture.json";
                    require(write_json(dir/ref,{{"schema","nane.asset"},{"version",1},{"kind","texture"},
                        {"name",usage},{"usage",usage},{"source",usage+".png"},{"decode","deferred"},
                        {"color_space",height?"linear":"srgb"}}),"write SPOM test texture");
                    material["textures"][usage]=ref;
                }
                material["alpha_cutoff"]=.50F;
                material["spom"]={{"displacement_scale",.80F},{"displacement_center",0.F},{"max_steps",32}};
            }
            require(
                write_json(dir / "materials" / "0_surface.nanematerial.json", material),
                "write static quad material");

            const Json metadata{
                {"schema", "nane.asset"},
                {"version", 1U},
                {"kind", "model"},
                {"name", model_name},
                {"mesh", "mesh/quad.nanemesh"},
                {"generate_lods", false},
                {"geometry",
                 {
                     {"vertex_count", vertices.size()},
                     {"index_count", indices.size()},
                     {"index_type", "uint32"},
                     {"primitive", "triangles"},
                     {"vertex_stride", nane::cooked_mesh_vertex_stride},
                 }},
                {"materials", {"materials/0_surface.nanematerial.json"}},
                {"submeshes",
                 {
                     {
                         {"name", "quad_submesh"},
                         {"first_index", 0U},
                         {"index_count", indices.size()},
                         {"material_index", 0U},
                         {"material", "materials/0_surface.nanematerial.json"},
                     },
                 }},
            };
            require(
                write_json(dir / (std::string(model_name) + ".naneasset.json"), metadata),
                "write static quad naneasset.json");
        };

        write_quad_model(
            "opaque_bg",
            "OpaqueRed",
            2.0F,
            {1.0F, 0.05F, 0.03F, 1.0F},
            0.8F,
            "opaque",
            false,
            true);
        write_quad_model(
            "blue_glass",
            "BlueGlass",
            2.5F,
            {0.08F, 0.55F, 0.95F, 0.35F},
            0.06F,
            "blend",
            true,
            true);

        write_quad_model("relief","Perforated",2.5F,{.025F,.96F,.025F,.8F},.76F,"mask",false,true);
        const auto build_glass_scene = [&](const bool include_glass) {
            nane::SceneDocument glass_doc;
            static_cast<void>(glass_doc.create_node("Sky", nane::SceneNodeKind::environment));
            static_cast<void>(glass_doc.create_node("Sun", nane::SceneNodeKind::directional_light));
            const nane::SceneNodeId light_id =
                glass_doc.create_node("KeyLight", nane::SceneNodeKind::point_light);
            if (auto node = glass_doc.node(light_id)) {
                node->get().transform.translation = glm::vec3(0.0F, 0.0F, -1.5F);
                node->get().light = nane::PunctualLight{
                    .color = glm::vec3(1.0F, 1.0F, 1.0F),
                    .intensity_candela = 900.0F,
                    .range = 30.0F,
                };
            }
            const nane::SceneNodeId bg_id =
                glass_doc.create_node("BgQuad", nane::SceneNodeKind::model);
            if (auto node = glass_doc.node(bg_id)) {
                node->get().asset_path = "opaque_bg/opaque_bg.naneasset.json";
                node->get().transform.translation = glm::vec3(0.0F, 0.0F, -5.5F);
            }
            if (include_glass) {
                const nane::SceneNodeId glass_id =
                    glass_doc.create_node("GlassQuad", nane::SceneNodeKind::model);
                if (auto node = glass_doc.node(glass_id)) {
                    node->get().asset_path = "blue_glass/blue_glass.naneasset.json";
                    node->get().transform.translation = glm::vec3(0.0F, 0.0F, -4.0F);
                }
            }
            return glass_doc;
        };

        struct PatchMetrics final {
            double mean_r = 0.0;
            double mean_g = 0.0;
            double mean_b = 0.0;
            double mean_neighbor_diff = 0.0;
        };
        const auto measure_center_patch = [](const nane::ScreenshotCapture& shot) {
            const std::uint32_t cx = shot.width / 2U;
            const std::uint32_t cy = shot.height / 2U;
            const std::uint32_t x0 = cx > 8U ? cx - 8U : 0U;
            const std::uint32_t y0 = cy > 8U ? cy - 8U : 0U;
            const std::uint32_t x1 = std::min(shot.width, x0 + 16U);
            const std::uint32_t y1 = std::min(shot.height, y0 + 16U);
            std::uint64_t sum_r = 0U;
            std::uint64_t sum_g = 0U;
            std::uint64_t sum_b = 0U;
            std::uint64_t sample_count = 0U;
            std::uint64_t diff_sum = 0U;
            std::uint64_t diff_pairs = 0U;
            const auto pixel_idx = [&](const std::uint32_t x, const std::uint32_t y) {
                return (static_cast<std::size_t>(y) * shot.width + x) * 4U;
            };
            const auto abs_u8 = [](const std::uint8_t a, const std::uint8_t b) noexcept {
                return static_cast<std::uint64_t>(a > b ? (a - b) : (b - a));
            };
            for (std::uint32_t y = y0; y < y1; ++y) {
                for (std::uint32_t x = x0; x < x1; ++x) {
                    const std::size_t idx = pixel_idx(x, y);
                    sum_r += shot.rgba[idx + 0U];
                    sum_g += shot.rgba[idx + 1U];
                    sum_b += shot.rgba[idx + 2U];
                    ++sample_count;
                    if (x + 1U < x1) {
                        const std::size_t right = pixel_idx(x + 1U, y);
                        diff_sum += abs_u8(shot.rgba[idx + 0U], shot.rgba[right + 0U]);
                        diff_sum += abs_u8(shot.rgba[idx + 1U], shot.rgba[right + 1U]);
                        diff_sum += abs_u8(shot.rgba[idx + 2U], shot.rgba[right + 2U]);
                        diff_pairs += 3U;
                    }
                    if (y + 1U < y1) {
                        const std::size_t down = pixel_idx(x, y + 1U);
                        diff_sum += abs_u8(shot.rgba[idx + 0U], shot.rgba[down + 0U]);
                        diff_sum += abs_u8(shot.rgba[idx + 1U], shot.rgba[down + 1U]);
                        diff_sum += abs_u8(shot.rgba[idx + 2U], shot.rgba[down + 2U]);
                        diff_pairs += 3U;
                    }
                }
            }
            require(sample_count > 0U && diff_pairs > 0U, "center patch is non-empty");
            return PatchMetrics{
                .mean_r = static_cast<double>(sum_r) / static_cast<double>(sample_count),
                .mean_g = static_cast<double>(sum_g) / static_cast<double>(sample_count),
                .mean_b = static_cast<double>(sum_b) / static_cast<double>(sample_count),
                .mean_neighbor_diff =
                    static_cast<double>(diff_sum) / static_cast<double>(diff_pairs),
            };
        };

        for (const nane::VisibilitySettings::Backend backend : backends) {
            const bool is_gpu = backend == nane::VisibilitySettings::Backend::gpu;
            renderer.invalidate_editor_scene();
            nane::VisibilitySettings vis{};
            vis.frustum = true;
            vis.occlusion = is_gpu;
            vis.lod = true;
            vis.dynamic_shadows = true;
            vis.backend = backend;
            vis.coarse_front_to_back = true;
            renderer.set_visibility_settings(vis);

            std::vector<nane::SceneGpuInstance> cubes_bg;
            std::vector<nane::SceneModelInstance> models_bg;
            std::vector<nane::ScenePunctualLight> lights_bg;
            nane::SceneDocument doc_bg = build_glass_scene(false);
            const nane::SceneRenderView view_bg =
                doc_bg.build_render_view(cubes_bg, models_bg, lights_bg);
            std::string sync_err;
            require(renderer.update_editor_scene(view_bg, temp_assets.path(), sync_err),
                    "sync opaque background scene: " + sync_err);
            render_frames(3U);
            const nane::ScreenshotCapture shot_bg = capture_frame();
            const PatchMetrics m_bg = measure_center_patch(shot_bg);
            require(m_bg.mean_r > 80.0 && m_bg.mean_r > m_bg.mean_b + 30.0,
                    "opaque background quad renders bright red before glass overlay");

            if (is_gpu) {
                // The first instance is outside, but the second must keep the draw alive.
                auto pair = build_glass_scene(false);
                const auto second = pair.create_node("SecondQuad", nane::SceneNodeKind::model);
                auto& quad = pair.node(second).value().get();
                quad.asset_path = "opaque_bg/opaque_bg.naneasset.json";
                quad.transform.translation = {0.F, 0.F, -5.5F};
                const auto view = pair.build_render_view(cubes_bg, models_bg, lights_bg);
                require(models_bg.size() == 2U, "two opaque instances for group visibility");
                models_bg[0].model_row_0.w = -100.F;
                renderer.invalidate_editor_scene();
                require(renderer.update_editor_scene(view, temp_assets.path(), sync_err), "sync mixed visibility");
                render_frames(3U);
                const auto mixed = measure_center_patch(capture_frame());
                require(mixed.mean_r > mixed.mean_b + 30.0, "a partially visible group still renders");

                view_matrix = nane::FlyCamera({45.F, 0.F, 0.F}, -1.57079632679F, 0.F).view_matrix();
                render_frames(3U);
                const auto away = measure_center_patch(capture_frame());
                require(away.mean_r < away.mean_b + 30.0, "camera movement hides both instances");
                view_matrix = camera.view_matrix();
                const auto back = measure_center_patch(capture_frame());
                require(back.mean_r > back.mean_b + 30.0, "returning to the view restores the group");

                models_bg[1].model_row_0.w = 100.F;
                renderer.invalidate_editor_scene();
                require(renderer.update_editor_scene(view, temp_assets.path(), sync_err), "sync offscreen group");
                render_frames(3U);
                const auto empty = measure_center_patch(capture_frame());
                require(empty.mean_r < empty.mean_b + 30.0, "offscreen group leaves the background clear");
                require(renderer.set_runtime_transform(models_bg[1].id, make_rows({0.F, 0.F, -5.5F})),
                        "move one instance into view without rebuilding the scene");
                const auto moved = measure_center_patch(capture_frame());
                require(moved.mean_r > moved.mean_b + 30.0, "moving an instance restores the rejected group");
                renderer.invalidate_editor_scene();

                // A posed actor must not invalidate a stationary wall. Moving
                // the wall itself must reveal the background on the first frame.
                write_quad_model("wall", "OpaqueGreen", 3.F, {.02F, 1.F, .02F, 1.F}, .8F, "opaque", false, true);
                auto occluders = build_glass_scene(false);
                const auto wall = occluders.create_node("Wall", nane::SceneNodeKind::model);
                auto& front = occluders.node(wall).value().get();
                front.asset_path = "wall/wall.naneasset.json";
                front.transform.translation = {0.F, 0.F, -3.75F};
                const auto actor = occluders.create_node("Actor", nane::SceneNodeKind::model);
                auto& animated = occluders.node(actor).value().get();
                animated.asset_path = "hero/hero.naneasset.json";
                animated.transform.translation = {6.F, 0.F, -9.F};
                const auto staged = occluders.build_render_view(cubes_bg, models_bg, lights_bg);
                const auto previous_depth = renderer.depth_prepass();
                require(renderer.set_depth_prepass(nane::DepthPrepass::full), "enable full prepass for Hi-Z");
                auto settings = vis;
                settings.occlusion_threshold = 1;
                renderer.set_visibility_settings(settings);
                require(renderer.update_editor_scene(staged, temp_assets.path(), sync_err), "sync wall and actor");
                const auto raise = make_pose({0.F, 1.F, 0.F});
                const auto lower = make_pose({0.F, -1.F, 0.F});
                renderer.set_skinned_model_pose(actor, "hero/hero.naneasset.json", raise);
                render_frames(6U);
                const auto covered = measure_center_patch(capture_frame());
                require(covered.mean_g > covered.mean_r + 30.0, "rigid prepass draws the wall");
                renderer.set_skinned_model_pose(actor, "hero/hero.naneasset.json", lower);
                render_frames(1U);
                require(!renderer.mesh_shader_stats().hiz_dispatches, "reuse rigid Hi-Z after pose change");
                const auto rear = std::ranges::find_if(models_bg, [](const auto& m) {
                    return m.asset_path == "opaque_bg/opaque_bg.naneasset.json";
                });
                require(rear != models_bg.end(), "moving rear panel");
                const auto slide = [&](float x, float z) {
                    require(renderer.set_runtime_transform(rear->id, make_rows({x,0.F,z}, glm::vec3(.4F))),
                            "move panel relative to the stationary wall");
                };
                auto without_depth_tests = settings;
                without_depth_tests.occlusion = false;
                renderer.set_visibility_settings(without_depth_tests);
                slide(0.F, -2.5F);
                const auto reference_panel = measure_center_patch(capture_frame());
                renderer.set_visibility_settings(settings);
                slide(-.15F, -5.5F);
                render_frames(7U);
                const auto hidden = renderer.visibility_statistics();
                for (unsigned n = 0; n < 9; ++n) {
                    slide(-.1F + .02F * float(n), -5.5F);
                    render_frames(1U);
                }
                const auto moving = renderer.visibility_statistics();
                std::cout << "Behind rigid wall visible " << hidden.visible << " to " << moving.visible
                          << " occluded " << hidden.occlusion_rejected << " to " << moving.occlusion_rejected << '\n';
                require(hidden.occlusion_rejected && hidden.visible == moving.visible &&
                        hidden.occlusion_rejected == moving.occlusion_rejected,
                        "movement behind a stationary wall should remain occluded");
                slide(0.F, -2.5F);
                const auto near_panel = measure_center_patch(capture_frame());
                std::cout << "Emerging panel R,G,B " << near_panel.mean_r << "," << near_panel.mean_g << ","
                          << near_panel.mean_b << " uncull " << reference_panel.mean_r << "," << reference_panel.mean_g
                          << "," << reference_panel.mean_b << " wall " << covered.mean_r << "," << covered.mean_g << '\n';
                // The key light nearly saturates this close surface. Compare
                // with its unculled image at the same pose and exposure.
                require(reference_panel.mean_r > covered.mean_r + 20.0 &&
                        std::abs(near_panel.mean_r - reference_panel.mean_r) <= 1.0 &&
                        std::abs(near_panel.mean_g - reference_panel.mean_g) <= 1.0 &&
                        std::abs(near_panel.mean_b - reference_panel.mean_b) <= 1.0,
                        "moving panel emerges on its first frame");
                slide(0.F, -5.5F);
                const auto returned = measure_center_patch(capture_frame());
                require(returned.mean_g > returned.mean_r + 30.0, "return behind the rigid wall");
                require(renderer.set_runtime_transform(wall, make_rows({15.F, 0.F, -3.75F})), "move wall");
                const auto revealed = measure_center_patch(capture_frame());
                require(revealed.mean_r > revealed.mean_g + 30.0, "vacated rigid depth cannot hide the background");
                require(renderer.set_depth_prepass(nane::DepthPrepass::off), "disable prepass after rigid depth");
                render_frames(1U);
                require(renderer.mesh_shader_stats().hiz_dispatches > 0, "rebuild full scene Hi-Z after mode switch");
                require(renderer.set_depth_prepass(previous_depth), "restore depth setting");
                renderer.clear_skinned_model_poses();
                renderer.set_visibility_settings(vis);
                renderer.invalidate_editor_scene();
            }

            std::vector<nane::SceneGpuInstance> cubes_glass;
            std::vector<nane::SceneModelInstance> models_glass;
            std::vector<nane::ScenePunctualLight> lights_glass;
            nane::SceneDocument doc_glass = build_glass_scene(true);
            const nane::SceneRenderView view_glass =
                doc_glass.build_render_view(cubes_glass, models_glass, lights_glass);
            require(renderer.update_editor_scene(view_glass, temp_assets.path(), sync_err),
                    "sync transparent glass scene: " + sync_err);
            render_frames(3U);
            const nane::ScreenshotCapture shot_glass = capture_frame();
            const PatchMetrics m_glass = measure_center_patch(shot_glass);
            require(m_glass.mean_r > 35.0 && m_glass.mean_r < m_bg.mean_r,
                    "dielectric glass transmits attenuated red background behind it");
            require(m_glass.mean_b > m_bg.mean_b + 12.0 && m_glass.mean_g > m_bg.mean_g + 8.0,
                    "dielectric glass contributes cyan-blue tint/reflection over background");
            require(m_glass.mean_neighbor_diff < 6.0,
                    "transparent glass blends smoothly without Bayer screen-door checkerboard");
            if (is_gpu && renderer.fsr3_available()) {
                require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::fsr3), "activate scaled FSR");
                render_frames(6);
                const auto scaled = measure_center_patch(capture_frame());
                require(scaled.mean_r > 35.0 && scaled.mean_g > m_bg.mean_g + 8.0,
                        "scaled FSR keeps the textured surface behind glass");
                require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::off), "restore native rendering");
            }

            // Test a material that does not use the strand lighting model.
            // The texture alpha alone is above the cutoff in the hole, but
            // multiplying by the material factor puts it below the cutoff.
            renderer.invalidate_editor_scene();
            auto cutout=build_glass_scene(false);
            const auto sheet=cutout.create_node("Relief",nane::SceneNodeKind::model);
            auto& surface=cutout.node(sheet)->get();
            surface.asset_path="relief/relief.naneasset.json";
            surface.transform.translation={0.F,0.F,-4.F};
            const auto view=cutout.build_render_view(cubes_glass,models_glass,lights_glass);
            require(renderer.update_editor_scene(view,temp_assets.path(),sync_err),"load cutout relief: "+sync_err);
            const std::array point{nane::RuntimePointLight{.position={.45F,.45F,-1.8F},.range=10.F}};
            const auto authored_count=renderer.local_light_count();
            auto plain=point.front();
            plain.source_radius=nane::RuntimePointLight::unshadowed;
            plain.position.x=150.F;
            std::vector<nane::RuntimePointLight> mixed(2*nane::max_shadowed_runtime_lights,plain);
            mixed.back()=point.front();
            require(renderer.set_runtime_lights(mixed,1.F) && renderer.local_light_count()==authored_count+mixed.size(),
                    "surface lights share the scene buffer without consuming shadow slots");
            render_frames(3U);
            mixed.front().scattering=.1F;
            mixed.front().position = point.front().position;
            require(renderer.set_runtime_lights(mixed,1.F),"volume need not reserve a shadow cube");
            render_frames(3U);
            mixed.front().scattering = 1.1F;
            require(!renderer.set_runtime_lights(mixed,1.F),"reject invalid volume without dropping the batch");
            std::fill(mixed.begin(),mixed.end(),point.front());
            require(!renderer.set_runtime_lights(mixed,1.F) && renderer.local_light_count()==authored_count+mixed.size(),
                    "shadow overflow preserves mixed batch");
            mixed.assign(nane::maximum_local_lights+1,plain);
            require(!renderer.set_runtime_lights(mixed,1.F),"surface lights respect the total scene budget");
            require(renderer.set_runtime_lights(std::span{&plain,1U},1.F),"remove all cached cube lights");
            render_frames(3U);
            require(renderer.set_runtime_lights(point,1.F),"enable point shadow atlas");
            const auto initial=renderer.depth_prepass();
            for (const auto mode:{nane::DepthPrepass::off,nane::DepthPrepass::full}) {
                require(renderer.set_depth_prepass(mode),"change SPOM prepass");
                render_frames(5U);
                for (int i=0;i<120 && renderer.resident_editor_texture_count()<2;++i) render_frames(1U);
                const auto shot=capture_frame();
                const auto center=measure_center_patch(shot);
                require(center.mean_r>80 && center.mean_r>center.mean_g+30,
                        "masked SPOM hole reveals the red background through the prepass");
                for (const auto x:{shot.width/3,2*shot.width/3}) {
                    const auto i=4*(std::size_t(shot.height/2)*shot.width+x);
                    require(shot.rgba[i+1]>shot.rgba[i]+25,"both relief heights keep opaque green texels");
                }
            }
            require(renderer.set_depth_prepass(initial,false),"restore depth mode");
            const auto* spom_lod = SDL_getenv("NANE_SPOM_LOD");
            const bool automatic = !spom_lod || std::string_view(spom_lod) != "0";
            const auto near_sheet = renderer.inspect_rendered_node(sheet);
            require(near_sheet.camera_spom_weight == 1.F, "near masked surface uses SPOM");
            if (is_gpu) {
                require(near_sheet.has_visibility_group && near_sheet.group_force_lod0 == (automatic ? 0U : 1U),
                        "SPOM only locks indirect draws to LOD0 in legacy mode");
            }
            // Keep the panel on screen with the same material and make its
            // relief subpixel. Then return without rebuilding the scene.
            require(renderer.set_runtime_transform(sheet, make_rows({0.F, 0.F, -20.F}, glm::vec3(.0005F))),
                    "minify masked relief");
            render_frames(3U);
            require(renderer.inspect_rendered_node(sheet).camera_spom_weight == (automatic ? 0.F : 1.F),
                    "subpixel masked surface switches to ordinary cutout");
            auto full_detail = vis;
            full_detail.lod = false;
            renderer.set_visibility_settings(full_detail);
            render_frames(2U);
            require(renderer.inspect_rendered_node(sheet).camera_spom_weight == 1.F,
                    "disabling LOD restores material detail");
            renderer.set_visibility_settings(vis);
            require(renderer.set_runtime_transform(sheet, make_rows({0.F, 0.F, -4.F})), "return masked relief");
            render_frames(3U);
            require(renderer.inspect_rendered_node(sheet).camera_spom_weight == 1.F,
                    "a moving surface recovers SPOM on approach");
            require(renderer.set_runtime_lights({},1.F),"clear point shadow atlas");
            const auto source=cutout.create_node("Emitter",nane::SceneNodeKind::point_light);
            auto& lamp=cutout.node(source)->get();
            lamp.light.cast_shadows=true;
            lamp.transform.translation={0,1,-2};
            require(cutout.set_component(source,nane::light_emitter_type,
                    {{"shape",1},{"columns",2},{"width",.5F},{"shadow_near",.05F},{"initial_gain",0.F},{"profile",27}}),"set shadowed line");
            const auto with_points=cutout.build_render_view(cubes_glass,models_glass,lights_glass);
            require(renderer.update_editor_scene(with_points,temp_assets.path(),sync_err),"load authored points: "+sync_err);
            require(renderer.local_light_count()==authored_count+2,"one binding controls two point samples");
            require(lights_glass.back().initial_gain==0.F && lights_glass.back().gpu.profile_id()==27
                    && renderer.set_runtime_light_gain(source,1.F),"start dark and enable the original rated intensity");
            render_frames(3);
            mixed.assign(nane::max_point_shadow_cubes-1,point.front());
            require(!renderer.set_runtime_lights(mixed,1.F),"authored points reserve two cube slots");
            std::array<nane::RuntimeEmitter,2> batch{};
            batch[0].type = nane::PunctualLightType::spot;
            batch[0].world[3] = {0.F,.5F,-1.F,1.F};
            batch[0].light.cast_shadows = true;
            batch[0].emitter.density = .01F;
            batch[1].world[3] = {1.F,.5F,-2.F,1.F};
            batch[1].emitter = {.shape=nane::LightEmitter::Shape::rectangle, .columns=2, .rows=2};
            batch[1].light.cast_shadows = true;
            require(renderer.set_runtime_emitters(batch) && renderer.local_light_count()==authored_count+7,
                    "spot and sampled area batch shares authored atlas");
            render_frames(3U);
            auto compact = std::array{point.front(), plain};
            compact[1].scattering = .003F;
            require(renderer.set_runtime_light_batch(batch, compact) && renderer.local_light_count()==authored_count+9,
                    "area, cone, compact shadow cube and low-density air share one submission");
            render_frames(3U);
            compact[1].scattering = 1.01F;
            require(!renderer.set_runtime_light_batch(batch, compact) &&
                    !renderer.set_runtime_light_batch(batch, mixed) &&
                    renderer.local_light_count()==authored_count+9,
                    "a bad compact suffix or excessive combined cube count preserves both lists");
            render_frames(3U);
            require(renderer.set_runtime_light_batch(batch, point, 0.F) &&
                    renderer.local_light_count()==authored_count+2, "zero gain clears both lists");
            std::swap(batch[0],batch[1]);
            batch[1].light.outer_cone_degrees = 50;
            require(renderer.set_runtime_emitters(batch), "reorder mixed batch and edit cone");
            render_frames(3U);
            batch[1].light.inner_cone_degrees = 60;
            require(!renderer.set_runtime_emitters(batch) && renderer.local_light_count()==authored_count+7,
                    "invalid last cone preserves all lights");
            batch[1].light.inner_cone_degrees = 10;
            batch[0].emitter.rows = nane::max_point_shadow_cubes;
            require(!renderer.set_runtime_emitters(batch), "mixed batch cannot exceed atlas");
            batch[0].light.cast_shadows = false;
            require(renderer.set_runtime_emitters(batch), "large unshadowed emitter needs no cube slots");
            render_frames(3U);
            require(renderer.set_runtime_lights(point,1.F),"share atlas with runtime light");
            render_frames(3);
            require(renderer.set_runtime_light_gain(source,0.F) && !renderer.set_runtime_light_gain(source,-1.F) &&
                    !renderer.set_runtime_light_gain({},1.F), "independent runtime switch for an authored emitter");
            render_frames(3);
            require(renderer.set_runtime_light_gain(source,.5F),"dim all samples of one emitter");
            renderer.reset_runtime_light_gains();
            require(renderer.set_runtime_transform(source,make_rows({1.F,1.F,-2.F})),"move all point samples");
            render_frames(3);
            require(renderer.set_runtime_lights({},1.F),"preserve authored points after runtime removal");
            render_frames(3);
            require(cutout.remove_component(source,nane::light_emitter_type),"collapse emitter to one point");
            const auto one=cutout.build_render_view(cubes_glass,models_glass,lights_glass);
            require(renderer.update_editor_scene(one,temp_assets.path(),sync_err),"refresh cube slots: "+sync_err);
            require(renderer.set_runtime_lights(mixed,1.F),"reuse released cube slot at atlas capacity");
            require(renderer.set_runtime_lights({},1.F),"drop transient batch before next scenario");
            render_frames(3);
        }
    }

    // A flat surface reflects a light at (0, 0, -6) near (0, -1, -3).
    // No volume, GI, visible light mesh or moving wave can account for this highlight.
    for (const auto kind : {nane::SceneNodeKind::ocean, nane::SceneNodeKind::lake}) {
        renderer.set_lighting_paused(true);
        renderer.invalidate_editor_scene();
        nane::SceneDocument water;
        auto& surface = water.node(water.create_node("Water", kind))->get();
        surface.transform.translation = {0.F, -1.F, -4.F};
        surface.ocean.wave_height = 0.F;
        surface.ocean.foam = 0.F;
        surface.ocean.transparency = 0.F;
        surface.ocean.width = surface.ocean.length = 20.F;
        std::string error;
        const auto view = water.build_render_view(cube_instances, model_instances, light_instances);
        require(renderer.update_editor_scene(view, temp_assets.path(), error), "load water: " + error);
        const std::array lamp{nane::RuntimePointLight{
            .position = {0.F, 0.F, -6.F}, .range = 8.F, .color = {1.F, 0.F, 0.F},
            .intensity_candela = 250.F, .source_radius = nane::RuntimePointLight::unshadowed,
            .voxel_gi = false}};
        render_frames(3);
        const auto baseline = capture_frame();
        const auto red_changes = [&](const nane::ScreenshotCapture& shot) {
            require(shot.width == baseline.width && shot.height == baseline.height, "water capture extents");
            unsigned changed = 0;
            for (auto y = shot.height / 2; y < shot.height; ++y) {
                for (auto x = shot.width / 4; x < 3 * shot.width / 4; ++x) {
                    const auto offset = (std::size_t(y) * shot.width + x) * 4;
                    if (shot.rgba[offset] > baseline.rgba[offset] + 12) ++changed;
                }
            }
            return changed;
        };
        for (const auto backend : {nane::LocalLightBackend::forward, nane::LocalLightBackend::clustered}) {
            require(renderer.set_local_light_backend(backend), "choose water light backend");
            require(renderer.set_runtime_lights(lamp, 1.F), "enable reflected lamp");
            render_frames(3);
            const auto lit = capture_frame();
            require(red_changes(lit) > 15, "water reflects the red point light");
            if (kind == nane::SceneNodeKind::ocean && backend == nane::LocalLightBackend::clustered) {
                // Only the final index emits red. The small black lights around the
                // reflection exercise the spill path without changing its radiance.
                auto dark = lamp.front();
                dark.color = glm::vec3(0.F);
                dark.range = .45F;
                dark.position = {0.F, -1.F, 3.F};
                std::vector<nane::RuntimePointLight> city(nane::maximum_local_lights, dark);
                dark.position.z = -3.F;
                std::fill_n(city.begin(), nane::local_light_inline_count + 1U, dark);
                city.back() = lamp.front();
                require(renderer.set_runtime_lights(city, 1.F) && renderer.local_light_count() == city.size(),
                        "accept the entire local light range");
                render_frames(4);
                const auto dense = renderer.local_light_statistics();
                require(dense.maximum_list_length > nane::local_light_inline_count && !dense.overflow_clusters && !dense.dropped_lights,
                        "a long cluster has a compact list, without dropping lights");
                require(red_changes(capture_frame()) == red_changes(lit),
                        "a light at the last GPU index preserves the reflected highlight");

                // Large overlapping spheres fill the shared pool. Affected
                // cells must evaluate the complete list rather than truncate it.
                dark.position = lamp.front().position;
                dark.range = lamp.front().range;
                city.assign(320, dark);
                city.back() = lamp.front();
                require(renderer.set_runtime_lights(city, 1.F), "submit overlapping volumes");
                render_frames(4);
                const auto saturated = renderer.local_light_statistics();
                require(saturated.overflow_clusters > 0 && !saturated.dropped_lights,
                        "pool saturation selects full evaluation");
                require(red_changes(capture_frame()) == red_changes(lit),
                        "saturated cells retain the reflected light");
                if (renderer.fog_supported()) {
                    // Match the individual draw to the depth-prefix variant
                    // (NANE_FROXEL_VOLUMES=1), including an eye-straddling
                    // source and an interval split over many depth slices.
                    auto haze = lamp.front();
                    haze.position = {0.F, .15F, -2.F};
                    haze.range = 2.8F;
                    haze.intensity_candela = 8.F;
                    haze.scattering = .018F;
                    std::array<nane::RuntimePointLight, 3> air{haze, haze, lamp.front()};
                    air[1].position = {.8F, -.25F, -4.F};
                    air[1].color = {0.F, .5F, 1.F};
                    require(renderer.set_runtime_lights(air, 1.F), "submit overlapping point volumes");
                    require(renderer.set_local_light_backend(nane::LocalLightBackend::forward),
                            "choose independent volume draws");
                    render_frames(4);
                    const auto reference = capture_frame();
                    air[0].scattering = air[1].scattering = 0.F;
                    require(renderer.set_runtime_lights(air, 1.F), "turn off the medium only");
                    render_frames(4);
                    const auto clear = capture_frame();
                    air[0].scattering = air[1].scattering = haze.scattering;
                    require(renderer.set_runtime_lights(air, 1.F) &&
                            renderer.set_local_light_backend(nane::LocalLightBackend::clustered),
                            "choose clustered volume traversal");
                    render_frames(4);
                    const auto check_volume = [&](const char* message) {
                        const auto volume = capture_frame();
                        require(volume.rgba.size() == reference.rgba.size() &&
                                clear.rgba.size() == reference.rgba.size(), "volume capture extents");
                        std::uint64_t variation = 0, signal = 0;
                        for (std::size_t i = 0; i < reference.rgba.size(); ++i) {
                            variation += std::abs(int(reference.rgba[i]) - int(volume.rgba[i]));
                            signal += std::abs(int(reference.rgba[i]) - int(clear.rgba[i]));
                        }
                        require(signal > reference.rgba.size() && variation * 100 < signal, message);
                    };
                    check_volume("volumes integrate each visible chord once up to scene depth");

                    std::array<nane::RuntimeEmitter, 1> marker{};
                    marker[0].light.cast_shadows = true;
                    marker[0].light.intensity_candela = 0.F;
                    require(renderer.set_runtime_light_batch(marker, air), "keep compact points with a shadowed prefix");
                    render_frames(4);
                    check_volume("a mixed prefix keeps compact point scattering at its original precision");

                    // Black spheres keep the reference radiance constant. Behind
                    // the eye they move the two emitting points to the last mask
                    // word. In view they exercise the full-column fallback.
                    auto blank = haze;
                    blank.color = glm::vec3(0.F);
                    blank.range = .18F;
                    const auto check_column = [&](std::size_t count, float z, const char* message) {
                        blank.position = {0.F, 0.F, z};
                        city.assign(count - air.size(), blank);
                        city.insert(city.end(), air.begin(), air.end());
                        require(renderer.set_runtime_lights(city, 1.F), "submit dense column");
                        render_frames(4);
                        const auto stats = renderer.local_light_statistics();
                        require(!stats.dropped_lights && !stats.overflow_clusters, "surface pool fits dense column");
                        if (z < 0.F) require(stats.maximum_list_length > 1024U, "column exceeds froxel list");
                        check_volume(message);
                    };
                    check_column(nane::maximum_local_lights, 3.F, "high volume indices preserve the visible chord");
                    require(!renderer.set_runtime_light_batch(marker, city) &&
                            renderer.local_light_count()==city.size(), "combined lists share the sample limit");
                    check_column(1025U + air.size(), -2.F, "full columns preserve every visible chord");
                }
                require(renderer.set_runtime_lights(lamp, 1.F), "restore one reflected lamp");
                render_frames(3);
            }
            if (renderer.set_bloom_enabled(true)) {
                render_frames(3);
                require(red_changes(capture_frame()) > red_changes(lit), "bloom spreads the reflected highlight");
                if (kind == nane::SceneNodeKind::ocean && backend == nane::LocalLightBackend::clustered) {
                    auto reflective = surface.ocean;
                    reflective.shore_reflections = 0.8F;
                    renderer.set_ocean_surface(reflective);
                    renderer.set_camera_focus_state({.active = true, .focus_distance_meters = 2.F});
                    require(renderer.set_exposure_settings({.mode = nane::ExposureMode::automatic}),
                            "meter the scene before bloom");
                    render_frames(4);
                    const auto combined = capture_frame();
                    require(combined.width == lit.width && combined.height == lit.height &&
                            renderer.exposure_state().invalid_sample_count == 0,
                            "shore reflections, focus and bloom preserve finite HDR input");
                    require(renderer.set_smaa_mode(nane::SmaaMode::t2x) &&
                            renderer.set_anti_aliasing(nane::AntiAliasingMethod::smaa), "enable temporal SMAA");
                    render_frames(5);
                    require(capture_frame().width == lit.width, "bloom scratch can be reused by temporal SMAA");
                    if (renderer.fsr3_available()) {
                        require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::fsr3), "switch bloom to FSR");
                        render_frames(5);
                        require(capture_frame().height == lit.height, "FSR reconstructs after bloom");
                    }
                    require(renderer.set_anti_aliasing(nane::AntiAliasingMethod::off) &&
                            renderer.set_smaa_mode(nane::SmaaMode::x1), "restore AA after bloom");
                    require(renderer.set_exposure_settings({}), "restore fixed exposure");
                    renderer.set_camera_focus_state({});
                    renderer.set_ocean_surface(surface.ocean);
                }
                require(renderer.set_bloom_enabled(false), "disable bloom");
            }
            require(renderer.set_runtime_lights({}, 1.F), "remove reflected lamp");
            render_frames(3);
            require(red_changes(capture_frame()) == 0, "removing the lamp clears the highlight");
        }
        require(renderer.set_local_light_backend(nane::LocalLightBackend::forward), "restore forward lighting");
        renderer.set_lighting_paused(false);
    }

    {
        // Freeze the emitter clock so both simulation paths are compared at the same age.
        renderer.set_lighting_paused(true);
        renderer.invalidate_editor_scene();
        nane::SceneDocument effects;
        const auto layer = nane::particle_preset(nane::ParticlePreset::smoke);
        const auto smoke = effects.create_node("Smoke", nane::SceneNodeKind::particle_emitter);
        auto& node = effects.node(smoke)->get();
        node.vfx = layer.settings;
        node.vfx.seed = 65535;
        node.material.base_color = layer.color;
        node.transform.translation = {0, -1.4F, -5};
        std::string error;
        const auto sync = [&] {
            effects.mark_content_changed();
            const auto view = effects.build_render_view(cube_instances, model_instances, light_instances);
            require(renderer.update_editor_scene(view, temp_assets.path(), error), "sync particle emitter: " + error);
            render_frames(3);
        };
        const auto different_pixels = [](const auto& a, const auto& b, int tolerance) {
            require(a.width == b.width && a.height == b.height, "particle capture extents match");
            unsigned pixels = 0;
            for (std::size_t i = 0; i < a.rgba.size(); i += 4) {
                for (int channel = 0; channel < 3; ++channel) {
                    if (std::abs(int(a.rgba[i + channel]) - int(b.rgba[i + channel])) > tolerance) {
                        ++pixels;
                        break;
                    }
                }
            }
            return pixels;
        };
        sync();
        const auto gpu = capture_frame();
        node.vfx.cpu_simulation = true;
        sync();
        require(different_pixels(gpu, capture_frame(), 2) < 10, "CPU and GPU cloud sprites agree at a fixed time");
        node.visible = false;
        sync();
        const auto empty = capture_frame();
        require(different_pixels(gpu, empty, 8) > 100, "smoke changes visible pixels");
        const auto bolt = nane::particle_preset(nane::ParticlePreset::lightning);
        require(renderer.emit_particle_burst(bolt, glm::translate(glm::mat4(1.F), glm::vec3(0, -1.4F, -5))),
                "spawn a bolt in a scene without visible emitters");
        render_frames(3);
        require(different_pixels(empty, capture_frame(), 12) > 70, "gameplay bolt produces a visible ribbon");
        renderer.clear_particle_bursts();
        render_frames(3);
        require(different_pixels(empty, capture_frame(), 2) < 10, "clearing bursts restores the original image");
        renderer.set_lighting_paused(false);
    }

    std::cout << "nane_renderer_skinning_tests passed all checks\n";
}

} // namespace

int main(int argc, char** argv) {
    try {
        if ((argc == 2 || argc == 3) && std::string_view(argv[1]) == "--material-pages")
            return run_material_pages(argc == 3 ? argv[2] : "");
        if (argc == 2 && std::string_view(argv[1]) == "--hybrid-lod")
            return run_hybrid_lod();
        if (argc == 2 && std::string_view(argv[1]) == "--hlod")
            return run_hlod();
        if (argc == 2 && std::string_view(argv[1]) == "--hlod-pages")
            return run_material_pages({}, true);
        if (argc == 2 && std::string_view(argv[1]) == "--dense-batches")
            return run_dense_batches();
        if (argc == 3 && std::string_view(argv[1]) == "--surface-batches")
            return run_surface_batches(argv[2]);
        if (argc>1 && std::string_view(argv[1])=="--object-lod") {
            run_static_morph(false,false,argc>2 && std::string_view(argv[2])=="cpu",true);
            return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="--static-morph") {
            const auto mode = argc>2 ? std::string_view(argv[2]) : "indexed";
            run_static_morph(mode=="mesh",argc>3,mode=="cpu");
            return 0;
        }
        run();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "nane_renderer_skinning_tests failed: " << error.what() << '\n';
        return 1;
    }
}
