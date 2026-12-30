#pragma once
#include "scene_io.hpp"
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace nane::editor_sync {
using Json=nlohmann::json;

// Convert ordinal references to UUIDs before comparing two independent edits.
// Otherwise deleting a sibling would look like reparenting every later node.
inline Json keyed(const SceneDocument& scene, std::vector<std::string>& order) {
    Json doc;
    std::string error;
    if (!encode_scene_json(scene,doc,error)) throw std::runtime_error(error);
    auto rows=std::move(doc.at("nodes"));
    auto& nodes=doc["nodes"]=Json::object();
    std::vector<std::string> ids;
    ids.reserve(rows.size());
    for (auto& row:rows) {
        const auto id=row.at("uuid").get<std::string>();
        if (!row.at("parent").is_null()) row["parent"]=ids.at(row.at("parent").get<std::size_t>());
        ids.push_back(id);
        order.push_back(id);
        nodes[id]=std::move(row);
    }
    if (doc.contains("startup_camera") && doc.at("startup_camera").is_number_unsigned())
        doc["startup_camera"]=ids.at(doc.at("startup_camera").get<std::size_t>());
    return doc;
}

inline Json merge(const Json& base,const Json& local,const Json& remote,const std::string& path) {
    if (base==local || local==remote) return remote;
    if (base==remote) return local;
    if (base.is_object() && local.is_object() && remote.is_object()) {
        Json result=Json::object();
        std::set<std::string> keys;
        for (const auto& source:{std::cref(base),std::cref(local),std::cref(remote)})
            for (auto it=source.get().begin();it!=source.get().end();++it) keys.insert(it.key());
        for (const auto& key:keys) {
            const bool b=base.contains(key),l=local.contains(key),r=remote.contains(key);
            if (b && l && r) result[key]=merge(base.at(key),local.at(key),remote.at(key),path+"/"+key);
            else if (!b && l && !r) result[key]=local.at(key);
            else if (!b && r && (!l || local.at(key)==remote.at(key))) result[key]=remote.at(key);
            else if ((l && (!b || local.at(key)!=base.at(key))) || (r && (!b || remote.at(key)!=base.at(key))))
                throw std::runtime_error("VFS_CONFLICT: concurrent edit at "+path+"/"+key);
        }
        return result;
    }
    // Lists are atomic: coinciding offsets need not refer to the same element.
    throw std::runtime_error("VFS_CONFLICT: concurrent edit at "+path);
}

inline void rebase(const SceneDocument& base,const SceneDocument& local,SceneDocument& remote) {
    std::vector<std::string> order,ignored;
    const auto original=keyed(base,ignored);
    const auto incoming=keyed(remote,order);
    const auto current=keyed(local,order);
    auto result=merge(original,current,incoming,"");
    auto nodes=std::move(result.at("nodes"));
    auto& rows=result["nodes"]=Json::array();
    std::unordered_map<std::string,std::size_t> indices;
    std::vector<std::string> chain;
    for (const auto& id:order) {
        if (!nodes.contains(id) || indices.contains(id)) continue;
        auto cursor=id;
        while (!indices.contains(cursor)) {
            if (!nodes.contains(cursor) || chain.size()>=nodes.size())
                throw std::runtime_error("VFS_CONFLICT: deleted or cyclic parent "+cursor);
            chain.push_back(cursor);
            const auto& parent=nodes.at(cursor).at("parent");
            if (parent.is_null()) break;
            cursor=parent.get<std::string>();
        }
        while (!chain.empty()) {
            const auto& next=chain.back();
            auto& row=nodes.at(next);
            if (!row.at("parent").is_null()) row["parent"]=indices.at(row.at("parent").get<std::string>());
            indices.emplace(next,rows.size());
            rows.push_back(std::move(row));
            chain.pop_back();
        }
    }
    std::string error;
    if (!load_scene_json(std::move(result),remote,error))
        throw std::runtime_error("VFS_CONFLICT: merged scene is invalid: "+error);
}
} // namespace nane::editor_sync
