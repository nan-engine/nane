#include "prepared_collision.hpp"
#include "project_bindings.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <type_traits>

namespace nane {
namespace {
using Json=nlohmann::json;
using Point=std::array<float,3>;
static_assert(sizeof(Point)==12 && sizeof(CookedCollisionBox)==24 && std::endian::native==std::endian::little);

void check_collision(bool valid) {
    if (!valid) throw std::runtime_error("Invalid V2 collision section");
}

template<class T>
void append(AssetBytes& buffer,std::span<const T> data) {
    static_assert(std::is_trivially_copyable_v<T>);
    check_collision(data.size_bytes()<=UINT32_MAX && buffer.size()<=UINT32_MAX-data.size_bytes());
    const auto offset=buffer.size();
    buffer.resize(offset+data.size_bytes());
    if (!data.empty()) std::memcpy(buffer.data()+offset,data.data(),data.size_bytes());
}
template<class T>
void array(AssetBytes& buffer,const std::vector<T>& values) {
    check_collision(values.size()<=UINT32_MAX);
    const auto count=static_cast<unsigned>(values.size());
    append(buffer,std::span(&count,1));
    append(buffer,std::span(values));
}
struct Reader {
    std::span<const std::uint8_t> data;
    template<class T> T value() {
        static_assert(std::is_trivially_copyable_v<T>);
        check_collision(data.size()>=sizeof(T));
        T result;
        std::memcpy(&result,data.data(),sizeof(T));
        data=data.subspan(sizeof(T));
        return result;
    }
    template<class T> void vector(std::vector<T>& out,std::size_t limit) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto size=value<unsigned>();
        check_collision(size<=limit && size<=data.size()/sizeof(T));
        out.resize(size);
        if (size) std::memcpy(out.data(),data.data(),size*sizeof(T));
        data=data.subspan(size*sizeof(T));
    }
};
}

AssetBytes bake_collision(const CookedModelCollision& model) {
    AssetBytes result{'N','A','N','E','C','O','L','1'};
    result.push_back(model.authored_in_metadata);
    append(result,std::span(&model.local_bounds,1));
    array(result,model.submesh_boxes);
    array(result,model.convex_hull_vertices);
    array(result,model.triangle_positions);
    array(result,model.triangle_indices);
    array(result,model.triangle_materials);
    Json contacts=Json::array();
    for (const auto& properties:model.material_contacts) {
        Json record=Json::object();
        for (const auto& field:properties.fields) {
            constexpr const char* names[]={"text","audio","float","int","bool","color"};
            auto& entry=record["contact"][field.key];
            entry["type"]=names[field.value.index()];
            std::visit([&](const auto& value) {
                if constexpr (std::is_same_v<std::decay_t<decltype(value)>,ContactAudio>) entry["value"]=value.path;
                else entry["value"]=value;
            },field.value);
        }
        contacts.push_back(std::move(record));
    }
    array(result,Json::to_msgpack(contacts));
    return result;
}

CookedModelCollision decode_collision(std::span<const std::uint8_t> bytes) {
    check_collision(bytes.size()>=9 && !std::memcmp(bytes.data(),"NANECOL1",8) && bytes[8]<=1);
    CookedModelCollision out;
    out.authored_in_metadata=bytes[8]!=0;
    Reader r{bytes.subspan(9)};
    out.local_bounds=r.value<CookedCollisionBox>();
    r.vector(out.submesh_boxes,maximum_cooked_collision_boxes);
    r.vector(out.convex_hull_vertices,maximum_cooked_convex_hull_vertices);
    r.vector(out.triangle_positions,CookedModelLoadOptions{}.maximum_vertices);
    r.vector(out.triangle_indices,maximum_cooked_collision_triangles*3);
    r.vector(out.triangle_materials,maximum_cooked_collision_triangles);
    const auto point=[](const Point& p){return std::ranges::all_of(p,[](float x){return std::isfinite(x);});};
    const auto box=[&](const CookedCollisionBox& b){
        return point(b.center) && point(b.half_extents) &&
            std::ranges::all_of(b.half_extents,[](float x){return x>=0;});
    };
    check_collision(box(out.local_bounds) && std::ranges::all_of(out.submesh_boxes,box) &&
        std::ranges::all_of(out.convex_hull_vertices,point) && std::ranges::all_of(out.triangle_positions,point) &&
        out.triangle_indices.size()%3==0);
    for (const auto i:out.triangle_indices) check_collision(i<out.triangle_positions.size());
    AssetBytes metadata;
    r.vector(metadata,16U<<20);
    check_collision(r.data.empty());
    const auto contacts=Json::from_msgpack(metadata);
    check_collision(contacts.is_array() && contacts.size()<=CookedModelLoadOptions{}.maximum_materials);
    for (const auto& item:contacts) {
        std::string error;
        if (!read_contact_properties(item,out.material_contacts.emplace_back(),error))
            throw std::runtime_error(error);
    }
    check_collision(out.triangle_materials.empty() ? contacts.empty() :
        out.triangle_materials.size()==out.triangle_indices.size()/3);
    for (const auto i:out.triangle_materials) check_collision(i<contacts.size());
    return out;
}
} // namespace nane
