#include "content_services.hpp"
#include "asset_vfs.hpp"
#include "audio_engine.hpp"
#include "local_storage.hpp"
#include "project_bindings.hpp"
#include "scene_uuid.hpp"

#include <algorithm>
#include <condition_variable>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>

namespace nane {
namespace fs = std::filesystem;
using Json = nlohmann::json;

struct ContentServices::State {
    struct Job {
        const ContentEntry* entry{}; // observer, mount outlives worker and tickets
        std::uint64_t offset{}, length{}, filled{};
        std::shared_ptr<AssetVfs> owner;
        std::shared_ptr<RetainedRange> range;
        NaneIoResult status=NANE_IO_PENDING;
        bool active{};
    };
    using Key=std::tuple<std::string,std::uint64_t,std::uint64_t,std::uint64_t>;
    struct Ticket {
        NanePriority priority{};
        std::uint64_t deadline{},order{};
        std::vector<Key> keys;
        std::uint64_t started{};
        bool recorded{};
        unsigned chunk{UINT32_MAX};
    };
    fs::path root;
    std::shared_ptr<AssetVfs> mount;
    std::uint64_t session=generate_scene_uuid().low;
    ProjectBindings bindings;
    std::map<std::uint64_t,std::string> resolved;
    Json rules;
    std::mutex mutex;
    std::condition_variable wake,completed;
    std::vector<std::uint64_t> startup;
    std::vector<std::shared_ptr<RetainedRange>> bootstrap;
    std::vector<std::string> learned;
    std::uint64_t bootstrap_bytes{};
    fs::path history;
    AssetBytes pending_history;
    std::uint64_t prefetch_limit=32ULL<<20;
    std::size_t max_keys=4096;
    std::map<Key,Job> jobs;
    std::map<std::uint64_t,Ticket> tickets;
    std::uint64_t serial{},reserved{},high_water{},budget=256ULL<<20;
    std::size_t queue_high{},slice=256U<<10;
    std::array<std::uint64_t,1024> latencies{};
    std::uint64_t finished{},late{},cancel_count{},rejected{};
    bool stopping{};
    std::map<fs::path,SlotRevision> revisions;
    NaneVfsV1 vfs{};
    NaneStorageV1 storage{};
    std::jthread worker;

    // C callbacks are host-thread only. The worker owns only engine data.
    static State& self(void* context) { return *static_cast<State*>(context); }
    explicit State(fs::path path) : root(std::move(path)),mount(mounted_assets(root/"assets")) {
        if (mount) {
            rules=Json::from_msgpack(mount->index().rules);
            if (rules.value("native_access","")=="legacy_files")
                std::cerr<<"Ship V2 compatibility mode: native module can access declared loose files.\n";
            if (rules.contains("profiles")) {
                const auto& p=rules.at("profiles").at(mount->index().profile);
                budget=std::clamp(p.value("cpu_mib",256ULL),1ULL,4096ULL)<<20;
                prefetch_limit=std::min<std::uint64_t>(p.value("prefetch_mib",32ULL),4096ULL)<<20;
                slice=std::clamp(p.value("max_read_kib",256U),4U,1024U)<<10;
            }
        }
    }
    ~State() {
        { std::lock_guard lock(mutex); stopping=true; }
        wake.notify_one();
        if (worker.joinable()) worker.join();
        for (const auto& [id,ticket]:tickets)
            if (ticket.priority<=NANE_VISIBLE) interest(ticket,false);
        if (!pending_history.empty()) {
            std::string error;
            if (!atomic_local_write(history,std::as_bytes(std::span(pending_history)),false,error))
                std::cerr<<"Optional startup history skipped: "<<error<<'\n';
        }
    }
    AssetVfs& view() {
        if (!mount) mount=AssetVfs::legacy(root/"assets");
        return *mount;
    }
    static NaneIoResult resolve(void* ctx,const char* path,NaneAssetRef* ref,std::uint64_t* size) noexcept try {
        if (!path || !ref || !size) return NANE_IO_RANGE;
        auto& s=self(ctx);
        std::string_view name(path);
        if (name.starts_with('@')) {
            std::string error;
            if (!s.bindings.load(s.root/"assets",{},error)) return NANE_IO_ERROR;
            name=s.bindings.text(name.substr(1));
        }
        const auto* e=s.view().lookup(name);
        if (!e) return NANE_IO_NOT_FOUND;
        const auto key=asset_key(name);
        auto [it,added]=s.resolved.try_emplace(key,name);
        if (!added && it->second!=name) return NANE_IO_CORRUPT;
        *ref={key,s.mount->index().generation,s.session};
        *size=e->size;
        return NANE_IO_OK;
    } catch (...) {return NANE_IO_ERROR;}
    const std::string* valid(NaneAssetRef ref) const {
        const auto it=resolved.find(ref.key);
        return it!=resolved.end() && ref.session==session && ref.generation==mount->index().generation ?
            &it->second : nullptr;
    }
    static NaneIoResult range(void* ctx,NaneAssetRef ref,std::uint64_t off,void* dst,std::uint64_t length) noexcept try {
        auto& s=self(ctx);
        const auto* name=s.valid(ref);
        if (!name) return NANE_IO_VERSION;
        const auto* e=s.mount->lookup(*name);
        if (!e || off>e->size || length>e->size-off || (!dst && length)) return NANE_IO_RANGE;
        s.mount->read_range(*e,off,{static_cast<std::uint8_t*>(dst),length});
        return NANE_IO_OK;
    } catch (...) {return NANE_IO_ERROR;}

