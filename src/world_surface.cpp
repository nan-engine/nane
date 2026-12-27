#include "local_storage.hpp"
#include "world_surface.hpp"
#include "asset_importer.hpp"
#include "binary_store.hpp"
#include "cinematic_camera.hpp"
#include "studio_asset_publication.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <locale>

namespace nane {
void TerrainCanvas::brush(float x, float z, float radius, float height_delta, int paint_layer,
                          float strength,float hardness) noexcept {
    if (paint_layer>=0) {
        paint.brush(x/cells,z/cells,radius/cells,static_cast<unsigned>(paint_layer),strength,hardness);
        return;
    }
    if (!std::isfinite(x) || !std::isfinite(z) || !std::isfinite(height_delta) ||
        !std::isfinite(radius) || radius <= 0)
        return;
    for (std::size_t row = 0; row <= cells; ++row)
        for (std::size_t col = 0; col <= cells; ++col) {
            const float distance = std::hypot(static_cast<float>(col)-x,static_cast<float>(row)-z);
            if (distance >= radius)
                continue;
            auto& h = heights[row * (cells + 1) + col];
            h = std::clamp(h + height_delta * (1.F - distance / radius), -128.F, 128.F);
        }
}

namespace {
struct SurfaceSources {
    std::filesystem::path directory, mesh, materials;
    ~SurfaceSources() noexcept {
        std::error_code ec;
        std::filesystem::remove(mesh, ec);
        std::filesystem::remove(materials, ec);
        std::filesystem::remove(directory, ec);
    }
};

nlohmann::json terrain_recipe(const TerrainCanvas& grid,const std::filesystem::path& package) {
    return {{"size", grid.size}, {"heights", grid.heights}, {"paint",terrain_paint_recipe(grid.paint,package)}};
}

void write_grid(std::ostream& out, const TerrainCanvas& grid) {
    constexpr auto n = TerrainCanvas::cells;
    for (std::size_t row = 0; row <= n; ++row)
        for (std::size_t col = 0; col <= n; ++col)
            out << "v " << grid.size * (static_cast<float>(col) / n - 0.5F) << ' '
                << grid.heights[row * (n + 1) + col] << ' '
                << grid.size * (static_cast<float>(row) / n - 0.5F) << '\n';
    // The model shader flips V. The first painted row is the minimum world Z.
    for (unsigned row=0;row<=n;++row) for (unsigned col=0;col<=n;++col)
        out<<"vt "<<float(col)/n<<' '<<1.F-float(row)/n<<'\n';
    out<<"usemtl blend\n";
    for (unsigned row=0;row<n;++row) for (unsigned col=0;col<n;++col) {
        const auto a=row*(n+1)+col+1,b=a+n+1;
        const auto face=[&](unsigned x,unsigned y,unsigned z) {
            out<<"f "<<x<<'/'<<x<<' '<<y<<'/'<<y<<' '<<z<<'/'<<z<<'\n';
        };
        face(a,b,a+1);
        face(a+1,b,b+1);
    }
}

bool write_ribbon(std::ostream& out, const SplineComponent& spline, float width, bool river) {
    const auto arc = build_spline_arc_table(spline, glm::mat4(1));
    if (!std::isfinite(arc.total_length) || arc.total_length < 0.001F)
        return false;
    const auto segments = static_cast<unsigned>(std::clamp(std::ceil(arc.total_length), 8.F, 4096.F));
    out << "usemtl " << (river ? "water" : "asphalt") << '\n';
    for (unsigned i = 0; i <= segments; ++i) {
        const auto u = map_distance_to_spline_u(arc, arc.total_length * (static_cast<float>(i) / segments),
                                                spline.closed_loop);
        const auto sample = evaluate_spline(spline, glm::mat4(1), u);
        auto side = glm::cross(sample.up, sample.tangent);
        if (glm::length(side) < 0.001F)
            side = glm::cross(glm::vec3(0, 0, 1), sample.tangent);
        if (glm::length(side) < 0.001F)
            return false;
        side = glm::normalize(side) * (width * 0.5F);
        for (auto p : {sample.position - side, sample.position + side})
            out << "v " << p.x << ' ' << p.y << ' ' << p.z << '\n';
        if (i) {
            const auto a = 2 * i - 1;
            out << "f " << a << ' ' << a + 2 << ' ' << a + 1 << "\nf " << a + 1 << ' ' << a + 2 << ' '
                << a + 3 << '\n';
        }
    }
    return true;
}
} // namespace

bool bake_world_surface(const std::filesystem::path& assets, const TerrainCanvas& terrain,
                        const SplineComponent* spline, float width, bool river, std::string& model,
                        std::string& error) {
    try {
        const auto id = format_scene_uuid(generate_scene_uuid());
        const std::string stem = (spline ? (river ? "river_" : "road_") : "terrain_") + id;
        const auto directory = local_path(assets.parent_path(), ".nane/work/surface-" + id, true, error);
        if (directory.empty()) return false;
        if (!std::filesystem::create_directory(directory)) {
            error = "Cannot reserve surface staging directory.";
            return false;
        }
        SurfaceSources source{directory, directory / (stem + ".obj"), directory / "surface.mtl"};
        std::ofstream obj(source.mesh);
        std::ofstream mtl(source.materials);
        obj.imbue(std::locale::classic());
        obj << std::setprecision(9) << "mtllib surface.mtl\ns 1\n";
        if (spline) mtl<<"newmtl asphalt\nKd 0.12 0.12 0.13\nnewmtl water\nKd 0.08 0.35 0.52\nNs 110\n";
        else mtl<<"newmtl blend\nKd 1 1 1\n";
        if (spline) {
            if (!write_ribbon(obj, *spline, width, river)) {
                error = "The spline needs a nonzero length and tangent.";
                return false;
            }
        } else
            write_grid(obj, terrain);
        obj.close();
        mtl.close();
        if (!obj || !mtl) {
            error = "Cannot write the surface mesh.";
            return false;
        }
        StudioAssetPublication publication;
        if (!spline && !publication.begin(assets, "terrain", error)) return false;
        const auto result = import_asset(source.mesh, {
            .asset_root = !spline ? publication.staging_root() : assets});
        if (!result) {
            error = result.error().message;
            return false;
        }
        if (!spline) {
            const auto package = result->primary_asset.parent_path();
            const auto folder=publication.staging_root()/package;
            const auto metadata=publication.staging_root()/result->primary_asset;
            std::ifstream input(metadata,std::ios::binary);
            auto document=nlohmann::json::parse(input);
            input.close();
            write_terrain_material(assets,folder,terrain.paint);
            // The cooker embeds the material index in the mesh as well as
            // metadata. Preserve the importer's unused default slot, if any.
            for (auto& submesh:document.at("submeshes")) {
                const auto index=submesh.at("material_index").get<std::size_t>();
                document.at("materials").at(index)="blend.nanematerial.json";
                submesh["material"]="blend.nanematerial.json";
            }
            std::ofstream output(metadata,std::ios::binary);
            output<<document;
            output.close();
            std::ofstream recipe(folder/"terrain.studio.json",std::ios::binary);
            const auto json=terrain_recipe(terrain,package).dump();
            if (json.size()>(2U<<20)) throw std::runtime_error("Terrain brush recipe exceeds 2 MiB.");
            recipe<<json;
            recipe.close();
            if (!recipe || !output) {
                error = "Cannot stage the terrain brush recipe.";
                return false;
            }
            if (!publication.commit(std::span(&package, 1), error)) return false;
        }
        model = result->primary_asset.generic_string();
        return true;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

bool load_terrain_canvas(const std::filesystem::path& assets, std::string_view model, TerrainCanvas& canvas,
                         std::string& error) {
    try {
        if (!valid_scene_asset_path(model))
            return false;
        const auto directory =
            (assets / std::filesystem::path(std::u8string(model.begin(), model.end()))).parent_path();
        const auto stem = directory.filename().string();
        if (!stem.starts_with("terrain_")) {
            error = "Select a baked brush terrain.";
            return false;
        }
        nlohmann::json j;
        if (auto view = binary_view(assets)) {
            const auto key = content_name(directory.lexically_relative(assets) / "terrain.studio.json");
            if (const auto* entry = view->lookup(key); entry && entry->kind == "meta")
                j = nlohmann::json::from_msgpack(view->read_all(*entry, 2U<<20));
        } else if (std::filesystem::exists(directory/"terrain.studio.json")) {
            const auto file=local_path(assets,content_name(directory.lexically_relative(assets)/"terrain.studio.json"),false,error);
            std::vector<std::uint8_t> bytes;
            if (file.empty() || !read_local_file(file,2U<<20,bytes,error)) return false;
            j=nlohmann::json::parse(bytes);
        } else {
            std::ifstream input(directory / "source" / (stem + ".obj"));
            std::string line;
            constexpr std::string_view prefix = "# nane_terrain ";
            // Legacy brush recipes follow the two OBJ directives.
            for (int i = 0; i < 3; ++i) {
                char c{};
                line.clear();
                while (line.size() < 65536 && input.get(c) && c != '\n')
                    line.push_back(c);
                if (!line.starts_with(prefix)) continue;
                j = nlohmann::json::parse(line.substr(prefix.size()));
                break;
            }
        }
        TerrainCanvas loaded;
        if (!j.is_object() || j.at("heights").size() != loaded.heights.size()) {
            error = "Brush terrain recipe is unavailable.";
            return false;
        }
        j.at("size").get_to(loaded.size);
        j.at("heights").get_to(loaded.heights);
        if (j.contains("paint")) loaded.paint=read_terrain_paint(assets,j.at("paint"));
        else {
            // Preserve the original cell centers. Between centers, filtering
            // now interpolates the neighboring one-hot weights.
            const auto& layers=j.at("layers");
            constexpr auto n=TerrainCanvas::cells;
            if (!layers.is_array() || layers.size()!=n*n) throw std::runtime_error("Invalid terrain layer count.");
            loaded.paint.width=loaded.paint.height=n;
            loaded.paint.weights.assign(4*n*n,0);
            for (std::size_t k=0;k<layers.size();++k) {
                const auto& layer=layers[k];
                if (!layer.is_number_unsigned() || layer>2) throw std::runtime_error("Invalid terrain layer.");
                loaded.paint.weights[4*k+layer.get<unsigned>()]=255;
            }
        }
        if (!std::isfinite(loaded.size) || loaded.size < 1 || loaded.size > 1024 ||
            !std::ranges::all_of(loaded.heights,
                                 [](float h) { return std::isfinite(h) && std::abs(h) <= 128.F; })) {
            error = "Invalid terrain dimensions or heights.";
            return false;
        }
        canvas = std::move(loaded);
        return true;
    } catch (const std::exception& e) {
        error = e.what();
    }
    return false;
}
} // namespace nane
