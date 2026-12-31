#include "gameplay_framework.hpp"
#include "storage_build.hpp"
#include "segment_replacement.hpp"
#include "binary_store.hpp"
#include "prepared_topology.hpp"
#include "dev_asset_tree.hpp"
#include "project_shaders.hpp"
#include <stb_image.h>
#include <spanstream>
#include <cctype>
#include "local_storage.hpp"
#include "project_system.hpp"
#include "runtime_assets.hpp"
#include "project_plugins.hpp"
#include "project_bindings.hpp"
#include "scene_io.hpp"
#include "texture_compression.hpp"
#include "cooked_model_asset.hpp"
#include "cooked_audio_asset.hpp"
#include "scene_uuid.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#define XXH_INLINE_ALL
#include <xxhash.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nane {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using Bytes = AssetBytes;
using Strings = std::vector<std::string>;
fs::path path_of(std::string_view s) { return fs::path(std::u8string(s.begin(),s.end())); }
void check(bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); }
Bytes bytes_of(const fs::path& path) {
    Bytes data;
    std::string error;
    if (!read_local_file(path, 1ULL<<31, data, error)) throw std::runtime_error(error);
    return data;
}
Json document(const fs::path& path) {
    auto doc = Json::parse(bytes_of(path),nullptr,false);
    check(!doc.is_discarded(),"Invalid JSON: "+content_name(path));
    return doc;
}
void save(const fs::path& path, std::span<const std::uint8_t> bytes) {
    std::string error;
    if (!atomic_local_write(path,std::as_bytes(bytes),false,error)) throw std::runtime_error(error);
}
void save_json(const fs::path& path, const Json& doc) {
    auto s = doc.dump(2)+"\n";
    std::string error;
    if (!atomic_local_write(path,std::as_bytes(std::span(s)),false,error)) throw std::runtime_error(error);
}
struct WriterLock {
#ifdef _WIN32
    struct Close { void operator()(void* file) const noexcept { CloseHandle(file); } };
    std::unique_ptr<void,Close> file;
    explicit WriterLock(const fs::path& root, std::string_view name) {
        std::string error;
        auto path = local_path(root,name,true,error);
        if (path.empty()) throw std::runtime_error(error);
        const auto handle = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,nullptr);
        if (handle==INVALID_HANDLE_VALUE) {
            const DWORD code=GetLastError();
            if (code==ERROR_FILE_EXISTS || code==ERROR_SHARING_VIOLATION) throw StorageWriterBusy{};
            throw std::runtime_error("Cannot lock read-only or inaccessible project");
        }
        file.reset(handle);
    }
#else
    explicit WriterLock(const fs::path&,std::string_view) { throw std::runtime_error("Storage writer requires Windows"); }
