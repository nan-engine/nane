#pragma once
#include <nlohmann/json_fwd.hpp>
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace nane {

// RGBA channels correspond to layers in order. Input maps use asset-root
// relative texture metadata, so a recipe also works in a mounted Dev store.
struct TerrainPaintLayer {
    std::array<float,3> tint{1,1,1}, orm{1,1,1};
    std::array<float,2> repeats{1,1};
    std::string base_color, normal, metallic_roughness;
    friend bool operator==(const TerrainPaintLayer&, const TerrainPaintLayer&)=default;
};
struct TerrainPaint {
    std::array<TerrainPaintLayer,4> layers{};
    unsigned layer_count=4;
    unsigned width=128, height=128;
    unsigned output_width=256, output_height=256;
    int surface_layer{};
    std::vector<std::uint8_t> weights;
    TerrainPaint();
    // UV and radius are normalized to the canvas. Edits keep a unit sum.
    void brush(float u,float v,float radius,unsigned layer,float strength,float hardness) noexcept;
    [[nodiscard]] std::array<float,4> sample(float u,float v) const noexcept;
    friend bool operator==(const TerrainPaint&,const TerrainPaint&)=default;
};

nlohmann::json terrain_paint_recipe(const TerrainPaint& paint,const std::filesystem::path& package);
TerrainPaint read_terrain_paint(const std::filesystem::path& assets,const nlohmann::json& recipe);
// Only write to a fresh, private publication directory.
void write_terrain_material(const std::filesystem::path& assets,const std::filesystem::path& directory,
                            const TerrainPaint& paint);
bool publish_terrain_material(const std::filesystem::path& assets,const std::filesystem::path& package,
                              const TerrainPaint& paint,std::string& error);
bool load_terrain_material(const std::filesystem::path& assets,std::string_view material,
                           TerrainPaint& paint,std::string& error);
} // namespace nane
