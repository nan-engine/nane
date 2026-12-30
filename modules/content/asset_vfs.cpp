#include "asset_vfs.hpp"
#include "binary_store.hpp"
#include "local_storage.hpp"
#include "ocean_shader.hpp"
#include <nlohmann/json.hpp>

#define XXH_INLINE_ALL
#include <xxhash.h>
#include <algorithm>
#include <cmath>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <list>
#include <deque>
#include <shared_mutex>
#include <unordered_set>
#include <unordered_map>
#include <fstream>
#include <mutex>
#include <set>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#endif

namespace nane {
namespace fs = std::filesystem;
namespace {
constexpr std::size_t max_index = 256U << 20;
constexpr std::uint64_t max_block = 1U << 20;
static_assert(std::endian::native == std::endian::little);
void require(bool ok, std::string_view message) {
    if (!ok) throw std::runtime_error(std::string(message));
}
struct Writer {
    AssetBytes bytes;
    template<std::unsigned_integral T> void word(T n) {
        const auto start = bytes.size();
        bytes.resize(start + sizeof n);
        std::memcpy(bytes.data()+start, &n, sizeof n);
    }
    void count(std::size_t n) {
        require(n <= max_index, "V2 table limit");
        word(static_cast<std::uint32_t>(n));
    }
    void text(std::string_view s) {
        count(s.size());
        bytes.insert(bytes.end(), s.begin(), s.end());
    }
};
struct Reader {
    std::span<const std::uint8_t> data;
    auto take(std::size_t n) {
        require(n <= data.size(), "Truncated V2 table");
        const auto view = data.first(n);
        data = data.subspan(n);
        return view;
    }
    template<std::unsigned_integral T> T word() {
        T n;
        std::memcpy(&n, take(sizeof n).data(), sizeof n);
        return n;
    }
    std::uint32_t count(std::size_t limit = 1'000'000U) {
        const auto n = word<std::uint32_t>();
        require(n <= limit, "V2 count limit exceeded");
        return n;
    }
    std::string text() {
        auto s = take(count(32767));
        return {s.begin(), s.end()};
    }
};
struct Volume {
    std::uint64_t length{};
#ifdef _WIN32
    struct Close { void operator()(void* h) const noexcept { CloseHandle(h); } };
    std::unique_ptr<void, Close> file;
    explicit Volume(const fs::path& path) {
        auto h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        require(h != INVALID_HANDLE_VALUE, "Cannot open content volume " + content_name(path));
        file.reset(h);
        LARGE_INTEGER size{};
        BY_HANDLE_FILE_INFORMATION info{};
        require(GetFileInformationByHandle(h, &info) && !(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                GetFileSizeEx(h, &size) && size.QuadPart >= 0, "Invalid content volume");
        length = static_cast<std::uint64_t>(size.QuadPart);
    }
    void read(std::uint64_t offset, std::span<std::uint8_t> dst) const {
        require(offset <= length && dst.size() <= length-offset && dst.size() <= MAXDWORD, "Invalid volume range");
        thread_local std::unique_ptr<void, Close> event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        require(bool(event), "Content I/O event");
        OVERLAPPED request{};
        request.hEvent = event.get();
        request.Offset = static_cast<DWORD>(offset);
        request.OffsetHigh = static_cast<DWORD>(offset >> 32);
        DWORD got{};
        if (!ReadFile(file.get(), dst.data(), static_cast<DWORD>(dst.size()), nullptr, &request) &&
            GetLastError() != ERROR_IO_PENDING) throw std::runtime_error("Content read failed");
        require(GetOverlappedResult(file.get(), &request, &got, TRUE) && got == dst.size(), "Incomplete content read");
    }
#else
    mutable std::mutex mutex;
    mutable std::ifstream file;
    explicit Volume(const fs::path& path) : length(fs::file_size(path)), file(path,std::ios::binary) {}
    void read(std::uint64_t offset, std::span<std::uint8_t> dst) const {
        std::lock_guard lock(mutex);
        file.seekg(offset);
        if (!file.read(reinterpret_cast<char*>(dst.data()),dst.size())) throw std::runtime_error("Content read failed");
    }
#endif
};
}
std::vector<std::uint32_t> read_shader_words(const fs::path& path,std::size_t limit) {
    // Use the same range reader as packed assets. MSVC filebuf can split a
    // single istream read into thousands of small reads for large SPIR-V.
    Volume file(path);
    require(file.length>=20 && file.length<=limit && file.length%4==0,"Invalid SPIR-V size: "+content_name(path));
    std::vector<std::uint32_t> words(file.length/4);
    file.read(0,{reinterpret_cast<std::uint8_t*>(words.data()),static_cast<std::size_t>(file.length)});
    return words;
}
std::string fold_asset_name(std::string_view name) {
#ifdef _WIN32
    const auto w = fs::path(std::u8string(name.begin(),name.end())).wstring();
    auto n = LCMapStringEx(LOCALE_NAME_INVARIANT,LCMAP_UPPERCASE,w.data(),static_cast<int>(w.size()),nullptr,0,nullptr,nullptr,0);
    require(n>0,"Invalid asset name");
    std::wstring out(n,L'\0');
    require(LCMapStringEx(LOCALE_NAME_INVARIANT,LCMAP_UPPERCASE,w.data(),static_cast<int>(w.size()),out.data(),n,nullptr,nullptr,0)==n,"Invalid asset name");
    return content_name(out);
#else
    return std::string(name);
#endif
}
std::string content_name(const fs::path& path) {
    auto s = path.generic_u8string();
    return {s.begin(), s.end()};
}
std::uint64_t asset_hash(std::span<const std::uint8_t> data) { return XXH3_64bits(data.data(), data.size()); }
std::uint64_t asset_key(std::string_view name) { return XXH3_64bits(name.data(), name.size()); }
std::uint32_t asset_crc(std::span<const std::uint8_t> data) {
    static constexpr auto table = [] {
        std::array<std::uint32_t,256> t{};
        for (std::uint32_t i=0; i<256; ++i) {
            auto c = i;
            for (int k=0; k<8; ++k) c = (c>>1) ^ ((c&1) ? 0x82f63b78U : 0U);
            t[i] = c;
        }
        return t;
    }();
    auto c = 0xffffffffU;
#if defined(_M_X64)
    static const bool accelerated=[] {
        int cpu[4]{};
        __cpuid(cpu,1);
        return (cpu[2] & (1<<20))!=0;
    }();
    if (accelerated) {
        std::uint64_t crc=c;
        while (data.size()>=8) {
            std::uint64_t word;
            std::memcpy(&word,data.data(),8);
            crc=_mm_crc32_u64(crc,word);
            data=data.subspan(8);
        }
        c=static_cast<std::uint32_t>(crc);
    }
#endif
    for (auto b : data) c = (c>>8) ^ table[(c^b)&255U];
    return ~c;
}
std::string content_volume_name(bool dev, std::uint32_t id) {
    auto digits = std::to_string(id);
    while (digits.size()<3) digits.insert(digits.begin(),'0');
    return (dev ? "ddc_" : "content_") + digits + (dev ? ".naneddc" : ".nanepak");
}
std::string ddc_volume_name(std::uint64_t epoch,std::uint32_t id) {
    auto name=content_volume_name(true,id);
    if (epoch) name.insert(4,std::to_string(epoch)+"_");
    return name;
}
bool binary_store(const fs::path& project) {
    return fs::is_directory(project/"assets/store.nane");
}
std::shared_ptr<AssetVfs> binary_view(const fs::path& assets) {
    const auto project=assets.parent_path();
    if (auto view=mounted_assets(assets)) {
        if (!view->index().binary) return {};
        if (auto pending=view->pending_edit.load()) return pending;
        return view;
    }
    return binary_store(project) ? AssetVfs::open(project,true) : nullptr;
}
std::string dev_volume_name(const fs::path& directory,std::uint64_t epoch,std::uint32_t id) {
    if (directory.filename()!="store.nane") return ddc_volume_name(epoch,id);
    return "data_"+std::to_string(epoch)+"_"+std::to_string(id)+".nanedata";
}
fs::path index_path(const fs::path& root, bool dev) {
    if (dev && binary_store(root)) return root/"assets/store.nane/catalog.naneidx";
    return root / (dev ? ".nane/cache/ddc/ddc_index.naneidx" : "assets/content.naneidx");
}
AssetBytes encode_index(const AssetIndex& index) {
    Writer w;
    w.text("NANEIDX2");
    w.word(index.generation);
    w.word(index.build);
    w.word(index.volumes);
    w.text(index.profile);
    w.count(index.rules.size());
    w.bytes.insert(w.bytes.end(),index.rules.begin(),index.rules.end());
    w.count(index.assets.size());
    for (const auto& [name,e] : index.assets) {
        w.word(asset_key(name)); w.text(name); w.text(e.kind);
        w.word(e.size); w.word(e.derived); w.word(e.hash); w.word(e.resident);
        w.count(e.dependencies.size());
        for (const auto& dep : e.dependencies) w.text(dep);
        w.count(e.sections.size());
        for (const auto& s : e.sections) {
            w.text(s.kind); w.word(s.number); w.word(s.offset); w.word(s.size);
        }
        w.count(e.blocks.size());
        for (const auto& b : e.blocks) {
            w.word(b.logical); w.word(b.offset); w.word(b.size); w.word(b.volume); w.word(b.crc);
        }
        require(w.bytes.size() < max_index-4, "V2 index capacity exceeded");
    }
    w.word(asset_crc(w.bytes));
    return std::move(w.bytes);
}
namespace {
// The journal is a compact transaction relative to the last checkpoint.
// Each publication replaces one file. Old journals are harmless once the
// checkpoint identity changes, even if a process dies between the two writes.
void replay(AssetBytes& base,const AssetBytes& log) {
    if (base.size()<24 || log.size()<40) return;
    Reader tail{std::span(log).last(4)};
    Reader r{std::span(log).first(log.size()-4)};
    if (asset_crc(r.data)!=tail.word<std::uint32_t>()) return;
    if (r.word<std::uint64_t>()!=0x324c4157454e414eULL || r.word<std::uint64_t>()!=asset_hash(base)) return;
    const auto generation=r.word<std::uint64_t>();
    const auto prefix=r.count(max_index),suffix=r.count(max_index),length=r.count(max_index);
    if (prefix>base.size()-24 || suffix>base.size()-24-prefix || length>max_index-24-prefix-suffix ||
        r.data.size()!=length+4) return;
    AssetBytes assembled;
    assembled.reserve(24+prefix+length+suffix);
    assembled.insert(assembled.end(),base.begin(),base.begin()+20+prefix);
    std::memcpy(assembled.data()+12,&generation,8);
    auto patch=r.take(length);
    assembled.insert(assembled.end(),patch.begin(),patch.end());
    assembled.insert(assembled.end(),base.end()-4-suffix,base.end()-4);
    assembled.insert(assembled.end(),r.data.begin(),r.data.end());
    base.swap(assembled);
}
}
struct RetainedRange::Blocks {
    std::mutex mutex;
    std::vector<bool> loaded;
    std::size_t first{};
};
RetainedRange::RetainedRange():blocks(std::make_unique<Blocks>()) {}
RetainedRange::~RetainedRange()=default;

namespace {
constexpr std::size_t layout_limit=65536;
constexpr std::uint64_t layout_magic=0x324f49454e414eULL;
bool io_flag(const char* name) noexcept {
#ifdef _WIN32
    char flag[2]{};
    return GetEnvironmentVariableA(name,flag,2)==1 && flag[0]=='1';
#else
    const auto value=std::getenv(name);
    return value && std::string_view(value)=="1";
#endif
}
fs::path layout_path(const fs::path& root,bool editor,bool create) {
    std::string error;
    return local_path(root,editor ? ".nane/cache/registry/startup_editor.bin" :
                                  ".nane/cache/registry/startup_game.bin",create,error);
}
std::vector<std::uint64_t> load_layout(const fs::path& root,bool editor,std::size_t& bytes_read) {
    AssetBytes data;
    std::string error;
    const auto path=layout_path(root,editor,false);
    if (path.empty() || !read_local_file(path,12+8*layout_limit,data,error)) return {};
    bytes_read=data.size();
    if (data.size()<20 || (data.size()-12)%8) return {};
    Reader tail{std::span(data).last(4)},payload{std::span(data).first(data.size()-4)};
    if (asset_crc(payload.data)!=tail.word<std::uint32_t>() || payload.word<std::uint64_t>()!=layout_magic) return {};
    std::vector<std::uint64_t> keys(payload.data.size()/8);
    std::memcpy(keys.data(),payload.data.data(),payload.data.size());
    return keys;
}
}
std::vector<std::uint64_t> startup_layout(const fs::path& root,bool editor) {
    std::size_t ignored{};
    return load_layout(root,editor,ignored);
}
std::uint64_t startup_block_key(const ContentEntry& entry,const AssetBlock& block) noexcept {
    const std::array<std::uint64_t,3> identity{entry.hash,block.logical,(block.size<<32)|block.crc};
    return XXH3_64bits(identity.data(),sizeof(identity)) & ~startup_reused;
}

struct AssetVfs::State {
    struct Page {
        std::mutex mutex;
        std::vector<AssetBlock> blocks;
        std::size_t size{},capacity{};
        std::unique_ptr<std::uint8_t[]> data;
        bool fetched{},pinned{};
        std::list<std::uint32_t>::iterator recency;
    };
    std::size_t batch_limit=4U<<20,cache_limit=160U<<20;
    std::vector<std::uint64_t> layout,record_keys;
    std::vector<std::uint32_t> order,page_ids;
    std::deque<Page> pages;
    std::list<std::uint32_t> lru;
    std::size_t resident{},peak{};
    std::atomic_bool batching{};
    bool recording{},editor{};
    std::shared_mutex batch_mutex;
    std::mutex pool_mutex;
    fs::path root;
    fs::path base;
    bool legacy{},vfs_only{};
    unsigned width{},height{};
    std::atomic_bool matched_extent{};
    std::uint64_t identity{};
    std::vector<std::unique_ptr<Volume>> volumes;
    using EntryIterator=decltype(AssetIndex::assets)::const_iterator;
    std::unordered_map<std::uint64_t,EntryIterator> names;
    std::atomic<std::uint64_t> opens{}, reads{}, bytes{}, index_bytes{}, failed{};
    std::atomic<std::uint64_t> repeated{},confirmed{},served{},cancelled{};
    struct Trace {
        std::uint64_t reads{},used{},startup_reads{},prior_reads{};
        std::uint32_t owner{UINT32_MAX};
        std::vector<std::pair<std::uint64_t,std::uint64_t>> intervals;
    };
    std::mutex trace_mutex,leases_mutex;
    bool frozen{};
    AssetTraffic startup,baseline;
    ChunkReport report;
    ChunkUse& chunk(std::uint32_t id) {
        return id<report.chunks.size() ? report.chunks[id] : report.unassigned;
    }
    std::vector<Trace> traces;
    std::map<const ContentEntry*,std::vector<std::weak_ptr<RetainedRange>>> leases;
    std::shared_ptr<RetainedRange> held(const ContentEntry& e,const AssetBlock& b,const std::uint8_t* target,std::uint64_t skip) {
        std::lock_guard guard(leases_mutex);
        auto list=leases.find(&e);
        if (list==leases.end()) return {};
        std::shared_ptr<RetainedRange> selected;
        for (auto& weak:list->second)
            if (auto live=weak.lock();live && live->offset<=b.logical &&
                live->offset+live->data.size()>=b.logical+b.size) {
                if (live->data.data()+(b.logical-live->offset)+skip==target) return live;
                if (!selected) selected=std::move(live);
            }
        return selected;
    }
    void read_raw(std::uint32_t volume, std::uint64_t offset, std::span<std::uint8_t> dst,
                  std::span<const AssetBlock> blocks,std::uint32_t initiator) {
        try {
            volumes.at(volume)->read(offset,dst);
        } catch (...) { ++failed; throw; }
        // Publish the result and all extents of this ReadFile together. A boundary
        // cannot fall between the byte counter and the corresponding block tags.
        std::lock_guard guard(trace_mutex);
        ++reads;
        bytes += dst.size();
        for (const auto& block:blocks) {
            auto& trace=traces.at(block.trace_index);
            if (recording && !trace.reads && order.size()<layout_limit && record_keys[block.trace_index])
                order.push_back(block.trace_index);
            if (!frozen) {
                const auto owner=initiator!=UINT32_MAX ? initiator : block.chunk;
                auto& use=chunk(owner);
                use.bytes+=block.size;
                if (trace.reads) use.repeated+=block.size;
                // Conservatively credit only the first copy of an extent per
                // window. A later consumer cannot move it to another chunk.
                if (trace.reads==trace.prior_reads) trace.owner=owner;
            }
            if (trace.reads++) repeated+=block.size;
        }
    }
    // The caller owns this page. Other pages may be in flight on different
    // loader threads. Never wait for another page while holding the pool lock.
    bool read_page(std::uint32_t id,std::uint32_t volume,std::uint64_t offset,std::span<std::uint8_t> dst) {
        auto& page=pages[id];
        const auto start=page.blocks.front().offset;
        require(volume==page.blocks.front().volume && offset>=start && dst.size()<=page.size &&
                offset-start<=page.size-dst.size(),"Invalid startup extent");
        std::lock_guard owner(page.mutex);
        if (page.data) {
            if (!page.pinned) {
                std::lock_guard pool(pool_mutex);
                lru.splice(lru.begin(),lru,page.recency);
            }
            served+=dst.size();
        } else {
            if (page.fetched) return false;
            // Full-sized rolling buffers are reused across the entire launch.
            page.capacity=(!page.pinned && page.size>batch_limit/2) ? batch_limit : page.size;
            std::unique_ptr<std::uint8_t[]> data;
            {
                std::lock_guard pool(pool_mutex);
                auto next=lru.end();
                while (resident+page.capacity>cache_limit) {
                    if (next==lru.begin()) return false;
                    auto& victim=pages[*--next];
                    std::unique_lock evict(victim.mutex,std::try_to_lock);
                    if (!evict) continue;
                    resident-=victim.capacity;
                    if (!data && victim.capacity==page.capacity) data=std::move(victim.data);
                    else victim.data.reset();
                    next=lru.erase(next);
                }
                resident+=page.capacity;
                peak=std::max(peak,resident);
            }
            try {
                if (!data) data=std::make_unique_for_overwrite<std::uint8_t[]>(page.capacity);
                read_raw(volume,start,{data.get(),page.size},page.blocks,UINT32_MAX);
                if (!page.pinned) {
                    std::lock_guard pool(pool_mutex);
                    lru.push_front(id);
                    page.recency=lru.begin();
                }
            } catch (...) {
                std::lock_guard pool(pool_mutex);
                resident-=page.capacity;
                throw;
            }
            page.data=std::move(data);
            page.fetched=true;
        }
        std::memcpy(dst.data(),page.data.get()+(offset-start),dst.size());
        return true;
    }
    void read(std::uint32_t volume,std::uint64_t offset,std::span<std::uint8_t> dst,
              std::span<const AssetBlock> blocks={},std::uint32_t initiator=UINT32_MAX) {
        if (blocks.empty() || !batching.load(std::memory_order_acquire))
            return read_raw(volume,offset,dst,blocks,initiator);
        // A pending ticket can finish while the first frame retires the cache.
        // Never hold the trace lock when entering this scope.
        std::shared_lock guard(batch_mutex);
        if (!batching.load(std::memory_order_relaxed)) {
            guard.unlock();
            return read_raw(volume,offset,dst,blocks,initiator);
        }
        while (!blocks.empty()) {
            const auto id=page_ids.at(blocks.front().trace_index);
            std::size_t count=1,size=blocks.front().size;
            while (count<blocks.size() && page_ids.at(blocks[count].trace_index)==id)
                size+=blocks[count++].size;
            if (id==UINT32_MAX || !read_page(id,volume,offset,dst.first(size))) {
                // A late consumer after eviction only pays for its own range.
                read_raw(volume,offset,dst.first(size),blocks.first(count),initiator);
            }
            dst=dst.subspan(size);
            blocks=blocks.subspan(count);
            offset+=size;
        }
    }
};
AssetVfs::AssetVfs() : state_(std::make_unique<State>()) {}
AssetVfs::~AssetVfs() = default;
void AssetVfs::begin_startup_io(bool editor) {
    auto& s=*state_;
    if (s.legacy || !s.cache_limit || io_flag("NANE_DISABLE_STARTUP_IO")) return;
    s.editor=editor;
    if (index_.development && !io_flag("NANE_TRAIN_STARTUP_IO")) {
        std::size_t size{};
        s.layout=load_layout(s.root,editor,size);
        if (s.layout.empty() && s.base.filename()=="store.nane") {
            const auto rules=nlohmann::json::from_msgpack(index_.rules);
            const auto key=editor ? "_startup_editor" : "_startup_io";
            if (rules.contains(key)) {
                require(rules.at(key).is_array() && rules.at(key).size()<=layout_limit,"Invalid embedded startup layout");
                s.layout=rules.at(key).get<std::vector<std::uint64_t>>();
            }
        }
        if (size) {
            ++s.reads;
            ++s.opens;
            s.bytes+=size;
            s.index_bytes+=size;
        }
    }
    if (s.layout.empty()) {
        if (!index_.development) return;
        std::lock_guard lock(s.trace_mutex);
        s.record_keys.resize(s.traces.size());
        s.order.reserve(std::min(layout_limit,s.traces.size()));
        for (const auto& [name,e]:index_.assets) if (e.kind!="clip")
            for (const auto& b:e.blocks) s.record_keys[b.trace_index]=startup_block_key(e,b);
        s.recording=true;
        return;
    }
    const std::unordered_set<std::uint64_t> selected(s.layout.begin(),s.layout.end());
    std::vector<AssetBlock> blocks;
    std::vector<bool> seen(s.traces.size()),hot(s.traces.size());
    std::uint64_t pinned{};
    for (const auto& [name,e]:index_.assets) if (e.kind!="clip")
        for (const auto& b:e.blocks) {
            const auto key=startup_block_key(e,b);
            const bool repeated=selected.contains(key|startup_reused);
            if (seen[b.trace_index] || (!repeated && !selected.contains(key))) continue;
            const auto rolling=std::max(s.batch_limit,s.cache_limit*2/5);
            if (repeated && pinned+b.size<=s.cache_limit-rolling) {
                hot[b.trace_index]=true;
                pinned+=b.size;
            }
            blocks.push_back(b);
            seen[b.trace_index]=true;
        }
    std::ranges::sort(blocks,{},[](const AssetBlock& b){return std::pair{b.volume,b.offset};});
    std::lock_guard guard(s.batch_mutex);
    s.page_ids.assign(s.traces.size(),UINT32_MAX);
    for (const auto& b:blocks) {
        if (s.pages.empty() || s.pages.back().pinned!=hot[b.trace_index] ||
            s.pages.back().blocks.front().volume!=b.volume ||
            s.pages.back().blocks.front().offset+s.pages.back().size!=b.offset ||
            s.pages.back().size+b.size>s.batch_limit) s.pages.emplace_back();
        auto& page=s.pages.back();
        page.pinned=hot[b.trace_index];
        page.blocks.push_back(b);
        page.size+=b.size;
        s.page_ids[b.trace_index]=static_cast<std::uint32_t>(s.pages.size()-1);
    }
    s.batching.store(true,std::memory_order_release);
}
void AssetVfs::finish_startup_io() {
    auto& s=*state_;
    std::vector<std::uint64_t> keys;
    {
        std::lock_guard guard(s.batch_mutex);
        s.batching.store(false,std::memory_order_release);
        if (io_flag("NANE_PROFILE_STARTUP"))
            std::fprintf(stderr,"Startup I/O reads=%llu bytes=%llu repeated=%llu pages=%zu peak=%zu\n",
                static_cast<unsigned long long>(s.reads.load()),static_cast<unsigned long long>(s.bytes.load()),
                static_cast<unsigned long long>(s.repeated.load()),s.pages.size(),s.peak);
        s.lru.clear();
        s.resident=0;
        // Repeated editor reads (including Play) share only immutable bytes
        // already requested during startup. Retire them with this generation.
        for (auto& page:s.pages) {
            if (s.editor && page.pinned && page.data) s.resident+=page.size;
            else {
                page.data.reset();
                for (const auto& block:page.blocks) s.page_ids[block.trace_index]=UINT32_MAX;
            }
        }
        if (s.resident) s.batching.store(true,std::memory_order_release);
        else {
            s.pages.clear();
            s.page_ids.clear();
        }
        s.layout.clear();
        std::lock_guard traces(s.trace_mutex);
        if (!s.recording) return;
        s.recording=false;
        keys.reserve(s.order.size());
        for (const auto i:s.order)
            if (s.traces[i].reads>1) keys.push_back(s.record_keys[i]|startup_reused);
        for (const auto i:s.order)
            if (s.traces[i].reads==1) keys.push_back(s.record_keys[i]);
        s.order.clear();
        s.record_keys.clear();
    }
    if (keys.empty()) return;
    Writer data;
    data.word(layout_magic);
    for (const auto key:keys) data.word(key);
    data.word(asset_crc(data.bytes));
    std::string error;
    const auto path=layout_path(s.root,s.editor,true);
    if (path.empty() || !atomic_local_write(path,std::as_bytes(std::span(data.bytes)),false,error))
        std::fprintf(stderr,"Cannot persist optional startup layout: %s\n",error.c_str());
}
std::uint64_t AssetVfs::content_identity() const noexcept { return state_->identity; }
void AssetVfs::select_startup_extent(unsigned width,unsigned height) noexcept {
    state_->matched_extent.store(width && height && state_->width==width && state_->height==height,std::memory_order_release);
}
bool AssetVfs::trace_enabled() const noexcept { return state_->matched_extent.load(std::memory_order_acquire); }
bool AssetVfs::requires_vfs_module() const noexcept { return state_->vfs_only; }
std::shared_ptr<AssetVfs> AssetVfs::open(const fs::path& root, bool dev) {
    if (!dev) return parse(root,false,{});
    // A concurrent compaction can retire the old filenames after we read the
    // checkpoint but before we acquire volume handles. Retry the whole snapshot.
    try { return parse(root,true,{}); }
    catch (const std::runtime_error&) { return parse(root,true,{}); }
}
std::shared_ptr<AssetVfs> AssetVfs::preview_dev(const fs::path& root,AssetBytes candidate) {
    require(!candidate.empty() && candidate.size()<=max_index,"Invalid candidate DDC size");
    return parse(root,true,std::move(candidate));
}
std::shared_ptr<AssetVfs> AssetVfs::preview(const fs::path& root,AssetBytes candidate) {
    require(!candidate.empty() && candidate.size()<=max_index,"Invalid candidate catalog size");
    return parse(root,false,std::move(candidate));
}
std::shared_ptr<AssetVfs> AssetVfs::parse(const fs::path& root,bool dev,AssetBytes bytes) {
    struct Owner : AssetVfs {};
    auto view = std::make_shared<Owner>();
    auto& state = *view->state_;
    auto& index = view->index_;
    index.development=dev;
    state.root=root;
    const auto file = index_path(root,dev);
    state.base = file.parent_path();
    index.binary=dev && state.base.filename()=="store.nane";
    const bool opening_store=index.binary && bytes.empty();
    std::string error;
    const bool replay_wal=dev && bytes.empty() && state.base.filename()!="store.nane";
    if (bytes.empty() && !read_local_file(file,max_index,bytes,error)) throw std::runtime_error(error);
    state.opens = state.reads = 1;
    state.bytes = state.index_bytes = bytes.size();
    if (replay_wal && fs::exists(state.base/"ddc_wal.log")) {
        AssetBytes log;
        if (!read_local_file(state.base/"ddc_wal.log",max_index,log,error)) throw std::runtime_error(error);
        ++state.opens;
        ++state.reads;
        state.bytes+=log.size();
        state.index_bytes+=log.size();
        replay(bytes,log);
    }
    require(bytes.size() >= 4, "Missing V2 index checksum");
    Reader r{std::span(bytes).first(bytes.size()-4)};
    Reader tail{std::span(bytes).last(4)};
    require(asset_crc(r.data) == tail.word<std::uint32_t>() && r.text() == "NANEIDX2", "Invalid V2 index or CRC32C");
    index.generation = r.word<std::uint64_t>();
    index.build = r.word<std::uint64_t>();
    index.volumes = r.count(64);
    index.profile = r.text();
    const auto rules = r.take(r.count(16U<<20));
    index.rules.assign(rules.begin(),rules.end());
    const auto settings=index.rules.empty() ? nlohmann::json::object() : nlohmann::json::from_msgpack(index.rules);
    state.vfs_only=settings.value("native_access","")=="vfs";
    if (settings.contains("profiles")) {
        const auto& profile=settings.at("profiles").at(index.profile);
        const auto cache=profile.value("startup_cache_mib",160ULL);
        const auto batch=profile.value("startup_read_mib",4ULL);
        require(cache<=512 && batch>=1 && batch<=16 && (!cache || cache>=batch),"Invalid startup I/O limits");
        state.batch_limit=batch<<20;
        state.cache_limit=cache<<20;
    }
    if (!dev && settings.contains("_startup_io")) {
        const auto& layout=settings.at("_startup_io");
        require(layout.is_array() && layout.size()<=layout_limit,"Invalid startup layout");
        state.layout=layout.get<std::vector<std::uint64_t>>();
    }
    const bool layered=settings.contains("_volumes");
    if (layered) require(!dev && settings.at("_volumes").is_array() &&
        settings.at("_volumes").size()==index.volumes,"Invalid layer table");
    std::set<std::pair<std::uint64_t,unsigned>> volume_keys;
    for (std::uint32_t id=0; id<index.volumes; ++id) {
        auto build=index.build;
        unsigned local_id=id;
        std::uint64_t layer=0;
        if (layered) {
            const auto& row=settings.at("_volumes").at(id);
            build=row.at("build").get<std::uint64_t>();
            layer=row.at("layer").get<std::uint64_t>();
            const auto local=row.at("id").get<std::uint64_t>();
            require(local<64 && volume_keys.emplace(layer,static_cast<unsigned>(local)).second,"Ambiguous volume");
            local_id=static_cast<unsigned>(local);
        }
        auto path=state.base/(dev ? dev_volume_name(state.base,settings.value("_segment_epoch",0ULL),local_id)
                                 : content_volume_name(false,local_id));
        if (layer) {
            path=local_path(state.base,"layers/"+std::to_string(layer)+"/"+content_volume_name(false,local_id),false,error);
            require(!path.empty(),"Invalid layer path: "+error);
        }
        state.volumes.emplace_back(std::make_unique<Volume>(path));
        ++state.opens;
        std::array<std::uint8_t,24> header{};
        state.read(id,0,header);
        Reader h{header};
        const auto magic = h.take(8);
        require(std::string(magic.begin(),magic.end()) == (dev ? "NANEDDC2" : "VCRPAK02") &&
                h.word<std::uint32_t>() == 2 && h.word<std::uint64_t>() == build &&
                h.word<std::uint32_t>() == local_id, "Content volume identity mismatch");
    }
    if (opening_store && settings.contains("_packages") && !settings.at("_packages").empty()) {
        // A package purge publishes the next generation before replacing files
        // at the same names. An opener straddling that switch must retry before
        // exposing an old index backed by an already sanitized volume.
        Volume current(file);
        std::array<std::uint8_t,28> header{}; // name, generation and build
        current.read(0,header);
        ++state.opens;
        ++state.reads;
        state.bytes+=header.size();
        state.index_bytes+=header.size();
        require(std::ranges::equal(header,std::span(bytes).first(header.size())),"Dev catalog changed during mount");
    }
    std::map<std::pair<std::uint32_t,std::uint64_t>,std::pair<std::uint32_t,AssetBlock>> physical;
    std::set<std::string> insensitive;
    for (auto left = r.count(); left; --left) {
        const auto key = r.word<std::uint64_t>();
        auto name = r.text();
        require(canonical_asset_name(name) && key == asset_key(name), "Invalid V2 path or key");
        require(insensitive.insert(fold_asset_name(name)).second,"Case-ambiguous V2 name");
        auto [it,added] = index.assets.try_emplace(name);
        require(added && state.names.emplace(key,it).second,"Duplicate V2 name or AssetKey");
        auto& e = it->second;
        e.kind = r.text();
        e.size = r.word<std::uint64_t>(); e.derived = r.word<std::uint64_t>();
        e.hash = r.word<std::uint64_t>(); e.resident = r.word<std::uint64_t>();
        for (auto n = r.count(); n; --n) e.dependencies.push_back(r.text());
        std::set<std::pair<std::string,std::uint32_t>> section_keys;
        std::uint64_t end=0;
        for (auto n = r.count(); n; --n) {
            AssetSection s{r.text(),r.word<std::uint32_t>(),r.word<std::uint64_t>(),r.word<std::uint64_t>()};
            require(s.offset <= e.size && s.size <= e.size-s.offset,"Invalid V2 section range");
            require(s.offset==end && !s.kind.empty() && section_keys.emplace(s.kind,s.number).second,
                    "Invalid or overlapping V2 section");
            end+=s.size;
            e.sections.emplace_back(std::move(s));
        }
        require(end==e.size,"Incomplete section table");
        std::uint64_t pos = 0;
        for (auto n = r.count(); n; --n) {
            AssetBlock b{r.word<std::uint64_t>(),r.word<std::uint64_t>(),r.word<std::uint64_t>(),
                         r.word<std::uint32_t>(),r.word<std::uint32_t>()};
            require(b.volume < index.volumes && b.logical == pos && b.size && b.size <= max_block &&
                    b.size <= e.size-pos && b.offset >= 24, "Invalid V2 block");
            const auto length = state.volumes[b.volume]->length;
            require(b.offset <= length && b.size <= length-b.offset, "Truncated V2 volume");
            auto [range,inserted]=physical.try_emplace({b.volume,b.offset},
                static_cast<std::uint32_t>(physical.size()),b);
            const auto& old=range->second.second;
            require(inserted || (old.size==b.size && old.crc==b.crc),"Inconsistent shared block");
            b.trace_index=range->second.first;
            pos += b.size;
            e.blocks.push_back(b);
        }
        require(pos == e.size, "Missing V2 blocks");
    }
    for (const auto& [name,e]:index.assets) {
        for (const auto& dep:e.dependencies)
            if (!index.assets.contains(dep)) throw std::runtime_error("Missing V2 dependency: "+name+" -> "+dep);
    }
    std::uint32_t last_volume=UINT32_MAX;
    std::uint64_t last_end{};
    for (const auto& [address,ext]:physical) {
        require(address.first!=last_volume || address.second>=last_end,"Overlapping V2 physical blocks");
        last_volume=address.first;
        last_end=address.second+ext.second.size;
    }
    state.traces.resize(physical.size());
    if (settings.contains("chunks")) {
        const auto& chunks=settings.at("chunks");
        require(chunks.is_array() && chunks.size()<UINT32_MAX-1U,"Invalid chunk list");
        std::set<std::string> unique;
        for (const auto& chunk:chunks) {
            const auto id=chunk.at("id").get<std::string>();
            require(!id.empty() && unique.insert(id).second && chunk.at("items").is_array(),"Invalid chunk identifier");
            const auto owner=static_cast<std::uint32_t>(state.report.chunks.size());
            state.report.chunks.push_back({id});
            for (const auto& item:chunk.at("items")) {
                const auto found=index.assets.find(item.at("path").get<std::string>());
                require(found!=index.assets.end(),"Missing chunk entry");
                auto& entry=found->second;
                const auto section=item.value("section","all");
                std::uint64_t begin=0,end=entry.size;
                if (section!="all" && !(section=="entry" && entry.kind=="scene")) {
                    const auto number=item.value("index",0U);
                    const auto part=std::ranges::find_if(entry.sections,[&](const auto& s) {
                        return s.kind==section && s.number==number;
                    });
                    require(part!=entry.sections.end(),"Missing chunk section");
                    begin=part->offset;
                    end=begin+part->size;
                }
                for (auto& block:entry.blocks) {
                    if (block.logical>=end || block.logical+block.size<=begin) continue;
                    if (block.chunk==UINT32_MAX && block.logical>=begin && block.logical+block.size<=end)
                        block.chunk=owner;
                    else if (block.chunk!=owner) block.chunk=UINT32_MAX-1U; // ambiguous without a ticket
                }
            }
        }
    }
    // Fingerprint data and interpretation, independent of volume offsets, generations and plan order.
    for (const auto& [name,entry]:index.assets)
        state.identity=std::rotl(state.identity,7)^asset_key(name)^entry.hash^std::rotl(entry.derived,17);
    if (!index.rules.empty()) {
        if (settings.contains("profiles")) {
            const auto& profile=settings.at("profiles").at(index.profile);
            if (profile.contains("startup_trace")) {
                const auto& plan=profile.at("startup_trace");
                require(plan.at("version")==1 && plan.at("texture_levels").is_object(),"Invalid startup trace");
                if (plan.at("content")==std::to_string(state.identity)) {
                    state.width=plan.at("width").get<unsigned>();
                    state.height=plan.at("height").get<unsigned>();
                    if (plan.contains("entry_eyes")) {
                        const auto& points=plan.at("entry_eyes");
                        require(points.is_array() && points.size()<=128,"Invalid entry camera list");
                        for (const auto& point:points) {
                            require(point.is_array() && point.size()==3,"Invalid entry camera");
                            const auto eye=point.get<std::array<float,3>>();
                            require(std::ranges::all_of(eye,[](float x){return std::isfinite(x);}),"Invalid entry coordinates");
                            index.entry_eyes.push_back(eye);
                        }
                    }
                    const auto& selections=plan.at("texture_levels");
                    const bool unseen=plan.value("defer_unseen",false);
                    if (plan.value("stream_geometry",false)) {
                        require(plan.at("model_levels").is_object(),"Invalid startup LOD table");
                        for (const auto& [name,levels]:plan.at("model_levels").items()) {
                            auto it=index.assets.find(name);
                            if (it==index.assets.end() || !name.ends_with(".naneasset.json")) continue;
                            require(levels.is_number_unsigned() && levels.get<std::uint64_t>()<64,"Invalid LOD usage mask");
                            const auto bits=levels.get<unsigned>();
                            if (!bits && unseen && settings.contains("_render_bounds") && settings.at("_render_bounds").contains(name)) {
                                const auto box=settings.at("_render_bounds").at(name).get<std::array<float,6>>();
                                require(std::ranges::all_of(box,[](float x){return std::isfinite(x);}) &&
                                        box[3]>0 && box[4]>0 && box[5]>0,"Invalid streaming bounds");
                                if (std::ranges::none_of(it->second.dependencies,[](const auto& dep){
                                    return dep.ends_with(".naneskin") || dep.ends_with(".nanemorph");
                                })) it->second.entry_bounds=box;
                            }
                            if (bits || unseen) it->second.entry_lod=std::min(5U,static_cast<unsigned>(std::countr_zero(bits)));
                        }
                    }
                    for (auto& [name,metadata]:index.assets) {
                        if (metadata.kind!="meta" || metadata.dependencies.empty() || !name.ends_with(".nanetexture.json")) continue;
                        auto it=selections.find(name);
                        if (it==selections.end() && metadata.dependencies.size()==2)
                            it=selections.find(metadata.dependencies[1]);
                        if (it==selections.end() || !it->is_number_unsigned() || it->get<std::uint64_t>()>=0x40000000ULL)
                            continue; // unknown footprint or dimension-sensitive displacement
                        const auto mask=it->get<unsigned>();
                        if (!mask && !unseen) continue;
                        auto& payload=index.assets.at(metadata.dependencies.front());
                        if (payload.kind!="texture") continue;
                        const auto level=static_cast<unsigned>(std::countr_zero(mask));
                        for (const auto& part:payload.sections) {
                            if ((part.kind=="mip" || part.kind=="tail") && part.number<=level && part.number<31 &&
                                part.offset>=72 && part.offset-72<=(16U<<20)) metadata.first_mip=part.number;
                        }
                        if (!metadata.first_mip) continue;
                        metadata.traced_mip=true;
                        if (!payload.detail) payload.detail=std::make_shared<std::atomic_uint>(0U);
                        metadata.detail=payload.detail;
                    }
                }
            }
            if (profile.contains("texture_first_mip")) {
                for (const auto& [name,first]:profile.at("texture_first_mip").items()) {
                    auto& metadata=index.assets.at(name);
                    const auto mip=first.get<unsigned>();
                    require(metadata.kind=="meta" && name.ends_with(".nanetexture.json") && !metadata.dependencies.empty() &&
                            first.is_number_unsigned() && mip<32,"Invalid texture profile selection");
                    auto& payload=index.assets.at(metadata.dependencies.front());
                    require(payload.kind=="texture" && std::ranges::any_of(payload.sections, [mip](const auto& section) {
                        return (section.kind=="mip" || section.kind=="tail") && section.number==mip;
                    }),"Texture section unavailable for "+name);
                    metadata.traced_mip=false;
                    metadata.first_mip=mip;
                    if (mip) {
                        if (!payload.detail) payload.detail=std::make_shared<std::atomic_uint>(0U);
                        metadata.detail=payload.detail;
                    }
                }
            }
        }
    }
    require(r.data.empty(), "Unexpected V2 index data");
    return view;
}

std::shared_ptr<AssetVfs> AssetVfs::legacy(const fs::path& assets) {
    struct Owner : AssetVfs {};
    auto view = std::make_shared<Owner>();
    auto& state = *view->state_;
    state.legacy = true;
    state.base = assets;
    auto& index = view->index_;
    if (!fs::is_directory(assets)) return view;
    index_v1(assets,index);
    if (!index.assets.empty()) state.volumes.emplace_back(std::make_unique<Volume>(assets / "content.nanepak"));
    for (const auto& file : fs::recursive_directory_iterator(assets)) {
        if (file.is_symlink() || !file.is_regular_file()) continue;
        const auto name = content_name(file.path().lexically_relative(assets));
        if (!canonical_asset_name(name) || name == "content.nanepak") continue;
        if (auto [it,added] = index.assets.try_emplace(name); added) {
            it->second.size = file.file_size();
            it->second.kind = "file";
            it->second.dependencies.push_back(name);
        }
    }
    return view;
}
const ContentEntry* AssetVfs::lookup(std::string_view name) const {
    if (!state_->legacy) {
        const auto i = state_->names.find(asset_key(name));
        if (i == state_->names.end() || i->second->first != name) return nullptr;
        return &i->second->second;
    }
    const auto it = index_.assets.find(name);
    return it == index_.assets.end() ? nullptr : &it->second;
}
AssetTraffic AssetVfs::traffic() const noexcept {
    return {state_->opens.load(),state_->reads.load(),state_->bytes.load(),state_->index_bytes.load(),state_->failed.load(),
            state_->repeated.load(),state_->confirmed.load(),state_->served.load(),state_->cancelled.load()};
}
void AssetVfs::cancelled(std::uint64_t bytes) const noexcept { state_->cancelled+=bytes; }
std::shared_ptr<RetainedRange> AssetVfs::retain(const ContentEntry& e,std::uint64_t off,std::uint64_t size) const {
    require(off<=e.size && size<=e.size-off,"Invalid retained range");
    auto lease=std::make_shared<RetainedRange>();
    lease->offset=off;
    lease->data.resize(size);
    if (state_->legacy || !size) return lease;
    const auto first=std::lower_bound(e.blocks.begin(),e.blocks.end(),off,
        [](const AssetBlock& b,auto start){return b.logical<start;});
    const auto end=std::lower_bound(first,e.blocks.end(),off+size,
        [](const AssetBlock& b,auto start){return b.logical<start;});
    require(first!=end && first->logical==off && (end-1)->logical+(end-1)->size==off+size,
            "Retained section must own complete blocks");
    lease->blocks->first=static_cast<std::size_t>(first-e.blocks.begin());
    lease->blocks->loaded.resize(static_cast<std::size_t>(end-first));
    std::lock_guard guard(state_->leases_mutex);
    auto& list=state_->leases[&e];
    std::erase_if(list,[](const auto& w){return w.expired();});
    list.emplace_back(lease);
    return lease;
}
AssetVfs::BlockUse AssetVfs::block_use(const ContentEntry& entry) const {
    BlockUse result;
    if (state_->legacy) return result;
    std::lock_guard guard(state_->trace_mutex);
    for (const auto& block:entry.blocks) {
        const auto& trace=state_->traces.at(block.trace_index);
        result.reads+=trace.reads;
        result.bytes+=trace.reads*block.size;
        result.confirmed+=trace.used;
    }
    return result;
}
AssetVfs::ChunkReport AssetVfs::profile_chunks() const {
    std::lock_guard guard(state_->trace_mutex);
    auto report=state_->report;
    auto bytes=report.unassigned.bytes;
    for (const auto& chunk:report.chunks) bytes+=chunk.bytes;
    const auto total=state_->frozen ? state_->startup.bytes : state_->bytes.load()-state_->baseline.bytes;
    require(bytes<=total,"Content coverage exceeds VFS bytes");
    report.overhead=total-bytes;
    return report;
}
void AssetVfs::complete_chunk(std::uint32_t id) const {
    if (id==UINT32_MAX) return;
    std::lock_guard guard(state_->trace_mutex);
    if (!state_->frozen && id<state_->report.chunks.size()) ++state_->report.chunks[id].completed;
}
void AssetVfs::begin_profile_window() {
    std::lock_guard guard(state_->trace_mutex);
    state_->frozen=false;
    state_->baseline=traffic();
    state_->report.unassigned={};
    for (auto& chunk:state_->report.chunks) chunk.bytes=chunk.confirmed=chunk.repeated=chunk.completed=0;
    for (auto& entry:state_->traces) {
        entry.prior_reads=entry.reads;
        entry.used=entry.startup_reads=0;
        entry.intervals.clear();
    }
}
void AssetVfs::freeze_startup() {
    std::lock_guard guard(state_->trace_mutex);
    if (state_->frozen) return;
    state_->startup=traffic();
    const auto& before=state_->baseline;
    auto& s=state_->startup;
    s.bytes-=before.bytes;
    s.reads-=before.reads;
    s.opens-=before.opens;
    s.index_bytes-=before.index_bytes;
    s.repeated-=before.repeated;
    s.cancelled-=before.cancelled;
    s.served_from_memory-=before.served_from_memory;
    s.failed-=before.failed;
    for (auto& entry:state_->traces) entry.startup_reads=entry.reads-entry.prior_reads;
    state_->frozen=true;
}
AssetTraffic AssetVfs::startup_traffic() const {
    std::lock_guard guard(state_->trace_mutex);
    auto totals=state_->startup;
    totals.confirmed=state_->confirmed.load()-state_->baseline.confirmed;
    return totals;
}
void AssetVfs::confirm(const ContentEntry& e,std::uint64_t off,std::uint64_t size,bool completed_draw) const {
    require(off<=e.size && size<=e.size-off,"Invalid consumption range");
    if (state_->legacy || !size) return;
    std::lock_guard guard(state_->trace_mutex);
    if (state_->frozen && !completed_draw) return;
    auto it=std::lower_bound(e.blocks.begin(),e.blocks.end(),off,[](const auto& b,auto pos) {
        return b.logical+b.size<=pos;
    });
    for (;it!=e.blocks.end();++it) {
        const auto& b=*it;
        if (b.logical>=off+size) break;
        if (b.logical+b.size<=off) continue;
        auto& trace=state_->traces.at(b.trace_index);
        if (!(state_->frozen ? trace.startup_reads : trace.reads-trace.prior_reads) || trace.used==b.size) continue;
        auto begin=std::max(b.logical,off)-b.logical,end=std::min(b.logical+b.size,off+size)-b.logical;
        const auto before=trace.used;
        std::erase_if(trace.intervals,[&](const auto& range) {
            if (range.second<begin || range.first>end) return false;
            begin=std::min(begin,range.first);end=std::max(end,range.second);
            trace.used-=range.second-range.first;
            return true;
        });
        trace.used+=end-begin;
        if (trace.used<b.size) trace.intervals.emplace_back(begin,end);
        state_->confirmed+=trace.used-before;
        state_->chunk(trace.owner).confirmed+=trace.used-before;
    }
}
std::map<std::string,std::uint64_t> AssetVfs::unconfirmed(bool repeats_only) const {
    std::map<std::string,std::uint64_t> out;
    std::lock_guard guard(state_->trace_mutex);
    std::set<std::uint32_t> seen;
    for (const auto& [name,e]:index_.assets)
        for (const auto& block:e.blocks) {
            if (block.trace_index==UINT32_MAX || !seen.insert(block.trace_index).second) continue;
            const auto& trace=state_->traces.at(block.trace_index);
            const auto reads=state_->frozen ? trace.startup_reads : trace.reads-trace.prior_reads;
            const auto unknown=repeats_only ? (reads && (trace.prior_reads || reads>1) ? (reads-(trace.prior_reads ? 0 : 1))*block.size : 0) : reads*block.size-trace.used;
            if (unknown) out[name]+=unknown;
        }
    return out;
}
void AssetVfs::read_range(const ContentEntry& e,std::uint64_t off,std::span<std::uint8_t> dst) const {
    read_for_chunk(e,off,dst,UINT32_MAX);
}
void AssetVfs::read_for_chunk(const ContentEntry& e,std::uint64_t off,std::span<std::uint8_t> dst,std::uint32_t owner) const {
    require(off <= e.size && dst.size() <= e.size-off, "Asset range out of bounds");
    if (dst.empty()) return;
    if (state_->legacy) {
        if (e.blocks.empty()) {
            std::string error;
            const auto path = local_path(state_->base,e.dependencies.at(0),false,error);
            if (path.empty()) throw std::runtime_error(error);
            Volume loose(path);
            ++state_->opens; ++state_->reads;
            loose.read(off,dst);
            state_->bytes += dst.size();
        } else state_->read(0,e.blocks.front().offset+off,dst);
        return;
    }
    auto it = std::lower_bound(e.blocks.begin(), e.blocks.end(), off,
        [](const AssetBlock& b, auto pos){return b.logical+b.size <= pos;});
    AssetBytes scratch;
    while (!dst.empty()) {
        require(it != e.blocks.end(), "Missing V2 block");
        const auto& b = *it++;
        const auto skip = off-b.logical;
        const auto size = std::min<std::size_t>(dst.size(),b.size-skip);
        auto verify_block=[&](const AssetBlock& block,std::span<const std::uint8_t> bytes) {
            if (asset_crc(bytes)!=block.crc) {
                ++state_->failed;
                throw std::runtime_error("V2 block CRC32C mismatch in "+content_name(state_->base)+
                    " volume "+std::to_string(block.volume)+" at "+std::to_string(block.offset));
            }
        };
        auto read=[&](std::span<std::uint8_t> bytes) {
            state_->read(b.volume,b.offset,bytes,{&b,1},owner);
            verify_block(b,bytes);
        };
        if (auto held=state_->held(e,b,dst.data(),skip)) {
            auto& blocks=*held->blocks;
            const auto index=static_cast<std::size_t>(it-e.blocks.begin()-1)-blocks.first;
            const auto range=std::span(held->data).subspan(b.logical-held->offset,b.size);
            {
                std::lock_guard guard(blocks.mutex);
                if (!blocks.loaded.at(index)) {
                    read(range);
                    blocks.loaded[index]=true;
                } else if (dst.data()!=range.data()+skip) state_->served+=size;
            }
            if (dst.data()!=range.data()+skip) std::memcpy(dst.data(),range.data()+skip,size);
        } else if (size==b.size) {
            // One syscall for already requested adjacent physical extents. Never cross a
            // populated lease or add gaps. Keep the original verification granularity.
            auto end=it;
            auto total=size;
            while (end!=e.blocks.end() && end->volume==b.volume && end->offset==b.offset+total &&
                   end->size<=std::min<std::size_t>(dst.size(),max_block)-total &&
                   !state_->held(e,*end,dst.data()+total,0)) {
                total+=end->size;
                ++end;
            }
            state_->read(b.volume,b.offset,dst.first(total),{it-1,end},owner);
            for (auto part=it-1;part!=end;++part)
                verify_block(*part,dst.subspan(part->logical-b.logical,part->size));
            it=end;
            off+=total;
            dst=dst.subspan(total);
            continue;
        } else {
            scratch.resize(b.size);
            read(scratch);
            std::memcpy(dst.data(),scratch.data()+skip,size);
        }
        off += size;
        dst = dst.subspan(size);
    }
}
AssetBytes AssetVfs::read_all(const ContentEntry& e, std::uint64_t limit) const {
    require(e.size <= limit, "Asset exceeds configured size limit");
    AssetBytes bytes(e.size);
    read_range(e,0,bytes);
    return bytes;
}
void AssetVfs::verify() const {
    AssetBytes buffer;
    for (const auto& [name,e] : index_.assets) {
        for (const auto& dep : e.dependencies) require(lookup(dep)!=nullptr, "Missing dependency: "+name+" -> "+dep);
        for (const auto& b : e.blocks) {
            buffer.resize(b.size);
            read_range(e,b.logical,buffer);
        }
    }
}
std::pair<std::shared_ptr<AssetVfs>, std::string> content_file(const fs::path& file) {
    for (auto base = file.parent_path(); !base.empty() && base != base.root_path(); base = base.parent_path()) {
        if (base.filename() != "assets") continue;
        if (auto mount = mounted_assets(base)) return {mount,content_name(file.lexically_relative(base))};
    }
    return {};
}
} // namespace nane