#endif
};
bool linked(const fs::path& p) {
#ifdef _WIN32
    return (GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return fs::is_symlink(p);
#endif
}
struct Input {
    std::uint64_t hash{}, size{};
    fs::path path;
    Strings refs;
    std::array<std::uint64_t,5> revision{};
    bool from_notification_snapshot{};
};
auto revision(const fs::path& path) {
    std::array<std::uint64_t,5> id{};
#ifdef _WIN32
    const auto handle=CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
        nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    check(handle!=INVALID_HANDLE_VALUE,"Cannot inspect input: "+content_name(path));
    std::unique_ptr<void,WriterLock::Close> owner(handle);
    FILE_BASIC_INFO info{};
    BY_HANDLE_FILE_INFORMATION key{};
    check(GetFileInformationByHandleEx(handle,FileBasicInfo,&info,sizeof info) &&
          GetFileInformationByHandle(handle,&key) && !(info.FileAttributes&FILE_ATTRIBUTE_REPARSE_POINT),
          "Invalid input identity: "+content_name(path));
    id={key.dwVolumeSerialNumber,(std::uint64_t{key.nFileIndexHigh}<<32)|key.nFileIndexLow,
        (std::uint64_t{key.nFileSizeHigh}<<32)|key.nFileSizeLow,
        static_cast<std::uint64_t>(info.LastWriteTime.QuadPart),static_cast<std::uint64_t>(info.ChangeTime.QuadPart)};
#else
    id[2]=fs::file_size(path);
#endif
    return id;
}
using Sources = std::map<std::string,Input>;
#ifdef _WIN32
// Get all five identity fields in the directory scan. A provider that cannot
// supply stable IDs falls back to the existing per-file path for that directory.
using Revision=decltype(Input::revision);
struct ListedInput {
    fs::path path;
    Revision id;
    bool directory;
};
bool list_inputs(const fs::path& dir,std::vector<ListedInput>& items,BuildSummary* metrics) {
    const auto raw=CreateFileW(dir.c_str(),FILE_LIST_DIRECTORY|FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    check(raw!=INVALID_HANDLE_VALUE,"Cannot scan "+content_name(dir));
    std::unique_ptr<void,WriterLock::Close> owner(raw);
    if (metrics) ++metrics->directory_opens;
    BY_HANDLE_FILE_INFORMATION info{};
    check(GetFileInformationByHandle(raw,&info) && (info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) &&
          !(info.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT),"Invalid asset directory");
    using Entry=FILE_ID_BOTH_DIR_INFO;
    alignas(Entry) std::array<std::byte,65536> buffer;
    auto mode=FileIdBothDirectoryRestartInfo;
    for (;;) {
        if (!GetFileInformationByHandleEx(raw,mode,buffer.data(),static_cast<DWORD>(buffer.size()))) {
            const auto code=GetLastError();
            if (code==ERROR_NO_MORE_FILES) return true;
            if (code==ERROR_INVALID_PARAMETER || code==ERROR_NOT_SUPPORTED || code==ERROR_INVALID_FUNCTION)
                return false;
            throw std::runtime_error("Directory scan failed: "+content_name(dir)+" "+std::to_string(code));
        }
        mode=FileIdBothDirectoryInfo;
        std::size_t pos=0;
        for (;;) {
            constexpr auto header=offsetof(Entry,FileName);
            const auto remaining=buffer.size()-pos;
            check(remaining>=sizeof(Entry) && pos%alignof(Entry)==0,"Invalid directory record");
            const auto& entry=*reinterpret_cast<const Entry*>(buffer.data()+pos);
            const auto next=entry.NextEntryOffset;
            check(entry.FileNameLength && entry.FileNameLength%sizeof(wchar_t)==0 &&
                  entry.FileNameLength<=remaining-header &&
                  (!next || (next>=header+entry.FileNameLength && next<remaining)),"Invalid directory name");
            const std::wstring_view leaf(entry.FileName,entry.FileNameLength/sizeof(wchar_t));
            if (leaf!=L"." && leaf!=L"..") {
                check(!(entry.FileAttributes&FILE_ATTRIBUTE_REPARSE_POINT),"Linked asset under "+content_name(dir));
                const bool folder=(entry.FileAttributes&FILE_ATTRIBUTE_DIRECTORY)!=0;
                if (!folder && (!entry.FileId.QuadPart || !entry.ChangeTime.QuadPart)) return false;
                items.push_back({dir/leaf,{info.dwVolumeSerialNumber,static_cast<std::uint64_t>(entry.FileId.QuadPart),
                    static_cast<std::uint64_t>(entry.EndOfFile.QuadPart),static_cast<std::uint64_t>(entry.LastWriteTime.QuadPart),
                    static_cast<std::uint64_t>(entry.ChangeTime.QuadPart)},folder});
            }
            if (!next) break;
            pos+=next;
        }
    }
}
#endif
template<class Catalog>
void refs(const Json& doc,const Catalog& all,const fs::path& parent,std::set<std::string>& found) {
    if (doc.is_string()) {
        const auto& value = doc.get_ref<const std::string&>();
        if (!canonical_asset_name(value)) return;
        if (all.contains(value)) found.insert(value);
        else if (!parent.empty()) {
            const auto local = content_name(parent/path_of(value));
            if (all.contains(local)) found.insert(local);
        }
    } else if (doc.is_array() || doc.is_object()) {
        for (const auto& value : doc) refs(value,all,parent,found);
    }
}
bool slot(std::string_view path) { return path.starts_with("saves/") || path.ends_with(".nanesave.json"); }
bool audio(std::string_view path) {
    return path.ends_with(".wav") || path.ends_with(".ogg") || path.ends_with(".flac") || path.ends_with(".mp3");
}
fs::path registry_path(const fs::path& root) {
    return root/".nane/cache/registry/asset_registry.naneidx";
}
Json load_registry(const fs::path& root,BuildSummary& metrics) {
    const auto file=registry_path(root);
    if (!fs::exists(file)) return {};
    try {
        auto data=bytes_of(file);
        metrics.registry_bytes=data.size();
        if (data.size()<4) return {};
        std::uint32_t expected{};
        std::memcpy(&expected,data.data()+data.size()-4,4);
        data.resize(data.size()-4);
        if (asset_crc(data)!=expected) return {};
        auto registry=Json::from_msgpack(data);
        if (registry.at("schema")==1 && registry.at("files").is_object()) return registry;
    } catch (const std::exception&) {
        // A damaged optional acceleration index is always a cache miss.
    }
    return {};
}
void save_registry(const fs::path& root,const Sources& inputs,std::uint64_t generation) {
    Json files=Json::object(),reverse=Json::object();
    for (const auto& [name,in]:inputs) {
        files[name]=Json::array({in.revision,in.hash,in.refs});
        for (const auto& dep:in.refs) reverse[dep].push_back(name);
    }
    auto data=Json::to_msgpack(Json{{"schema",1},{"generation",generation},
        {"files",std::move(files)},{"reverse",std::move(reverse)}});
    const auto checksum=asset_crc(data);
    const auto n=data.size();
    data.resize(n+4);
    std::memcpy(data.data()+n,&checksum,4);
    save(registry_path(root),data);
}
Sources inventory(const fs::path& root,const Json& cache={},BuildSummary* metrics=nullptr,
                  std::span<const std::string> changes={}) {
    const auto* cached=cache.is_object() ? &cache.at("files") : nullptr;
    std::set<std::string> unchanged;
    std::set<std::string,std::less<>> dirty(changes.begin(),changes.end());
    Sources result;
    std::set<std::string> names;
    std::set<std::uint64_t> keys;
    const auto base = root/"assets";
    check(!linked(base),"Missing or linked assets directory");
    auto inspect=[&](const fs::path& file,const std::string& name,bool trust_notification,
                     std::optional<decltype(Input::revision)> listed=std::nullopt) {
        check(canonical_asset_name(name) && names.insert(fold_asset_name(name)).second && keys.insert(asset_key(name)).second,
              "Ambiguous or colliding asset: "+name);
        check(name!="content.nanepak" && name!="content.naneidx","Packed or mixed project requires V1 adapter or authoring sources");
        Input input;
        input.path=file;
        input.from_notification_snapshot=trust_notification;
        auto probe=[&] {
            if (metrics) ++metrics->individual_probes;
            return revision(file);
        };
        if (cached && cached->contains(name)) {
            const auto& old=cached->at(name);
            const auto known=old.at(0).get<decltype(input.revision)>();
            input.revision=trust_notification ? known : listed && *listed==known ? known : probe();
            if (known==input.revision && known[1] && known[4] && !dirty.contains(name)) {
                input.hash=old.at(1).get<std::uint64_t>();
                input.size=known[2];
                input.refs=old.at(2).get<Strings>();
                unchanged.insert(name);
                result.emplace(name,std::move(input));
                if (metrics) ++metrics->reused_inputs;
                return;
            }
        } else input.revision=probe();
        auto bytes=bytes_of(file);
        check(probe()==input.revision,"Input changed while hashing: "+name);
        input.hash=asset_hash(bytes);
        input.size=bytes.size();
        if (metrics) metrics->hashed_bytes+=input.size;
        result.emplace(name,std::move(input));
    };
    bool partial=cached && !changes.empty();
    if (partial) {
        for (const auto& name:dirty)
            if (!cached->contains(name) || !fs::is_regular_file(base/path_of(name))) partial=false;
    }
    if (partial) {
        for (const auto& [name,value]:cached->items()) inspect(base/path_of(name),name,!dirty.contains(name));
#ifdef _WIN32
    } else if (cached) {
        std::vector<fs::path> pending{base};
        std::vector<ListedInput> items;
        while (!pending.empty()) {
            auto dir=std::move(pending.back());
            pending.pop_back();
            items.clear();
            if (list_inputs(dir,items,metrics)) {
                for (const auto& item:items) {
                    auto name=content_name(item.path.lexically_relative(base));
                    check(canonical_asset_name(name),"Invalid asset: "+name);
                    if (item.directory) pending.push_back(item.path);
                    else if (!slot(name)) inspect(item.path,name,false,item.id);
                }
            } else {
                for (const auto& file:fs::directory_iterator(dir)) {
                    auto name=content_name(file.path().lexically_relative(base));
                    check(!linked(file.path()) && canonical_asset_name(name),"Linked or invalid asset: "+name);
                    if (file.is_directory()) pending.push_back(file.path());
                    else if (file.is_regular_file() && !slot(name)) inspect(file.path(),name,false);
                }
            }
        }
#endif
    } else {
        for (const auto& file:fs::recursive_directory_iterator(base)) {
            auto name=content_name(file.path().lexically_relative(base));
            check(!linked(file.path()) && canonical_asset_name(name),"Linked or invalid asset: "+name);
            if (file.is_regular_file() && !slot(name)) inspect(file.path(),name,false);
        }
    }
    // A new filename may satisfy a previously unresolved optional reference.
    const bool same_names=cached && cached->size()==result.size() &&
        std::ranges::all_of(result,[&](const auto& pair){return cached->contains(pair.first);});
    for (auto& [name,input]:result) {
        if (!name.ends_with(".json") || (same_names && unchanged.contains(name))) continue;
        auto doc = document(input.path);
        auto dir = path_of(name).parent_path();
        if (dir.filename()=="textures" || dir.filename()=="materials") dir = dir.parent_path();
        std::set<std::string> found;
        refs(doc,result,dir,found);
        found.erase(name);
        input.refs.assign(found.begin(),found.end());
        if (name.ends_with(".nanetexture.json") || name.ends_with(".naneasset.json")) {
            auto ref = doc.at(name.ends_with(".nanetexture.json") ? "source":"mesh").get<std::string>();
            check(canonical_asset_name(ref) && (result.contains(content_name(dir/path_of(ref))) || result.contains(ref)),
                  "Required payload missing: "+name+" -> "+ref);
        }
    }
    return result;
}
std::uint64_t derived(const Sources& inputs,const std::string& name,float cutoff=0.F) {
    Json signature = Json::array({"desktop",2,name,std::bit_cast<std::uint32_t>(cutoff),inputs.at(name).hash});
    if (name.ends_with(".naneasset.json") || name.ends_with(".nanetexture.json")) {
        for (const auto& dep : inputs.at(name).refs) {
            signature.push_back(Json::array({dep,inputs.at(dep).hash}));
            if (dep.ends_with(".naneasset.json"))
                for (const auto& lod : inputs.at(dep).refs)
                    signature.push_back(Json::array({lod,inputs.at(lod).hash}));
        }
    }
    return asset_hash(Json::to_msgpack(signature));
}
template<typename T> T get_word(const Bytes& data, std::size_t offset) {
    check(data.size()>=offset+sizeof(T),"Truncated prepared asset");
    T value;
    std::memcpy(&value,data.data()+offset,sizeof(T));
    return value;
}
void sections(ContentEntry& e,Bytes& data) {
    if (e.kind == "texture" && data.size()>=72 && std::memcmp(data.data(),"VCRTEX02",8)==0) {
        std::vector<std::size_t> offsets;
        std::uint64_t total{};
        const auto format = data[8]==1 ? CookedTexturePixelFormat::bc7_unorm : CookedTexturePixelFormat::bc4_unorm;
        check(compute_bc_mip_layout(get_word<unsigned>(data,12),get_word<unsigned>(data,16),
            get_word<unsigned>(data,20),format,offsets,total) && total == data.size()-72,"Invalid mip layout");
        e.sections.push_back({"header",0,0,72});
        offsets.push_back(total);
        for (std::uint32_t i=0;i+1<offsets.size();++i) {
            if (total-offsets[i]<=65536) {
                e.sections.push_back({"tail",i,72+offsets[i],total-offsets[i]});
                break;
            }
            e.sections.push_back({"mip",i,72+offsets[i],offsets[i+1]-offsets[i]});
        }
    } else if (e.kind == "skin") {
        const auto count=get_word<unsigned>(data,16);
        check(data.size()>=32 && count && count<=(data.size()-32)/sizeof(CookedSkinVertex),"Invalid prepared skin");
        const auto size=count*sizeof(CookedSkinVertex);
        e.sections={{"skeleton",0,0,data.size()-size},{"weights",0,data.size()-size,size}};
    } else if (e.kind == "mesh") {
        const auto version = get_word<unsigned>(data,8);
        check(version>=1 && version<=3 && data.size()>=40, "Unsupported mesh schema");
        const auto stride = get_word<unsigned>(data,12);
        const auto vertices = get_word<std::uint64_t>(data,16);
        const auto indices = get_word<std::uint64_t>(data,24);
        check(stride && vertices<=data.size()/stride && indices<=data.size()/4,"Invalid mesh counts");
        const auto vertex_bytes = vertices*stride, index_bytes = indices*4;
        check(vertex_bytes+index_bytes <= data.size()-40,"Invalid mesh layout");
        const auto head = data.size()-vertex_bytes-index_bytes;
        std::memcpy(data.data(),"VCRMESH4",8);
        const unsigned v4=4;
        std::memcpy(data.data()+8,&v4,4);
        std::memcpy(data.data()+36,&version,4);
        e.sections = {{"header",0,0,head},{"vertices",0,head,vertex_bytes}};
        const auto parts=get_word<unsigned>(data,32);
        const auto levels=version==3 ? model_lod_count : version==2 ? 4U : 0U;
        const auto record=24ULL+levels*12ULL;
        check(parts && parts*record==head-40,"Invalid submesh table");
        std::uint64_t primary{};
        for (unsigned i=0;i<parts;++i) {
            const auto begin=get_word<std::uint64_t>(data,40+i*record);
            const auto count=get_word<std::uint64_t>(data,48+i*record);
            check(begin<=indices && count<=indices-begin,"Invalid submesh bounds");
            if (begin!=primary) {primary=indices;break;}
            primary+=count;
        }
        e.sections.push_back({"lod",0,head+vertex_bytes,primary*4});
        for (unsigned level=1;level<levels && primary<indices;++level) {
            const auto begin=primary;
            bool packed=true;
            for (unsigned i=0;i<parts;++i) {
                const auto at=40+i*record+24+level*4;
                const auto start=get_word<unsigned>(data,at);
                const auto count=get_word<unsigned>(data,at+levels*4);
                if (!count) continue;
                check(start<=indices && count<=indices-start,"Invalid LOD interval");
                if (start!=primary) {packed=false;break;}
                primary+=count;
            }
            // Older sources may alias or interleave LODs. Do not pretend they form one range.
            if (!packed) {primary=begin;break;}
            if (primary>begin) e.sections.push_back({"lod",level,head+vertex_bytes+begin*4,(primary-begin)*4});
        }
        if (primary<indices) e.sections.push_back({"indices",0,head+vertex_bytes+primary*4,(indices-primary)*4});
    }
    if (e.sections.empty()) e.sections.push_back({e.kind,0,0,data.size()});
}

class SegmentWriter {
    fs::path dir_;
    AssetIndex& index_;
    bool dev_;
    std::uint64_t epoch_{};
    std::string filename() const {
        return dev_ ? dev_volume_name(dir_,epoch_,id_) : content_volume_name(false,id_);
    }
    std::ofstream stream_;
    std::uint64_t pos_{};
    std::uint32_t id_{};
    std::size_t block_size_;
    std::map<std::pair<std::uint64_t,std::uint64_t>,std::vector<AssetBlock>> known_;
    void start(std::size_t minimum) {
        if (index_.volumes && dev_) {
            id_ = index_.volumes-1;
            const auto last = dir_/filename();
            pos_ = fs::file_size(last);
            if (pos_<=limit() && minimum<=limit()-pos_) {
                check(!linked(last),"Linked DDC segment");
                stream_.open(last,std::ios::binary|std::ios::app);
                return;
            }
        }
        check(index_.volumes<64,"Volume limit exceeded");
        id_ = index_.volumes;
        const auto file = dir_/filename();
        if (dev_ && fs::exists(file) && !linked(file) && fs::is_regular_file(file)) {
            auto path=file;
            path+=".abandoned-"+format_scene_uuid(generate_scene_uuid());
            fs::rename(file,path);
        }
        check(!fs::exists(file),"Unclaimed volume: "+content_name(file));
        stream_.open(file,std::ios::binary);
        ++index_.volumes;
        stream_.write(dev_?"NANEDDC2":"VCRPAK02",8);
        const std::uint32_t version=2;
        stream_.write(reinterpret_cast<const char*>(&version),4);
        stream_.write(reinterpret_cast<const char*>(&index_.build),8);
        stream_.write(reinterpret_cast<const char*>(&id_),4);
        pos_=24;
    }
public:
    // Keep source-controlled segments below 100 MiB for typical projects.
    std::uint64_t limit() const {
        return dev_ && index_.volumes<=32 && dir_.filename()=="store.nane" ? 96ULL<<20 : 4ULL<<30;
    }
    std::uint64_t written{};
    SegmentWriter(fs::path dir, AssetIndex& index, bool dev, std::size_t block_size=256U<<10,std::uint64_t epoch=0)
        : dir_(std::move(dir)),index_(index),dev_(dev),epoch_(epoch),block_size_(block_size) {
        stream_.exceptions(std::ios::badbit | std::ios::failbit);
    }
    void finish() {
        if (!stream_.is_open()) return;
        stream_.flush();
        stream_.close();
#ifdef _WIN32
        const auto path=dir_/filename();
        auto handle=CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
            nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        check(handle!=INVALID_HANDLE_VALUE,"Cannot flush prepared volume");
        std::unique_ptr<void,WriterLock::Close> owner(handle);
        check(FlushFileBuffers(handle)!=0,"Failed to flush prepared volume");
#endif
    }
    void write(ContentEntry& entry,std::uint64_t offset,std::span<const std::uint8_t> data) {
        if (!stream_.is_open()) start(data.size());
        if (pos_+data.size()>limit()) { finish(); start(data.size()); }
        entry.blocks.push_back({offset,pos_,data.size(),id_,asset_crc(data)});
        stream_.write(reinterpret_cast<const char*>(data.data()),static_cast<std::streamsize>(data.size()));
        pos_+=data.size();
        written+=data.size();
    }
    void add(const std::string& name,ContentEntry e,Bytes data) {
        check(canonical_asset_name(name),"Invalid output name");
        e.size=data.size();
        if (!e.resident) e.resident=e.size;
        sections(e,data);
        e.hash=asset_hash(data);
        if (auto old=index_.assets.find(name); old!=index_.assets.end()) {
            check(old->second.hash==e.hash,"Conflicting prepared asset: "+name);
            return;
        }
        const auto key = std::pair{e.hash,e.size};
        if (auto existing=known_.find(key); existing!=known_.end()) e.blocks=existing->second;
        else {
            std::size_t pos=0;
            for (const auto& s : e.sections) {
                check(s.offset==pos && s.size<=data.size()-pos,"Invalid prepared range");
                auto end=pos+s.size;
                while(pos<end) {
                    const auto block=e.kind=="clip" ? std::min<std::size_t>(block_size_,64U<<10) : block_size_;
                    const auto count=std::min(block,end-pos);
                    write(e,pos,std::span(data).subspan(pos,count));
                    pos+=count;
                }
            }
            check(pos==data.size(),"Missing prepared bytes");
            known_[key]=e.blocks;
        }
        index_.assets.emplace(name,std::move(e));
    }
    // Order physical blocks by the first chunk that needs them. Preserve the
    // logical order of each asset and share identical source ranges.
    void geometry_pages(std::size_t bytes) { geometry_page_=bytes; }
    void finish_layout() {
        finish();
        if (pages_.empty()) return;
        // All aliases of an extent must have the same partition. Replacing
        // entries here leaves slot indices stable during per-chunk placement.
        for (auto& [name,entry]:index_.assets) {
            std::vector<AssetBlock> updated;
            for (const auto& b:entry.blocks) {
                const auto i=pages_.find({b.volume,b.offset});
                if (i==pages_.end()) { updated.push_back(b); continue; }
                for (auto part:i->second) {
                    part.logical+=b.logical;
                    updated.push_back(part);
                }
            }
            entry.blocks=std::move(updated);
        }
        pages_.clear();
    }
    void copy(const std::string& name,const AssetVfs& source,std::string_view section="all",unsigned number=0,
              std::size_t only=SIZE_MAX) {
        const auto& input=source.index().assets.at(name);
        auto [dest,inserted]=index_.assets.try_emplace(name,input);
        auto& e=dest->second;
        if (inserted) for (auto& block:e.blocks) block.offset=0;
        std::uint64_t begin=0,end=e.size;
        if (section!="all" && !(section=="entry" && e.kind=="scene")) {
            const auto i=std::ranges::find_if(input.sections,[&](const auto& item){
                return item.kind==section && item.number==number;
            });
            check(i!=input.sections.end(),"Missing section for Ship: "+name);
            begin=i->offset;
            end=begin+i->size;
        }
        Bytes buffer;
        const auto first_block=only==SIZE_MAX ? 0 : only;
        const auto last_block=only==SIZE_MAX ? input.blocks.size() : only+1;
        for (std::size_t n=first_block;n<last_block;++n) {
            const auto& block=input.blocks[n];
            if (e.blocks[n].offset || block.logical>=end || block.logical+block.size<=begin) continue;
            const auto key=std::pair{block.volume,block.offset};
            auto [it,first]=copies_.try_emplace(key);
            if (first) {
                buffer.resize(block.size);
                source.read_range(input,block.logical,buffer);
                ContentEntry output;
                write(output,block.logical,buffer);
                it->second=output.blocks.front();
                if (geometry_page_ && block.size>geometry_page_ && (e.kind=="skin" || e.kind=="mesh")) {
                    const auto& extent=it->second;
                    auto& pages=pages_[{extent.volume,extent.offset}];
                    for (std::size_t pos=0;pos<buffer.size();pos+=geometry_page_) {
                        const auto page=std::span(buffer).subspan(pos,std::min(geometry_page_,buffer.size()-pos));
                        pages.push_back({pos,extent.offset+pos,page.size(),extent.volume,asset_crc(page)});
                    }
                }
            }
            e.blocks[n]=it->second;
            e.blocks[n].logical=block.logical;
        }
    }
private:
    std::size_t geometry_page_{};
    std::map<std::pair<std::uint32_t,std::uint64_t>,std::vector<AssetBlock>> pages_;
    std::map<std::pair<std::uint32_t,std::uint64_t>,AssetBlock> copies_;
};

void copy_startup(SegmentWriter& writer,const AssetVfs& source,std::span<const std::uint64_t> keys,bool converting=false) {
    if (keys.empty()) return;
    // Physical order may change without invalidating the logical section table.
    // A stale hint cannot select data outside the currently verified catalog.
    using BlockRef=std::pair<std::reference_wrapper<const std::string>,std::size_t>;
    std::map<std::uint64_t,BlockRef> by_key;
    for (const auto& [name,e]:source.index().assets) if (e.kind!="clip" &&
        !(converting && e.kind=="file" && (name.ends_with(".json") || name.ends_with(".pgm") ||
            name.ends_with(".png") || name.ends_with(".nanecanvas"))))
        for (std::size_t i=0;i<e.blocks.size();++i)
            by_key.try_emplace(startup_block_key(e,e.blocks[i]),std::cref(name),i);
    for (const auto key:keys)
        if (const auto item=by_key.find(key & ~startup_reused);item!=by_key.end())
            writer.copy(item->second.first.get(),source,"all",0,item->second.second);
}

Json plan_rules(const fs::path& root,const ProjectManifest& manifest,const Json* override_rules=nullptr) {
    const auto file = root/"pack_rules.json";
    Json rules = override_rules ? *override_rules : fs::exists(file) ? document(file) : Json{
        {"version",1},{"chunks",Json::array({{{"id","startup"},{"when","before_play"},
            {"priority","required"},{"retain","active"},{"items",Json::array({{{"path",manifest.startup_scene},{"section","entry"}}})}}})}};
    check(rules.at("version")==1,"Unsupported pack rules version");
    for (const auto& [key,value]:rules.items())
        check(!key.starts_with("_"),"Reserved pack rule: "+key);
    const auto native=rules.value("native_access","legacy_files");
    check(native=="legacy_files" || native=="vfs","Unknown native access policy");
    if (!rules.contains("chunks")) rules["chunks"]=Json::array();
    check(rules.at("chunks").is_array(),"Invalid chunks");
    ProjectBindings bindings;
    std::string error;
    if (!bindings.load(root/"assets",{},error)) throw std::runtime_error(error);
    std::set<std::string> ids;
    for (auto& chunk:rules.at("chunks")) {
        const auto id=chunk.at("id").get<std::string>();
        check(!id.empty() && ids.insert(id).second,"Duplicate chunk "+id);
        const auto when=chunk.value("when","on_request");
        check((when=="on_request" || when=="before_play") &&
              (!chunk.contains("order") || (chunk.at("order").is_number_unsigned() &&
                chunk.at("order").get<std::uint64_t>()<=UINT32_MAX)),"Invalid chunk activation or order: "+id);
        const auto priority=chunk.value("priority","required");
        const auto retain=chunk.value("retain","active");
        check((priority=="required" || priority=="visible" || priority=="prefetch" || priority=="background") &&
              (retain=="active" || retain=="evictable" || retain=="session") && chunk.at("items").is_array(),
              "Invalid chunk policy: "+id);
        for(auto& item:chunk.at("items")) {
            if (item.contains("binding")) {
                check(!item.contains("path"),"Ambiguous chunk binding");
                item["path"]=bindings.text(item.at("binding").get<std::string>());
            }
            check(canonical_asset_name(item.at("path").get<std::string>()),"Invalid chunk path: "+id);
        }
    }
    return rules;
}
bool matches(std::string_view pattern,std::string_view name) {
    const auto wildcard=pattern.find('*');
    return wildcard==pattern.npos ? pattern==name :
        name.size()>=pattern.size()-1 && name.starts_with(pattern.substr(0,wildcard)) &&
        name.ends_with(pattern.substr(wildcard+1));
}
bool distributable(std::string_view name) {
    const auto path=path_of(name);
    const auto ext=path.has_extension() ? fold_asset_name(content_name(path.extension())) : std::string{};
    const auto upper=fold_asset_name(name);
    if (ext.starts_with(".BLEND") || ext.starts_with(".CASC") || slot(name) ||
        upper.starts_with("SAVES/") || upper.ends_with(".NANESAVE.JSON")) return false;
    for (const auto* prefix:{".NANE/","SAVED/","SOURCES/","BUILD/","CACHE/","WORK/","LOGS/",".GIT/"})
        if (upper.starts_with(prefix) || upper.find(std::string("/")+prefix)!=std::string::npos) return false;
    for (const auto* suffix:{".TMP",".LOG",".BAK",".PDB",".CPP",".HPP",".H",".C",".OBJ",".FBX",
                             ".GLB",".GLTF",".PSD",".PY",".EXE",".DLL",".NANEDDC",".NANEPAK",".NANEIDX"})
        if (ext==suffix) return false;
    return true;
}
std::set<std::string> includes(const fs::path& root,const Json& rules,const Sources& sources) {
    std::set<std::string> result;
    if (fs::exists(root/"ship_files.json")) {
        auto files=document(root/"ship_files.json").at("files").get<Strings>();
        for (const auto& name:files) {
            check(sources.contains(name),"Missing ship_files entry: "+name);
            result.insert(name);
        }
    }
    for (const auto& pattern:rules.value("include",Strings{}))
        for (const auto& [name,input]:sources) if (matches(pattern,name)) result.insert(name);
    for (const auto& chunk:rules.at("chunks"))
        for(const auto& item:chunk.at("items")) result.insert(item.at("path").get<std::string>());
    for (const auto& name:result) {
        check(distributable(name),"Forbidden distribution file: "+name);
    }
    return result;
}
void validate_rules(const AssetIndex& index,const Json& rules) {
    std::set<std::string> pinned;
    std::uint64_t resident=0;
    for(const auto& chunk:rules.at("chunks")) {
        for(const auto& item:chunk.at("items")) {
            const auto name=item.at("path").get<std::string>();
            check(index.assets.contains(name),"Missing chunk dependency: "+name);
            const auto& e=index.assets.at(name);
            const auto section=item.value("section","all");
            check(section=="all" || (section=="entry" && e.kind=="scene") ||
                std::ranges::any_of(e.sections,[&](const auto& s){return s.kind==section && s.number==item.value("index",0U);}),
                "Missing section: "+name+" -> "+section);
            if (chunk.value("retain","active")=="session" && pinned.insert(name).second) resident+=e.resident;
        }
    }
    if (rules.contains("profiles")) {
        const auto& profile=rules.at("profiles").at(index.profile);
        const auto page=profile.value("geometry_page_kib",32ULL);
        const auto cache=profile.value("startup_cache_mib",160ULL);
        const auto batch=profile.value("startup_read_mib",4ULL);
        check((!profile.contains("startup_cache_mib") || profile.at("startup_cache_mib").is_number_unsigned()) &&
              (!profile.contains("startup_read_mib") || profile.at("startup_read_mib").is_number_unsigned()) &&
              cache<=512 && batch>=1 && batch<=16 && (!cache || cache>=batch),"Invalid startup I/O limits");
        check(page>=4 && page<=1024 && std::has_single_bit(page),"Invalid geometry_page_kib");
        check(resident <= (profile.value("pinned_cpu_mib",256ULL)<<20),"Session resources exceed pinned_cpu_mib");
        if (profile.contains("startup_trace")) {
            const auto& trace=profile.at("startup_trace");
            check(trace.at("version")==1 && trace.at("texture_levels").is_object() &&
                trace.at("content").is_string() && trace.at("width").is_number_unsigned() &&
                trace.at("height").is_number_unsigned() && trace.at("width").get<std::uint64_t>()<=65536 &&
                trace.at("height").get<std::uint64_t>()<=65536 && (!trace.contains("defer_unseen") || trace.at("defer_unseen").is_boolean()),
                "Invalid startup trace");
            if (trace.contains("shared")) {
                const auto& shared=trace.at("shared");
                check(shared.is_array() && shared.size()<=4096,"Invalid startup reuse table");
                for (const auto& key:shared)
                    check(key.is_string() && canonical_asset_name(key.get<std::string>()),"Invalid startup reuse name");
            }
            if (trace.value("stream_geometry",false)) {
                check(trace.at("model_levels").is_object(),"Invalid startup LOD table");
                for (const auto& [name,levels]:trace.at("model_levels").items())
                    check(canonical_asset_name(name) && levels.is_number_unsigned() && levels.get<std::uint64_t>()<64,
                          "Invalid startup LOD mask");
            }
            for (const auto& [name,levels]:trace.at("texture_levels").items())
                check(canonical_asset_name(name) && levels.is_number_unsigned() && levels.get<std::uint64_t>()<=UINT32_MAX,
                      "Invalid startup mip mask");
        }
        if (profile.contains("texture_first_mip")) {
            check(profile.at("texture_first_mip").is_object(),"texture_first_mip must be an object");
            for (const auto& [name,first]:profile.at("texture_first_mip").items()) {
                check(name.ends_with(".nanetexture.json") && first.is_number_unsigned() && first.get<std::uint64_t>()<32 &&
                      index.assets.contains(name) && !index.assets.at(name).dependencies.empty(),"Invalid mip profile: "+name);
                const auto& payload=index.assets.at(index.assets.at(name).dependencies.front());
                check(payload.kind=="texture" && std::ranges::any_of(payload.sections,[&](const auto& part){
                    return (part.kind=="mip" || part.kind=="tail") && first==part.number;
                }),"Unavailable mip profile section: "+name);
            }
        }
    }
}
void add_mesh(SegmentWriter& writer,const std::string& key,Bytes bytes,std::uint64_t signature) {
    ContentEntry mesh;
    mesh.derived=signature;
    mesh.kind="mesh";
    writer.add(key,std::move(mesh),std::move(bytes));
}
void commit_snapshot(const fs::path& checkpoint,const AssetIndex& index) {
    const auto bytes=encode_index(index);
    if (!fs::exists(checkpoint) || index.generation%32==0) {
        save(checkpoint,bytes);
        return;
    }
    const auto base=bytes_of(checkpoint);
    constexpr std::size_t head=20,tail=4;
    if (base.size()<head+tail || get_word<std::uint64_t>(base,20)!=index.build) {
        save(checkpoint,bytes);
        return;
    }
    const auto bound=std::min(base.size(),bytes.size())-head-tail;
    std::size_t prefix=0,suffix=0;
    while (prefix<bound && base[head+prefix]==bytes[head+prefix]) ++prefix;
    while (suffix<bound-prefix && base[base.size()-tail-1-suffix]==bytes[bytes.size()-tail-1-suffix]) ++suffix;
    const auto length=bytes.size()-head-tail-prefix-suffix;
    if (length+44>=bytes.size()/2) {
        save(checkpoint,bytes);
        return;
    }
    Bytes transaction;
    auto word=[&](auto value) {
        const auto begin=transaction.size();
        transaction.resize(begin+sizeof value);
        std::memcpy(transaction.data()+begin,&value,sizeof value);
    };
    word(0x324c4157454e414eULL);
    word(asset_hash(base));
    word(index.generation);
    word(static_cast<std::uint32_t>(prefix));
    word(static_cast<std::uint32_t>(suffix));
    word(static_cast<std::uint32_t>(length));
    transaction.insert(transaction.end(),bytes.begin()+head+prefix,bytes.begin()+head+prefix+length);
    transaction.insert(transaction.end(),bytes.end()-4,bytes.end());
    word(asset_crc(transaction));
    save(checkpoint.parent_path()/"ddc_wal.log",transaction);
}
BuildSummary cook(const fs::path& root,const ProjectManifest& manifest,const Sources& inputs,bool strict,bool importing=false) {
    const auto file=index_path(root,true);
    auto rules=importing ? Json{{"version",1},{"chunks",Json::array()}} : plan_rules(root,manifest);
    auto extra=includes(root,rules,inputs);
    for (const auto& [name,input]:inputs) {
        if (!name.ends_with(".nanefont.json")) continue;
        for (const auto& image:input.refs)
            if (image.ends_with(".png") && distributable(image)) extra.insert(image);
    }
    std::shared_ptr<AssetVfs> previous;
    if (fs::exists(file)) {
        try {
            previous=AssetVfs::open(root,true);
            if (strict) previous->verify();
        } catch(const std::exception& ex) {
            std::cerr<<"Rebuilding damaged derived data: "<<ex.what()<<'\n';
            previous.reset();
        }
    }
    if (!previous && fs::exists(file.parent_path())) {
        // Quarantine abandoned generations inside this cache only. Existing
        // readers own delete-shared handles. Never overwrite orphan segments.
        auto dir=file.parent_path();
        check(!linked(dir),"Linked DDC directory");
        for (const auto& child:fs::directory_iterator(dir)) {
            const auto name=content_name(child.path().filename());
            check(!linked(child.path()) && child.is_regular_file() &&
               (name=="ddc_index.naneidx" || name=="ddc_wal.log" || name.ends_with(".tmp") ||
                (name.starts_with("ddc_") && name.ends_with(".naneddc"))),"Unexpected DDC contents");
        }
        if (!fs::is_empty(dir)) {
            const auto recovery=dir.parent_path()/("ddc-recovery-"+format_scene_uuid(generate_scene_uuid()));
            fs::rename(dir,recovery);
        }
    }
    BuildSummary summary;
    AssetIndex index;
    index.generation=previous ? previous->index().generation+1 : 1;
    index.build=previous ? previous->index().build : asset_key(format_scene_uuid(generate_scene_uuid()));
    index.volumes=previous ? previous->index().volumes : 0;
    Json old;
    if (previous) old=Json::from_msgpack(previous->index().rules);
    auto& outputs=rules["_outputs"]=Json::object();
    auto& cutoffs=rules["_cutoffs"]=Json::object();
    auto& render_bounds=rules["_render_bounds"]=Json::object();
    const auto plan=rules.value("profiles",Json::object()).value(index.profile,Json::object()).value("startup_trace",Json::object());
    const bool defer_models=plan.value("stream_geometry",false) && plan.value("defer_unseen",false);
    const auto record_bounds=[&](const std::string& name,std::span<const std::uint8_t> bytes) {
        if (bytes.size()<33 || std::memcmp(bytes.data(),"NANECOL1",8)!=0 || bytes[8]) return;
        std::array<float,6> box;
        std::memcpy(box.data(),bytes.data()+9,sizeof(box));
        render_bounds[name]=box;
    };
    // Sharing is legal only for identical storage, interpretation, mip chain and sampler.
    // Keep the interpretation in the Dev registry so an edit never opens unchanged metadata.
    auto& views=rules["_texture_views"]=Json::object();
    auto texture_view=[](Json doc) {
        doc.erase("source");
        doc.erase("name");
        return doc;
    };
    std::string error;
    if (local_path(root,".nane/cache/ddc/ddc_index.naneidx",true,error).empty()) throw std::runtime_error(error);
    const auto block_size=rules.value("block_kib",256U);
    check(block_size>=4 && block_size<=1024,"Invalid block_kib");
    const auto epoch=previous ? old.value("_segment_epoch",0ULL) : 0ULL;
    if (epoch) rules["_segment_epoch"]=epoch;
    SegmentWriter writer(file.parent_path(),index,true,block_size<<10,epoch);
    auto reuse=[&](const std::string& name,std::uint64_t key) {
        if (previous && previous->lookup(name) && previous->lookup(name)->derived==key) {
            const auto& assets=previous->index().assets;
            index.assets.emplace(name,assets.at(name));
            if (old.at("_outputs").contains(name)) {
                const auto target=old.at("_outputs").at(name).get<std::string>();
                index.assets.emplace(target,assets.at(target));
                outputs[name]=target;
            }
            if (old.at("_cutoffs").contains(name)) cutoffs[name]=old.at("_cutoffs").at(name);
            return true;
        }
        summary.changed.push_back(name);
        ++summary.converted;
        return false;
    };
    auto metadata=[&](const std::string& name,std::uint64_t key,const Bytes& data,Strings deps) {
        ContentEntry e;
        e.kind="meta"; e.derived=key; e.dependencies=std::move(deps);
        writer.add(name,std::move(e),Json::to_msgpack(Json::parse(data)));
    };
    // A policy change invalidates the model recipe even when its source
    // files are unchanged. Explicit tree packages can opt out of baking.
    const bool cook_clusters = manifest.cluster_lod && manifest.cluster_lod_auto_bake;
    const auto policy = manifest.cluster_build;
    const auto recipe = cook_clusters
        ? asset_key("topology/6+collision/1/" + std::to_string(policy.minimum_triangles) +
            (policy.include_masked ? "/all" : "/opaque"))
        : asset_key("topology/4+collision/1");
    for (const auto& [name,input]:inputs) {
        if (!name.ends_with(".naneasset.json")) continue;
        const auto skin=name+".bound.naneskin";
        const bool skinned=std::ranges::any_of(input.refs,[](const auto& dep){return dep.ends_with(".naneskin");});
        const auto key=derived(inputs,name)^(skinned ? asset_key("bound/1") : 0ULL)^recipe^(std::uint64_t(manifest.mesh_shaders)<<1)^std::uint64_t(cook_clusters);
        const auto sidecar=name+(cook_clusters?".nanecluster":".nanemeshlets");
        const auto collision=name+".nanecollision";
        const bool need_bounds=defer_models && !skinned && plan.contains("model_levels") &&
            plan.at("model_levels").contains(name) && plan.at("model_levels").at(name)==0;
        if (reuse(name,key)) {
            if (need_bounds) {
                if (old.contains("_render_bounds") && old.at("_render_bounds").contains(name))
                    render_bounds[name]=old.at("_render_bounds").at(name);
                else {
                    std::array<std::uint8_t,33> header;
                    previous->read_range(previous->index().assets.at(collision),0,header);
                    record_bounds(name,header);
                }
            }
            index.assets.emplace(collision,previous->index().assets.at(collision));
            if (previous->lookup(skin) && previous->lookup(skin)->kind=="skin")
                index.assets.emplace(skin,previous->index().assets.at(skin));
            if (previous->lookup(sidecar)) index.assets.emplace(sidecar,previous->index().assets.at(sidecar));
            continue;
        }
        auto baked=prepare_model(root/"assets",name,document(input.path),cook_clusters,manifest.mesh_shaders,policy);
        ContentEntry proxy;
        proxy.kind="collision";
        proxy.derived=key;
        if (need_bounds) record_bounds(name,baked.collision);
        writer.add(collision,std::move(proxy),std::move(baked.collision));
        if (!baked.topology.empty()) {
            ContentEntry topology;
            topology.kind=cook_clusters?"clusters":"meshlets";
            topology.derived=key;
            writer.add(sidecar,std::move(topology),std::move(baked.topology));
        }
        cutoffs[name]=baked.alpha_cutoffs;
        if (baked.has_cooked_mesh) {
            outputs[name]=baked.mesh_key;
            add_mesh(writer,baked.mesh_key,std::move(baked.mesh_bytes),key);
        }
        auto refs=input.refs;
        if (!baked.skin.empty()) {
            check(!inputs.contains(skin),"Generated skin name conflicts with a source: "+skin);
            ContentEntry binding;
            binding.kind="skin";
            binding.derived=key;
            writer.add(skin,std::move(binding),std::move(baked.skin));
            std::erase_if(refs,[](const auto& dep){return dep.ends_with(".naneskin");});
            refs.push_back(skin);
        }
        refs.push_back(collision);
        metadata(name,key,baked.json_bytes,refs);
    }
    std::map<std::string,float> alpha;
    for (const auto& list:cutoffs)
        for (const auto& pair:list) {
            const auto value=pair.at(1).get<float>();
            auto [i,inserted]=alpha.try_emplace(pair.at(0).get<std::string>(),value);
            if (!inserted) i->second=std::min(value,i->second);
        }
    for (const auto& [name,input]:inputs) {
        if (!name.ends_with(".nanetexture.json")) continue;
        const auto key=derived(inputs,name,alpha[name]);
        if (reuse(name,key)) {
            if (old.contains("_texture_views") && old["_texture_views"].contains(name))
                views[name]=old["_texture_views"].at(name);
            else
                views[name]=texture_view(Json::from_msgpack(previous->read_all(*previous->lookup(name),16ULL<<20)));
            continue;
        }
        auto baked=prepare_texture(root/"assets",name,document(input.path),alpha[name]);
        outputs[name]=baked.nanetex_key;
        ContentEntry payload;
        payload.kind="texture"; payload.derived=key;
        writer.add(baked.nanetex_key,std::move(payload),std::move(baked.nanetex_bytes));
        views[name]=texture_view(Json::parse(baked.json_bytes));
        metadata(name,key,baked.json_bytes,{baked.nanetex_key});
    }
    for (const auto& [name,input]:inputs) {
        if (index.assets.contains(name) || !distributable(name) || name.starts_with("shaders/stream_mips/")) continue;
        const auto format=importing && name.ends_with(".json") &&
            (name.starts_with("scenes/") || name.starts_with("prefabs/")) ? document(input.path).value("format","") : "";
        const bool scene=name.starts_with("scenes/") && name.ends_with(".json") && (!importing || format=="nane_scene");
        const bool prefab=name.ends_with(".naneprefab.json") || (name.starts_with("prefabs/") && name.ends_with(".json") &&
            (!importing || format=="nane_prefab"));
        const bool material=name.ends_with(".nanematerial.json");
        const bool structured=(importing && name.ends_with(".json")) || (!extra.contains(name) && (name.ends_with(".naneaudio.json") ||
            name.ends_with(".nanecue.json") || name.ends_with(".nanefont.json") ||
            name.ends_with(".naneseq.json") || name.ends_with(".nanebt.json") ||
            name.ends_with(".nanenav.json") || name.ends_with(".naneloc.json") ||
            name.ends_with(".nanedlg.json") || name=="config/bindings.json" ||
            (name.ends_with(".json") && (name.starts_with("dialogues/") || name.starts_with("localization/")))));
        const bool include_file=structured || extra.contains(name) || name.ends_with(".naneskin") || name.ends_with(".naneanim") ||
            name.ends_with(".nanemorph") || name.ends_with(".nanelod") || name.ends_with(".nanecluster") ||
            name.ends_with(".spv") || name.starts_with("config/") ||
            name.ends_with(".naneaudio.json") || name.ends_with(".nanecue.json") || name.ends_with(".nanefont.json") ||
            name.ends_with(".naneseq.json") || name.ends_with(".nanebt.json") || name.ends_with(".nanenav.json") ||
            name.ends_with(".naneloc.json") || name.ends_with(".nanedlg.json") || name.starts_with("localization/") ||
            name.starts_with("dialogues/") || name.starts_with("cutscenes/");
        if (!scene && !prefab && !material && !audio(name) && !include_file && !name.ends_with(".nanemesh")) continue;
        const auto key=derived(inputs,name) ^ (name.ends_with(".naneskin") ? asset_key("skin/1") : 0ULL) ^ ((scene || prefab) ? asset_key("document/2") : audio(name) ? asset_key(name.ends_with(".wav")?"pcm/1":"stream/2") : structured ? asset_key("structured/2") : 0ULL);
        if (reuse(name,key)) continue;
        ContentEntry e;
        e.derived=key; e.kind="file";
        Bytes data;
        if (scene || prefab) {
            e.kind=scene ? "scene":"prefab";
            if (scene) {
                SceneDocument parsed;
                if (!load_scene_file(input.path,parsed,error)) throw std::runtime_error(name+": "+error);
                for (const auto& level:parsed.sublevels)
                    check(inputs.contains(level.scene_path),"Missing sublevel: "+level.scene_path);
            }
            data=compile_document(document(input.path),e);
            e.dependencies=input.refs;
        } else if (material || structured) {
            auto doc=document(input.path);
            if (material) doc.erase("source");
            data=Json::to_msgpack(doc);
            e.kind="meta";
            e.dependencies=input.refs;
        } else {
            data=bytes_of(input.path);
            if (audio(name)) {
                AudioSourceFormatInfo info;
                const bool wav=name.ends_with(".wav");
                if (!(wav ? prepare_wav_clip(data,info,error) : inspect_audio_source_file(input.path,info,error)))
                    throw std::runtime_error(name+": "+error);
                e.kind="clip";
                e.resident=wav ? info.total_pcm_frames*info.channels*sizeof(float)
                               : static_cast<std::uint64_t>(info.duration_seconds*48000.0+1.0)*2*sizeof(float);
            } else if (name.ends_with(".nanemesh")) e.kind="mesh";
            else if (name.ends_with(".naneskin")) e.kind="skin";
            else if (name.ends_with(".nanelod")) e.kind="lod_indices";
            else if (name.ends_with(".nanecluster")) e.kind="clusters";
        }
        writer.add(name,std::move(e),std::move(data));
    }
    writer.finish();
    summary.written=writer.written;
    for (auto& [name,e]:index.assets) {
        std::erase_if(e.dependencies,[&](const auto& dep) {
            return !index.assets.contains(dep) || dep.starts_with("scenes/") || audio(dep);
        });
        summary.textures+=name.ends_with(".nanetexture.json");
    }
    std::map<std::tuple<std::uint32_t,std::uint64_t,std::string>,std::string> aliases;
    for (const auto& [name,view]:views.items()) {
        auto& deps=index.assets.at(name).dependencies;
        const auto& payload=index.assets.at(deps.at(0));
        deps.resize(1);
        if (payload.kind!="texture" || payload.blocks.empty()) continue;
        const auto& block=payload.blocks.front();
        const auto identity=std::tuple{block.volume,block.offset,view.dump()};
        auto [canonical,added]=aliases.try_emplace(identity,name);
        if (!added) deps.push_back(canonical->second);
    }
    validate_rules(index,rules);
    check(importing || index.assets.contains(manifest.startup_scene),"Missing startup scene");
    index.rules=Json::to_msgpack(rules);
    if (previous && !summary.converted && index.assets.size()==previous->index().assets.size() &&
        index.rules==previous->index().rules) {
        summary.generation=previous->index().generation;
        return summary;
    }
    // The watcher keeps a subscription live during the cook. Recheck inputs actually
    // opened by this conversion; other changes will be delivered with the next batch.
    std::set<std::string> consumed;
    for (const auto& name:summary.changed) {
        if (!inputs.contains(name)) continue;
        for (const auto& dependency:inputs.at(name).refs) {
            consumed.insert(dependency);
            if (dependency.ends_with(".naneasset.json"))
                consumed.insert(inputs.at(dependency).refs.begin(),inputs.at(dependency).refs.end());
        }
    }
    for (const auto& [name,input]:inputs)
        if (!input.from_notification_snapshot || consumed.contains(name))
            check(revision(input.path)==input.revision,"Input changed during cook: "+name);
    commit_snapshot(file,index);
    summary.generation=index.generation;
    return summary;
}
std::shared_ptr<AssetVfs> publish_documents(const fs::path& assets, std::span<DocumentEdit> edits,
                                             bool guarded, bool erase) {
    const auto root=assets.parent_path();
    check(assets.filename()=="assets" && binary_store(root) && !linked(assets) && !linked(assets/"store.nane"),
          "Expected a binary project asset");
    check(!edits.empty(),"Empty document transaction");
    WriterLock lock(root,".nane/work/ddc.lock");
    const auto view=AssetVfs::open(root,true);
    auto index=view->index();
    auto rules=Json::from_msgpack(index.rules);
    const auto checkpoint=index_path(root,true);
    struct Pending { std::string name; ContentEntry entry; Bytes data; };
    std::vector<Pending> pending;
    Strings removed;
    std::set<std::string> names;
    for (const auto& edit:edits) {
        const auto& name=edit.path;
        check(canonical_asset_name(name) && !slot(name) && distributable(name) &&
              (name.ends_with(".json") || name.ends_with(".nanecanvas")),"Invalid document name: "+name);
        check(names.insert(name).second,"Duplicate document in transaction: "+name);
        // Discover references to documents created in this same batch.
        index.assets.try_emplace(name);
    }
    for (auto& edit:edits) {
        const auto& name=edit.path;
        auto& doc=edit.value;
        const auto previous=view->lookup(name);
        if (guarded) {
            const auto current=previous ? std::optional{previous->hash} : std::nullopt;
            check(current==edit.expected,"VFS_CONFLICT: "+name+" changed. Read the current revision before retrying.");
        }
        const auto format=doc.is_object() && doc.contains("format") && doc.at("format").is_string()
            ? doc.at("format").get<std::string>() : std::string{};
        const bool scene=format=="nane_scene";
        const bool prefab=format=="nane_prefab" || name.ends_with(".naneprefab.json");
        const bool author_only=name.ends_with(".nanecanvas") || name.ends_with(".naneveg.json") ||
            name.ends_with(".studio.json") || rules.value("_author_only",Json::object()).contains(name);
        const std::string kind=scene?"scene":prefab?"prefab":"meta";
        check(!previous || previous->kind==kind,"Cannot replace another asset type: "+name);
        if (!erase && previous && name.ends_with(".nanecanvas"))
            check(Json::from_msgpack(view->read_all(*previous,1ULL<<20)).at("id")==doc.at("id"),
                  "A different Canvas already uses this name");
        check(!name.ends_with(".nanetexture.json") && !name.ends_with(".naneasset.json"),
              "Changing a model or texture requires importing the associated payload");
        check(index.generation<UINT64_MAX,"Out of catalog generations");
        if (erase) {
            check(previous && author_only,"Cannot erase a runtime document");
            removed.push_back(name);
            rules["_author_only"].erase(name);
        } else {
            std::set<std::string> deps;
            auto dir=path_of(name).parent_path();
            if (dir.filename()=="materials") dir=dir.parent_path();
            refs(doc,index.assets,dir,deps);
            ContentEntry entry;
            entry.kind=kind;
            for (const auto& dep:deps)
                if (dep!=name && !dep.starts_with("scenes/") && !audio(dep) &&
                    !(rules.contains("_author_only") && rules.at("_author_only").contains(dep)))
                    entry.dependencies.push_back(dep);
            auto data=scene || prefab ? compile_document(std::move(doc),entry) : Json::to_msgpack(doc);
            entry.derived=asset_hash(data);
            if (previous && previous->hash==entry.derived && previous->dependencies==entry.dependencies &&
                view->read_all(*previous,1ULL<<31)==data) continue;
            pending.push_back({name,std::move(entry),std::move(data)});
            if (author_only) rules["_author_only"][name]=true;
        }
    }
    if (pending.empty() && removed.empty()) return view;
    for (const auto& name:removed) index.assets.erase(name);
    SegmentWriter writer(checkpoint.parent_path(),index,true,256U<<10,rules.at("_segment_epoch").get<std::uint64_t>());
    for (auto& item:pending) {
        index.assets.erase(item.name);
        writer.add(item.name,std::move(item.entry),std::move(item.data));
    }
    writer.finish();
    ++index.generation;
    index.rules=Json::to_msgpack(rules);
    validate_rules(index,rules);
    auto bytes=encode_index(index);
    auto published=AssetVfs::preview_dev(root,bytes);
    for (const auto& item:pending) {
        const auto& saved=published->index().assets.at(item.name);
        check(asset_hash(published->read_all(saved,1ULL<<31))==saved.hash,"Edited payload did not verify");
    }
    save(checkpoint,bytes);
    if (auto mount=mounted_assets(assets); mount && mount->index().binary)
        mount->pending_edit.store(published);
    return published;
}

bool edit_document(const fs::path& path,Json doc,bool erase,std::string& error) {
    try {
        const auto file=fs::absolute(path).lexically_normal();
        auto assets=file.parent_path();
        while (!assets.empty() && assets!=assets.root_path() && assets.filename()!="assets")
            assets=assets.parent_path();
        const auto root=assets.parent_path();
        check(assets.filename()=="assets" && binary_store(root) && !linked(assets) && !linked(assets/"store.nane"),
              "Expected a binary project asset");
        DocumentEdit edit{content_name(file.lexically_relative(assets)),std::move(doc),{}};
        // A mounted writer must not silently overwrite another process' newer version.
        const auto mount=mounted_assets(assets);
        if (mount) {
            const auto pending=mount->pending_edit.load();
            if (const auto* entry=(pending ? pending : mount)->lookup(edit.path)) edit.expected=entry->hash;
        }
        publish_documents(assets,std::span(&edit,1),bool(mount),erase);
        return true;
    } catch (const std::exception& ex) { error=ex.what(); return false; }
}
} // namespace

std::shared_ptr<AssetVfs> commit_documents(const fs::path& assets, std::span<DocumentEdit> edits,
                                           std::string& error) {
    error.clear();
    try {
        return publish_documents(fs::absolute(assets).lexically_normal(),edits,true,false);
    } catch (const std::exception& ex) {error=ex.what();return {};}
}

bool store_document(const fs::path& file,Json doc,std::string& error) {
    return edit_document(file,std::move(doc),false,error);
}
bool erase_document(const fs::path& file,std::string& error) {
    return edit_document(file,{},true,error);
}

std::uint64_t add_cluster_supplements(const fs::path& project, std::uint64_t generation,
        ClusterLodBuild policy, std::span<const ClusterSupplement> additions) {
    const auto root=fs::absolute(project).lexically_normal();
    check(binary_store(root) && !linked(root/"assets/store.nane"),"Expected a binary Dev store");
    WriterLock lock(root,".nane/work/ddc.lock");
    const auto inspect=inspect_project_directory(root);
    check(inspect.state==ProjectDiskState::ready && inspect.manifest.storage==StorageMode::dev &&
          inspect.manifest.cluster_lod && inspect.manifest.cluster_lod_auto_bake &&
          inspect.manifest.cluster_build==policy,"Project cluster policy changed. Recheck the catalog.");
    const auto view=AssetVfs::open(root,true);
    auto index=view->index();
    check(index.generation==generation,"Catalog changed. Recheck cluster data.");
    if (additions.empty()) return generation;
    check(generation<UINT64_MAX,"Out of catalog generations");
    auto rules=Json::from_msgpack(index.rules);
    const auto checkpoint=index_path(root,true);
    // Verify the whole plan before adding any blocks. A derived supplemental
    // tree follows its source package through future replacement or removal.
    std::map<std::string,std::string> owners;
    if (rules.contains("_packages")) {
        for (const auto& [key,pkg] : rules.at("_packages").items())
            for (const auto& [name,hash] : pkg.at("members").items()) {
                if (!name.ends_with(".naneasset.json")) continue;
                check(owners.emplace(name,key).second, "Multiple model owners: "+name);
            }
    }
    const auto mounted=mounted_assets(root/"assets");
    check(mounted && mounted->index().generation==generation,"Model catalog is not mounted");
    std::set<std::string> names;
    for (const auto& item : additions) {
        const auto name=item.model+std::string(cluster_lod_suffix);
        check(item.model.ends_with(".naneasset.json") && index.assets.contains(item.model) &&
              index.assets.at(item.model).kind=="meta" && !index.assets.contains(name) &&
              index.assets.at(item.model).hash==item.model_hash &&
              mounted->lookup(item.model) && mounted->lookup(item.model)->hash==item.model_hash &&
              names.insert(name).second,"Invalid new cluster tree: "+name);
    }
    SegmentWriter writer(checkpoint.parent_path(),index,true,256U<<10,rules.at("_segment_epoch").get<std::uint64_t>());
    // Reproduce one tree at a time under the writer lock. Retaining all
    // payloads from the planning pass would scale with the entire library.
    for (const auto& item : additions) {
        const auto name=item.model+std::string(cluster_lod_suffix);
        auto model=load_cooked_model_asset(root/"assets",item.model);
        check(bool(model),"Model unavailable: "+item.model);
        auto payload=bake_cluster_lods(*model,root/"assets",policy);
        ClusterLodForest tree;
        check(!payload.empty() && asset_hash(payload)==item.tree_hash &&
              apply_cluster_lods(*model,tree,payload),"Unbound cluster tree: "+name);
        ContentEntry entry;
        entry.kind="clusters";
        entry.derived=index.assets.at(item.model).derived;
        writer.add(name,std::move(entry),std::move(payload));
        if (const auto owner=owners.find(item.model); owner!=owners.end())
            rules.at("_packages").at(owner->second).at("members")[name]=index.assets.at(name).hash;
    }
    writer.finish();
    ++index.generation;
    index.rules=Json::to_msgpack(rules);
    validate_rules(index,rules);
    auto bytes=encode_index(index);
    auto next=AssetVfs::preview_dev(root,bytes);
    check(next->index().assets.size()==view->index().assets.size()+names.size(),
          "Unexpected change to asset inventory");
    for (const auto& [name,original] : view->index().assets) {
        const auto* current=next->lookup(name);
        check(current && current->hash==original.hash && current->kind==original.kind &&
              current->dependencies==original.dependencies && current->size==original.size,
              "Changed source during cluster preparation: "+name);
    }
    for (const auto& name : names) {
        const auto& entry=next->index().assets.at(name);
        check(entry.kind=="clusters" && asset_hash(next->read_all(entry,maximum_prepared_asset_bytes))==entry.hash,
              "Cluster data failed readback: "+name);
    }
    save(checkpoint,bytes);
    mounted->pending_edit.store(std::move(next));
    return index.generation;
}

std::string binary_package_revision(const AssetVfs& view,std::string_view entry) {
    const auto rules=Json::from_msgpack(view.index().rules);
    if (!rules.contains("_packages") || !rules.at("_packages").contains(entry)) return {};
    return rules.at("_packages").at(entry).at("revision").get<std::string>();
}

namespace {
void erase_package_member(AssetIndex& index,Json& rules,const std::string& name) {
    index.assets.erase(name);
    for (const auto* key:{"_outputs","_cutoffs","_texture_views","_render_bounds","_author_only"})
        if (rules.contains(key)) rules.at(key).erase(name);
}
void replace_package(AssetIndex& index,Json& rules,const AssetIndex& incoming,const BinaryPackageUpdate& update) {
    check(incoming.assets.contains(update.entry) && parse_scene_uuid(update.revision) &&
          update.revision!=update.previous,"Invalid package entry or revision: "+update.entry);
    auto& packages=rules["_packages"];
    if (packages.contains(update.entry)) {
        const auto& prior=packages.at(update.entry);
        check(prior.at("revision")==update.previous,"Package changed. Reopen "+update.entry);
        const auto& members=prior.at("members");
        check(members.is_object() && members.contains(update.entry),"Missing package inventory");
        for (const auto& [name,hash]:members.items()) {
            auto old=index.assets.find(name);
            check(old!=index.assets.end() && hash==old->second.hash,"Package asset changed: "+name);
            if (auto next=incoming.assets.find(name); next!=incoming.assets.end())
                check(next->second.kind==old->second.kind,"Cannot change asset type: "+name);
            erase_package_member(index,rules,name);
        }
        for (const auto& [name,e]:index.assets)
            for (const auto& dep:e.dependencies)
                if (members.contains(dep) && !incoming.assets.contains(dep))
                    throw std::runtime_error("Package asset is still referenced: "+name+" -> "+dep);
    } else check(update.previous.empty(),"Missing previous package: "+update.entry);
    Json members=Json::object();
    for (const auto& [name,e]:incoming.assets) members[name]=e.hash;
    packages[update.entry]={{"revision",update.revision},{"members",std::move(members)}};
}

bool import_assets(const fs::path& project,const fs::path& staging_assets,
                   const BinaryPackageUpdate* update,std::string& error) {
    try {
        const auto root=fs::absolute(project).lexically_normal();
        const auto staging=fs::absolute(staging_assets).lexically_normal();
        const auto work=staging.parent_path();
        check(binary_store(root) && staging.filename()=="assets" && work.parent_path()==root/".nane/work" &&
              content_name(work.filename()).starts_with("import-") && !linked(work) && !linked(staging) &&
              !linked(root/"assets/store.nane"),"Invalid binary import workspace: "+content_name(staging)+
              ". Use a private .nane/work/import-<id>/assets directory for typed Dev V2 publication.");
        const auto inspection=inspect_project_directory(root);
        check(inspection.state==ProjectDiskState::ready && inspection.manifest.storage==StorageMode::dev,
              "Import requires a writable binary project");
        Strings index_levels, cluster_trees;
        {
            AuthoringReads read_staged;
            const auto inputs=inventory(work);
            for (const auto& item : inputs) {
                if (item.first.ends_with(".nanelod")) index_levels.push_back(item.first);
                if (item.first.ends_with(".nanecluster")) cluster_trees.push_back(item.first);
            }
            cook(work,inspection.manifest,inputs,true,true);
        }
        const auto incoming=AssetVfs::open(work,true);
        incoming->verify();
        for (const auto& key : index_levels) {
            const auto* level = incoming->lookup(key);
            check(level && level->kind == "lod_indices" && level->size, "Missing prepared index levels: " + key);
        }
        for (const auto& key : cluster_trees) {
            const auto* tree = incoming->lookup(key);
            check(tree && tree->kind == "clusters" && tree->size, "Missing prepared cluster tree: " + key);
        }
        check(!incoming->index().assets.empty(),"No supported assets in import");
        WriterLock lock(root,".nane/work/ddc.lock");
        const auto view=AssetVfs::open(root,true);
        auto index=view->index();
        auto rules=Json::from_msgpack(index.rules);
        if (update) replace_package(index,rules,incoming->index(),*update);
        for (const auto& [name,e]:incoming->index().assets) {
            check(!index.assets.contains(name),"Asset already exists: "+name);
            check(e.kind!="file" || (!name.ends_with(".json") && !name.ends_with(".png")),
                  "Unsupported raw import: "+name);
        }
        const auto metadata=Json::from_msgpack(incoming->index().rules);
        for (const auto* key:{"_outputs","_cutoffs","_texture_views","_render_bounds"})
            if (metadata.contains(key)) rules[key].update(metadata.at(key));
        const auto checkpoint=index_path(root,true);
        SegmentWriter writer(checkpoint.parent_path(),index,true,256U<<10,rules.at("_segment_epoch").get<std::uint64_t>());
        for (const auto& [name,e]:incoming->index().assets) {
            if (name.ends_with(".studio.json") || name.ends_with(".naneveg.json")) rules["_author_only"][name]=true;
            writer.copy(name,*incoming);
        }
        writer.finish();
        check(index.generation<UINT64_MAX,"Out of catalog generations");
        ++index.generation;
        index.rules=Json::to_msgpack(rules);
        validate_rules(index,rules);
        auto bytes=encode_index(index);
        auto published=AssetVfs::preview_dev(root,bytes);
        for (const auto& [name,entry]:incoming->index().assets)
            check(asset_hash(published->read_all(published->index().assets.at(name),1ULL<<31))==entry.hash,
                  "Imported asset did not verify: "+name);
        save(checkpoint,bytes);
        if (auto mount=mounted_assets(root/"assets");mount && mount->index().binary)
            mount->pending_edit.store(std::move(published));
        return true;
    } catch (const std::exception& ex) {error=ex.what();return false;}
}

} // namespace

bool import_binary_assets(const fs::path& project,const fs::path& staging_assets,std::string& error) {
    return import_assets(project,staging_assets,nullptr,error);
}

bool publish_binary_package(const fs::path& project,const fs::path& staging_assets,
                            const BinaryPackageUpdate& update,std::string& error) {
    return import_assets(project,staging_assets,&update,error);
}

namespace {
BuildSummary refresh_catalog(const fs::path& root,std::span<const std::string> changes,bool strict,
                             std::string* watch_warning) {
    AuthoringReads source_scope;
    WriterLock lock(root,".nane/work/ddc.lock");
    const auto project=inspect_project_directory(root);
    check(project.state==ProjectDiskState::ready && project.manifest.storage!=StorageMode::ship,
        "Invalid authoring project: "+project.diagnostic);
    BuildSummary stats;
    if (binary_store(root)) {
        // Keep observing valid catalog edits while the user repairs the tree.
        auto tree=inspect_dev_asset_tree(project);
        if (watch_warning) *watch_warning=std::move(tree.diagnostic);
        else check(tree.diagnostic.empty(),tree.diagnostic);
        auto view=AssetVfs::open(root,true);
        if (strict) view->verify();
        auto index=view->index();
        auto rules=plan_rules(root,project.manifest);
        const auto saved=Json::from_msgpack(index.rules);
        for (auto& [key,value]:saved.items()) if (key.starts_with("_")) rules[key]=value;
        validate_rules(index,rules);
        if (rules!=saved) {
            check(index.generation<UINT64_MAX,"Out of catalog generations");
            ++index.generation;
            index.rules=Json::to_msgpack(rules);
            const auto bytes=encode_index(index);
            AssetVfs::preview_dev(root,bytes);
            save(index_path(root,true),bytes);
        }
        stats.generation=index.generation;
        for (const auto& [name,entry]:index.assets) stats.textures+=name.ends_with(".nanetexture.json");
        return stats;
    }
    const auto registry=strict ? Json{} : load_registry(root,stats);
    auto inputs=inventory(root,registry,&stats,changes);
    auto result=cook(root,project.manifest,inputs,strict);
    if (registry.empty() || registry.at("generation")!=result.generation ||
        stats.reused_inputs!=inputs.size() || registry.at("files").size()!=inputs.size())
        save_registry(root,inputs,result.generation);
    result.hashed_bytes=stats.hashed_bytes;
    result.reused_inputs=stats.reused_inputs;
    result.directory_opens=stats.directory_opens;
    result.individual_probes=stats.individual_probes;
    result.registry_bytes=stats.registry_bytes;
    return result;
}
} // namespace
BuildSummary refresh_dev_catalog(const fs::path& root,std::span<const std::string> changes,bool strict) {
    return refresh_catalog(root,changes,strict,nullptr);
}
BuildSummary refresh_watched_catalog(const fs::path& root,std::span<const std::string> changes,std::string& warning) {
    warning.clear();
    return refresh_catalog(root,changes,false,&warning);
}
BuildSummary build_dev_catalog(const fs::path& root) {
    return refresh_dev_catalog(root,{},false);
}
#ifdef _WIN32
void verify_isolated_ship(const fs::path& bin,const fs::path& folder) {
    // The headless host is launched in a fresh process with the isolated Ship root.
    // It cannot inherit this thread's authoring adapter or a previous mount.
    const auto app=bin/"nane_headless.exe";
    std::wstring command=L"nane_headless.exe --project . --ticks 2";
    STARTUPINFOW startup{};
    startup.cb=sizeof(startup);
    PROCESS_INFORMATION child{};
    check(CreateProcessW(app.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,
          folder.c_str(),&startup,&child)!=0,"Cannot launch isolated headless verification");
    std::unique_ptr<void,WriterLock::Close> process(child.hProcess),thread(child.hThread);
    if (WaitForSingleObject(process.get(),120000)!=WAIT_OBJECT_0) {
        if (TerminateProcess(process.get(),1)) WaitForSingleObject(process.get(),5000);
        throw std::runtime_error("Timed out verifying isolated headless snapshot");
    }
    DWORD exit{};
    check(GetExitCodeProcess(process.get(),&exit)!=0 && !exit,"Isolated headless Ship trial failed");
}
#endif
Json compact_dev_catalog(const fs::path& root) {
    const auto inspection=inspect_project_directory(root);
    check(inspection.state==ProjectDiskState::ready && inspection.manifest.storage==StorageMode::dev,
          "Compaction requires a Dev V2 project");
    WriterLock lock(root,".nane/work/ddc.lock");
    const auto old=AssetVfs::open(root,true);
    const auto& base=old->index();
    const auto checkpoint=index_path(root,true);
    const auto dir=checkpoint.parent_path();
    check(base.generation<UINT64_MAX,"DDC generation limit");
    auto rules=Json::from_msgpack(base.rules);
    const auto previous=rules.value("_segment_epoch",0ULL);
    const auto epoch=asset_key(format_scene_uuid(generate_scene_uuid()));
    check(epoch && epoch!=previous,"Invalid DDC segment epoch");
    AssetIndex next;
    next.build=base.build;
    next.generation=base.generation+1;
    next.profile=base.profile;
    rules["_segment_epoch"]=epoch;
    next.rules=Json::to_msgpack(rules);
    std::uint64_t old_bytes=0;
    for (unsigned i=0;i<base.volumes;++i) {
        const auto path=dir/dev_volume_name(dir,previous,i);
        check(!linked(path) && fs::is_regular_file(path),"Invalid DDC segment");
        old_bytes+=fs::file_size(path);
    }
    const auto available=fs::space(dir).available;
    const auto metadata=encode_index(base).size();
    std::set<std::pair<std::uint32_t,std::uint64_t>> extents;
    std::uint64_t live=metadata+64ULL*24;
    for (const auto& [name,entry]:base.assets)
        for (const auto& block:entry.blocks)
            if (extents.emplace(block.volume,block.offset).second) live+=block.size;
    check(available>=live && available-live>=metadata,"Insufficient free space for a verified DDC copy");
    // Only the names from the two validated snapshots belong to this operation.
    // Open readers own FILE_SHARE_DELETE handles, never paths into a recycled slot.
    auto discard=[&](std::uint64_t key,unsigned volumes) {
        unsigned remaining=0;
        for (unsigned i=0;i<volumes;++i) {
            const auto path=dir/dev_volume_name(dir,key,i);
            std::error_code ec;
            if (linked(path) || !fs::is_regular_file(path,ec) || !fs::remove(path,ec)) {
                std::cerr<<"Retained DDC segment "<<path<<": "<<ec.message()<<'\n';
                ++remaining;
            }
        }
        return remaining;
    };
    std::uint64_t written{};
    try {
        SegmentWriter writer(dir,next,true,256U<<10,epoch);
        copy_startup(writer,*old,startup_layout(root,false));
        copy_startup(writer,*old,startup_layout(root,true));
        for (const auto& [name,asset]:base.assets) writer.copy(name,*old);
        writer.finish();
        written=writer.written+24ULL*next.volumes;
        auto data=encode_index(next);
        AssetVfs::preview_dev(root,data)->verify();
        save(checkpoint,data);
    } catch (...) {
        discard(epoch,next.volumes);
        throw;
    }
    const auto retained=discard(previous,base.volumes);
    return {{"generation",next.generation},{"previous_bytes",old_bytes},{"new_bytes",written},
            {"retained_segments",retained},{"converted",0}};
}
std::size_t ship_catalog(const fs::path& root,const fs::path& target) {
    const auto summary=refresh_dev_catalog(root,{},true);
    const auto source=AssetVfs::open(root,true);
    AssetIndex index;
    auto rules=Json::from_msgpack(source->index().rules);
    rules.erase("_segment_epoch");
    rules.erase("_packages");
    rules.erase("_texture_views");
    rules.erase("_cutoffs");
    rules.erase("_outputs");
    const auto author_only=rules.value("_author_only",Json::object());
    rules.erase("_author_only");
    rules.erase("_startup_editor");
    auto layout=startup_layout(root,false);
    if (layout.empty() && rules.contains("_startup_io")) layout=rules.at("_startup_io").get<std::vector<std::uint64_t>>();
    if (!layout.empty()) rules["_startup_io"]=layout;
    const auto manifest=document(root/project_manifest_filename);
    if (manifest.contains("game_module") && !manifest.at("game_module").empty() &&
        rules.value("native_access","")!="vfs") {
        rules["native_access"]="legacy_files";
        std::cerr<<"Ship V2 compatibility mode: native module with direct project file access. "
                     "Opaque ship_files and configuration files will also be supplied loose.\n";
    }
    index.rules=Json::to_msgpack(rules);
    index.generation=1;
    auto identity=asset_hash(index.rules);
    for(const auto& [name,e]:source->index().assets)
        if (!author_only.contains(name)) identity=std::rotl(identity,7)^asset_key(name)^e.hash;
    index.build=identity;
    SegmentWriter writer(target/"assets",index,false);
    if (rules.contains("profiles")) {
        const auto& p=rules.at("profiles").at(index.profile);
        if (p.contains("geometry_page_kib") || (p.contains("startup_trace") && p.at("startup_trace").value("stream_geometry",false)))
            writer.geometry_pages(p.value("geometry_page_kib",32ULL)<<10);
    }
    auto chunks=rules.at("chunks").get<std::vector<Json>>();
    std::stable_sort(chunks.begin(),chunks.end(),[](const auto& a,const auto& b){
        auto rank=[](const auto& chunk) {
            const auto p=chunk.value("priority","required");
            return std::tuple{chunk.value("when","")!="before_play",
                p=="required"?0:p=="visible"?1:p=="prefetch"?2:3,chunk.value("order",0ULL)};
        };
        return rank(a)<rank(b);
    });
    for (const auto& chunk:chunks)
        for (const auto& item:chunk.at("items")) {
            auto name=item.at("path").get<std::string>();
            check(!author_only.contains(name),"Cannot ship an author-only document: "+name);
            writer.copy(name,*source,item.value("section","all"),item.value("index",0U));
        }
    copy_startup(writer,*source,layout);
    for(const auto& [name,e]:source->index().assets)
        if (!author_only.contains(name)) writer.copy(name,*source);
    for (const auto& [name,item]:author_only.items()) index.assets.erase(name);
    writer.finish_layout();
    // Unconverted native modules use explicit compatibility files until
    // migrated to nane.vfs. Never expose the authoring tree as a fallback.
    if (rules.value("native_access","")=="legacy_files") {
        std::set<std::string> compatibility;
        if (fs::exists(root/"ship_files.json")) {
            const auto files=document(root/"ship_files.json").at("files").get<Strings>();
            compatibility.insert(files.begin(),files.end());
        }
        for (const auto& [name,e]:index.assets) {
            if (name.starts_with("config/") && name.ends_with(".json") && e.kind=="file" &&
                name!="config/bindings.json" && name!="config/input_bindings.json")
                compatibility.insert(name);
        }
        for (const auto& name:compatibility) {
            const auto& e=source->index().assets.at(name);
            check(e.kind=="file","Compatibility file must be an opaque file: "+name);
            save(target/"assets"/path_of(name),source->read_all(e,1ULL<<31));
        }
    }
    save(index_path(target,false),encode_index(index));
    return summary.textures;
}

namespace {
void switch_index(const fs::path& root,const Bytes& old_bytes,const Bytes& candidate) {
    // Open with the same parser and volume identity checks as a normal game, before publication.
    AssetVfs::preview(root,candidate)->verify();
    const auto file=index_path(root,false);
    SlotRevision current(file,old_bytes);
    std::string error;
    if (!atomic_local_write(file,std::as_bytes(std::span(candidate)),false,error,&current))
        throw std::runtime_error(error);
}
fs::path parent_snapshot(const fs::path& root,std::uint64_t layer,bool create) {
    std::string error;
    auto file=local_path(root,"assets/layers/"+std::to_string(layer)+"/parent.naneidx",create,error);
    if (file.empty()) throw std::runtime_error(error);
    return file;
}
}
Json apply_storage_patch(const fs::path& game,const fs::path& update,std::uint64_t expected) {
    WriterLock writer_lock(game,".nane/work/patch.lock");
    const auto current=bytes_of(index_path(game,false));
    const auto old=AssetVfs::preview(game,current);
    const auto target=AssetVfs::open(update,false);
    const auto& base=old->index();
    const auto& replacement=target->index();
    check(base.build==expected && base.build!=replacement.build && base.generation!=UINT64_MAX,
          "Incompatible patch base or identical build");
    auto previous=Json::from_msgpack(base.rules),rules=Json::from_msgpack(replacement.rules);
    check(!rules.contains("_volumes") && previous.value("native_access","")!="legacy_files" &&
          rules.value("native_access","")==previous.value("native_access","") &&
          replacement.profile==base.profile,"Patch requires a complete, compatible VFS-only Ship snapshot");
    if (fs::exists(game/project_manifest_filename)) {
        auto manifest=document(game/project_manifest_filename);
        auto incoming=document(update/project_manifest_filename);
        // Ship stamps otherwise identical manifests at export time.
        manifest.erase("created_utc");
        incoming.erase("created_utc");
        check(manifest==incoming && replacement.assets.contains(manifest.at("startup_scene").get<std::string>()),
            "Manifest change requires a full update");
    }
    old->verify();
    target->verify();
    const auto layer=generate_scene_uuid().low;
    check(layer && !fs::exists(game/"assets"/"layers"/std::to_string(layer)),"Layer identity collision");
    const auto backup=parent_snapshot(game,layer,true);
    save(backup,current);
    Json volumes=Json::array(),deleted=Json::array();
    for (const auto& [name,e]:base.assets)
        if (!replacement.assets.contains(name)) deleted.push_back(name);
    const auto ancestor=[&](unsigned i) -> Json {
        if (previous.contains("_volumes")) return previous.at("_volumes").at(i);
        return Json{{"build",base.build},{"id",i},{"layer",0}};
    };
    AssetIndex next;
    next.generation=base.generation+1;
    next.build=replacement.build;
    next.profile=base.profile;
    AssetIndex payload;
    payload.build=next.build;
    SegmentWriter writer(backup.parent_path(),payload,false);
    using Address=std::pair<unsigned,std::uint64_t>;
    std::map<Address,AssetBlock> physical;
    std::map<unsigned,unsigned> ancestors;
    std::uint64_t reused=0;
    Bytes block,check_bytes;
    for (const auto& [name,input]:replacement.assets) {
        auto& output=next.assets.emplace(name,input).first->second;
        const auto* prior=old->lookup(name);
        for (auto& b:output.blocks) {
            const auto key=Address{b.volume,b.offset};
            if (const auto alias=physical.find(key);alias!=physical.end()) {
                const auto logical=b.logical;
                b=alias->second;
                b.logical=logical;
                continue;
            }
            block.resize(b.size);
            target->read_range(input,b.logical,block);
            bool matched=false;
            if (prior) {
                const auto p=std::ranges::lower_bound(prior->blocks,b.logical,{},&AssetBlock::logical);
                if (p!=prior->blocks.end() && p->logical==b.logical && p->size==b.size && p->crc==b.crc) {
                    check_bytes.resize(b.size);
                    old->read_range(*prior,b.logical,check_bytes);
                    if (block==check_bytes) {
                        auto [slot,added]=ancestors.emplace(p->volume,static_cast<unsigned>(volumes.size()));
                        if (added) volumes.push_back(ancestor(p->volume));
                        b=*p;
                        b.volume=slot->second;
                        reused+=b.size;
                        matched=true;
                    }
                }
            }
            if (!matched) {
                ContentEntry stored;
                writer.write(stored,b.logical,block);
                b=stored.blocks.front();
                b.volume+=64; // local marker until the final layer table is assembled
            }
            physical.emplace(key,b);
        }
    }
    writer.finish();
    check(volumes.size()+payload.volumes<=64,"Patch would exceed 64 active volumes");
    for (auto& [name,e]:next.assets) for (auto& b:e.blocks)
        if (b.volume>=64) b.volume=b.volume-64+static_cast<unsigned>(volumes.size());
    for (unsigned id=0;id<payload.volumes;++id)
        volumes.push_back({{"build",next.build},{"id",id},{"layer",layer}});
    next.volumes=static_cast<std::uint32_t>(volumes.size());
    rules["_volumes"]=volumes;
    rules["_parent"]={{"build",base.build},{"hash",asset_hash(current)},{"layer",layer},{"removed",deleted}};
    next.rules=Json::to_msgpack(rules);
    validate_rules(next,rules);
    Json report={{"base",base.build},{"build",next.build},{"removed",deleted},{"reused",reused},
                 {"payload_written",writer.written},{"generation",next.generation}};
    switch_index(game,current,encode_index(next));
    return report;
}

Json rollback_storage_patch(const fs::path& game,std::uint64_t expected) {
    WriterLock writer_lock(game,".nane/work/patch.lock");
    const auto current=bytes_of(index_path(game,false));
    const auto view=AssetVfs::preview(game,current);
    check(view->index().build==expected,"Patch rollback conflicts with active build");
    const auto parent=Json::from_msgpack(view->index().rules).at("_parent");
    const auto backup=bytes_of(parent_snapshot(game,parent.at("layer").get<std::uint64_t>(),false));
    check(asset_hash(backup)==parent.at("hash") && AssetVfs::preview(game,backup)->index().build==parent.at("build"),
          "Mismatched rollback catalog");
    Json report={{"from",expected},{"restored",parent.at("build")}};
    switch_index(game,current,backup);
    return report;
}

void validate_pack_rules(const fs::path& root,const AssetIndex& index,const Json& proposed) {
    ProjectManifest manifest;
    std::string error;
    if (!load_project_manifest(root/project_manifest_filename,manifest,error)) throw std::runtime_error(error);
    check(manifest.storage==StorageMode::dev,"Storage rule editing requires a Dev project");
    const auto rules=plan_rules(root,manifest,&proposed);
    validate_rules(index,rules);
}
Json storage_report(const AssetIndex& index) {
    const auto rules=Json::from_msgpack(index.rules);
    validate_rules(index,rules);
    Json chunks=Json::array();
    using Address=std::pair<unsigned,std::uint64_t>;
    std::set<Address> all;
    std::uint64_t total=0,shared=0;
    for (const auto& chunk:rules.at("chunks")) {
        auto summary=chunk;
        std::set<Address> unique;
        std::set<std::string> clips;
        std::uint64_t read=0,logical=0,pcm=0,gpu=0,duplicate=0,common=0;
        for (auto& item:summary.at("items")) {
            const auto path=item.at("path").get<std::string>();
            const auto& entry=index.assets.at(path);
            const auto kind=item.value("section","all");
            auto begin=std::uint64_t{0},end=entry.size;
            if (kind!="all" && !(kind=="entry" && entry.kind=="scene")) {
                const auto& part=*std::ranges::find_if(entry.sections,[&](const auto& s) {
                    return s.kind==kind && s.number==item.value("index",0U);
                });
                begin=part.offset;
                end=part.offset+part.size;
            }
            item["reason"]=item.contains("binding") ? "binding" : "path";
            item["dependencies"]=entry.dependencies;
            item["logical_bytes"]=end-begin;
            item["kind"]=entry.kind;
            if (entry.kind=="clip" && clips.insert(path).second) pcm+=entry.resident;
            for (const auto& b:entry.blocks) {
                if (b.logical+b.size<=begin || b.logical>=end) continue;
                if (!unique.emplace(b.volume,b.offset).second) { duplicate+=b.size;continue; }
                read+=b.size;
                logical+=std::min(end,b.logical+b.size)-std::max(begin,b.logical);
                if (entry.kind=="mesh" || entry.kind=="texture") gpu+=b.size;
                if (!all.emplace(b.volume,b.offset).second) common+=b.size;
            }
        }
        summary["estimate"]={{"read",read},{"logical",logical},{"pcm",pcm},{"staging_and_pcm",logical+pcm},
            {"gpu_payload",gpu},{"shared_with_prior",common},{"duplicate_references",duplicate}};
        total+=read-common;
        shared+=common;
        chunks.push_back(std::move(summary));
    }
    return Json{{"build",index.build},{"generation",index.generation},{"profile",index.profile},
        {"native_access",rules.value("native_access","none")},{"unique_chunk_bytes",total},{"shared_chunk_bytes",shared},{"chunks",chunks}};
}
namespace {
std::uint64_t fingerprint(const fs::path& root,const Sources& inputs) {
    Json hashes=Json::array();
    for (const auto& [name,file]:inputs) hashes.push_back(Json::array({name,file.hash}));
    for (const auto* name:{"pack_rules.json","ship_files.json","nane.plugins.json"})
        if (fs::exists(root/name)) hashes.push_back(Json::array({name,asset_hash(bytes_of(root/name))}));
    return asset_hash(Json::to_msgpack(hashes));
}
void verify_snapshot(const fs::path& root,const AssetVfs& view) {
    view.verify();
    for (const auto& [name,entry]:view.index().assets) {
        const auto file=root/"assets"/path_of(name);
        if (entry.kind=="scene" || entry.kind=="prefab") {
            check(restore_document(view,entry)==document(file),"Document mismatch: "+name);
        } else if (entry.kind=="file" || entry.kind=="clip") {
            auto bytes=bytes_of(file);
            if (entry.kind=="clip" && name.ends_with(".wav")) {
                AudioSourceFormatInfo info;
                std::string error;
                if (!prepare_wav_clip(bytes,info,error)) throw std::runtime_error(name+": "+error);
            }
            check(entry.hash==asset_hash(bytes),"Content mismatch: "+name);
        }
    }
}
void replace_if_unchanged(const fs::path& path,const Bytes& expected,const Bytes& target) {
    SlotRevision revision(path,expected);
    std::string error;
    if (!atomic_local_write(path,std::as_bytes(std::span(target)),false,error,&revision))
        throw std::runtime_error("Concurrent change or denied publication of "+content_name(path)+": "+error);
}
fs::path pending_migration(const fs::path& base) {
    fs::path found;
    if (!fs::exists(base)) return found;
    check(!linked(base),"Unsafe migration directory");
    for(const auto& entry:fs::directory_iterator(base)) {
        const auto id=content_name(entry.path().filename());
        if (!parse_scene_uuid(id)) continue;
        check(!linked(entry.path()) && entry.is_directory(),"Unsafe migration entry");
        const auto file=entry.path()/"journal.json";
        if (!fs::exists(file)) continue; // No public change precedes planned.
        const auto journal=document(file);
        check(journal.at("id")==id && journal.at("schema")==2,"Unknown migration journal");
        if (journal.at("state")=="complete" || journal.at("state")=="rolled_back") continue;
        check(found.empty(),"Multiple pending migrations");
        found=entry.path();
    }
    return found;
}
struct InventoryReport {
    std::vector<std::pair<fs::path,fs::path>> saves;
    Json slots=Json::array();
    Strings authors,consumers;
    std::uint64_t bytes{};
};
InventoryReport inspect_inputs(const fs::path& root,const Sources& inputs) {
    InventoryReport result;
    for(const auto& [name,file]:inputs) result.bytes+=file.size;
    for (auto it=fs::recursive_directory_iterator(root);it!=fs::recursive_directory_iterator();++it) {
        const auto path=it->path();
        const auto rel=content_name(path.lexically_relative(root));
        if (rel==".git" || rel=="build" || rel==".nane" || rel=="saved" || rel=="engine") {
            it.disable_recursion_pending();
            continue;
        }
        check(!linked(path),"Refusing project link: "+rel);
        if(!it->is_regular_file()) continue;
        if (rel.ends_with(".blend") || rel.ends_with(".casc") || rel.ends_with(".cascadeur"))
            result.authors.push_back(rel);
        if (rel.ends_with(".dll")) result.consumers.push_back(rel+" (native, unverified)");
        if (rel.ends_with(".cpp") || rel.ends_with(".hpp") || rel.ends_with(".inl")) {
            auto bytes=bytes_of(path);
            const std::string_view text(reinterpret_cast<const char*>(bytes.data()),bytes.size());
            if (text.find("asset_root")!=text.npos || text.find("ifstream")!=text.npos)
                result.consumers.push_back(rel);
        }
        if (rel.starts_with("assets/saves/") || rel.ends_with(".nanesave.json")) {
            std::string error;
            auto target=save_path(root,rel.starts_with("assets/") ? rel.substr(7) : rel,error);
            check(!target.empty(),error);
            GameStateSnapshot snapshot;
            if (!load_game_state_file(path,snapshot,error)) throw std::runtime_error(rel+": "+error);
            const auto bytes=bytes_of(path);
            if (fs::exists(target)) check(bytes_of(target)==bytes,"Conflicting save: "+rel);
            result.saves.emplace_back(path,target);
            result.slots.push_back({{"source",rel},{"target",content_name(target.lexically_relative(root))},
                                    {"hash",asset_hash(bytes)}});

        }
    }
    std::ranges::sort(result.slots.get_ref<Json::array_t&>(),{},[](const Json& slot){return slot.at("source").get<std::string>();});
    return result;
}
#ifdef _WIN32
void erase_trial(const fs::path& folder) {
    if (fs::is_directory(folder) && !linked(folder)) {
        for (const auto& child:fs::directory_iterator(folder)) erase_trial(child.path());
    }
    fs::remove(folder);
}
struct TrialDirectory {
    fs::path path;
    explicit TrialDirectory(const fs::path& migration)
        :path(migration/("t-"+format_scene_uuid(generate_scene_uuid()).substr(0,8))) {
        check(parse_scene_uuid(content_name(migration.filename())).has_value() &&
              !linked(migration) && migration.parent_path().filename()=="migrations" &&
              fs::create_directory(path),"Cannot create private migration snapshot");
    }
    TrialDirectory(const TrialDirectory&)=delete;
    TrialDirectory& operator=(const TrialDirectory&)=delete;
    ~TrialDirectory() noexcept {
        try {erase_trial(path);}
        catch (const std::exception& e) {std::cerr<<"Cannot remove migration trial "<<path<<": "<<e.what()<<'\n';}
    }
};
void trial_snapshot(const fs::path& root,const fs::path& directory,const ProjectInspection& inspection,Json& journal) {
    const auto bin=executable_directory();
    check(bin && fs::is_regular_file(*bin/"nane_headless.exe"),"Migration requires the selected engine's nane_headless.exe");
    TrialDirectory trial(directory);
    const auto& folder=trial.path;
    fs::create_directory(folder/"assets");
    const auto textures=ship_catalog(root,folder);
    auto manifest=inspection.manifest;
    manifest.storage=StorageMode::ship;
    if (manifest.executable.empty()) manifest.executable="trial.exe";
    std::string error;
    if (!manifest.game_module.empty()) {
        const auto from=local_path(root,manifest.game_module,false,error);
        const auto to=local_path(folder,manifest.game_module,true,error);
        check(!from.empty() && !to.empty() && fs::is_regular_file(from),"Missing game DLL for isolated verification");
        fs::copy_file(from,to);
    }
    plugins::ship(root,folder,*bin);
    if (!save_project_manifest(manifest,folder/project_manifest_filename,error)) throw std::runtime_error(error);
    auto snapshot=AssetVfs::open(folder,false);
    snapshot->verify();
    const auto dev=AssetVfs::open(root,true);
    check(snapshot->index().assets.size()==dev->index().assets.size(),"Trial catalog entry count mismatch");
    for (const auto& [name,entry]:dev->index().assets) {
        const auto* target=snapshot->lookup(name);
        check(target && target->hash==entry.hash && target->size==entry.size &&
              target->derived==entry.derived && target->dependencies==entry.dependencies,"Trial asset mismatch: "+name);
    }
    verify_isolated_ship(*bin,folder);
    journal["trial"]={{"entries",snapshot->index().assets.size()},{"build",snapshot->index().build},
                     {"textures",textures},{"headless_ticks",2}};
}
#endif
void check_scenes(const Sources& inputs) {
    for(const auto& [name,input]:inputs) {
        if (!name.starts_with("scenes/") || !name.ends_with(".json")) continue;
        SceneDocument scene;
        std::string error;
        if (!load_scene_file(input.path,scene,error)) throw std::runtime_error(name+": "+error);
        for (const auto& level:scene.sublevels) {
            check(inputs.contains(level.scene_path),"Missing sublevel: "+level.scene_path);
            SceneDocument sub;
            if (!load_scene_file(inputs.at(level.scene_path).path,sub,error)) throw std::runtime_error(error);
            check(sub.sublevels.empty(),"Nested sublevel: "+level.scene_path);
        }
        std::vector<SceneNodeRecord> nodes;
        scene.build_node_records(nodes);
        for(const auto& node:nodes) {
            const auto& ref=node.value.asset_path;
            if (uses_model_asset(node.value.kind) && !ref.empty() && !ref.starts_with('@'))
                check(inputs.contains(ref),"Missing model: "+name+" -> "+ref);
        }
    }
}
// Conversion reads the loose inventory exactly once. The published directory
// owns all of its bytes, including editor-only documents and startup plans.
Json migrate_binary(const fs::path& root,const ProjectManifest& manifest) {
    WriterLock migration(root,".nane/work/migration.lock");
    WriterLock writer_lock(root,".nane/work/ddc.lock");
    check(!binary_store(root) && pending_migration(root/".nane/migrations").empty(),"Migration already active");
    auto inputs=inventory(root);
    check_scenes(inputs);
    const auto signature=fingerprint(root,inputs);
    const auto plan=plan_rules(root,manifest);
    check(manifest.game_module.empty() || plan.value("native_access","")=="vfs",
          "Migrate the native module to VFS access before removing loose assets");
    cook(root,manifest,inputs,true);
    const auto source=AssetVfs::open(root,true);
    verify_snapshot(root,*source);
    const auto& old=source->index();
    auto rules=Json::from_msgpack(old.rules);
    const auto epoch=asset_key(format_scene_uuid(generate_scene_uuid()));
    rules["_segment_epoch"]=epoch;
    const auto game=startup_layout(root,false),editor=startup_layout(root,true);
    rules["_startup_io"]=game;
    rules["_startup_editor"]=editor;
    auto& author_only=rules["_author_only"]=Json::object();
    std::string error;
    const auto id=format_scene_uuid(generate_scene_uuid());
    const auto marker=local_path(root,".nane/migrations/"+id+"/binary.receipt",true,error);
    if (marker.empty()) throw std::runtime_error(error);
    // Keep transient paths short enough for the native Windows toolchain.
    struct BinaryStage {
        fs::path path;
        explicit BinaryStage(const fs::path& project) : path(project/".nane/work"/
            ("b-"+format_scene_uuid(generate_scene_uuid()).substr(0,8))) {
            check(!linked(path.parent_path()) && fs::create_directory(path),"Cannot create binary staging folder");
        }
        ~BinaryStage() noexcept {
            try {erase_trial(path);}
            catch (const std::exception& e) {std::cerr<<"Cannot remove binary stage "<<path<<": "<<e.what()<<'\n';}
        }
    } stage(root);
    const auto dir=stage.path/"assets/store.nane";
    check(fs::create_directories(dir),"Cannot stage binary storage");
    AssetIndex next;
    next.generation=old.generation+1;
    next.profile=old.profile;
    next.build=asset_key(id);
    SegmentWriter writer(dir,next,true,256U<<10,epoch);
    // File entries that require conversion must never be copied, even when
    // their old byte ranges were part of a recorded startup trace.
    copy_startup(writer,*source,game,true);
    copy_startup(writer,*source,editor,true);
    std::set<std::string> font_images;
    for (const auto& [name,input]:inputs) if (name.ends_with(".nanefont.json"))
        for (const auto& dep:input.refs) if (dep.ends_with(".png")) font_images.insert(dep);
    for (const auto& [name,e]:old.assets) {
        if (e.kind=="file" && (name.ends_with(".json") || name.ends_with(".nanecanvas"))) {
            ContentEntry entry;
            entry.kind="meta";
            entry.derived=e.derived;
            writer.add(name,std::move(entry),Json::to_msgpack(document(inputs.at(name).path)));
        } else if (e.kind=="file" && (name.ends_with(".pgm") || font_images.contains(name))) {
            auto bytes=bytes_of(inputs.at(name).path);
            check(bytes.size()<=INT_MAX,"Image too large");
            int width{},height{},channels{};
            Bytes data;
            if (name.ends_with(".pgm")) {
                std::ispanstream input(std::span<char>(reinterpret_cast<char*>(bytes.data()),bytes.size()));
                std::string magic;
                auto number=[&](int& value) {
                    while ((input>>std::ws).peek()=='#') input.ignore(INT_MAX,'\n');
                    return bool(input>>value);
                };
                int max_value{};
                check((input>>magic) && magic=="P5" && number(width) && number(height) && number(max_value) &&
                      width>0 && height>0 && max_value==255 && std::isspace(input.peek()),"Invalid P5 map: "+name);
                if (input.get()=='\r' && input.peek()=='\n') input.get();
                const auto count=std::size_t(width)*height;
                check(count<=bytes.size() && input.tellg()==std::streamoff(bytes.size()-count),"Invalid P5 size: "+name);
                data.resize(16+count);
                std::memcpy(data.data()+16,bytes.data()+bytes.size()-count,count);
            } else {
                std::unique_ptr<stbi_uc,decltype(&stbi_image_free)> pixels(
                    stbi_load_from_memory(bytes.data(),static_cast<int>(bytes.size()),&width,&height,&channels,1),stbi_image_free);
                check(pixels && width>0 && height>0,"Invalid font atlas: "+name);
                const auto count=std::size_t(width)*height;
                data.resize(16+count);
                std::memcpy(data.data()+16,pixels.get(),count);
            }
            std::memcpy(data.data(),"NANEGRY1",8);
            std::memcpy(data.data()+8,&width,4);
            std::memcpy(data.data()+12,&height,4);
            ContentEntry entry;
            entry.kind="gray8";
            entry.derived=e.derived;
            writer.add(name,std::move(entry),std::move(data));
        } else {
            check(!name.ends_with(".png") && !name.ends_with(".jpg") && !name.ends_with(".jpeg"),
                  "An image consumer still requests encoded source bytes: "+name);
            writer.copy(name,*source);
        }
    }
    std::set<std::string> textures;
    for (const auto& [name,input]:inputs) if (name.ends_with(".nanetexture.json")) {
        const auto& payload=next.assets.at(rules.at("_outputs").at(name).get<std::string>());
        check(payload.kind=="texture" && payload.size>0,"Missing prepared texture: "+name);
        textures.insert(input.refs.begin(),input.refs.end());
    }
    for (const auto& [name,input]:inputs) {
        if (next.assets.contains(name) || name=="shaders/stages.json" || !distributable(name)) continue;
        if (name.ends_with(".json") || name.ends_with(".nanecanvas")) {
            ContentEntry entry;
            entry.kind="meta";
            entry.derived=input.hash;
            writer.add(name,std::move(entry),Json::to_msgpack(document(input.path)));
            author_only[name]=true;
        } else if (name.ends_with(".png") || name.ends_with(".jpg") || name.ends_with(".jpeg") ||
                   name.ends_with(".nanetex")) {
            check(textures.contains(name),"Image has no prepared texture: "+name);
        } else if (name.ends_with(".bin") || name.ends_with(".nanemorph") || name.ends_with(".naneanim") ||
                   name.ends_with(".naneskin") || name.ends_with(".nanemesh")) {
            ContentEntry entry;
            entry.kind="file";
            entry.derived=input.hash;
            writer.add(name,std::move(entry),bytes_of(input.path));
            author_only[name]=true;
        } else if (audio(name) || name.ends_with(".pgm")) throw std::runtime_error("Unconverted asset: "+name);
    }
    writer.finish();
    next.rules=Json::to_msgpack(rules);
    validate_rules(next,rules);
    save(index_path(stage.path,true),encode_index(next));
    auto view=AssetVfs::open(stage.path,true);
    view->verify();
    for (const auto& [name,entry]:view->index().assets) {
        if (entry.kind=="scene" || entry.kind=="prefab")
            check(restore_document(*view,entry)==document(inputs.at(name).path),"Document mismatch: "+name);
        if (entry.kind=="meta" && (!old.assets.contains(name) || old.assets.at(name).kind=="file"))
            check(Json::from_msgpack(view->read_all(entry,1ULL<<31))==document(inputs.at(name).path),"Metadata mismatch: "+name);
    }
    for (const auto& [name,input]:inputs)
        check(revision(input.path)==input.revision,"Input changed during conversion: "+name);
    if (!migrate_shader_manifest(root/"assets/shaders",error)) throw std::runtime_error(error);
    Json receipt{{"mode","binary"},{"id",id},{"fingerprint",signature},{"generation",next.generation},
                 {"entries",next.assets.size()},{"segments",next.volumes},{"bytes",writer.written},
                 {"author_only",author_only.size()}};
    save(marker,Json::to_msgpack(receipt));
    view.reset();
    fs::rename(dir,root/"assets/store.nane");
    return receipt;
}

using RemovalRanges=std::map<std::uint32_t,std::map<std::uint64_t,std::uint64_t>>;

void verify_member(const AssetVfs& view,const std::string& name,const ContentEntry& entry) {
    // A member can be much larger than a block. Check its complete published
    // hash in logical order, in addition to the per-block CRCs checked by VFS.
    XXH3_state_t state{};
    check(XXH3_64bits_reset(&state)==XXH_OK,"Cannot initialize member hash");
    Bytes bytes;
    for (const auto& block:entry.blocks) {
        bytes.resize(block.size);
        view.read_range(entry,block.logical,bytes);
        check(XXH3_64bits_update(&state,bytes.data(),bytes.size())==XXH_OK,"Cannot hash package member");
    }
    check(XXH3_64bits_digest(&state)==entry.hash,"Package payload changed: "+name);
}

void check_removal_references(const AssetVfs& view,const AssetIndex& next,const Json& rules,
                              const std::set<std::string>& removed) {
    auto reject=[&](const std::string& owner,const std::string& dep) {
        if (removed.contains(dep)) throw std::runtime_error("Package asset is still referenced: "+owner+" -> "+dep);
    };
    for (const auto& [name,entry]:next.assets)
        for (const auto& dep:entry.dependencies) reject(name,dep);
    // Some references (audio, sublevels, authoring metadata, and imports made
    // against a private staging tree) are intentionally absent from the DAG.
    auto scan=[&](const std::string& owner,const Json& doc,const fs::path& parent={}) {
        std::set<std::string> found;
        refs(doc,removed,parent,found);
        if (!found.empty()) reject(owner,*found.begin());
    };
    for (const auto* key:{"_outputs","_cutoffs","_texture_views"})
        if (rules.contains(key)) scan(key,rules.at(key));
    for (const auto& [name,entry]:next.assets) {
        if (entry.kind!="meta" && entry.kind!="scene" && entry.kind!="prefab") continue;
        auto parent=path_of(name).parent_path();
        if (parent.filename()=="materials" || parent.filename()=="textures") parent=parent.parent_path();
        if (entry.kind=="meta") {
            scan(name,Json::from_msgpack(view.read_all(entry,1ULL<<31)),parent);
        } else if (entry.sections.size()>1 && entry.sections.at(1).kind=="hierarchy") {
            Json globals;
            PreparedRows rows(view,entry,globals);
            scan(name,globals,parent);
            PreparedRows::Node node;
            for (std::uint32_t i=0;i<rows.count;++i) {
                rows.next(node);
                scan(name,node.properties,parent);
            }
        } else scan(name,restore_document(view,entry),parent);
    }
}

RemovalRanges retire_packages(const AssetVfs& view,AssetIndex& next,Json& rules,
                              const std::set<std::string>& selection,Json& report) {
    check(rules.contains("_packages") && rules.at("_packages").is_object(),"No published Dev packages");
    auto& packages=rules.at("_packages");
    std::set<std::string> removed;
    std::set<std::uint64_t> startup_keys;
    RemovalRanges retired;
    for (const auto& entry:selection) {
        check(packages.contains(entry),"Unknown package entry: "+entry);
        const auto& package=packages.at(entry);
        const auto version=package.at("revision").get<std::string>();
        const auto& members=package.at("members");
        check(parse_scene_uuid(version).has_value() && members.is_object() && members.contains(entry),
              "Invalid package revision or inventory: "+entry);
        auto& summary=report["packages"][entry];
        summary["revision"]=version;
        for (const auto& [name,hash]:members.items()) {
            const auto asset=view.index().assets.find(name);
            check(removed.insert(name).second,"Duplicate package ownership: "+name);
            check(asset!=view.index().assets.end() && hash.is_number_unsigned() &&
                  hash.get<std::uint64_t>()==asset->second.hash,"Package asset changed: "+name);
            verify_member(view,name,asset->second);
            summary["members"][name]=std::to_string(asset->second.hash);
            for (const auto& block:asset->second.blocks) {
                retired[block.volume].emplace(block.offset,block.size);
                startup_keys.insert(startup_block_key(asset->second,block));
            }
            erase_package_member(next,rules,name);
        }
        packages.erase(entry);
    }
    for (const auto& [owner,package]:packages.items()) {
        const auto& members=package.at("members");
        check(members.is_object() && members.contains(owner),"Invalid package inventory: "+owner);
        for (const auto& [name,hash]:members.items())
            if (removed.contains(name)) throw std::runtime_error("Package member also owned by "+owner+": "+name);
    }
    check_removal_references(view,next,rules,removed);
    // The VFS parser already rejects partial overlaps and unequal aliases.
    // Subtract the union of all surviving extents before merging adjacent ones.
    std::uint64_t shared=0;
    for (const auto& [name,entry]:next.assets) {
        for (const auto& block:entry.blocks) {
            const auto volume=retired.find(block.volume);
            if (volume!=retired.end() && volume->second.erase(block.offset)) shared+=block.size;
            if (!startup_keys.empty()) startup_keys.erase(startup_block_key(entry,block));
        }
    }
    for (const auto* key:{"_startup_io","_startup_editor"}) {
        if (!rules.contains(key)) continue;
        auto& layout=rules.at(key).get_ref<Json::array_t&>();
        std::erase_if(layout,[&](const Json& id){return startup_keys.contains(id.get<std::uint64_t>() & ~startup_reused);});
    }
    std::erase_if(retired,[](const auto& pair){return pair.second.empty();});
    for (auto& [volume,ranges]:retired) {
        for (auto it=ranges.begin();it!=ranges.end();) {
            auto following=std::next(it);
            if (following!=ranges.end() && it->first+it->second==following->first) {
                it->second+=following->second;
                ranges.erase(following);
            } else ++it;
        }
    }
    report["member_count"]=removed.size();
    report["shared_bytes_preserved"]=shared;
    return retired;
}

void verify_survivors(const AssetVfs& view,const AssetIndex& next,const RemovalRanges& retired) {
    Bytes bytes;
    for (const auto& [name,entry]:next.assets) {
        for (const auto& block:entry.blocks) {
            const auto segment=retired.find(block.volume);
            if (segment==retired.end()) continue;
            const auto& ranges=segment->second;
            const auto end=ranges.lower_bound(block.offset+block.size);
            if (end!=ranges.begin()) {
                const auto& [offset,length]=*std::prev(end);
                check(offset+length<=block.offset,"Retired extent overlaps live data: "+name);
            }
            bytes.resize(block.size);
            view.read_range(entry,block.logical,bytes);
        }
    }
}
} // namespace

Json remove_dev_packages(const fs::path& project,std::span<const std::string> entries,const DevPackageRemoval& options) {
#ifdef _WIN32
    check(!project.empty(),"Missing Dev project");
    std::set<std::string> selection;
    check(!entries.empty(),"Expected at least one exact Dev package entry");
    for (const auto& entry:entries) {
        check(canonical_asset_name(entry),"Invalid package entry: "+entry);
        check(selection.insert(entry).second,"Duplicate package entry: "+entry);
    }
    const auto root=fs::absolute(project).lexically_normal();
    const auto checkpoint=index_path(root,true);
    const auto dir=checkpoint.parent_path();
    check(binary_store(root) && !linked(root) && !linked(root/"assets") && !linked(dir) && !linked(checkpoint),
          "Removal requires an existing binary Dev V2 store");
    std::optional<WriterLock> writer;
    if (options.apply) writer.emplace(root,".nane/work/ddc.lock");
    else if (fs::exists(root/".nane/work/ddc.lock")) throw StorageWriterBusy{};
    const auto original=bytes_of(checkpoint);
    auto next=AssetVfs::preview_dev(root,original)->index();
    auto rules=Json::from_msgpack(next.rules);
    check(next.binary && next.generation<UINT64_MAX && rules.at("_segment_epoch").is_number_unsigned(),
          "Invalid binary Dev catalog or generation");
    const auto epoch=rules.at("_segment_epoch").get<std::uint64_t>();
    const auto segment=[&](std::uint32_t id){return dir/dev_volume_name(dir,epoch,id);};
    auto stamp=[&] {
        // An interrupted paired publication uses this revision to recover
        // its source archive. Never erase that evidence during recovery.
        for (const auto& name:selection) {
            const auto folder=root/".assets.nane-studio-exports"/path_of(name);
            check(!fs::exists(folder/".publish.lock") && !fs::exists(folder/".work/pending.json"),
                  "Active or unfinished package publication: "+name);
        }
        Json state=Json::array({asset_hash(original),selection,options.purge_data,
                               asset_hash(bytes_of(root/project_manifest_filename)),fingerprint(root,{})});
        for (std::uint32_t i=0;i<next.volumes;++i) state.push_back(revision(segment(i)));
        return std::to_string(asset_hash(Json::to_msgpack(state)));
    };
    const auto token=stamp();
    check(options.expected.empty() || options.expected==token,"Stale removal token. Run --dry-run again.");
    // Open the handles used for payload verification after sampling the file
    // identities. A rename during validation will invalidate the final stamp.
    const auto view=AssetVfs::preview_dev(root,original);
    ProjectManifest manifest;
    std::string error;
    if (!load_project_manifest(root/project_manifest_filename,manifest,error)) throw std::runtime_error(error);
    check(manifest.storage==StorageMode::dev,"Package removal requires a Dev V2 project");
    Json report={{"mode",options.apply?"apply":"dry-run"},{"token",token},{"purge_data",options.purge_data},
                 {"previous_generation",next.generation},{"generation",next.generation+1},
                 {"segments",Json::array()},{"purged_bytes",0}};
    const auto retired=retire_packages(*view,next,rules,selection,report);
    check(next.assets.contains(manifest.startup_scene) && next.assets.at(manifest.startup_scene).kind=="scene",
          "Missing or selected startup scene: "+manifest.startup_scene);
    const auto project_rules=plan_rules(root,manifest);
    auto check_project_rules=[&](const Json& settings) {
        validate_rules(next,settings);
        for (const auto& name:settings.value("include",Strings{}))
            check(!view->index().assets.contains(name) || next.assets.contains(name),"Referenced by pack_rules.json: "+name);
        if (settings.contains("profiles"))
            for (const auto& profile:settings.at("profiles"))
                if (profile.contains("texture_first_mip"))
                    for (const auto& [name,mip]:profile.at("texture_first_mip").items())
                        check(!view->index().assets.contains(name) || next.assets.contains(name),"Referenced by profile: "+name);
    };
    check_project_rules(rules);
    check_project_rules(project_rules);
    if (fs::exists(root/"ship_files.json"))
        for (const auto& name:document(root/"ship_files.json").at("files").get<Strings>())
            check(!view->index().assets.contains(name) || next.assets.contains(name),"Referenced by ship_files.json: "+name);
    ++next.generation;
    next.rules=Json::to_msgpack(rules);
    const auto candidate=encode_index(next);
    AssetVfs::preview_dev(root,candidate);
    std::uint64_t unique=0,staging=0;
    for (const auto& [id,ranges]:retired) {
        const auto file=segment(id);
        const auto size=fs::file_size(file);
        check(size<=UINT64_MAX-staging,"Segment sizes overflow");
        staging+=size;
        Json intervals=Json::array();
        for (const auto& [offset,length]:ranges) {
            intervals.push_back({{"offset",offset},{"length",length}});
            unique+=length;
        }
        report["segments"].push_back({{"file",content_name(file.filename())},{"size",size},{"ranges",std::move(intervals)}});
    }
    report["unique_bytes"]=unique;
    report["staging_bytes"]=options.purge_data ? staging : 0;
    std::map<std::uint32_t,storage::SegmentReplacement> replacements;
    if (options.purge_data) {
        const auto available=fs::space(dir).available;
        report["available_bytes"]=available;
        if (options.apply)
            check(available>=staging && available-staging>=candidate.size(),"Insufficient free space for affected segments");
        for (const auto& [id,ranges]:retired)
            replacements.try_emplace(id,segment(id));
        verify_survivors(*view,next,retired);
        if (options.apply)
            for (auto& [id,replacement]:replacements) replacement.prepare(retired.at(id));
    }
    check(token==stamp() && bytes_of(checkpoint)==original,"Project changed while preparing package removal");
    if (!options.apply) return report;

    // Commit the entire logical removal once. Only the new snapshot is allowed
    // to observe replacement files, each of which is valid for that snapshot.
    replace_if_unchanged(checkpoint,original,candidate);
    try {
        check(encode_index(AssetVfs::open(root,true)->index())==candidate,"Published Dev catalog did not verify");
    } catch (...) {
        replace_if_unchanged(checkpoint,candidate,original);
        throw;
    }
    try {
        for (auto& [id,replacement]:replacements) replacement.install();
        auto published=AssetVfs::open(root,true);
        check(encode_index(published->index())==candidate,"Unexpected Dev catalog after package removal");
        if (options.purge_data) {
            for (auto& [id,replacement]:replacements) replacement.verify_zeroes(retired.at(id));
            verify_survivors(*published,published->index(),retired);
            report["purged_bytes"]=unique;
        }
        if (auto mount=mounted_assets(root/"assets"); mount && mount->index().binary)
            mount->pending_edit.store(std::move(published));
    } catch (const std::exception& ex) {
        // Never roll back a catalog to point at an already retired range.
        throw std::runtime_error("Dev catalog committed, physical cleanup or verification incomplete: "+std::string(ex.what()));
    }
    return report;
#else
    throw std::runtime_error("Dev package removal requires Windows");
#endif
}

bool manage_storage(const fs::path& project,std::string_view action,std::string_view id,std::string& report) {
    return manage_storage(project,action,id,report,{});
}

bool manage_storage(const fs::path& project,std::string_view action,std::string_view id,std::string& report,
                    const MigrationProgress& progress) {
    try {
        AuthoringReads source_scope;
        const auto root=fs::absolute(fs::is_regular_file(project)?project.parent_path():project).lexically_normal();
        check(!linked(root),"Linked project root");
        const auto manifest=root/project_manifest_filename;
        const auto current=bytes_of(manifest);
        const auto original=Json::parse(current);
        check(original.value("format","")=="nane_project" && (original.at("version")==1 || original.at("version")==2),
              "Unsupported project schema; converter required");
        const auto inspection=inspect_project_directory(root);
        check(inspection.state==ProjectDiskState::ready,inspection.diagnostic);
        const auto storage=inspection.manifest.storage;
        if (storage==StorageMode::ship) {
            check(action=="--verify" || action=="--dry-run","Ship is immutable; use the authoring project");
            AssetVfs::open(root,false)->verify();
            report="Verified Ship V2";
            return true;
        }
        std::string error;
        const auto base=root/".nane/migrations";
        if (binary_store(root)) {
            check(storage==StorageMode::dev && (action=="--binary" || action=="--verify" || action=="--dry-run" ||
                  action=="--apply" || action=="--resume" || action=="--verify-catalog"),
                  "Cannot roll back a live binary store as a loose project");
            bool catalog_only=action=="--verify-catalog";
            if (!catalog_only) {
                const auto tree=inspect_dev_asset_tree(inspection);
                check(action!="--verify" || tree.diagnostic.empty(),tree.diagnostic);
                if (!tree.diagnostic.empty()) {
                    catalog_only=true;
                    std::cerr<<"Dev warning: "<<tree.diagnostic<<'\n';
                }
            }
            auto view=AssetVfs::open(root,true);
            view->verify();
            report=Json{{"mode","binary"},{"entries",view->index().assets.size()},
                        {"generation",view->index().generation},{"state",catalog_only ? "catalog_verified" : "verified"}}.dump();
            return true;
        }
        if (action=="--binary") {
            check(storage==StorageMode::dev,"Run --apply before --binary on a legacy project");
            report=migrate_binary(root,inspection.manifest).dump();
            return true;
        }
        if (action=="--rollback") {
            check(parse_scene_uuid(id).has_value(),"Invalid migration ID");
            WriterLock lock(root,".nane/work/migration.lock");
            const auto dir=base/path_of(id);
            const auto pending=pending_migration(base);
            check((pending.empty() || pending==dir) && !linked(dir),"A different migration is active");
            check(bytes_of(manifest)==current,"Concurrent manifest change");
            auto journal=document(dir/"journal.json");
            const auto before=bytes_of(dir/"original.json");
            check(journal.at("id").get<std::string>()==id && journal.at("before")==asset_hash(before),"Migration backup mismatch");
            if (current!=before) {
                check(journal.at("after")==asset_hash(current),"Manifest changed since migration; refusing rollback");
                replace_if_unchanged(manifest,current,before);
            }
            journal["state"]="rolled_back";
            save_json(dir/"journal.json",journal);
            report=journal.dump();
            return true;
        }
        check(action=="--apply" || action=="--resume" || action=="--verify" || action=="--dry-run","Unknown migration action");
        if (fs::exists(root/"assets/content.nanepak")) {
            auto adapter=AssetVfs::legacy(root/"assets");
            report=Json{{"mode","legacy V1 archive"},{"entries",adapter->index().assets.size()},
                {"blocked","Mixed or shipped project. Supply authoring project before conversion."}}.dump();
            return action=="--dry-run" || action=="--verify";
        }
        auto inputs=inventory(root);
        check(inputs.contains(inspection.manifest.startup_scene),"Missing startup scene");
        const auto signature=fingerprint(root,inputs);
        const auto rules=plan_rules(root,inspection.manifest);
        static_cast<void>(includes(root,rules,inputs));
        check_scenes(inputs);
        if (storage==StorageMode::dev && action!="--resume") {
            check(pending_migration(base).empty(),"Unfinished migration; use --resume or --rollback");
            auto view=AssetVfs::open(root,true);
            verify_snapshot(root,*view);
            check(bytes_of(manifest)==current && pending_migration(base).empty(),"Concurrent migration");
            report=Json{{"mode","dev"},{"state","verified"},{"generation",view->index().generation}}.dump();
            return true;
        }
        check(action!="--verify","Use --dry-run to inspect an unmigrated project");
        const auto plan=inspect_inputs(root,inputs);
        Json summary{{"files",inputs.size()},{"source_bytes",plan.bytes},{"saves",plan.saves.size()},
            {"authors_unverified",plan.authors},{"native_access_review",plan.consumers},
            {"fingerprint",signature},{"estimated_peak",plan.bytes*3+current.size()*3}};
        if (action=="--dry-run") { report=summary.dump(); return true; }
        WriterLock lock(root,".nane/work/migration.lock");
        check(bytes_of(manifest)==current,"Concurrent manifest edit");
        fs::path dir=pending_migration(base);
        Json journal;
        if (!dir.empty()) journal=document(dir/"journal.json");
        if (action=="--resume" && dir.empty() && storage==StorageMode::dev) {
            verify_snapshot(root,*AssetVfs::open(root,true));
            report="Migration already complete";
            return true;
        }
        const bool resume=action=="--resume";
        check(resume==!dir.empty(),resume ? "No pending migration" : "Migration incomplete; use --resume");
        if (!resume) {
            check(fs::space(root).available>summary.at("estimated_peak").get<std::uint64_t>(),"Insufficient migration space");
            const auto key=format_scene_uuid(generate_scene_uuid());
            dir=base/key;
            auto candidate=original;
            candidate["version"]=2;
            candidate["storage"]={{"mode","dev"}};
            save(dir/"original.json",current);
            save_json(dir/"candidate.json",candidate);
            journal=summary;
            journal["id"]=key;
            journal["before"]=asset_hash(current);
            journal["after"]=asset_hash(bytes_of(dir/"candidate.json"));
            journal["created"]=Json::array();
            journal["schema"]=2;
            journal["tool"]="nane-storage/2";
            journal["slots"]=plan.slots;
            journal["state"]="planned";
            save_json(dir/"journal.json",journal);
            if (progress) progress("planned");
        }
        const auto after=bytes_of(dir/"candidate.json");
        const auto before=bytes_of(dir/"original.json");
        check(asset_hash(before)==journal.at("before") && asset_hash(after)==journal.at("after") && journal.at("fingerprint")==signature &&
              (current==before || current==after),"Input changed during migration");
        check(journal.at("slots")==plan.slots,"Slot sources changed since planning");
        auto verify_slots=[&] {
            for (const auto& slot:plan.slots) {
                const auto from=root/path_of(slot.at("source").get<std::string>());
                const auto to=root/path_of(slot.at("target").get<std::string>());
                const auto bytes=bytes_of(from);
                check(slot.at("hash")==asset_hash(bytes) && bytes_of(to)==bytes,"Concurrent change to migrated save");
                GameStateSnapshot snapshot;
                if (!load_game_state_file(to,snapshot,error)) throw std::runtime_error("Migrated save: "+error);
            }
        };
        auto mark=[&](const char* state) {
            journal["state"]=state;
            save_json(dir/"journal.json",journal);
        };
        if (current!=after) {
            if (journal.at("state")=="planned") {
                const auto build=build_dev_catalog(root);
                journal["generation"]=build.generation;
                for (const auto& [from,to]:plan.saves) {
                    const auto bytes=bytes_of(from);
                    if (!fs::exists(to)) {
                        const auto name=content_name(to.lexically_relative(root));
                        if (std::ranges::find(journal["created"],Json(name))==journal["created"].end())
                            journal["created"].push_back(name);
                        save_json(dir/"journal.json",journal);
                        SlotRevision missing(to,{},true);
                        if (!atomic_local_write(to,std::as_bytes(std::span(bytes)),false,error,&missing))
                            throw std::runtime_error("Migration save conflict: "+error);
                    }
                    check(bytes_of(to)==bytes && bytes_of(from)==bytes,"Save changed during copy");
                }
                verify_slots();
                mark("staged");
                if (progress) progress("staged");
            }
            if (journal.at("state")=="staged") {
                verify_snapshot(root,*AssetVfs::open(root,true));
#ifdef _WIN32
                trial_snapshot(root,dir,inspection,journal);
#endif
                mark("verified");
                if (progress) progress("verified");
            }
            check(journal.at("state")=="verified" || journal.at("state")=="switched","Invalid pending state");
            check(fingerprint(root,inventory(root))==signature,"Concurrent project edit");
            verify_slots();
            replace_if_unchanged(manifest,before,after);
        }
        try {
            if (progress) progress("published");
            mark("switched");
            if (progress) progress("switched");
            const auto reopened=inspect_project_directory(root);
            check(reopened.state==ProjectDiskState::ready && reopened.manifest.storage==StorageMode::dev,
                  "Failed to reopen Dev V2");
            verify_snapshot(root,*AssetVfs::open(root,true));
            verify_slots();
            check(bytes_of(manifest)==after,"Concurrent manifest edit after switch");
            mark("complete");
        } catch (const std::exception& failure) {
            const auto cause=std::string(failure.what());
            try {
                replace_if_unchanged(manifest,after,before);
            } catch (const std::exception& conflict) {
                throw std::runtime_error(cause+"; cannot restore manifest without overwriting edits: "+conflict.what());
            }
            try {mark("planned");}
            catch (const std::exception& diagnostic) {
                throw std::runtime_error(cause+"; restored V1, journal write failed: "+diagnostic.what());
            }
            throw std::runtime_error(cause+"; restored V1");
        }
        report=journal.dump();
        return true;
    } catch(const std::exception& ex) {
        report=ex.what();
        return false;
    }
}
} // namespace nane