    // A stream keeps its immutable mount across a Dev refresh. Its window is
    // charged against the same CPU admission limit as pending chunk requests.
    struct Stream {
        std::shared_ptr<AssetVfs> owner;
        const ContentEntry* entry{}; // observer, owned by owner
        std::uint64_t base{},size{},cursor{},begin{},valid{};
        AssetBytes window;
    };
    std::map<std::uint64_t,Stream> streams;
    static NaneIoResult section(void* ctx,NaneAssetRef ref,uint32_t ordinal,NaneSectionInfo* info) noexcept try {
        auto& s=self(ctx);
        if (!info) return NANE_IO_RANGE;
        const auto* path=s.valid(ref);
        if (!path) return NANE_IO_VERSION;
        const auto* entry=s.mount->lookup(*path);
        if (ordinal>=entry->sections.size()) return NANE_IO_NOT_FOUND;
        const auto& part=entry->sections[ordinal];
        *info={part.kind.c_str(),part.number,part.offset,part.size};
        return NANE_IO_OK;
    } catch (...) {return NANE_IO_ERROR;}
    static NaneIoResult next_asset(void* ctx,const char* prefix,const char* after,const char** name) noexcept try {
        if (!prefix || !name) return NANE_IO_RANGE;
        const auto& catalog=self(ctx).view().index().assets;
        auto i=after ? catalog.upper_bound(after) : catalog.lower_bound(prefix);
        if (i==catalog.end() || !i->first.starts_with(prefix)) return NANE_IO_NOT_FOUND;
        *name=i->first.c_str();
        return NANE_IO_OK;
    } catch (...) {return NANE_IO_ERROR;}
    static NaneIoResult open_stream(void* ctx,NaneAssetRef ref,const char* kind,uint32_t number,
                                    uint64_t* handle,uint64_t* length) noexcept try {
        auto& s=self(ctx);
        if (!handle || !kind || !length) return NANE_IO_RANGE;
        const auto* path=s.valid(ref);
        if (!path) return NANE_IO_VERSION;
        const auto* entry=s.mount->lookup(*path);
        Stream stream{s.mount,entry,0,entry->size};
        if (std::string_view(kind)!="all") {
            const auto i=std::ranges::find_if(entry->sections,[&](const auto& part){
                return part.kind==kind && part.number==number;
            });
            if (i==entry->sections.end()) return NANE_IO_NOT_FOUND;
            stream.base=i->offset;
            stream.size=i->size;
        }
        std::uint64_t window=std::min<std::uint64_t>(stream.size,65536);
        for (const auto& b:entry->blocks)
            if (b.trace_index!=UINT32_MAX) window=std::max(window,b.size);
        std::lock_guard guard(s.mutex);
        if (s.streams.size()>=64 || window>s.budget-std::min(s.budget,s.reserved)) return NANE_IO_FULL;
        stream.window.resize(window);
        *length=stream.size;
        s.streams.emplace(++s.serial,std::move(stream));
        s.reserved+=window;
        s.high_water=std::max(s.high_water,s.reserved);
        *handle=s.serial;
        return NANE_IO_OK;
    } catch (const std::bad_alloc&) {return NANE_IO_FULL;}
      catch (...) {return NANE_IO_ERROR;}
    static NaneIoResult seek(void* ctx,uint64_t handle,uint64_t offset) noexcept {
        auto& s=self(ctx);
        auto it=s.streams.find(handle);
        if (it==s.streams.end()) return NANE_IO_CANCELLED;
        if (offset>it->second.size) return NANE_IO_RANGE;
        it->second.cursor=offset;
        return NANE_IO_OK;
    }
    static NaneIoResult read_stream(void* ctx,uint64_t handle,void* dst,uint64_t limit,uint64_t* received) noexcept try {
        auto& s=self(ctx);
        if (!received || (limit && !dst)) return NANE_IO_RANGE;
        *received=0;
        auto it=s.streams.find(handle);
        if (it==s.streams.end()) return NANE_IO_CANCELLED;
        auto& stream=it->second;
        while (*received<limit && stream.cursor<stream.size) {
            const auto pos=stream.cursor+stream.base;
            if (pos<stream.begin || pos-stream.begin>=stream.valid) {
                const auto& blocks=stream.entry->blocks;
                const auto block=std::lower_bound(blocks.begin(),blocks.end(),pos,[](const auto& b,auto p){
                    return b.logical+b.size<=p;
                });
                auto begin=pos,amount=std::min<std::uint64_t>(stream.size-stream.cursor,stream.window.size());
                if (block!=blocks.end() && block->trace_index!=UINT32_MAX) {
                    begin=block->logical;
                    amount=block->size;
                }
                stream.valid=0;
                stream.owner->read_range(*stream.entry,begin,std::span(stream.window).first(amount));
                stream.begin=begin;
                stream.valid=amount;
            }
            const auto count=std::min({limit-*received,stream.size-stream.cursor,stream.valid-(pos-stream.begin)});
            std::memcpy(static_cast<std::uint8_t*>(dst)+*received,stream.window.data()+(pos-stream.begin),count);
            stream.cursor+=count;
            *received+=count;
        }
        return NANE_IO_OK;
    } catch (const std::exception& e) {return std::strstr(e.what(),"CRC32C") ? NANE_IO_CORRUPT : NANE_IO_ERROR;}
      catch (...) {return NANE_IO_ERROR;}
    static void close_stream(void* ctx,uint64_t handle) noexcept {
        auto& s=self(ctx);
        std::lock_guard guard(s.mutex);
        const auto it=s.streams.find(handle);
        if (it==s.streams.end()) return;
        s.reserved-=it->second.window.size();
        s.streams.erase(it);
    }

