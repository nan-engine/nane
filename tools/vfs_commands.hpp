#pragma once
#include "binary_store.hpp"
#include "prefab_io.hpp"
#include "project_bindings.hpp"
#include "project_system.hpp"
#include "scene_io.hpp"
#include "storage_build.hpp"
#include <chrono>
#include <iostream>
#include <map>
#include <thread>

namespace nane::vfs_tools {
using Json = nlohmann::json;
using Path = std::filesystem::path;

inline void require(bool ok, const std::string& error) {
    if (!ok) throw std::runtime_error(error);
}

inline Json read(const AssetVfs& view, const ContentEntry& entry) {
    if (entry.kind=="scene" || entry.kind=="prefab") return restore_document(view,entry);
    require(entry.kind=="meta","Only scene, prefab and meta records have JSON representations");
    return Json::from_msgpack(view.read_all(entry,128ULL<<20));
}

inline std::string revision(const ContentEntry& entry) {
    return "d:"+std::to_string(entry.hash);
}

inline std::string node_id(const Json& args,const ContentEntry* entry) {
    if (!args.contains("uuid")) return {};
    auto id=args.at("uuid").get<std::string>();
    require(!id.empty() && entry && (entry->kind=="scene" || entry->kind=="prefab"),
            "UUID selection requires a scene or prefab node");
    return id;
}

inline Json& by_uuid(Json& doc, const std::string& id) {
    for (auto& row:doc.at("nodes"))
        if (row.value("uuid","")==id) return row;
    throw std::runtime_error("VFS_CONFLICT: node does not exist: "+id);
}

inline std::string node_revision(const Json& doc, Json row) {
    // Parent indices are incidental: unrelated insertions must not conflict.
    auto& parent=row.at("parent");
    if (!parent.is_null()) parent=doc.at("nodes").at(parent.get<std::size_t>()).at("uuid");
    return "n:"+std::to_string(asset_hash(Json::to_msgpack(row)));
}

inline void validate(const AssetVfs& view, const std::string& path, const Json& doc) {
    std::string error;
    if (doc.is_object() && doc.value("format","")=="nane_scene") {
        SceneDocument scene;
        if (!load_scene_json(doc,scene,error)) throw std::runtime_error(error);
        for (const auto& row:doc.at("nodes")) {
            require(row.contains("uuid") && parse_scene_uuid(row.at("uuid").get<std::string>()).has_value(),
                    "Each scene node requires a stable UUID");
            const auto model=row.value("asset_path","");
            if (!model.empty()) require(view.lookup(model)!=nullptr,"Missing model: "+model);
        }
    } else if (path.ends_with(".naneprefab.json") || (doc.is_object() && doc.value("format","")=="nane_prefab")) {
        if (!validate_prefab_json(doc,path,error)) throw std::runtime_error(error);
    } else if (path=="config/bindings.json" || path.starts_with("config/bindings/")) {
        if (!ProjectBindings::validate(doc,path!="config/bindings.json",error)) throw std::runtime_error(error);
        require(Json::to_msgpack(doc).size()<=(4U<<20),"Bindings exceed 4 MiB");
    } else if (path.ends_with(".nanematerial.json")) {
        require(doc.at("schema")=="nane.asset" && doc.at("kind")=="material" && doc.at("version")==1 &&
                doc.at("name").is_string() && Json::to_msgpack(doc).size()<=(1U<<20),"Invalid material header or size");
        const auto& pbr=doc.at("pbr");
        const auto& color=pbr.at("base_color");
        require(color.is_array() && color.size()==4,"Invalid base_color");
        const auto unit=[](const Json& v) {return v.is_number() && v>=0 && v<=1;};
        for (const auto& v:color) require(unit(v),"Invalid color channel");
        for (const auto* key:{"roughness","metallic","ambient_occlusion"})
            if (pbr.contains(key)) require(unit(pbr.at(key)),"Invalid material factor");
    }
}

inline Json execute(const Path& root, const Json& request) {
    const auto method=request.at("name").get<std::string>();
    const auto& args=request.at("arguments");
    const auto view=AssetVfs::open(root,true);
    require(view->index().binary && view->index().development,"Expected binary Dev V2");
    Json result={{"generation",view->index().generation}};
    if (method=="vfs.list") {
        const auto prefix=args.value("prefix",""),kind=args.value("kind","");
        const auto search=args.value("search","");
        const auto offset=args.value("offset",0U);
        const auto limit=args.value("limit",100U);
        require(limit && limit<=1000,"Limit must be 1..1000");
        auto& items=result["items"]=Json::array();
        std::size_t total=0;
        for (const auto& [key,e]:view->index().assets) {
            if (!key.starts_with(prefix) || (!kind.empty() && kind!=e.kind) || key.find(search)==key.npos) continue;
            if (total++<offset || items.size()>=limit) continue;
            items.push_back({{"path",key},{"kind",e.kind},{"size",e.size},{"revision",revision(e)}});
        }
        result["total"]=total;
        return result;
    }
    if (method=="vfs.read_json" || method=="vfs.diff") {
        const auto key=args.at("path").get<std::string>();
        const auto* entry=view->lookup(key);
        require(entry!=nullptr,"Unknown asset: "+key);
        auto doc=read(*view,*entry);
        const auto id=node_id(args,entry);
        auto& scope=id.empty()?doc:by_uuid(doc,id);
        result["revision"]=id.empty()?revision(*entry):node_revision(doc,scope);
        result["document_revision"]=revision(*entry);
        result["kind"]=entry->kind;
        const auto pointer=args.value("pointer","");
        const auto& value=scope.at(Json::json_pointer(pointer));
        if (method=="vfs.diff") result["patch"]=Json::diff(value,args.at("value"),pointer);
        else if (args.contains("limit") || args.contains("offset")) {
            const auto begin=args.value("offset",0U),count=args.value("limit",100U);
            require(value.is_array() && begin<=value.size() && count && count<=1000,"Expected an array and valid page");
            result["total"]=value.size();
            auto& page=result["value"]=Json::array();
            for (std::size_t i=begin;i<value.size() && page.size()<count;++i) page.push_back(value[i]);
        } else result["value"]=value;
        return result;
    }
    const bool batch=method=="vfs.transaction";
    require(batch || method=="vfs.write_json" || method=="vfs.patch_json","Unknown VFS tool");
    const Json single=batch?Json{}:Json::array({args});
    const auto& operations=batch?args.at("edits"):single;
    require(operations.is_array() && !operations.empty() && operations.size()<=256,"Expected 1..256 edits");
    std::vector<DocumentEdit> edits;
    std::map<std::string,std::size_t> lookup;
    for (const auto& op:operations) {
        const auto key=op.at("path").get<std::string>();
        const auto& expected=op.at("expected");
        const bool patch=op.contains("patch");
        require(patch!=op.contains("value") && (batch || patch==(method=="vfs.patch_json")),
                "Supply exactly one of patch or value for this operation");
        const auto* entry=view->lookup(key);
        const auto id=node_id(op,entry);
        const auto [it,inserted]=lookup.emplace(key,edits.size());
        if (inserted) {
            if (entry) edits.push_back({key,read(*view,*entry),entry->hash});
            else edits.push_back({key,nullptr,{}});
        }
        auto& doc=edits[it->second].value;
        if (!entry) {
            require(inserted && expected.is_null() && !patch && id.empty(),"VFS_CONFLICT: missing document: "+key);
            doc=op.at("value");
            continue;
        }
        auto& target=id.empty()?doc:by_uuid(doc,id);
        require(expected==(id.empty()?revision(*entry):node_revision(doc,target)),
                "VFS_CONFLICT: stale revision for "+key+" "+id);
        Json updated;
        if (patch) {
            const auto& ops=op.at("patch");
            require(ops.is_array() && ops.size()<=1024,"Expected up to 1024 JSON Patch operations");
            for (const auto& change:ops) {
                const auto type=change.at("op").get<std::string>();
                require(type=="add" || type=="replace" || type=="remove" || type=="test",
                        "Supported operations: add, replace, remove, test");
            }
            updated=target.patch(ops);
        } else updated=op.at("value");
        if (!id.empty()) require(updated.at("uuid")==id && updated.at("parent")==target.at("parent"),
                                 "Use a document revision for structural changes");
        target=std::move(updated);
    }
    for (const auto& edit:edits) validate(*view,edit.path,edit.value);
    std::string error;
    auto published=commit_documents(root/"assets",edits,error);
    if (!published) throw std::runtime_error(error);
    result["generation"]=published->index().generation;
    result["changed"]=published->index().generation!=view->index().generation;
    for (const auto& edit:edits) result["revisions"][edit.path]=revision(published->index().assets.at(edit.path));
    return result;
}

inline int command(const Path& root) {
    try {
        const auto project=inspect_project_directory(root);
        require(project.state==ProjectDiskState::ready && project.manifest.storage==StorageMode::dev &&
                binary_store(root),"The VFS editor requires an existing binary Dev V2 project");
        const auto request=Json::parse(std::cin);
        for (unsigned attempt=0;;++attempt) {
            try {
                const auto answer=execute(root,request);
                std::cout<<answer.dump()<<'\n';
                return 0;
            } catch (const std::exception& ex) {
                const std::string_view message=ex.what();
                if (attempt>=5 || (message!="Project writer busy" &&
                    !(message.starts_with("VFS_CONFLICT:") && message.ends_with("before retrying.")))) throw;
                // Recompute scoped patches against the latest immutable snapshot.
                std::this_thread::sleep_for(std::chrono::milliseconds(100U<<attempt));
            }
        }
    } catch (const std::exception& ex) {
        std::cout<<Json{{"error",ex.what()}}.dump(-1,' ',false,Json::error_handler_t::replace)<<'\n';
        return 1;
    }
}
} // namespace nane::vfs_tools
