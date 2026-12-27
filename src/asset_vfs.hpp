#pragma once
#include <atomic>
#include <array>
#include <optional>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace nane {
using AssetBytes = std::vector<std::uint8_t>;
struct AssetBlock {
    std::uint64_t logical{}, offset{}, size{};
    std::uint32_t volume{}, crc{};
    std::uint32_t chunk{UINT32_MAX}; // unique section owner for direct requests only
    std::uint32_t trace_index{UINT32_MAX}; // runtime only, shared by aliases of the same disk extent
};
struct AssetSection {
    std::string kind;
    std::uint32_t number{};
    std::uint64_t offset{}, size{};
};
struct ContentEntry {
    std::string kind;
    std::uint64_t size{}, derived{}, hash{}, resident{};
    std::optional<std::array<float,6>> entry_bounds;
    unsigned entry_lod{}; // optional renderer bootstrap, normal SDK reads remain complete
    bool traced_mip{};
    unsigned first_mip{}; // runtime profile selection, never serialized into the block table
    // Shared by the active mount, SDK requests and its renderer. The flag only ranks demand.
    std::shared_ptr<std::atomic_uint> detail;
    std::vector<AssetBlock> blocks;
    std::vector<AssetSection> sections;
    std::vector<std::string> dependencies;
};
struct AssetIndex {
    std::uint64_t generation{}, build{};
    std::uint32_t volumes{};
    bool development{}; // mount policy, excluded from the wire format
    bool binary{}; // persistent editable store, excluded from the wire format
    std::string profile{"desktop"};
    AssetBytes rules;
    std::vector<std::array<float,3>> entry_eyes; // validated, derived from rules at mount
    std::map<std::string, ContentEntry, std::less<>> assets;
};
struct AssetTraffic {
    std::uint64_t opens{}, reads{}, bytes{}, index_bytes{}, failed{};
    std::uint64_t repeated{}, confirmed{}, served_from_memory{}, cancelled{};
};
std::uint64_t asset_hash(std::span<const std::uint8_t> data);
std::uint64_t asset_key(std::string_view name);
std::uint32_t asset_crc(std::span<const std::uint8_t> data);
std::string content_volume_name(bool dev, std::uint32_t id);
std::string ddc_volume_name(std::uint64_t epoch, std::uint32_t id);
std::string dev_volume_name(const std::filesystem::path& directory, std::uint64_t epoch, std::uint32_t id);
AssetBytes encode_index(const AssetIndex& index);
std::filesystem::path index_path(const std::filesystem::path& root, bool dev);
// Layout hints use content identity, never a volume number or an unchecked offset.
inline constexpr std::uint64_t startup_reused=1ULL<<63;
std::uint64_t startup_block_key(const ContentEntry&,const AssetBlock&) noexcept;
std::vector<std::uint64_t> startup_layout(const std::filesystem::path& project,bool editor);

// A stream, ticket or decoder retains its mount until its last pending operation returns.
struct RetainedRange {
    std::uint64_t offset{};
    AssetBytes data;
    struct Blocks;
    std::unique_ptr<Blocks> blocks;
    RetainedRange();
    ~RetainedRange();
};
class AssetVfs {
public:
    static std::shared_ptr<AssetVfs> open(const std::filesystem::path& root, bool dev);
    static std::shared_ptr<AssetVfs> preview(const std::filesystem::path& root, AssetBytes candidate);
    static std::shared_ptr<AssetVfs> preview_dev(const std::filesystem::path& root, AssetBytes candidate);
    static std::shared_ptr<AssetVfs> legacy(const std::filesystem::path& assets);
    ~AssetVfs();
    AssetVfs(const AssetVfs&) = delete;
    AssetVfs& operator=(const AssetVfs&) = delete;
    const ContentEntry* lookup(std::string_view name) const;
    bool requires_vfs_module() const noexcept;
    std::uint64_t content_identity() const noexcept;
    void select_startup_extent(unsigned width,unsigned height) noexcept;
    void begin_startup_io(bool editor);
    void finish_startup_io();
    bool trace_enabled() const noexcept;
    const AssetIndex& index() const noexcept { return index_; }
    // A save can precede the editor's frame-boundary mount switch. Only
    // authoring reads see that newer snapshot until the watcher picks it up.
    std::atomic<std::shared_ptr<AssetVfs>> pending_edit;
    AssetTraffic traffic() const noexcept;
    // Per-extent attribution for a specific asset. Coalesced requests may contain several blocks.
    struct BlockUse { std::uint64_t reads{},bytes{},confirmed{}; };
    BlockUse block_use(const ContentEntry& entry) const;
    std::shared_ptr<RetainedRange> retain(const ContentEntry&,std::uint64_t offset,std::uint64_t length) const;
    void confirm(const ContentEntry&,std::uint64_t offset,std::uint64_t length,bool completed_draw=false) const;
    struct ChunkUse {
        std::string id;
        std::uint64_t bytes{},confirmed{},repeated{},completed{};
    };
    struct ChunkReport {
        std::vector<ChunkUse> chunks;
        ChunkUse unassigned;
        std::uint64_t overhead{};
    };
    ChunkReport profile_chunks() const;
    void complete_chunk(std::uint32_t id) const;
    void begin_profile_window();
    void freeze_startup();
    AssetTraffic startup_traffic() const;
    std::map<std::string,std::uint64_t> unconfirmed(bool repeats_only=false) const;
    void cancelled(std::uint64_t bytes) const noexcept;
    void read_range(const ContentEntry& entry, std::uint64_t offset, std::span<std::uint8_t> dst) const;
    void read_for_chunk(const ContentEntry&,std::uint64_t,std::span<std::uint8_t>,std::uint32_t) const;
    AssetBytes read_all(const ContentEntry& entry, std::uint64_t limit) const;
    void verify() const;
private:
    static std::shared_ptr<AssetVfs> parse(const std::filesystem::path&,bool,AssetBytes);
    AssetVfs();
    struct State;
    std::unique_ptr<State> state_;
    AssetIndex index_;
};
// A cooker reads authored files even if this process also hosts a runtime
// snapshot. Scope is confined to the cook thread and never changes readers.
struct AuthoringReads {
    AuthoringReads() noexcept;
    ~AuthoringReads() noexcept;
    AuthoringReads(const AuthoringReads&)=delete;
    AuthoringReads& operator=(const AuthoringReads&)=delete;
};
void index_v1(const std::filesystem::path& root, AssetIndex& index);
std::shared_ptr<AssetVfs> mounted_assets(const std::filesystem::path& assets);
void publish_assets(const std::filesystem::path& assets, const std::shared_ptr<AssetVfs>& view);
std::string fold_asset_name(std::string_view name);
std::string content_name(const std::filesystem::path& path);
std::pair<std::shared_ptr<AssetVfs>, std::string> content_file(const std::filesystem::path& file);
} // namespace nane
