#include "prepared_document.hpp"
#include "prefab_io.hpp"
#include "scene_io.hpp"
#include <stdexcept>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <limits>

namespace nane {
using Json = nlohmann::json;
namespace {
template<class T> void write(AssetBytes& bytes,T value) {
    const auto size=bytes.size();
    bytes.resize(size+sizeof(T));
    std::memcpy(bytes.data()+size,&value,sizeof value);
}
void write_string(AssetBytes& bytes,const std::string& text) {
    if (text.size()>65535) throw std::runtime_error("Oversized row field");
    write(bytes,static_cast<std::uint16_t>(text.size()));
    bytes.insert(bytes.end(),text.begin(),text.end());
}
template<class T> T read(std::span<const std::uint8_t> bytes,std::size_t& cursor) {
    if (cursor>bytes.size() || bytes.size()-cursor<sizeof(T)) throw std::runtime_error("Truncated node row");
    T value{};
    std::memcpy(&value,bytes.data()+cursor,sizeof value);
    cursor+=sizeof value;
    return value;
}
std::string read_string(std::span<const std::uint8_t> bytes,std::size_t& cursor) {
    const auto length=read<std::uint16_t>(bytes,cursor);
    if (length>bytes.size()-cursor) throw std::runtime_error("Invalid node string length");
    const auto start=cursor;
    cursor+=length;
    return {bytes.begin()+start,bytes.begin()+cursor};
}
constexpr const char* core[]{"name","kind","parent","visible","expanded","transform","color"};
bool base_field(std::string_view name) {
    return std::ranges::any_of(core,[&](auto key){return name==key;});
}
}
AssetBytes compile_document(Json document, ContentEntry& entry) {
    if ((entry.kind!="scene" && entry.kind!="prefab") ||
        !document.is_object() || !document.contains("nodes") || !document["nodes"].is_array() ||
        document["nodes"].size()>1'000'000 || document.value("version",0)!=1 ||
        document.value("format","") != (entry.kind=="scene" ? "nane_scene" : "nane_prefab"))
        throw std::runtime_error("Unknown scene or prefab schema");
    auto nodes=std::move(document.at("nodes"));
    document.erase("nodes");
    const auto limit=entry.kind=="scene" ? maximum_scene_file_bytes : maximum_prefab_file_bytes;
    AssetBytes result;
    auto append=[&](const std::string& kind,const AssetBytes& data) {
        if (data.size()>limit-result.size()) throw std::runtime_error("Prepared document exceeds its size limit");
        entry.sections.push_back({kind,0,result.size(),data.size()});
        result.insert(result.end(),data.begin(),data.end());
    };
    append("globals",Json::to_msgpack(Json::array({2,nodes.size(),std::move(document)})));
    AssetBytes rows;
    std::map<std::string,AssetBytes> columns;
    for (std::uint32_t i=0;i<nodes.size();++i) {
        const auto& node=nodes[i];
        write_string(rows,node.at("name").get_ref<const std::string&>());
        write_string(rows,node.at("kind").get_ref<const std::string&>());
        const auto& parent=node.at("parent");
        if (!parent.is_null() && (!parent.is_number_unsigned() || parent>=i))
            throw std::runtime_error("Invalid node hierarchy");
        write(rows,parent.is_null() ? UINT32_MAX : parent.get<std::uint32_t>());
        write(rows,static_cast<std::uint8_t>(node.at("visible").get<bool>()+2*node.at("expanded").get<bool>()));
        auto vector=[&](const Json& values,std::size_t count) {
            if (!values.is_array() || values.size()!=count) throw std::runtime_error("Invalid node vector");
            for (const auto& value:values) {
                if (!value.is_number()) throw std::runtime_error("Invalid node coordinate");
                const auto coordinate=value.get<double>();
                if (!std::isfinite(coordinate) || std::abs(coordinate)>std::numeric_limits<float>::max())
                    throw std::runtime_error("Invalid node coordinate");
                write(rows,coordinate);
            }
        };
        const auto& transform=node.at("transform");
        for (auto key:{"translation","rotation_degrees","scale"}) vector(transform.at(key),3);
        vector(node.at("color"),4);
        for (const auto& [name,value]:node.items()) {
            if (base_field(name)) continue;
            auto& column=columns[name];
            const auto bytes=Json::to_msgpack(value);
            if (bytes.size()>limit) throw std::runtime_error("Oversized node property");
            write(column,i);
            write(column,static_cast<std::uint32_t>(bytes.size()));
            column.insert(column.end(),bytes.begin(),bytes.end());
        }
    }
    append("hierarchy",rows);
    for (auto& [name,bytes]:columns) append("node."+name,bytes);
    return result;
}

PreparedRows::PreparedRows(const AssetVfs& source,const ContentEntry& e,Json& globals) {
    const auto limit=e.kind=="prefab" ? maximum_prefab_file_bytes : maximum_scene_file_bytes;
    if (e.size>limit || e.sections.size()<2 || e.sections[0].kind!="globals" ||
        e.sections[1].kind!="hierarchy") throw std::runtime_error("Invalid prepared document header");
    std::size_t end=0;
    for (const auto& section:e.sections) {
        if (section.number || section.offset!=end || section.size>e.size-end)
            throw std::runtime_error("Invalid prepared document range");
        end+=section.size;
    }
    if (end!=e.size || !e.sections[0].size) throw std::runtime_error("Incomplete prepared document");
    // Loading consumes all node columns. A single request lets the VFS combine adjacent
    // blocks and reuse retained extents without separate reads per component type.
    payload_=source.read_all(e,limit);
    at_=e.sections[1].offset;
    rows_end_=at_+e.sections[1].size;
    auto header=Json::from_msgpack(payload_.data(),payload_.data()+at_);
    if (header.at(0)!=2 || !header.at(1).is_number_unsigned() || header.at(1)>1'000'000 ||
        !header.at(2).is_object()) throw std::runtime_error("Invalid prepared document schema");
    globals=std::move(header.at(2));
    count=header.at(1).get<std::uint32_t>();
    if (!count && (at_!=rows_end_ || e.sections.size()>2)) throw std::runtime_error("Unreferenced node data");
    for (std::size_t i=2;i<e.sections.size();++i) {
        const auto& s=e.sections[i];
        if (!s.kind.starts_with("node.") || s.number || base_field(s.kind.substr(5)) || !s.size)
            throw std::runtime_error("Unknown or duplicate property column");
        columns_.push_back({s.kind.substr(5),s.offset,s.offset+s.size});
    }
}
void PreparedRows::next(Node& row) {
    if (next_>=count) throw std::runtime_error("Invalid node count");
    const auto rows=std::span(payload_).first(rows_end_);
    row.name=read_string(rows,at_);
    row.kind=read_string(rows,at_);
    row.parent=read<std::uint32_t>(rows,at_);
    const auto flags=read<std::uint8_t>(rows,at_);
    if (flags>3 || (row.parent!=UINT32_MAX && row.parent>=next_))
        throw std::runtime_error("Invalid node or forward parent");
    row.visible=(flags&1)!=0;
    row.expanded=(flags&2)!=0;
    auto vector=[&](auto& values) {
        for (auto& value:values) {
            value=read<double>(rows,at_);
            if (!std::isfinite(value) || std::abs(value)>std::numeric_limits<float>::max())
                throw std::runtime_error("Invalid node coordinate");
        }
    };
    vector(row.translation); vector(row.rotation); vector(row.scale); vector(row.color);
    row.properties=Json::object();
    for (auto& [name,cursor,end]:columns_) {
        if (cursor==end) continue;
        const auto bytes=std::span(payload_).first(end);
        auto pos=cursor;
        const auto owner=read<std::uint32_t>(bytes,pos);
        if (owner<next_ || owner>=count) throw std::runtime_error("Invalid column owner");
        if (owner!=next_) continue;
        const auto len=read<std::uint32_t>(bytes,pos);
        if (len>bytes.size()-pos) throw std::runtime_error("Truncated property");
        row.properties[name]=Json::from_msgpack(bytes.data()+pos,bytes.data()+pos+len);
        cursor=pos+len;
    }
    if (++next_==count && (at_!=rows_end_ || std::ranges::any_of(columns_,[](const auto& c){
            return c.at!=c.end;
        }))) throw std::runtime_error("Unconsumed node data");
}
Json restore_document(const AssetVfs& view, const ContentEntry& entry) {
    if (entry.sections.empty() || entry.sections.front().kind != "globals")
        throw std::runtime_error("Missing document header");
    if (entry.sections.size()>1 && entry.sections.at(1).kind=="hierarchy") {
        Json doc;
        PreparedRows rows(view,entry,doc);
        auto& nodes=doc["nodes"]=Json::array();
        for (std::uint32_t i=0;i<rows.count;++i) {
            PreparedRows::Node row;
            rows.next(row);
            auto node=std::move(row.properties);
            node["name"]=row.name;
            node["kind"]=row.kind;
            node["parent"]=row.parent==UINT32_MAX ? Json(nullptr) : Json(row.parent);
            node["visible"]=row.visible;
            node["expanded"]=row.expanded;
            node["transform"]={{"translation",row.translation},{"rotation_degrees",row.rotation},{"scale",row.scale}};
            node["color"]=row.color;
            nodes.push_back(std::move(node));
        }
        return doc;
    }
    const auto data = view.read_all(entry, 128U<<20);
    auto table = [&](const AssetSection& s) {
        return Json::from_msgpack(data.data()+s.offset,data.data()+s.offset+s.size);
    };
    auto header = table(entry.sections.front());
    if (header.at(0) != 1 || !header.at(1).is_number_unsigned() || header.at(1) > 1'000'000)
        throw std::runtime_error("Invalid document version or size");
    auto output = std::move(header.at(2));
    auto& nodes = output["nodes"];
    nodes = Json::array();
    nodes.get_ref<Json::array_t&>().resize(header.at(1).get<std::size_t>());
    for (std::size_t i=1;i<entry.sections.size();++i) {
        const auto& s = entry.sections[i];
        if (!s.kind.starts_with("node.")) throw std::runtime_error("Unknown document section");
        auto values = table(s);
        if (!values.is_array() || values.size()%2) throw std::runtime_error("Invalid property column");
        const auto key = s.kind.substr(5);
        for (std::size_t j=0;j<values.size();j+=2) {
            if (!values[j].is_number_unsigned()) throw std::runtime_error("Invalid component owner");
            auto& node = nodes.at(values[j].get<std::size_t>());
            if (node.contains(key)) throw std::runtime_error("Duplicate node property");
            node[key] = std::move(values[j+1]);
        }
    }
    return output;
}
} // namespace nane
