#include "runtime_assets.hpp"
#include "scene_io.hpp"
#include "storage_build.hpp"
#include "local_storage.hpp"

#include <atomic>
#include <iostream>
#include <mutex>
#include <set>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nane {
#ifdef _WIN32
namespace {
struct Close { void operator()(void* file) const noexcept {CloseHandle(file);} };
using Handle=std::unique_ptr<void,Close>;
struct Watch final : DevUpdates {
    std::filesystem::path root;
    Handle directory,stop{CreateEventW(nullptr,TRUE,FALSE,nullptr)},ready{CreateEventW(nullptr,TRUE,FALSE,nullptr)};
    std::mutex lock;
    std::atomic<bool> pending{};
    std::shared_ptr<AssetVfs> replacement;
    std::string diagnostic,tracked;
    std::uint64_t baseline{},prepared_hash{};
    std::shared_ptr<SceneDocument> prepared;
    void track_scene(std::string key,std::uint64_t hash) override {
        std::lock_guard guard(lock);
        tracked=std::move(key);
        baseline=hash;
    }
    std::jthread worker;
    explicit Watch(const RuntimeAssetRoot& project):root(project.project_root) {
        auto handle=CreateFileW(root.c_str(),FILE_LIST_DIRECTORY,FILE_SHARE_READ|FILE_SHARE_DELETE|FILE_SHARE_WRITE,
            nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OVERLAPPED|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (handle==INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot watch project");
        directory.reset(handle);
        if (!stop || !ready) throw std::runtime_error("Project notification event failed");
        worker=std::jthread([this]{run();});
    }
    ~Watch() noexcept override {
        SetEvent(stop.get());
        if (worker.joinable()) worker.join();
    }
    void notify(std::shared_ptr<AssetVfs> view,std::string error) {
        std::string key;
        std::uint64_t previous{};
        {
            std::lock_guard guard(lock);
            key=tracked;
            previous=baseline;
        }
        std::shared_ptr<SceneDocument> candidate;
        const auto* entry=view && !key.empty() ? view->lookup(key) : nullptr;
        if (entry && entry->hash!=previous && entry->kind=="scene") {
            candidate=std::make_shared<SceneDocument>();
            if (!load_scene_entry(*view,*entry,*candidate,error)) candidate.reset();
        }
        std::lock_guard guard(lock);
        prepared=std::move(candidate);
        prepared_hash=entry ? entry->hash : 0;
        replacement=std::move(view);
        diagnostic=std::move(error);
        pending.store(true,std::memory_order_release);
    }
    std::shared_ptr<AssetVfs> take(std::string& error) override {
        if (!pending.load(std::memory_order_acquire)) return {};
        std::lock_guard guard(lock);
        pending.store(false,std::memory_order_relaxed);
        error=std::move(diagnostic);
        scene=std::move(prepared);
        scene_hash=prepared_hash;
        return std::move(replacement);
    }
    void run() noexcept try {
        alignas(FILE_NOTIFY_INFORMATION) std::array<std::byte,64*1024> buffer{};
        std::set<std::string> changes;
        bool published=false;
        std::string last_warning;
        std::uint64_t last_prepared{};
        bool rescan=true; // close the gap between initial mount and first subscription
        HANDLE events[]={stop.get(),ready.get()};
        for (;;) {
            OVERLAPPED io{};
            io.hEvent=ready.get();
            ResetEvent(ready.get());
            if (!ReadDirectoryChangesW(directory.get(),buffer.data(),static_cast<DWORD>(buffer.size()),TRUE,
                    FILE_NOTIFY_CHANGE_LAST_WRITE|FILE_NOTIFY_CHANGE_FILE_NAME|FILE_NOTIFY_CHANGE_DIR_NAME,
                    nullptr,&io,nullptr)) throw std::runtime_error("Cannot subscribe to project changes");
            DWORD bytes{};
            for (;;) {
                const auto wait=WaitForMultipleObjects(2,events,FALSE,rescan || published || !changes.empty() ? 90U : INFINITE);
                if (wait==WAIT_OBJECT_0+1) break;
                if (wait!=WAIT_TIMEOUT) {
                    CancelIoEx(directory.get(),&io);
                    GetOverlappedResult(directory.get(),&io,&bytes,TRUE);
                    return;
                }
                try {
                    if (published && !rescan && changes.empty()) {
                        published=false;
                        auto snapshot=AssetVfs::open(root,true);
                        if (snapshot->index().generation!=last_prepared) {
                            last_prepared=snapshot->index().generation;
                            notify(std::move(snapshot),{});
                        }
                        continue;
                    }
                    const std::vector<std::string> names(changes.begin(),changes.end());
                    std::string warning;
                    auto build=refresh_watched_catalog(root,rescan?std::span<const std::string>{}:std::span(names),warning);
                    if (warning!=last_warning) {
                        if (!warning.empty()) std::cerr<<"Dev warning: "<<warning<<'\n';
                        last_warning=std::move(warning);
                    }
                    last_prepared=build.generation;
                    auto active=mounted_assets(root/"assets");
                    if (!active || active->index().generation!=build.generation) {
                        auto next=AssetVfs::open(root,true);
                        std::cerr<<"Dev prepared generation "<<build.generation<<" converted "<<build.converted
                                 <<" hash bytes "<<build.hashed_bytes<<" written "<<build.written<<'\n';
                        notify(std::move(next),{});
                    }
                } catch (const StorageWriterBusy&) {
                    // Keep the pending input set across a concurrent build or compaction.
                    continue;
                } catch (const std::exception& error) {
                    notify({},error.what());
                }
                published=false;
                rescan=false;
                changes.clear();
            }
            if (!GetOverlappedResult(directory.get(),&io,&bytes,TRUE) || bytes==0) {
                rescan=true;
                continue;
            }
            for (std::size_t at=0;at<bytes;) {
                const auto* item=reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(buffer.data()+at);
                auto name=content_name(std::filesystem::path(std::wstring_view(item->FileName,item->FileNameLength/2)));
                if (name=="assets/store.nane/catalog.naneidx") published=true;
                else if (name.starts_with("assets/") &&
                    !(name.starts_with("assets/store.nane/") && name.ends_with(".nanedata")) &&
                    !name.ends_with(".tmp") && !name.ends_with(".writing") && !name.ends_with(".bak") &&
                    !(name.starts_with("assets/saves/") && name.ends_with(".nanesave.json"))) {
                    if (changes.size()<4096) changes.insert(name.substr(7));
                    else rescan=true;
                } else if (name=="pack_rules.json" || name=="ship_files.json" || name=="project.naneproject.json") rescan=true;
                else if (name==".nane/cache/ddc/ddc_index.naneidx" || name==".nane/cache/ddc/ddc_wal.log") published=true;
                if (!item->NextEntryOffset) break;
                at+=item->NextEntryOffset;
            }
        }
    } catch(const std::exception& error) {notify({},error.what());}
};
}
#endif
std::unique_ptr<DevUpdates> observe_dev_assets(const RuntimeAssetRoot& root) {
#ifdef _WIN32
    if (root.development) return std::make_unique<Watch>(root);
#endif
    return {};
}
} // namespace nane
