#include "terrain_paint.hpp"
#include "binary_store.hpp"
#include "local_storage.hpp"
#include "png_encoder.hpp"
#include "studio_asset_publication.hpp"
#include "texture_compression.hpp"
#include <nlohmann/json.hpp>
#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <span>
#include <stdexcept>

namespace nane {
namespace {
using Json=nlohmann::json;
namespace fs=std::filesystem;
constexpr unsigned max_dimension=4096;
constexpr std::size_t max_source_bytes=256ULL<<20;
void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}
constexpr bool dimensions(unsigned w,unsigned h) noexcept {
    return w && h && w<=max_dimension && h<=max_dimension;
}
bool valid_mask(const TerrainPaint& p) noexcept {
    return dimensions(p.width,p.height) && p.weights.size()==4ULL*p.width*p.height &&
           p.layer_count>0 && p.layer_count<=p.layers.size();
}
void validate(const TerrainPaint& p) {
    require(valid_mask(p) && dimensions(p.output_width,p.output_height) &&
            p.surface_layer>=0 && p.surface_layer<=255,"Invalid paint mask, output dimensions or surface layer.");
    for (const auto& l:p.layers) {
        for (const auto& factors:{l.tint,l.orm})
            for (float v:factors) require(v>=0 && v<=1,"Paint factors must be in [0,1].");
        for (float v:l.repeats) require(v>0 && v<=65536,"Invalid paint repeat count.");
    }
}
struct Axis { unsigned a,b; float t; };
Axis axis(float uv,unsigned size,bool wrap) noexcept {
    const float q=(wrap?uv-std::floor(uv):std::clamp(uv,0.F,1.F))*static_cast<float>(size)-.5F;
    const int a=static_cast<int>(std::floor(q));
    const auto at=[&](int i)->unsigned {
        if (i<0) return wrap?size-1:0;
        if (unsigned(i)>=size) return wrap?0:size-1;
        return unsigned(i);
    };
    return {at(a),at(a+1),q-static_cast<float>(a)};
}
template<class Fetch>
auto bilinear(Axis x,Axis y,Fetch fetch) noexcept {
    return glm::mix(glm::mix(fetch(x.a,y.a),fetch(x.b,y.a),x.t),
                    glm::mix(fetch(x.a,y.b),fetch(x.b,y.b),x.t),y.t);
}
std::uint8_t quantize(float x) noexcept {
    return static_cast<std::uint8_t>(std::lround(std::clamp(x,0.F,1.F)*255.F));
}
float linear(float v) noexcept {
    return v<=.04045F ? v/12.92F : std::pow((v+.055F)/1.055F,2.4F);
}
float srgb(float v) noexcept {
    return v<=.0031308F ? v*12.92F : 1.055F*std::pow(v,1.F/2.4F)-.055F;
}
struct Map {
    std::vector<std::uint8_t> pixels;
    unsigned width{},height{};
    bool xy_normal{};
    void load(const fs::path& root,const std::string& path,CookedTextureSemantic semantic,std::size_t& remaining) {
        if (path.empty()) return;
        require(canonical_asset_name(path),"Invalid paint texture path.");
        const CookedTextureLoadOptions limits{.maximum_pixels=remaining/4,.maximum_dimension=max_dimension,
                                             .maximum_decoded_bytes=remaining};
        const auto texture=load_cooked_texture_asset(root,fs::path(std::u8string(path.begin(),path.end())),limits);
        if (!texture) throw std::runtime_error(path+" - "+texture.error().message);
        const auto space=semantic==CookedTextureSemantic::base_color ?
                         CookedTextureColorSpace::srgb : CookedTextureColorSpace::linear;
        if (texture->color_space!=space || (texture->semantic!=semantic && !(space==CookedTextureColorSpace::linear &&
             texture->semantic==CookedTextureSemantic::data)))
            throw std::runtime_error(path+" - incompatible texture usage or color space.");
        width=texture->width;
        height=texture->height;
        require(dimensions(width,height) && 4ULL*width*height<=remaining,"Paint input budget exceeded.");
        xy_normal=texture->pixel_format==CookedTexturePixelFormat::bc5 ||
                  texture->pixel_format==CookedTexturePixelFormat::bc5_snorm;
        std::string error;
        if (!decode_bc_mip0_to_rgba8(*texture,pixels,error)) throw std::runtime_error(error);
        remaining-=pixels.size();
    }
    glm::vec3 read(float u,float v,const std::array<float,256>* table=nullptr) const noexcept {
        return bilinear(axis(u,width,true),axis(v,height,true),[&](unsigned x,unsigned y) {
            const auto i=4ULL*(std::size_t(y)*width+x);
            if (table) return glm::vec3{(*table)[pixels[i]],(*table)[pixels[i+1]],(*table)[pixels[i+2]]};
            return glm::vec3{pixels[i],pixels[i+1],pixels[i+2]}/255.F;
        });
    }
};
void write_bytes(const fs::path& file,std::span<const std::uint8_t> bytes) {
    std::ofstream output(file,std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
    output.close();
    require(bool(output),"Cannot write paint texture.");
}
void write_json(const fs::path& file,const Json& value) {
    std::ofstream output(file,std::ios::binary);
    output<<value;
    output.close();
    require(bool(output),"Cannot write paint metadata.");
}
void texture(const fs::path& dir,std::string name,const char* usage,unsigned w,unsigned h,
             std::span<const std::uint8_t> data) {
    const auto png=encode_png_rgba(data,w,h);
    if (!png) throw std::runtime_error(png.error);
    write_bytes(dir/(name+".png"),png.bytes);
    write_json(dir/(name+".nanetexture.json"),{{"schema","nane.asset"},{"version",1},{"kind","texture"},
        {"name",name},{"usage",usage},{"color_space",std::string_view(usage)=="base_color"?"srgb":"linear"},
        {"decode","deferred"},{"clamp_to_edge",true},{"source",name+".png"},{"dimensions",{w,h}}});
}
} // namespace

TerrainPaint::TerrainPaint() : weights(4ULL*width*height) {
    for (std::size_t i=0;i<weights.size();i+=4) weights[i]=255;
    for (auto& layer:layers) layer.orm={1,.9F,0};
    layers[0].tint={.19F,.35F,.09F};
    layers[1].tint={.39F,.23F,.12F};
    layers[2].tint={.45F,.45F,.47F};
}

std::array<float,4> TerrainPaint::sample(float u,float v) const noexcept {
    if (!valid_mask(*this) || !std::isfinite(u) || !std::isfinite(v)) return {1,0,0,0};
    const auto value=bilinear(axis(u,width,false),axis(v,height,false),[&](unsigned x,unsigned y) {
        const auto i=4ULL*(std::size_t(y)*width+x);
        glm::vec4 result(0.F);
        for (unsigned c=0;c<layer_count;++c) result[static_cast<int>(c)]=weights[i+c];
        return result;
    });
    const float sum=value.x+value.y+value.z+value.w;
    if (sum<=0) return {1,0,0,0};
    return {value.x/sum,value.y/sum,value.z/sum,value.w/sum};
}

void TerrainPaint::brush(float u,float v,float radius,unsigned layer,float strength,float hardness) noexcept {
    if (!valid_mask(*this) || layer>=layer_count || !(u>=0 && u<=1 && v>=0 && v<=1 &&
        radius>0 && std::isfinite(radius) && strength>0 && strength<=1 && hardness>=0 && hardness<=1)) return;
    const auto w=static_cast<float>(width),h=static_cast<float>(height);
    const unsigned x0=static_cast<unsigned>(std::max(0.F,u-radius)*w);
    const unsigned y0=static_cast<unsigned>(std::max(0.F,v-radius)*h);
    const unsigned x1=static_cast<unsigned>(std::ceil(std::min(1.F,u+radius)*w));
    const unsigned y1=static_cast<unsigned>(std::ceil(std::min(1.F,v+radius)*h));
    for (unsigned y=y0;y<y1;++y) for (unsigned x=x0;x<x1;++x) {
        const float s=(static_cast<float>(x)+.5F)/w,t=(static_cast<float>(y)+.5F)/h;
        const float d=std::hypot(s-u,t-v)/radius;
        if (d>=1) continue;
        const float blend=strength*(hardness>=1?1.F:1.F-glm::smoothstep(hardness,1.F,d));
        const auto i=4ULL*(std::size_t(y)*width+x);
        const auto previous=sample(s,t);
        // Quantize cumulative proportions so rounding cannot change their sum.
        float total=0;
        unsigned written=0;
        for (unsigned c=0;c<4;++c) {
            total+=std::lerp(previous[c],c==layer?1.F:0.F,blend);
            const unsigned end=c==3?255:quantize(total);
            weights[i+c]=static_cast<std::uint8_t>(end-written);
            written=end;
        }
    }
}

static Json paint_parameters(const TerrainPaint& paint) {
    validate(paint);
    Json layers=Json::array();
    for (unsigned i=0;i<paint.layer_count;++i) {
        const auto& l=paint.layers[i];
        layers.push_back({{"tint",l.tint},{"orm",l.orm},{"repeats",l.repeats},{"base_color",l.base_color},
                          {"normal",l.normal},{"metallic_roughness",l.metallic_roughness}});
    }
    return {{"version",1},{"layers",layers},
            {"output_width",paint.output_width},{"output_height",paint.output_height},{"surface_layer",paint.surface_layer}};
}

Json terrain_paint_recipe(const TerrainPaint& paint,const fs::path& package) {
    auto recipe=paint_parameters(paint);
    // Avoid constructing a JSON number object per byte for large project masks.
    if (paint.weights.size()>4ULL*256*256) {
        recipe["weights"]=content_name(package/"paint_weights.nanetexture.json");
        return recipe;
    }
    recipe["width"]=paint.width;
    recipe["height"]=paint.height;
    recipe["weights"]=paint.weights;
    return recipe;
}

TerrainPaint read_terrain_paint(const fs::path& assets,const Json& recipe) {
    require(recipe.at("version")==1,"Unknown surface paint version.");
    TerrainPaint p;
    const auto& layers=recipe.at("layers");
    require(layers.is_array() && !layers.empty() && layers.size()<=4,"Expected one to four paint layers.");
    p.layer_count=static_cast<unsigned>(layers.size());
    for (unsigned i=0;i<p.layer_count;++i) {
        const auto& item=layers.at(i);
        require(item.is_object(),"Invalid paint layer.");
        auto& layer=p.layers[i];
        layer=TerrainPaintLayer{};
        const auto factors=[&](const char* key,auto& value) {
            if (!item.contains(key)) return;
            const auto& a=item.at(key);
            require(a.is_array() && a.size()==value.size(),"Invalid paint layer parameters.");
            a.get_to(value);
        };
        factors("tint",layer.tint);
        factors("orm",layer.orm);
        factors("repeats",layer.repeats);
        layer.base_color=item.value("base_color","");
        layer.normal=item.value("normal","");
        layer.metallic_roughness=item.value("metallic_roughness","");
        if (!item.contains("orm") && layer.metallic_roughness.empty()) layer.orm={1,.9F,0};
    }
    const auto number=[&](const char* key,unsigned fallback,unsigned limit) {
        if (!recipe.contains(key)) return fallback;
        const auto& value=recipe.at(key);
        require(value.is_number_integer() && value>=0 && value<=limit,"Invalid paint dimension or layer number.");
        return value.get<unsigned>();
    };
    p.surface_layer=static_cast<int>(number("surface_layer",0,255));
    const auto& mask=recipe.at("weights");
    if (mask.is_string()) {
        Map image;
        std::size_t remaining=max_source_bytes;
        image.load(assets,mask.get<std::string>(),CookedTextureSemantic::data,remaining);
        p.weights=std::move(image.pixels);
        p.width=image.width;
        p.height=image.height;
    } else {
        p.width=number("width",0,max_dimension);
        p.height=number("height",0,max_dimension);
        require(mask.is_array() && mask.size()==4ULL*p.width*p.height,"Invalid paint weight count.");
        p.weights.resize(mask.size());
        for (std::size_t i=0;i<mask.size();++i) {
            require(mask[i].is_number_integer() && mask[i]>=0 && mask[i]<=255,"Invalid paint weight.");
            p.weights[i]=mask[i].get<std::uint8_t>();
        }
    }
    p.output_width=number("output_width",p.width,max_dimension);
    p.output_height=number("output_height",p.height,max_dimension);
    validate(p);
    return p;
}

void write_terrain_material(const fs::path& assets,const fs::path& directory,const TerrainPaint& p) {
    validate(p);
    struct Input { Map color,normal,orm; };
    std::array<Input,4> maps;
    std::size_t remaining=max_source_bytes;
    for (unsigned i=0;i<p.layer_count;++i) {
        const auto& l=p.layers[i];
        maps[i].color.load(assets,l.base_color,CookedTextureSemantic::base_color,remaining);
        maps[i].normal.load(assets,l.normal,CookedTextureSemantic::normal,remaining);
        maps[i].orm.load(assets,l.metallic_roughness,CookedTextureSemantic::metallic_roughness,remaining);
    }
    std::array<float,256> table{};
    for (unsigned i=0;i<table.size();++i) table[i]=linear(float(i)/255.F);
    const unsigned w=p.output_width,h=p.output_height;
    std::vector<std::uint8_t> color(4ULL*w*h,255),normal(color),orm(color);
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
        const float u=(static_cast<float>(x)+.5F)/static_cast<float>(w);
        const float v=(static_cast<float>(y)+.5F)/static_cast<float>(h);
        const auto weights=p.sample(u,v);
        glm::vec3 rgb(0),n(0),properties(0);
        for (unsigned i=0;i<p.layer_count;++i) {
            if (weights[i]<=0) continue;
            const auto& layer=p.layers[i];
            const auto& m=maps[i];
            const float s=u*layer.repeats[0],t=v*layer.repeats[1];
            glm::vec3 c=glm::vec3(layer.tint[0],layer.tint[1],layer.tint[2]);
            if (m.color.width) c*=m.color.read(s,t,&table);
            glm::vec3 tangent{0,0,1};
            if (m.normal.width) {
                tangent=2.F*m.normal.read(s,t)-1.F;
                if (m.normal.xy_normal)
                    tangent.z=std::sqrt(std::max(0.F,1.F-tangent.x*tangent.x-tangent.y*tangent.y));
            }
            const auto factors=m.orm.width?m.orm.read(s,t):glm::vec3(1);
            rgb+=weights[i]*c;
            n+=weights[i]*tangent;
            properties+=weights[i]*factors*glm::vec3(layer.orm[0],layer.orm[1],layer.orm[2]);
        }
        n=glm::dot(n,n)>1.e-8F?glm::normalize(n):glm::vec3{0,0,1};
        const auto pos=4ULL*(std::size_t(y)*w+x);
        for (int c=0;c<3;++c) {
            color[pos+c]=quantize(srgb(rgb[c]));
            normal[pos+c]=quantize(n[c]*.5F+.5F);
            orm[pos+c]=quantize(properties[c]);
        }
    }
    fs::create_directories(directory);
    texture(directory,"paint_color","base_color",w,h,color);
    texture(directory,"paint_normal","normal",w,h,normal);
    texture(directory,"paint_orm","metallic_roughness",w,h,orm);
    texture(directory,"paint_weights","data",p.width,p.height,p.weights);
    write_json(directory/"blend.nanematerial.json",{{"schema","nane.asset"},{"version",1},{"kind","material"},
        {"name","Painted surface"},{"surface_layer",p.surface_layer},{"occlusion_in_metallic_roughness",true},
        {"pbr",{{"model","standard"},{"base_color",{1,1,1,1}},{"metallic",1},{"roughness",1},{"ambient_occlusion",1}}},
        {"textures",{{"base_color","paint_color.nanetexture.json"},{"normal","paint_normal.nanetexture.json"},
                     {"metallic_roughness","paint_orm.nanetexture.json"}}}});
}