    bool used(const Key& key) const {
        for (const auto& [id,ticket]:tickets)
            if (std::ranges::find(ticket.keys,key)!=ticket.keys.end()) return true;
        return false;
    }
    void sweep() {
        std::erase_if(jobs,[&](const auto& pair){
            if (pair.second.active || used(pair.first)) return false;
            if (pair.second.status==NANE_IO_PENDING) pair.second.owner->cancelled(pair.second.filled);
            reserved-=pair.second.length;
            return true;
        });
    }
    static std::uint64_t now_us() noexcept {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    static NaneQueueStats statistics(void* ctx) noexcept {
        auto& s=self(ctx);
        std::unique_lock guard(s.mutex);
        NaneQueueStats result{s.reserved,s.high_water,s.budget,s.tickets.size(),s.queue_high,
            s.finished,s.late,s.cancel_count,s.rejected};
        auto samples=s.latencies;
        guard.unlock();
        const auto count=std::min<std::uint64_t>(result.completed,samples.size());
        if (count) {
            std::sort(samples.begin(),samples.begin()+static_cast<std::ptrdiff_t>(count));
            result.p95_us=samples[(count*95+99)/100-1];
            result.p99_us=samples[(count*99+99)/100-1];
        }
        return result;
    }
    void interest(const Ticket& ticket,bool acquire) {
        for (const auto& key:ticket.keys) {
            const auto& demand=jobs.at(key).entry->detail;
            if (!demand) continue;
            if (acquire) demand->fetch_add(1,std::memory_order_relaxed);
            else demand->fetch_sub(1,std::memory_order_relaxed);
        }
    }
    void measure(Ticket& ticket,std::uint64_t now) {
        if (ticket.recorded || !std::ranges::all_of(ticket.keys,[this](const auto& k) {
            return jobs.at(k).status==NANE_IO_OK;
        })) return;
        ticket.recorded=true;
        if (ticket.chunk!=UINT32_MAX) jobs.at(ticket.keys.front()).owner->complete_chunk(ticket.chunk);
        latencies[finished++%latencies.size()]=now-ticket.started;
        if (ticket.deadline && now>ticket.deadline) ++late;
    }
    void run() {
        std::uint64_t bytes_per_us=1,consecutive=0;
        std::unique_lock lock(mutex);
        while (!stopping) {
            Job* next=nullptr;
            using Rank=std::tuple<NanePriority,std::uint64_t,std::uint64_t,std::uint64_t>;
            Rank best{};
            Job* oldest=nullptr;
            unsigned initiator=UINT32_MAX,oldest_chunk=UINT32_MAX;
            const auto start=now_us();
            for (const auto& [id,t] : tickets) {
                if (t.recorded) continue;
                Job* pending=nullptr;
                std::uint64_t remaining=0;
                for (const auto& key:t.keys) {
                    auto& job=jobs.at(key);
                    if (job.status!=NANE_IO_PENDING) continue;
                    if (!pending) pending=&job;
                    remaining+=job.length-job.filled;
                }
                if (!pending) continue;
                if (!oldest && t.priority==NANE_BACKGROUND) {oldest=pending;oldest_chunk=t.chunk;}
                const auto cost=remaining/bytes_per_us;
                const Rank rank{t.priority,t.deadline ? t.deadline-std::min(cost,t.deadline) : UINT64_MAX,t.order,id};
                if (!next || rank<best) {next=pending;best=rank;initiator=t.chunk;}
            }
            if (!next) {wake.wait(lock);continue;}
            // Give background traffic a slice when there is slack, without delaying a required request.
            if (oldest && consecutive>=32 && std::get<0>(best)!=NANE_REQUIRED &&
                std::get<1>(best)>start+slice/bytes_per_us) {next=oldest;initiator=oldest_chunk;}
            consecutive=next==oldest ? 0 : consecutive+1;
            next->active=true;
            const auto amount=std::min<std::uint64_t>(slice,next->length-next->filled);
            lock.unlock();
            NaneIoResult result=NANE_IO_OK;
            try {
                next->owner->read_for_chunk(*next->entry,next->offset+next->filled,
                    std::span(next->range->data).subspan(next->filled,amount),initiator);
            } catch (const std::bad_alloc&) {result=NANE_IO_FULL;}
              catch (const std::exception& ex) {
                result=std::strstr(ex.what(),"CRC32C") ? NANE_IO_CORRUPT : NANE_IO_ERROR;
            }
            lock.lock();
            next->active=false;
            const auto now=now_us();
            const auto elapsed=std::max<std::uint64_t>(1,now-start);
            if (result==NANE_IO_OK) bytes_per_us=std::max<std::uint64_t>(1,(bytes_per_us*7+amount/elapsed)/8);
            if (result!=NANE_IO_OK) next->status=result;
            else {
                next->filled+=amount;
                if (next->filled==next->length) next->status=NANE_IO_OK;
            }
            if (next->status==NANE_IO_OK)
                for (auto& [id,ticket]:tickets) measure(ticket,now);
            sweep();
            completed.notify_all();
        }
    }
    NaneIoResult select(Ticket& t,const std::string& path,std::string_view section,std::uint32_t number) {
        const auto* e=view().lookup(path);
        if (!e) return NANE_IO_NOT_FOUND;
        std::uint64_t off=0,length=e->size;
        if (section!="all" && !(section=="entry" && e->kind=="scene") && section!=e->kind) {
            const auto it=std::ranges::find_if(e->sections,[&](const auto& s){return s.kind==section && s.number==number;});
            if (it==e->sections.end()) return NANE_IO_NOT_FOUND;
            off=it->offset;length=it->size;
        }
        Key key{path,off,length,mount->index().generation};
        if (std::ranges::find(t.keys,key)!=t.keys.end()) return NANE_IO_OK;
        if (t.keys.size()>=max_keys) return NANE_IO_FULL;
        t.keys.emplace_back(std::move(key));
        return NANE_IO_OK;
    }
    NaneIoResult submit(Ticket ticket,std::uint64_t* out) {
        if (!out || ticket.priority>NANE_BACKGROUND || ticket.keys.empty()) return NANE_IO_RANGE;
        std::lock_guard lock(mutex);
        const bool critical=ticket.priority==NANE_REQUIRED;
        ticket.started=now_us();
        const auto reject=[&]{++rejected;return NANE_IO_FULL;};
        if (stopping || tickets.size()>=(critical?256U:224U) || ticket.keys.size()>4096) return reject();
        const auto limit=critical?budget:budget-budget/8;
        auto bytes=reserved;
        std::uint64_t speculative{};
        if (ticket.priority>=NANE_PREFETCH) {
            for (const auto& [id,other]:tickets)
                if (other.priority>=NANE_PREFETCH) for (const auto& key:other.keys) speculative+=std::get<2>(key);
        }
        for (const auto& key:ticket.keys) {
            if (jobs.contains(key)) continue;
            if (bytes>limit || std::get<2>(key)>limit-bytes) return reject();
            if (ticket.priority>=NANE_PREFETCH && (speculative+=std::get<2>(key))>prefetch_limit)
                return reject();
            bytes+=std::get<2>(key);
        }
        try {
            if (!worker.joinable()) worker=std::jthread([this]{run();});
            for (const auto& key:ticket.keys) {
                if (jobs.contains(key)) continue;
                const auto* entry=mount->lookup(std::get<0>(key));
                auto range=mount->retain(*entry,std::get<1>(key),std::get<2>(key));
                jobs.emplace(key,Job{entry,std::get<1>(key),std::get<2>(key),0,mount,std::move(range)});
                reserved+=std::get<2>(key);
            }
            tickets.emplace(++serial,std::move(ticket));
            auto& published=tickets.at(serial);
            if (published.priority<=NANE_VISIBLE) interest(published,true);
            measure(published,now_us());
        } catch (...) {sweep();throw;}
        *out=serial;
        high_water=std::max(high_water,reserved);
        queue_high=std::max(queue_high,tickets.size());
        wake.notify_one();
        return NANE_IO_OK;
    }
    static NaneIoResult request(void* ctx,NaneAssetRef ref,const char* kind,uint32_t index,NanePriority p,
                                uint64_t deadline,uint64_t* ticket) noexcept try {
        auto& s=self(ctx);
        const auto* name=s.valid(ref);
        if (!name) return NANE_IO_VERSION;
        Ticket t{p,deadline};
        auto status=s.select(t,*name,kind?kind:"all",index);
        return status==NANE_IO_OK ? s.submit(std::move(t),ticket):status;
    } catch (...) {return NANE_IO_ERROR;}
    static NaneIoResult activate(void* ctx,const char* id,uint64_t deadline,uint64_t* ticket) noexcept try {
        auto& s=self(ctx);
        if (!id || s.rules.is_null()) return NANE_IO_NOT_FOUND;
        unsigned ordinal{};
        for (const auto& chunk:s.rules.at("chunks")) {
            if (chunk.at("id")!=id) {++ordinal;continue;}
            const auto label=chunk.value("priority","required");
            Ticket t{label=="prefetch"?NANE_PREFETCH:label=="visible"?NANE_VISIBLE:
                label=="background"?NANE_BACKGROUND:NANE_REQUIRED,deadline,chunk.value("order",0ULL)};
            t.chunk=ordinal;
            for (const auto& item:chunk.at("items")) {
                const auto result=s.select(t,item.at("path").get<std::string>(),item.value("section","all"),
                                        item.value("index",0U));
                if (result!=NANE_IO_OK) return result;
            }
            return s.submit(std::move(t),ticket);
        }
        return NANE_IO_NOT_FOUND;
    } catch (...) {return NANE_IO_ERROR;}
    void begin_play() {
        if (!mount || rules.is_null()) return;
        auto chunks=rules.at("chunks").get<std::vector<Json>>();
        auto rank=[](const Json& chunk) {
            auto p=chunk.value("priority","required");
            return std::pair{p=="required"?0:p=="visible"?1:p=="prefetch"?2:3,chunk.value("order",0ULL)};
        };
        std::stable_sort(chunks.begin(),chunks.end(),[&](const auto& a,const auto& b){return rank(a)<rank(b);});
        for (const auto& chunk:chunks) {
            if (chunk.value("when","on_request")!="before_play") continue;
            auto id=chunk.at("id").get<std::string>();
            std::uint64_t ticket{};
            const auto status=activate(this,id.c_str(),0,&ticket);
            const bool required=rank(chunk).first==0;
            if (status!=NANE_IO_OK) {
                if (required) throw std::runtime_error("Cannot admit required chunk: "+id);
                continue;
            }
            startup.push_back(ticket);
            if (required) {
                std::unique_lock guard(mutex);
                const auto& keys=tickets.at(ticket).keys;
                completed.wait(guard,[&]{
                    return std::ranges::none_of(keys,[&](const auto& key){return jobs.at(key).status==NANE_IO_PENDING;});
                });
                for (const auto& key:keys) if (jobs.at(key).status!=NANE_IO_OK)
                    throw std::runtime_error("Required chunk failed: "+id+" -> "+std::get<0>(key));
            }
        }
    }
    static NaneIoResult poll(void* ctx,uint64_t id,const void** data,uint64_t* length) noexcept try {
        auto& s=self(ctx);
        std::lock_guard lock(s.mutex);
        auto i=s.tickets.find(id);
        if (i==s.tickets.end()) return NANE_IO_CANCELLED;
        for (const auto& key:i->second.keys) {
            const auto& job=s.jobs.at(key);
            if (job.status!=NANE_IO_OK) return job.status;
        }
        const auto& bytes=s.jobs.at(i->second.keys.front()).range->data;
        if (data) *data=bytes.data();
        if (length) *length=bytes.size();
        return NANE_IO_OK;
    } catch (...) {return NANE_IO_ERROR;}
    static NaneIoResult priority(void* ctx,uint64_t id,NanePriority p,uint64_t deadline) noexcept {
        if (p>NANE_BACKGROUND) return NANE_IO_RANGE;
        auto& s=self(ctx);
        std::lock_guard lock(s.mutex);
        auto it=s.tickets.find(id);
        if (it==s.tickets.end()) return NANE_IO_CANCELLED;
        if ((p<=NANE_VISIBLE)!=(it->second.priority<=NANE_VISIBLE))
            s.interest(it->second,p<=NANE_VISIBLE);
        it->second.priority=p;it->second.deadline=deadline;
        return NANE_IO_OK;
    }
    static void release(void* ctx,uint64_t id) noexcept {
        auto& s=self(ctx);
        std::lock_guard lock(s.mutex);
        const auto it=s.tickets.find(id);
        if (it==s.tickets.end()) return;
        if (it->second.priority<=NANE_VISIBLE) s.interest(it->second,false);
        if (!it->second.recorded) ++s.cancel_count;
        s.tickets.erase(it);
        s.sweep();
    }
    fs::path path(NaneStorageArea area,const char* name) {
        if (!name || !canonical_asset_name(name)) return {};
        std::string error;
        if (area==NANE_SAVES) return save_path(root,name,error);
        static constexpr const char* prefix[]={"","saved/settings/","saved/logs/",".nane/cache/modules/",".nane/work/modules/"};
        if (static_cast<unsigned>(area)>=std::size(prefix)) return {};
        return local_path(root,std::string(prefix[area])+name,false,error);
    }
    static NaneIoResult read(void* ctx,NaneStorageArea area,const char* name,void* dst,uint64_t capacity,uint64_t* size) noexcept try {
        auto& s=self(ctx);
        auto file=s.path(area,name);
        if (file.empty() || !size || (!dst && capacity)) return NANE_IO_RANGE;
        std::string error;
        AssetBytes bytes;
        const auto source=area==NANE_SAVES ? readable_save(s.root,name,error) : file;
        if (source.empty() || !read_local_file(source,64U<<20,bytes,error)) return NANE_IO_ERROR;
        *size=bytes.size();
        if (capacity<bytes.size()) return NANE_IO_RANGE;
        if (!bytes.empty()) std::memcpy(dst,bytes.data(),bytes.size());
        if (area==NANE_SAVES) {
            if (s.revisions.size()>=4096 && !s.revisions.contains(file)) return NANE_IO_FULL;
            s.revisions[file]={file,bytes,source!=file};
        }
        return NANE_IO_OK;
    } catch (...) {return NANE_IO_ERROR;}
    static NaneIoResult replace(void* ctx,NaneStorageArea area,const char* name,const void* data,uint64_t size) noexcept try {
        auto& s=self(ctx);
        auto file=s.path(area,name);
        if (file.empty() || (!data && size) || size>(64U<<20)) return NANE_IO_RANGE;
        std::string error;
        if (area==NANE_SAVES && s.revisions.size()>=4096 && !s.revisions.contains(file)) return NANE_IO_FULL;
        return atomic_local_write(file,{static_cast<const std::byte*>(data),size},area==NANE_SAVES,error,
               area==NANE_SAVES ? &s.revisions[file] : nullptr) ? NANE_IO_OK : NANE_IO_ERROR;
    } catch (...) {return NANE_IO_ERROR;}
};

ContentServices::ContentServices(const fs::path& root,AudioEngine* audio):state_(std::make_unique<State>(root)) {
    auto& s=*state_;
    s.vfs={&s,State::resolve,State::range,State::request,State::activate,State::poll,State::priority,State::release,
           State::next_asset,State::section,State::open_stream,State::seek,State::read_stream,State::close_stream,State::now_us,State::statistics};
    s.storage={&s,State::read,State::replace};
    tables={NaneService{"nane.vfs",1,sizeof(s.vfs),&s.vfs},NaneService{"nane.storage",1,sizeof(s.storage),&s.storage}};
    s.begin_play();
    attach_audio(audio);
}
// Legacy readers may independently load the same cooked geometry as the renderer.
// Keep only observed shared requests between those two startup phases. This does not
// prefetch anything. Any real request (including a decoder) populates the same lease.
void ContentServices::begin_startup_sharing() {
    auto& s=*state_;
    if (!s.mount || s.rules.value("native_access","")!="legacy_files" || !s.history.empty()) return;
    std::string error;
    s.history=local_path(s.root,".nane/cache/registry/startup_reuse.bin",false,error);
    const auto limit=std::min(s.budget/2,128ULL<<20);
    AssetBytes data;
    try {
        Json reuse=Json::array();
        if (s.rules.contains("profiles")) {
            const auto& profile=s.rules.at("profiles").at(s.mount->index().profile);
            if (profile.contains("startup_trace")) {
                const auto& plan=profile.at("startup_trace");
                if (plan.at("content")==std::to_string(s.mount->content_identity()) && plan.contains("shared"))
                    reuse=plan.at("shared");
            }
        }
        if (reuse.empty() && !s.history.empty() && read_local_file(s.history,512U<<10,data,error) && !data.empty()) {
            const auto old=Json::from_msgpack(data);
            if (old.at("build")==s.mount->index().build) reuse=old.at("assets");
        }
        if (!reuse.is_array() || reuse.size()>4096) return;
        std::lock_guard lock(s.mutex);
        for (const auto& value:reuse) {
            const auto name=value.get<std::string>();
            const auto* e=s.mount->lookup(name);
            if (!e || (e->kind!="mesh" && e->kind!="meta") || !e->size || e->size>limit-s.bootstrap_bytes ||
                s.reserved+e->size>s.budget-s.budget/8 || std::ranges::find(s.learned,name)!=s.learned.end()) continue;
            if (std::ranges::any_of(s.jobs,[&](const auto& job){return job.second.entry==e;})) continue;
            s.bootstrap.emplace_back(s.mount->retain(*e,0,e->size));
            s.bootstrap_bytes+=e->size;
            s.reserved+=e->size;
            s.high_water=std::max(s.high_water,s.reserved);
            s.learned.push_back(name);
        }
    } catch (const std::exception&) {
        // Invalid optional history is a miss. The read path still verifies each real block.
    }
}
void ContentServices::finish_startup_sharing() {
    auto& s=*state_;
    {
        std::lock_guard lock(s.mutex);
        s.bootstrap.clear();
        s.reserved-=s.bootstrap_bytes;
        s.bootstrap_bytes=0;
    }
    if (s.history.empty()) return;
    const auto repeats=s.mount->unconfirmed(true);
    if (repeats.empty()) return;
    auto names=s.learned;
    for (const auto& [name,bytes]:repeats) {
        const auto* e=s.mount->lookup(name);
        if (e && (e->kind=="mesh" || e->kind=="meta") && names.size()<4096 &&
            std::ranges::find(names,name)==names.end()) names.push_back(name);
    }
    if (names==s.learned) return;
    std::ranges::stable_sort(names,[&](const auto& a,const auto& b) {
        return s.mount->lookup(a)->size>s.mount->lookup(b)->size;
    });
    auto data=Json::to_msgpack(Json{{"build",s.mount->index().build},{"assets",names}});
    if (data.size()<=512U<<10) s.pending_history=std::move(data);
}

void ContentServices::attach_audio(AudioEngine* audio) {
    auto& s=*state_;
    if (audio && audio->initialized() && s.mount && !s.rules.is_null()) {
        for (const auto& chunk:s.rules.at("chunks")) {
            if (chunk.value("when","")!="before_play" || chunk.value("retain","")!="session") continue;
            for (const auto& item:chunk.at("items")) {
                if (item.value("section","")!="clip") continue;
                std::string error;
                if (!audio->pin_clip(item.at("path").get<std::string>(),error))
                    throw std::runtime_error("Pinned clip: "+error);
            }
        }
    }
}
void ContentServices::refresh() {
    auto& s=*state_;
    auto next=mounted_assets(s.root/"assets");
    if (!next || next==s.mount) return;
    auto rules=Json::from_msgpack(next->index().rules);
    for (const auto ticket:s.startup) State::release(&s,ticket);
    s.startup.clear();
    {
        std::lock_guard guard(s.mutex);
        s.mount=std::move(next);
        s.rules=std::move(rules);
        s.resolved.clear();
    }
    s.begin_play();
}
ContentServices::~ContentServices()=default;
} // namespace nane