bool publish_terrain_material(const fs::path& assets,const fs::path& destination,const TerrainPaint& p,std::string& error) {
    try {
        // Windows extended-length staging paths require native separators throughout.
        auto package=destination;
        package.make_preferred();
        const auto key=content_name(package);
        require(canonical_asset_name(key) && package.filename()!="materials" && package.filename()!="textures",
                "Choose a paint package name other than materials or textures.");
        StudioAssetPublication publication;
        if (!publication.begin(assets,package,error)) return false;
        bool exists=fs::exists(assets/package);
        if (publication.binary()) {
            const auto view=binary_view(assets);
            if (!view) throw std::runtime_error("The project's binary store is unavailable.");
            const auto& entries=view->index().assets;
            const auto prefix=key+"/";
            const auto it=entries.lower_bound(prefix);
            exists=exists || entries.contains(key) || (it!=entries.end() && it->first.starts_with(prefix));
        }
        if (exists) {
            error="Choose a new paint package to preserve earlier materials.";
            return false;
        }
        const auto folder=publication.staging_root()/package;
        write_terrain_material(assets,folder,p);
        // Keep the original brush bytes in Dev even after BC compression.
        // Loose projects can edit the PNG directly and rebake the recipe.
        auto recipe=publication.binary()?terrain_paint_recipe(p,package):paint_parameters(p);
        if (!publication.binary()) recipe["weights"]=content_name(package/"paint_weights.nanetexture.json");
        write_json(folder/"paint.studio.json",recipe);
        return publication.commit({&package,1},error);
    } catch (const std::exception& e) { error=e.what(); return false; }
}

bool load_terrain_material(const fs::path& assets,std::string_view material,TerrainPaint& paint,std::string& error) {
    try {
        constexpr std::string_view suffix="blend.nanematerial.json";
        require(canonical_asset_name(material) && material.ends_with("/blend.nanematerial.json"),
                "Select a baked paint material.");
        const auto name=std::string(material.substr(0,material.size()-suffix.size()))+"paint.studio.json";
        Json recipe;
        if (auto view=binary_view(assets)) {
            const auto* entry=view->lookup(name);
            if (!entry || entry->kind!="meta") throw std::runtime_error("Missing paint recipe.");
            recipe=Json::from_msgpack(view->read_all(*entry,2U<<20));
        } else {
            const auto file=local_path(assets,name,false,error);
            std::vector<std::uint8_t> bytes;
            if (file.empty() || !read_local_file(file,2U<<20,bytes,error)) return false;
            recipe=Json::parse(bytes);
        }
        paint=read_terrain_paint(assets,recipe);
        error.clear();
        return true;
    } catch (const std::exception& e) { error=e.what(); return false; }
}
} // namespace nane
