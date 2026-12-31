#include "asset_browser.hpp"
#include "asset_vfs.hpp"
#include "audio_engine.hpp"
#include "binary_store.hpp"
#include "dev_asset_tree.hpp"
#include "content_services.hpp"
#include "cooked_audio_asset.hpp"
#include "cooked_texture_asset.hpp"
#include "game_overlay.hpp"
#include "gameplay_framework.hpp"
#include "local_storage.hpp"
#include "prefab_io.hpp"
#include "project_system.hpp"
#include "scene_io.hpp"
#include "scene_uuid.hpp"
#include "storage_build.hpp"
#include "studio_asset_publication.hpp"
#include "prepared_collision.hpp"
#include "prepared_topology.hpp"
#include "sublevel_streaming.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <thread>
#include <cstdlib>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {
using namespace nane;
namespace fs=std::filesystem;
using Json=nlohmann::json;
void require(bool ok,const std::string& what) {
    if (!ok) throw std::runtime_error(std::string(what));
}
struct Sandbox {
    fs::path root=fs::temp_directory_path()/("nane-storage-"+format_scene_uuid(generate_scene_uuid()));
    Sandbox() { require(fs::create_directory(root),"Create sandbox"); }
    ~Sandbox() noexcept {
        std::error_code error;
        fs::remove_all(root,error);
        if (error) std::cerr<<"Cannot clean "<<root<<": "<<error.message()<<'\n';
    }
};
void wave(const fs::path& path,std::uint32_t samples) {
    std::ofstream file(path,std::ios::binary);
    file.exceptions(std::ios::badbit|std::ios::failbit);
    auto word=[&](auto x){file.write(reinterpret_cast<const char*>(&x),sizeof x);};
    file<<"RIFF"; word(36U+2*samples); file<<"WAVEfmt "; word(16U);
    word(std::uint16_t{1}); word(std::uint16_t{1}); word(48000U); word(96000U);
    word(std::uint16_t{2}); word(std::uint16_t{16}); file<<"data"; word(2*samples);
    for (std::uint32_t i=0;i<samples;++i) word(static_cast<std::int16_t>((i%96<48)?8192:-8192));
}
void check_slot(const fs::path& root) {
    const std::string name="saves/slot.nanesave.json";
    const auto legacy=root/"assets"/name;
    fs::create_directories(legacy.parent_path());
    std::string error;
    GameStateSnapshot state{};
    require(save_game_state_file(legacy,state,error),error);
    require(readable_save(root,name,error)==legacy,"V1 slot not found");
    require(!fs::exists(root/"saved"),"Read changed the project");
    const auto current=save_path(root,name,error);
    require(!current.empty() && save_path(root,"../escape",error).empty(),"Slot escape");
    require(save_game_state_file(current,state,error),error);
    SlotRevision a,b;
    require(load_game_state_file(current,state,error,16U<<20,&a),error);
    require(load_game_state_file(current,state,error,16U<<20,&b),error);
    const std::string corrupt="broken";
    require(atomic_local_write(current,std::as_bytes(std::span(corrupt)),true,error,&a),error);
    require(!save_game_state_file(current,state,error,&b),"Stale writer overwrote new data");
    require(readable_save(root,name,error)==current && !load_game_state_file(current,state,error),
            "Corruption hidden by legacy slot");
    auto backup=current;
    backup+=".bak";
    require(load_game_state_file(backup,state,error),error);
    fs::remove(current);
}
void check_audio(const fs::path& game,const AssetVfs& mount) {
    constexpr auto pcm_header_bytes = 32U;
    constexpr auto pcm_frames = 12266U;
    constexpr auto pcm_bytes = pcm_frames * sizeof(float);
    constexpr auto clip_bytes = pcm_header_bytes + pcm_bytes;
    std::string error;
    AudioEngine engine;
    require(engine.initialize({.asset_root=game/"assets",.enable_hardware_output=false},error),error);
    const auto cold=mount.traffic();
    ContentServices host(game,&engine);
    const auto start=mount.traffic();
    require(start.bytes-cold.bytes==clip_bytes+7 && start.served_from_memory>=clip_bytes,
            "before_play did not share the preload with the audio decoder");
    require(mount.read_all(*mount.lookup("config/data.json"),100).size()==7 &&
        mount.traffic().reads==start.reads,"Discarded automatic startup chunk");
    std::array<float,512> samples{};
    std::vector<float> full(pcm_frames*2),reference;
    float weakest=1;
    for (std::size_t i=0;i<1000;++i) {
        const auto voice=engine.play_asset("audio/short.wav",{},error);
        require(bool(voice),error);
        engine.render_frames_for_test(full);
        if (reference.empty()) reference=full;
        require(full==reference && full[80]>.1F && full[160]<-.1F && std::abs(full.back())>.1F,
            "Decoded clip differs, is silent, truncated or has incorrect polarity");
        float peak=0;
        for (float sample:full) {
            require(std::isfinite(sample),"Non-finite PCM");
            peak=std::max(peak,std::abs(sample));
        }
        weakest=std::min(weakest,peak);
        engine.stop_voice(voice,0.F);
        engine.render_frames_for_test(samples);
        engine.update(.01F);
    }
    engine.confirm_playback();
    auto end=mount.traffic();
    require(end.confirmed-start.confirmed==pcm_bytes,"Missing PCM consumption or counted header");
    std::cout<<"PCM plays=1000 peak_min="<<weakest<<" reads="<<end.reads-start.reads
             <<" bytes="<<end.bytes-start.bytes<<'\n';
    require(weakest>.001F && end.reads==start.reads && end.opens==start.opens,"Pinned PCM invariant");
    VoicePlaybackSample clip_sample{},stream_sample{};
    require(bool(engine.play_probe("audio/short.wav",false,error)),error);
    engine.render_frames_for_test(full);
    engine.render_frames_for_test(samples);
    require(engine.take_probe(clip_sample) && clip_sample.frames==pcm_frames && clip_sample.peak>0 &&
        !clip_sample.streaming && !clip_sample.invalid,"Resident mixer probe");
    require(bool(engine.play_probe("audio/short.wav",true,error)),error);
    for (unsigned i=0;i<50;++i) {
        engine.pump_streams_sync_for_test();
        engine.render_frames_for_test(samples);
    }
    require(engine.take_probe(stream_sample) && stream_sample.streaming && !stream_sample.starved &&
        stream_sample.frames==clip_sample.frames && stream_sample.pcm_hash==clip_sample.pcm_hash,
        "Stream lost the last interpolation endpoint or changed PCM");
    engine.update(.01F);
    end=mount.traffic();
    AudioStreamReader stream;
    require(stream.open(game/"assets","audio/stream.wav",48000,error),error);
    bool eof=false;
    require(stream.read_stereo_frames(samples,false,eof)==256 && !eof,"Stream start");
    const auto initial=samples;
    for (int i=0;i<600;++i) require(stream.read_stereo_frames(samples,false,eof)==256 && !eof,"Stream data");
    require(stream.seek_to_start() && stream.read_stereo_frames(samples,false,eof)==256 && initial==samples,"Seek PCM");
    stream.close();
    std::cout<<"stream reads="<<mount.traffic().reads-end.reads<<" bytes="<<mount.traffic().bytes-end.bytes<<'\n';
    require(!stream.is_open(),"Stream still open");
    constexpr auto block_count=(pcm_header_bytes + 601U * 256U * sizeof(float) + 65535U) / 65536U;
    require(mount.traffic().bytes-end.bytes<=block_count*65536 && mount.traffic().reads-end.reads<=block_count,
            "Repeated decoder header or overread");
    CookedAudioAsset resampled;
    require(load_cooked_audio_asset(game/"assets","audio/short.wav",resampled,error,24000),error);
    require(resampled.channels==1 && resampled.frame_count==pcm_frames/2,"Resampled PCM frame count");
    require(stream.open(game/"assets","audio/short.wav",24000,error),error);
    require(stream.read_stereo_frames(samples,false,eof)==256 && !eof,"Resampled stream start");
    for (std::size_t i=0;i<256;++i)
        require(samples[i*2]==resampled.samples[i] && samples[i*2+1]==samples[i*2],"Resampled stream changed PCM");
    const auto first_resampled=samples;
    require(stream.seek_to_start() && stream.read_stereo_frames(samples,false,eof)==256 &&
        first_resampled==samples,"Resampled stream rewind");
    stream.close();
    auto& api=*static_cast<const NaneVfsV1*>(host.tables[0].table);
    NaneAssetRef ref{};
    std::uint64_t size{},first{},second{};
    require(api.resolve(api.context,"audio/short.wav",&ref,&size)==NANE_IO_OK && size==clip_bytes,"SDK resolve");
    require(api.read_range(api.context,ref,size,&weakest,1)==NANE_IO_RANGE,"Past EOF");
    NaneAssetRef long_sound{};
    NaneSectionInfo part{};
    const char* found_name=nullptr;
    std::uint64_t token{},stream_size{},got{};
    std::array<unsigned char,32> window{};
    require(api.next_asset(api.context,"audio/",nullptr,&found_name)==NANE_IO_OK && std::string_view(found_name).starts_with("audio/") &&
        api.resolve(api.context,"audio/stream.wav",&long_sound,&stream_size)==NANE_IO_OK &&
        api.section(api.context,long_sound,0,&part)==NANE_IO_OK && part.length==stream_size &&
        api.open_stream(api.context,long_sound,"clip",0,&token,&stream_size)==NANE_IO_OK,"SDK section stream");
    const auto stream_start=mount.traffic();
    constexpr float first_sample=.25F;
    for (auto i=0U;i<100U;++i)
        require(api.seek(api.context,token,pcm_header_bytes)==NANE_IO_OK &&
                api.read_stream(api.context,token,window.data(),window.size(),&got)==NANE_IO_OK &&
                got==window.size() && std::memcmp(window.data(),&first_sample,sizeof(float))==0,"SDK repeated seek");
    require(mount.traffic().reads==stream_start.reads+1 && api.seek(api.context,token,stream_size+1)==NANE_IO_RANGE,"SDK stream window");
    api.close_stream(api.context,token);
    require(api.seek(api.context,token,0)==NANE_IO_CANCELLED,"Stale stream");
    const auto before=mount.traffic();
    require(api.request(api.context,ref,"clip",0,NANE_PREFETCH,0,&first)==NANE_IO_OK,"SDK enqueue");
    require(api.activate(api.context,"sounds",0,&second)==NANE_IO_OK,"SDK activation");
    api.release(api.context,first);
    require(api.poll(api.context,first,nullptr,nullptr)==NANE_IO_CANCELLED,"Cancelled ticket live");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    const void* data{};
    NaneIoResult result{};
    while ((result=api.poll(api.context,second,&data,&size))==NANE_IO_PENDING &&
           std::chrono::steady_clock::now()<deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(result==NANE_IO_OK && data && size==clip_bytes && std::memcmp(data,"NANEPCM1",8)==0,"Shared PCM ticket");
    api.release(api.context,second);
    require(mount.traffic().bytes==before.bytes,"Session I/O duplicated");
    std::uint64_t prefetch{};
    require(api.activate(api.context,"next",0,&prefetch)==NANE_IO_OK,"Prefetch");
    require(api.reprioritize(api.context,prefetch,NANE_REQUIRED,1)==NANE_IO_OK,"Promote");
    const auto prefetch_end=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while ((result=api.poll(api.context,prefetch,&data,&size))==NANE_IO_PENDING &&
           std::chrono::steady_clock::now()<prefetch_end) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    require(result==NANE_IO_OK,"Prefetch failed");
    auto primed=mount.traffic();
    SceneDocument scene;
    require(load_scene_file(game/"assets/scenes/editor_scene.json",scene,error),error);
    require(mount.traffic().reads==primed.reads,"Loader reread prefetched scene");
    api.release(api.context,prefetch);
    require(load_scene_file(game/"assets/scenes/editor_scene.json",scene,error) &&
            mount.traffic().reads>primed.reads,"Evictable data failed to release");
    auto streaming=std::make_unique<SublevelStreaming>();
    std::array<SublevelReference,1> levels{{{"scenes/editor_scene.json",{},10.F}}};
    streaming->configure(game/"assets",levels);
    NaneServices services{&api,[](const void* io,const char* name,std::uint32_t version,std::uint32_t bytes)->const void* {
        return std::string_view(name)=="nane.vfs" && version==1 && bytes<=sizeof(NaneVfsV1)?io:nullptr;
    },nullptr};
    streaming->bind_services(services);
    SceneDocument world;
    const auto base_count=world.size();
    for (unsigned round=0;round<3;++round) {
        const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        error.clear();
        while (!streaming->update(world,{},error) && std::chrono::steady_clock::now()<limit) {
            require(error.empty(),error);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        require(world.size()>base_count,"Sublevel attach");
        require(streaming->update(world,{1000,0,0},error) && world.size()==base_count,"Sublevel detach");
        const auto pinned=mount.traffic();
        const auto handle=engine.play_asset("audio/short.wav",{},error);
        require(bool(handle),error);
        engine.render_frames_for_test(samples);
        engine.stop_voice(handle,0.F);
        require(pinned.reads==mount.traffic().reads,"Session clip evicted on level switch");
    }
    streaming->stop();
    require(api.request(api.context,ref,"bad",0,NANE_VISIBLE,0,&first)==NANE_IO_NOT_FOUND,"Unknown section");
    NaneAssetRef a{},b{};
    require(api.resolve(api.context,"audio/stream.wav",&a,&size)==NANE_IO_OK &&
            api.resolve(api.context,"audio/another.wav",&b,&size)==NANE_IO_OK,"Pressure records");
    require(api.request(api.context,a,"all",0,NANE_PREFETCH,0,&first)==NANE_IO_OK,"Budget admission");
    require(api.request(api.context,b,"all",0,NANE_BACKGROUND,0,&second)==NANE_IO_FULL,"Budget exceeded");
    require(api.request(api.context,ref,"all",0,NANE_REQUIRED,0,&second)==NANE_IO_OK,"Lost pinned reservation");
    api.release(api.context,first);
    api.release(api.context,second);
    const auto clip_repeats=[&] {
        const auto repeats=mount.unconfirmed(true);
        const auto it=repeats.find("audio/short.wav");
        return it==repeats.end()?std::uint64_t{}:it->second;
    };
    const auto post_pressure=clip_repeats();
    auto replay=engine.play_asset("audio/short.wav",{},error);
    require(bool(replay),error);
    engine.render_frames_for_test(full);
    require(full==reference,"Pinned PCM changed under pressure");
    require(post_pressure==clip_repeats(),"Pinned clip reread under pressure");
    auto& storage=*static_cast<const NaneStorageV1*>(host.tables[1].table);
    require(storage.replace(storage.context,NANE_SETTINGS,"../test",&size,8)==NANE_IO_RANGE,"SDK path escape");
    require(storage.replace(storage.context,NANE_SETTINGS,"test",&size,8)==NANE_IO_OK,"SDK settings write");
    std::uint64_t value{},length{};
    require(storage.read(storage.context,NANE_SETTINGS,"test",&value,8,&length)==NANE_IO_OK &&
        length==8 && value==size,"SDK settings read");
}
void check_migration(const fs::path& root) {
    std::string error;
    ProjectManifest manifest;
    manifest.name="Crash test";
    fs::create_directories(root/"assets/scenes");
    const auto file=root/project_manifest_filename;
    require(save_project_manifest(manifest,file,error),error);
    auto scene=SceneDocument::make_default();
    require(save_scene_file(scene,root/"assets"/manifest.startup_scene,error),error);
    check_slot(root);
}
#ifdef _WIN32
fs::path test_executable() {
    std::wstring path(32768,L'\0');
    auto length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
    require(length && length<path.size(),"Test executable path");
    path.resize(length);
    return path;
}
DWORD storage_child(const fs::path& path,const fs::path& project,std::wstring command) {
    STARTUPINFOW start{};
    start.cb=sizeof(start);
    PROCESS_INFORMATION info{};
    require(CreateProcessW(path.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,
        nullptr,project.c_str(),&start,&info)!=0,"Cannot launch storage child");
    struct Close {void operator()(void* h) const noexcept {CloseHandle(h);}};
    std::unique_ptr<void,Close> thread(info.hThread),process(info.hProcess);
    if (WaitForSingleObject(process.get(),60000)!=WAIT_OBJECT_0) {
        TerminateProcess(process.get(),1);
        WaitForSingleObject(process.get(),5000);
        throw std::runtime_error("Storage child timeout");
    }
    DWORD code{};
    require(GetExitCodeProcess(process.get(),&code)!=0,"Read child exit code");
    return code;
}
void interrupt_migration(const fs::path& project,std::string_view stage) {
    const auto code=storage_child(test_executable(),project,L"child --crash "+std::wstring(stage.begin(),stage.end()));
    require(code==91,"Did not reach "+std::string(stage)+", child code "+std::to_string(code));
}

void package_removal() {
    Sandbox temp;
    const auto root=temp.root/"project",assets=root/"assets";
    const auto cooker=test_executable().parent_path()/"nane_content_cooker.exe";
    std::string report,error;
    ProjectManifest manifest;
    manifest.name="Retire packages";
    manifest.storage=StorageMode::dev;
    fs::create_directories(assets/"scenes");
    require(save_project_manifest(manifest,root/project_manifest_filename,error),error);
    std::ofstream(root/"pack_rules.json")<<R"({"version":1,"native_access":"vfs","chunks":[]})";
    require(save_scene_file(SceneDocument::make_default(),assets/manifest.startup_scene,error),error);
    require(manage_storage(root,"--binary",{},report),report);
    fs::remove(assets/manifest.startup_scene);
    const auto checkpoint=index_path(root,true),dir=checkpoint.parent_path();
    auto read=[&](const fs::path& file) {
        AssetBytes bytes;
        require(read_local_file(file,16U<<20,bytes,error),error);
        return bytes;
    };
    auto write=[&](const fs::path& file,const AssetBytes& bytes) {
        require(atomic_local_write(file,std::as_bytes(std::span(bytes)),false,error),error);
    };
    const std::array<std::string,2> both{"bundle/a.json","bundle/b.json"};
    const std::string keep="bundle/c.json",shared="bundle/shared.json",clip="bundle/a.naneanim";
    for (const auto& name:{both[0],both[1],keep}) {
        const auto stage=root/".nane/work"/("import-"+format_scene_uuid(generate_scene_uuid()))/"assets";
        fs::create_directories(stage/"bundle");
        std::ofstream(stage/name)<<Json{{"target",name==both[1]?both[0]:""}};
        if (name==both[0]) {
            std::ofstream(stage/shared)<<R"({"shared":true})";
            std::ofstream(stage/"bundle/a.studio.json")<<R"({"editable":true})";
            std::ofstream(stage/clip,std::ios::binary)<<std::string(600000,'X');
        }
        require(publish_binary_package(root,stage,{name,{},format_scene_uuid(generate_scene_uuid())},error),error);
    }
    // Put one payload in a second volume, leave a third one untouched, and
    // give another asset an alias of one removed block.
    auto index=AssetVfs::open(root,true)->index();
    auto rules=Json::from_msgpack(index.rules);
    auto segment=[&](unsigned id){return dir/dev_volume_name(dir,rules.at("_segment_epoch").get<std::uint64_t>(),id);};
    index.assets.emplace("retained.json",index.assets.at(shared));
    for (unsigned i=1;i<=2;++i) {
        auto data=read(segment(0));
        std::memcpy(data.data()+20,&i,sizeof i);
        write(segment(i),data);
    }
    index.volumes=3;
    for (auto& b:index.assets.at(clip).blocks) b.volume=1;
    for (auto& b:index.assets.at(keep).blocks) b.volume=2;
    write(checkpoint,encode_index(index));
    auto rejects=[&](std::span<const std::string> entries,std::string_view part,std::string token={}) {
        const auto before=read(checkpoint);
        try { (void)remove_dev_packages(root,entries,{true,true,token}); }
        catch (const std::exception& ex) {
            require(std::string_view(ex.what()).contains(part),ex.what());
            require(read(checkpoint)==before,"Rejected removal changed the catalog");
            return;
        }
        throw std::runtime_error("Expected rejection: "+std::string(part));
    };
    rejects(std::span(both).first(1),"still referenced");
    rejects(std::array{both[0],both[0]},"Duplicate");
    rejects(std::array{clip},"Unknown package");
    const auto lock=root/".nane/work/ddc.lock";
    std::ofstream(lock)<<"busy";
    rejects(both,"writer busy");
    fs::remove(lock);
    const auto pending=root/".assets.nane-studio-exports"/both[0]/".work/pending.json";
    fs::create_directories(pending.parent_path());
    std::ofstream(pending)<<"{}";
    rejects(both,"unfinished package");
    fs::remove(pending);
    const auto busy=dir/"catalog.naneidx.writing";
    std::ofstream(busy)<<"busy";
    rejects(both,"denied publication");
    fs::remove(busy);
    for (const auto& item:fs::directory_iterator(dir))
        require(!item.path().filename().string().starts_with(".purge-"),"Staging leaked on publication failure");
    auto bad=rules;
    bad["_packages"][both[0]]["revision"]="invalid";
    index.rules=Json::to_msgpack(bad);
    write(checkpoint,encode_index(index));
    rejects(both,"Invalid package revision");
    bad=rules;
    bad["_packages"][both[0]]["members"][clip]=0;
    index.rules=Json::to_msgpack(bad);
    write(checkpoint,encode_index(index));
    rejects(both,"asset changed");
    bad=rules;
    bad["_packages"][keep]["members"][shared]=index.assets.at(shared).hash;
    index.rules=Json::to_msgpack(bad);
    write(checkpoint,encode_index(index));
    rejects(both,"also owned");
    index.rules=Json::to_msgpack(rules);
    write(checkpoint,encode_index(index));
    auto corrupted=read(segment(1));
    corrupted.at(index.assets.at(clip).blocks.front().offset)^=1;
    write(segment(1),corrupted);
    rejects(both,"CRC32C");
    corrupted.at(index.assets.at(clip).blocks.front().offset)^=1;
    write(segment(1),corrupted);
    const auto prior=remove_dev_packages(root,both,{false,true});
    require(store_document(assets/"other.json",Json{{"ref",both[1]}},error),error);
    rejects(both,"Stale",prior.at("token").get<std::string>());
    rejects(both,"still referenced");
    require(store_document(assets/"other.json",Json::object(),error),error);
    auto old=AssetVfs::open(root,true);
    const auto before=read(checkpoint);
    std::array expected{read(segment(0)),read(segment(1)),read(segment(2))};
    const auto untouched=fs::last_write_time(segment(2));
    const auto plan=remove_dev_packages(root,both,{false,true});
    require(plan.at("segments").size()==2 && plan.at("member_count")==5 &&
            plan.at("shared_bytes_preserved")==index.assets.at(shared).size,"Incorrect physical plan");
    const std::wstring command=L"cooker --remove-dev-packages . ";
    const std::wstring args=L" --purge-data bundle/a.json bundle/b.json";
    require(storage_child(cooker,root,command+L"--apply bundle//a.json bundle/b.json")==1,"Normalized input accepted");
    require(storage_child(cooker,root,command+L"--apply bundle/a.json bundle/b.json --expect stale")==1,"Stale CLI plan accepted");
    require(storage_child(cooker,root,command+L"--dry-run"+args)==0,"CLI removal dry run");
    require(read(checkpoint)==before && read(segment(0))==expected[0] && read(segment(1))==expected[1],
            "Dry run changed Dev storage");
    std::uint64_t total=0;
    for (const auto& name:{both[0],both[1],clip,std::string("bundle/a.studio.json")}) {
        for (const auto& b:old->index().assets.at(name).blocks) {
            std::fill_n(expected.at(b.volume).begin()+b.offset,b.size,std::uint8_t{});
            total+=b.size;
        }
    }
    const auto token=plan.at("token").get<std::string>();
    require(plan.at("unique_bytes")==total && storage_child(cooker,root,command+L"--apply --expect "+
            std::wstring(token.begin(),token.end())+args)==0,"CLI purge");
    auto current=AssetVfs::open(root,true);
    const auto after=Json::from_msgpack(current->index().rules);
    require(after.at("_packages").size()==1 && after.at("_packages").contains(keep) &&
            !after.at("_author_only").contains("bundle/a.studio.json") && current->lookup("retained.json") &&
            !current->lookup(shared) && current->index().generation==old->index().generation+1 &&
            current->index().assets.size()+5==old->index().assets.size(),"Incorrect removal or generated rules");
    for (unsigned i=0;i<3;++i) require(read(segment(i))==expected[i],"Purge changed non-retired bytes");
    require(fs::last_write_time(segment(2))==untouched,"Rewrote unrelated segment");
    old->verify();
    current->verify();
    require(manage_storage(root,"--verify",{},report),report);
    const auto logical=remove_dev_packages(root,std::array{keep},{true,false});
    require(logical.at("purged_bytes")==0 && read(segment(2))==expected[2] &&
            !AssetVfs::open(root,true)->lookup(keep),"Catalog-only removal touched payload");
    require(manage_storage(root,"--verify",{},report),report);
    for (const auto& item:fs::directory_iterator(dir))
        require(!item.path().filename().string().starts_with(".purge-"),"Staged segment left behind");
    std::cout<<"Dev package removal: "<<total<<" unique bytes, shared range and open snapshot preserved\n";
}
#endif
void migration_failures() {
    Sandbox temp;
    std::string report,error;
    auto read=[&](const fs::path& path){
        AssetBytes data;
        require(read_local_file(path,16U<<20,data,error),error);
        return data;
    };
#ifdef _WIN32
    for (std::string_view stage:{"planned","staged","verified","published","switched"}) {
        const auto project=temp.root/stage;
        check_migration(project);
        const auto file=project/project_manifest_filename;
        const auto before=read(file);
        const auto original=project/"assets/saves/slot.nanesave.json";
        const auto slot=save_path(project,"slot.nanesave.json",error);
        const auto saved=read(original);
        interrupt_migration(project,stage);
        const auto storage=inspect_project_directory(project).manifest.storage;
        const bool switched=stage=="published" || stage=="switched";
        require(storage==(switched?StorageMode::dev:StorageMode::legacy),"Interrupted publication inconsistent");
        require(!manage_storage(project,"--verify",{},report),"Pending migration reported verified");
        require(manage_storage(project,"--resume",{},report),report);
        const auto id=Json::parse(report).at("id").get<std::string>();
        require(read(slot)==saved && read(original)==saved,"Slot not migrated exactly");
        require(manage_storage(project,"--verify",{},report),report);
        require(manage_storage(project,"--rollback",id,report),report);
        require(read(file)==before && read(slot)==saved && read(original)==saved,"Rollback changed slots");
        require(manage_storage(project,"--apply",{},report),report);
        require(read(slot)==saved,"Repeat migration changed slot");
        std::cout<<"Migration interruption "<<stage<<": resume, slot copy and rollback OK\n";
    }
#endif
    const auto test=temp.root/"restore";
    check_migration(test);
    const auto file=test/project_manifest_filename;
    const auto before=read(file);
    require(!manage_storage(test,"--apply",{},report,[&](auto stage) {
        if (stage=="switched") {
            auto index=index_path(test,true);
            std::fstream data(index,std::ios::binary|std::ios::in|std::ios::out);
            data.put('!');
        }
    }),"Bad post-publication snapshot accepted");
    require(read(file)==before && report.contains("restored V1"),"Post-publication failure did not restore V1");
    require(manage_storage(test,"--resume",{},report),report);
    const auto edit=temp.root/"concurrent";
    check_migration(edit);
    const auto changed=edit/project_manifest_filename;
    AssetBytes external;
    require(!manage_storage(edit,"--apply",{},report,[&](auto stage) {
        if (stage=="published") {
            std::ofstream(changed,std::ios::app)<<' ';
            external=read(changed);
            throw std::runtime_error("Concurrent edit");
        }
    }),"External edit accepted");
    require(!external.empty() && read(changed)==external,"Restoration overwrote external edit");
    const auto stale=temp.root/"slot_change";
    check_migration(stale);
    const auto legacy=stale/"assets/saves/slot.nanesave.json";
    const auto old=read(legacy);
    require(!manage_storage(stale,"--apply",{},report,[&](auto stage) {
        if (stage=="staged") std::ofstream(legacy,std::ios::app)<<' ';
    }),"Source edit went unnoticed");
    require(inspect_project_directory(stale).manifest.storage==StorageMode::legacy &&
        read(legacy)!=old && read(save_path(stale,"slot.nanesave.json",error))==old,"Lost newer save");
}
void automatic_cluster_geometry() {
    Sandbox temp;
    const auto root=temp.root/"clusters", assets=root/"assets";
    ProjectManifest manifest;
    manifest.name="Cluster automation";
    manifest.storage=StorageMode::dev;
    manifest.cluster_lod=true;
    manifest.cluster_lod_auto_bake=false;
    std::string report,error;
    fs::create_directories(assets/"scenes");
    require(save_project_manifest(manifest,root/project_manifest_filename,error),error);
    std::ofstream(root/"pack_rules.json")<<R"({"version":1,"native_access":"vfs","chunks":[]})";
    require(save_scene_file(SceneDocument::make_default(),assets/manifest.startup_scene,error),error);
    require(manage_storage(root,"--binary",{},report),report);
    fs::remove(assets/manifest.startup_scene);
    const std::string name="grid.naneasset.json", tree=name+std::string(cluster_lod_suffix);
    std::string revision;
    const auto publish=[&] {
        const auto id=format_scene_uuid(generate_scene_uuid());
        const auto stage=root/".nane/work"/("import-"+id)/"assets";
        fs::create_directories(stage);
        CookedModelAsset mesh;
        constexpr unsigned width=17;
        for (unsigned z=0;z<width;++z) for (unsigned x=0;x<width;++x)
            mesh.vertices.push_back({.position={float(x),0,float(z)},.normal={0,1,0},.texcoord={float(x),float(z)}});
        for (unsigned z=1;z<width;++z) for (unsigned x=1;x<width;++x) {
            const auto a=(z-1)*width+x-1;
            mesh.indices.insert(mesh.indices.end(),{a,a+width,a+1,a+1,a+width,a+width+1});
        }
        auto& part=mesh.submeshes.emplace_back();
        part.index_count=mesh.indices.size();
        part.lod_count[0]=static_cast<unsigned>(part.index_count);
        part.lod_error.fill(std::numeric_limits<float>::infinity());
        part.lod_error[0]=0;
        AssetBytes data;
        require(serialize_prebaked_nanemesh(mesh,data,error),error);
        std::ofstream(stage/"grid.nanemesh",std::ios::binary).write(reinterpret_cast<const char*>(data.data()),data.size());
        std::ofstream(stage/"grid.nanematerial.json")<<R"({"schema":"nane.asset","version":1,"kind":"material","name":"m",
            "pbr":{"base_color":[1,1,1,1],"metallic":0,"roughness":1,"ambient_occlusion":1,"ior":1.46},"textures":{}})";
        std::ofstream(stage/name)<<R"({"schema":"nane.asset","version":1,"kind":"model","name":"grid",
            "mesh":"grid.nanemesh","prebaked_lods":true,"generate_lods":false,
            "geometry":{"vertex_count":289,"index_count":1536,"vertex_stride":48,"index_type":"uint32","primitive":"triangles"},
            "materials":["grid.nanematerial.json"],"submeshes":[{"name":"one","first_index":0,"index_count":1536,
            "material_index":0,"material":"grid.nanematerial.json"}]})";
        require(publish_binary_package(root,stage,{name,revision,id},error),error);
        revision=id;
    };
    publish();
    auto view=AssetVfs::open(root,true);
    require(view->lookup(name) && !view->lookup(tree),"Unexpected initial tree");
    publish_assets(assets,view);
    manifest.cluster_lod_auto_bake=true;
    require(save_project_manifest(manifest,root/project_manifest_filename,error),error);
    auto model=load_cooked_model_asset(assets,name);
    require(bool(model),model ? "" : model.error().message);
    const auto bytes=bake_cluster_lods(*model,assets);
    require(!bytes.empty(),"Expected a tree");
    const auto generation=view->index().generation;
    const std::array plan{ClusterSupplement{name,view->lookup(name)->hash,asset_hash(bytes)}};
    const auto refused=[&](std::uint64_t version,ClusterLodBuild policy,ClusterSupplement proposal) {
        try {
            static_cast<void>(add_cluster_supplements(root,version,policy,std::span{&proposal,1}));
        } catch (const std::exception&) {
            require(AssetVfs::open(root,true)->index().generation==generation,"Rejected preparation changed the store");
            return;
        }
        throw std::runtime_error("Accepted invalid cluster preparation");
    };
    refused(generation-1,{},plan[0]);
    refused(generation,{1024},plan[0]);
    refused(generation,{},ClusterSupplement{name,0,plan[0].tree_hash});
    refused(generation,{},ClusterSupplement{name,plan[0].model_hash,0});
    require(add_cluster_supplements(root,generation,{},plan)==generation+1,"Generation not advanced");
    auto added=AssetVfs::open(root,true);
    require(added->lookup(tree) && added->lookup(tree)->hash==plan[0].tree_hash &&
            added->lookup(name)->hash==plan[0].model_hash && !view->lookup(tree),"Supplement changed the source");
    require(add_cluster_supplements(root,generation+1,{}, {})==generation+1,"Empty plan changed catalog");
    publish();
    auto rebaked=AssetVfs::open(root,true);
    require(rebaked->lookup(tree) && rebaked->lookup(tree)->hash==plan[0].tree_hash,
            "A regular package replacement did not bake the same tree");
    manifest.cluster_build.minimum_triangles=1024;
    require(save_project_manifest(manifest,root/project_manifest_filename,error),error);
    publish();
    require(!AssetVfs::open(root,true)->lookup(tree),"Policy change left stale geometry in a replaced package");
}
void progressive_geometry() {
    Sandbox temp;
    const auto project=temp.root/"geometry";
    const auto assets=project/"assets";
    fs::create_directories(assets/"scenes");
    ProjectManifest manifest;
    manifest.name="Geometry";
    manifest.storage=StorageMode::dev;
    std::string error;
    require(save_project_manifest(manifest,project/project_manifest_filename,error),error);
    auto scene=SceneDocument::make_default();
    require(save_scene_file(scene,assets/manifest.startup_scene,error),error);
    CookedModelAsset mesh;
    mesh.vertices.resize(12000);
    mesh.vertices[1].position={1,0,0};
    mesh.vertices[2].position={0,1,0};
    mesh.vertices.back().position={0,0,2};
    mesh.indices={0,1,11999,0,1,2};
    CookedModelSubmesh part;
    part.index_count=3;
    part.lod_first[1]=3;
    part.lod_count={3,3};
    part.lod_error.fill(std::numeric_limits<float>::infinity());
    part.lod_error[0]=0;
    part.lod_error[1]=1;
    mesh.submeshes.push_back(part);
    AssetBytes data;
    require(serialize_prebaked_nanemesh(mesh,data,error),error);
    std::ofstream(assets/"test.nanemesh",std::ios::binary).write(reinterpret_cast<const char*>(data.data()),data.size());
    std::ofstream(assets/"test.nanematerial.json")<<R"({"schema":"nane.asset","version":1,"kind":"material","name":"m",
        "pbr":{"base_color":[1,1,1,1],"metallic":0,"roughness":1,"ambient_occlusion":1,"ior":1.46},"textures":{}})";
    std::ofstream(assets/"test.naneasset.json")<<R"({"schema":"nane.asset","version":1,"kind":"model","name":"test",
        "mesh":"test.nanemesh","prebaked_lods":true,"skinned_lods":true,"skeleton":"test.naneskin","generate_lods":false,
        "geometry":{"vertex_count":12000,"index_count":6,"vertex_stride":48,"index_type":"uint32","primitive":"triangles"},
        "materials":["test.nanematerial.json"],"submeshes":[{"name":"one","first_index":0,"index_count":3,
        "material_index":0,"material":"test.nanematerial.json"}]})";
    CookedSkeletonAsset skeleton;
    skeleton.bones.emplace_back().name="root";
    std::vector<CookedSkinVertex> weights(mesh.vertices.size());
    require(write_cooked_skin_file(assets/"test.naneskin",skeleton,weights,error),error);
    build_dev_catalog(project);
    const auto identity=AssetVfs::open(project,true)->content_identity();
    Json plan={{"version",1},{"content",std::to_string(identity)},{"texture_levels",Json::object()},
               {"width",1280},{"height",720},{"stream_geometry",true},{"model_levels",{{"test.naneasset.json",2}}}};
    Json rules={{"version",1},{"chunks",Json::array()}};
    rules["profiles"]["desktop"]["startup_trace"]=plan;
    std::ofstream(project/"pack_rules.json")<<rules.dump();
    build_dev_catalog(project);
    auto view=AssetVfs::open(project,true);
    publish_assets(assets,view);
    std::vector<std::uint8_t> morphs;
    unsigned level{};
    view->select_startup_extent(1280,720);
    auto coarse=load_startup_geometry(assets,"test.naneasset.json",{},morphs,level);
    require(bool(coarse),coarse ? "" : coarse.error().message);
    require(level==1 && coarse->vertices.size()==3 && coarse->skin_vertices.size()==3 &&
            coarse->submeshes[0].lod_first[0]==3 && coarse->indices[5]==2 &&
            view->block_use(*view->lookup("test.nanemesh")).bytes<data.size() &&
            view->block_use(*view->lookup("test.naneskin")).bytes<weights.size()*sizeof(CookedSkinVertex),
            "LOD selection read fine data or lost its draw");
    auto full=load_cooked_model_asset(assets,"test.naneasset.json");
    require(full && full->vertices.size()==12000 && full->skin_vertices.size()==12000 &&
            full->indices[2]==11999 && full->collision.triangle_positions==coarse->collision.triangle_positions &&
            full->collision.triangle_indices==coarse->collision.triangle_indices,"Fine geometry or collision not preserved");
    view->select_startup_extent(1920,1080);
    auto other=load_startup_geometry(assets,"test.naneasset.json",{},morphs,level);
    require(other && !level && other->vertices.size()==12000,"Reused incompatible startup profile");
}
void binary_authoring() {
    Sandbox temp;
    const auto project=temp.root/"project", assets=project/"assets", game=temp.root/"ship";
    fs::create_directories(assets/"scenes");
    fs::create_directories(assets/"audio");
    fs::create_directories(game/"assets");
    ProjectManifest manifest;
    manifest.name="Binary authoring";
    manifest.storage=StorageMode::dev;
    std::string error,report;
    require(save_project_manifest(manifest,project/project_manifest_filename,error),error);
    std::ofstream(project/"pack_rules.json")<<R"({"version":1,"native_access":"vfs","chunks":[]})";
    const auto startup=assets/manifest.startup_scene;
    constexpr auto prefab="prefabs/props/box.naneprefab.json";
    constexpr auto copy="scenes/nested/copy.json";
    constexpr auto clip="audio/short.wav";
    wave(assets/clip,12266);
    fs::create_directories(assets/"config");
    fs::create_directories(assets/"ui");
    std::ofstream(assets/"config/overlay_images.json")<<R"({"images":["ui/mark.nanetexture.json"]})";
    std::ofstream(assets/"ui/mark.nanetexture.json")<<R"({"schema":"nane.asset","version":1,
        "kind":"texture","name":"mark","source":"mark.rgba8","storage":"rgba8",
        "dimensions":[4,4],"usage":"base_color","color_space":"srgb"})";
    std::ofstream(assets/"ui/mark.rgba8",std::ios::binary)<<std::string(64,'x');
    const auto check_overlay=[&](const fs::path& base, const AssetVfs& mount) {
        const auto paths=load_game_ui_image_paths(base,error);
        require(error.empty() && paths==std::vector<std::string>{"ui/mark.nanetexture.json"},
                "Missing overlay image manifest in VFS: "+error);
        const auto tex=load_cooked_texture_asset(base,paths.front());
        require(tex && tex->semantic==CookedTextureSemantic::base_color &&
                tex->color_space==CookedTextureColorSpace::srgb && tex->width==4 && tex->height==4 &&
                !tex->pixels.empty(),"Invalid VFS overlay image");
        GameOverlayCanvas canvas;
        canvas.set_image_paths(paths);
        const auto before=mount.traffic();
        const std::array<GameUiVertex,3> triangle{{{{0,0},{0,0}},{{16,0},{1,0}},{{0,16},{0,1}}}};
        for (unsigned i=0; i<8; ++i) {
            canvas.clear();
            require(canvas.draw_image_triangles(paths.front(),triangle),"Overlay image lost on clear");
        }
        const auto after=mount.traffic();
        require(before.reads==after.reads && before.served_from_memory==after.served_from_memory,
                "Drawing a resident overlay image read the VFS again");
    };
    SceneDocument source;
    const auto root=source.create_node("Group",SceneNodeKind::folder);
    const auto child=source.create_node("Box",SceneNodeKind::cube,root);
    require(root && child && source.set_collider(child,ColliderComponent{}),"Create authoring fixture");
    const ObjectLod initial{.fade=LodFadePattern::bayer4,.fade_seconds=.4F};
    const ObjectLod edited{.fade=LodFadePattern::bayer8,.fade_seconds=.6F};
    source.lod_fade=LodFadePattern::off;
    source.node(root)->get().lod=initial;
    source.node(child)->get().transform.translation={2.F,3.F,4.F};
    const auto id=*source.uuid(child);
    require(save_scene_file(source,startup,error),error);
    build_dev_catalog(project);
    require(manage_storage(project,"--binary",{},report),report);
    require(binary_store(project),"Migration did not publish an editable store");
    require(manage_storage(project,"--verify-catalog",{},report),report);
    require(!manage_storage(project,"--verify",{},report) && report.contains("NANE_DEV_LOOSE_ASSETS") &&
            report.contains("assets/"+manifest.startup_scene) && report.contains("import_binary_assets"),
            "Verification silently accepted originals pending retirement");
    require(inspect_project_directory(project).state==ProjectDiskState::ready,
            "Cannot open a binary project for repair");
    ShipProjectResult blocked;
    require(!ship_project(project,temp.root/"blocked",blocked,error) && error.contains("NANE_DEV_LOOSE_ASSETS") &&
            !fs::exists(temp.root/"blocked"),"Ship did not reject physical exports before staging");
    {
        StudioAssetPublication misplaced;
        require(!misplaced.begin(assets/"nested","package",error) && error.contains("NANE_DEV_LOOSE_ASSETS"),
                "A nested root bypassed binary publication");
        const auto generation=AssetVfs::open(project,true)->index().generation;
        StudioAssetPublication edit;
        require(edit.begin_editable(assets,"bundles/test.json",{},error),error);
        const std::array<fs::path,1> entries{"bundles"};
        const auto nested=edit.staging_root()/"bundles"/"private";
        fs::create_directories(nested);
        std::ofstream(nested/"item.JSON")<<"{}";
        fs::create_directories(edit.runtime_root()/"bundles");
        std::ofstream(edit.runtime_root()/"bundles/test.json")<<"{}";
        require(!edit.commit(entries,error) && error.contains("assets/bundles/private/item.JSON") &&
                error.contains("runtime_root()") && !fs::exists(assets/"bundles") &&
                AssetVfs::open(project,true)->index().generation==generation,
                "A paired edit leaked loose JSON or updated the catalog despite rejection");
    }
    {
        constexpr auto entry="bundles/test.json";
        const auto publish=[&](std::string previous,int version,bool success) {
            StudioAssetPublication edit;
            require(edit.begin_editable(assets,entry,std::move(previous),error),error);
            const std::array<fs::path,1> files{fs::path("bundles")/"source.nanestudio"};
            fs::create_directories(edit.staging_root()/"bundles");
            fs::create_directories(edit.runtime_root()/"bundles");
            std::ofstream(edit.staging_root()/files.front())<<version;
            std::ofstream(edit.runtime_root()/entry)<<Json{{"version",version}};
            if (version==1) wave(edit.runtime_root()/"bundles/first.wav",480);
            if (version==4) wave(edit.runtime_root()/"bundles/other.wav",480);
            const bool committed=edit.commit(files,error);
            require(committed==success,"Unexpected package publication result "+std::to_string(version)+": "+error);
            return edit.revision();
        };
        const auto first=publish({},1,true);
        const auto old=AssetVfs::open(project,true);
        require(old->lookup("bundles/first.wav") && !old->lookup("bundles/source.nanestudio"),
                "Runtime dependencies or private source isolation failed");
        const auto second=publish(first,2,true);
        publish(first,3,false);
        publish({},4,false);
        const auto live=AssetVfs::open(project,true);
        int local{};
        std::ifstream(assets/"bundles"/"source.nanestudio")>>local;
        require(local==2 && binary_package_revision(*live,entry)==second &&
                live->index().generation==old->index().generation+1 &&
                !live->lookup("bundles/first.wav") && !live->lookup("bundles/other.wav") &&
                live->lookup(clip) && old->lookup("bundles/first.wav"),"Stale save damaged the package");
        live->verify();
        old->verify();
    }

    constexpr auto detail_path="surface/textures/tile.nanetexture.json";
    constexpr auto material_path="surface/materials/finish.nanematerial.json";
    {
        const auto stage=project/".nane/work/import-detail/assets";
        fs::create_directories(stage/"surface/textures");
        fs::create_directories(stage/"surface/materials");
        std::ofstream(stage/material_path)<<R"({"schema":"nane.asset","version":1,"kind":"material","name":"Finish",
            "pbr":{"base_color":[1,1,1,1],"metallic":0,"roughness":0.5,"ambient_occlusion":1},
            "textures":{"detail":"textures/tile.nanetexture.json"},
            "detail":{"repeats_u":4,"repeats_v":8,"normal_strength":1,"brightness_strength":0.25,"roughness_strength":0.5}})";
        std::ofstream(stage/detail_path)<<R"({"schema":"nane.asset","version":1,"kind":"texture","name":"Tile",
            "usage":"data","color_space":"linear","storage":"rgba8","independent_channels":true,
            "dimensions":[8,4],"source":"textures/tile.rgba8"})";
        std::ofstream(stage/"surface/textures/tile.rgba8",std::ios::binary)<<std::string(128,'\x80');
        std::ofstream(stage/"surface/panel.naneasset.json.nanelod",std::ios::binary)<<"index levels";
        require(publish_binary_package(project,stage,{material_path,{},format_scene_uuid(generate_scene_uuid())},error),error);
    }
    const auto verify_detail=[&](const fs::path& base,const AssetVfs& view) {
        const auto* levels=view.lookup("surface/panel.naneasset.json.nanelod");
        require(levels && levels->kind=="lod_indices" && levels->size==12, "Missing prepared LOD payload");
        const auto& material=view.index().assets.at(material_path);
        const auto& texture=view.index().assets.at(detail_path);
        require(material.kind=="meta" && std::ranges::find(material.dependencies,detail_path)!=material.dependencies.end() &&
                texture.kind=="meta" && !texture.dependencies.empty() &&
                view.index().assets.at(texture.dependencies.front()).kind=="texture","Broken detail dependency chain");
        const auto tile=load_cooked_texture_asset(base,detail_path);
        require(tile && tile->supports_pbr_detail() && tile->pixel_format==CookedTexturePixelFormat::bc7_unorm &&
                tile->mip_levels==4 && !view.lookup("surface/textures/tile.rgba8"),"Packed detail map or mips lost");
    };
    // Prove that the store alone survives loss of both the loose files and derived data.
    fs::remove(startup);
    fs::remove(assets/clip);
    fs::remove(assets/"config/overlay_images.json");
    fs::remove(assets/"ui/mark.nanetexture.json");
    fs::remove(assets/"ui/mark.rgba8");
    fs::remove(assets/"scenes");
    fs::remove(assets/"audio");
    const auto cache=project/".nane/cache";
    require(fs::weakly_canonical(cache)==fs::canonical(temp.root)/"project/.nane/cache","Fixture cache escape");
    fs::remove_all(cache);
    const auto inspection=inspect_project_directory(project);
    const auto tree=inspect_dev_asset_tree(inspection);
    require(tree.checked && tree.loose_count==0 && tree.diagnostic.empty(),tree.diagnostic);
    require(manage_storage(project,"--verify",{},report),report);
    require(inspection.state==ProjectDiskState::ready && inspection.startup_scene_exists &&
            inspection.scene_relative_paths==std::vector<std::string>{manifest.startup_scene},
            "Startup scene was not discovered in the binary index");
    SceneDocument scene;
    require(load_startup_scene(startup,scene,error),error);
    const auto loaded=scene.find_by_uuid(id);
    require(loaded && scene.parent(loaded) && scene.collider(loaded) &&
            scene.node(loaded)->get().transform.translation.y==3.F,"Standalone load lost node data");
    require(scene.lod_fade==LodFadePattern::off && scene.node(scene.parent(loaded))->get().lod==initial,
            "Binary migration lost the independent mesh fade");
    AssetBrowser browser;
    require(browser.initialize(assets,error) && browser.navigate_to("scenes",error),error);
    require(browser.entries().size()==1 && browser.entries()[0].kind==AssetEntryKind::scene &&
            browser.entries()[0].relative_display==manifest.startup_scene &&
            !browser.navigate_to("../escape",error) && !browser.navigate_to("missing",error) &&
            browser.current_directory()=="scenes","Invalid virtual directory navigation");
    {
        auto old=AssetVfs::open(project,true);
        publish_assets(assets,old);
        check_overlay(assets,*old);
        verify_detail(assets,*old);
        const auto& audio=old->index().assets.at(clip);
        require(scene.rename_node(loaded,"Edited"),"Rename binary node");
        scene.node(scene.parent(loaded))->get().lod=edited;
        require(save_scene_file(scene,startup,error),error);
        auto current=binary_view(assets);
        require(current && current->index().generation==old->index().generation+1 &&
                current->index().assets.at(clip).blocks.front().offset==audio.blocks.front().offset &&
                current->index().assets.at(clip).blocks.front().volume==audio.blocks.front().volume,
                "Editing one scene moved unrelated audio");
        require(save_scene_file(scene,startup,error),error);
        require(AssetVfs::open(project,true)->index().generation==current->index().generation,
                "Unchanged save published another generation");
        SceneDocument immediate;
        require(load_scene_file(startup,immediate,error) && immediate.find_by_uuid(id) &&
                immediate.node(immediate.find_by_uuid(id))->get().name=="Edited",
                "Editor reopened a stale generation");
        require(save_scene_file(scene,assets/copy,error),error);
        require(save_prefab_file(scene,scene.parent(loaded),assets,prefab,error),error);
        require(browser.refresh(error) && browser.entries().size()==2 &&
                browser.navigate_to("prefabs/props",error) && browser.entries().size()==1 &&
                browser.entries()[0].kind==AssetEntryKind::prefab,"New virtual assets missing in browser");
        SceneDocument instance;
        PrefabInstantiateResult result;
        require(instantiate_prefab_file(instance,assets,prefab,{},result,error) && result.instantiated_nodes==2,error);
    }
    require(!mounted_assets(assets) && !fs::exists(assets/"scenes") && !fs::exists(assets/"prefabs") &&
            !fs::exists(assets/"audio"),"Saving recreated loose assets or retained an editor mount");
    const auto verify=[&](const fs::path& base) {
        SceneDocument reopened;
        require(load_scene_file(base/copy,reopened,error),error);
        const auto box=reopened.find_by_uuid(id);
        require(box && reopened.node(box)->get().name=="Edited" && reopened.collider(box),
                "Saved hierarchy or components did not survive restart");
        PrefabInstantiateResult result;
        require(instantiate_prefab_file(reopened,base,prefab,{},result,error) && result.instantiated_nodes==2,error);
        require(reopened.lod_fade==LodFadePattern::off && reopened.node(reopened.parent(box))->get().lod==edited &&
                reopened.node(result.root_id)->get().lod==edited,"Dev or Ship lost scene or prefab fade edits");
    };
    verify(assets);
    ship_catalog(project,game);
    auto ship=AssetVfs::open(game,false);
    ship->verify();
    publish_assets(game/"assets",ship);
    check_overlay(game/"assets",*ship);
    verify_detail(game/"assets",*ship);
    verify(game/"assets");
    require(ship->lookup(clip) && !save_scene_file(scene,game/"assets"/manifest.startup_scene,error) &&
            !fs::exists(game/"assets/scenes") && !fs::exists(game/"assets/prefabs") &&
            !fs::exists(game/"assets/audio"),"Ship lost audio or allowed a loose write");
}
void run() {
    automatic_cluster_geometry();
    progressive_geometry();
    migration_failures();
    Sandbox temp;
    auto project=temp.root/"project";
    auto game=temp.root/"game";
    const auto base=project/"assets";
    fs::create_directories(base/"audio");
    fs::create_directories(base/"scenes");
    fs::create_directories(base/"config");
    fs::create_directories(game/"assets");
    ProjectManifest manifest;
    manifest.name="Storage";
    std::string error;
    require(save_project_manifest(manifest,project/project_manifest_filename,error),error);
    auto scene=SceneDocument::make_default();
    require(save_scene_file(scene,base/manifest.startup_scene,error),error);
    wave(base/"audio/short.wav",12266);
    // Each prepared float32 clip fits the 1 MiB budget, both together exceed it.
    wave(base/"audio/stream.wav",192000);
    wave(base/"audio/another.wav",175000);
    std::ofstream(base/"config/data.json")<<"{}";
    std::ofstream(project/"pack_rules.json")<<R"({"version":1,"profiles":{"desktop":{"cpu_mib":1,"prefetch_mib":1}},"chunks":[
        {"id":"configuration","order":2,"when":"before_play","retain":"active","items":[{"path":"config/data.json"}]},
        {"id":"sounds","order":1,"when":"before_play","retain":"session","priority":"required","items":[{"path":"audio/short.wav","section":"clip"}]},
        {"id":"next","when":"on_request","priority":"prefetch","retain":"evictable","items":[{"path":"scenes/editor_scene.json","section":"entry"}]}
    ]})";
    CookedModelCollision proxy;
    proxy.triangle_positions={{{1,0,0}},{{0,1,0}},{{0,0,1}}};
    proxy.triangle_indices={0,1,2};
    proxy.triangle_materials={0};
    proxy.material_contacts.emplace_back().fields.push_back({"gain",.5F});
    auto bytes=bake_collision(proxy);
    const auto collision=decode_collision(bytes);
    require(collision.triangle_indices==proxy.triangle_indices && collision.material_contacts==proxy.material_contacts,
            "Prepared collision changed contact properties");
    bytes.pop_back();
    bool invalid=false;
    try { (void)decode_collision(bytes); } catch(const std::exception&) {invalid=true;}
    require(invalid,"Truncated collision accepted");
    check_slot(project);
    std::string report;
    require(manage_storage(project,"--dry-run",{},report),report);
    require(!fs::exists(project/".nane"),"Dry run wrote data");
    require(manage_storage(project,"--apply",{},report),report);
    const auto id=Json::parse(report).at("id").get<std::string>();
    require(manage_storage(project,"--verify",{},report),report);
    require(manage_storage(project,"--resume",{},report),report);
    auto repeat=build_dev_catalog(project);
    require(!repeat.hashed_bytes && !repeat.converted && !repeat.written,"Unchanged DDC");
#ifdef _WIN32
    require(repeat.directory_opens && !repeat.individual_probes,"Warm inventory reopened unchanged files");
#endif
    {
        auto recording=AssetVfs::open(project,true);
        recording->begin_startup_io(false);
        for (const auto& name:{"config/data.json","scenes/editor_scene.json","audio/short.wav"})
            (void)recording->read_all(*recording->lookup(name),1U<<20);
        recording->finish_startup_io();
        std::vector<std::uint64_t> expected;
        for (const auto& name:{"config/data.json","scenes/editor_scene.json"}) {
            const auto& entry=*recording->lookup(name);
            for (const auto& block:entry.blocks) expected.push_back(startup_block_key(entry,block));
        }
        require(startup_layout(project,false)==expected && startup_layout(project,true).empty(),
                "Startup recording mixed sparse audio or editor data");
    }
    std::ofstream(base/"config/data.json")<<R"({"k":1})";
    auto edit=build_dev_catalog(project);
    require(edit.converted==1 && edit.hashed_bytes==7 && edit.generation==repeat.generation+1,"Single input edit");
    const auto index=index_path(project,true);
    const auto journal=index.parent_path()/"ddc_wal.log";
    require(AssetVfs::open(project,true)->index().generation==edit.generation,"Transaction replay failed");
    require(fs::is_regular_file(journal),"Expected a compact edit journal");
    const auto journal_size=fs::file_size(journal);
    fs::resize_file(journal,journal_size-2);
    require(AssetVfs::open(project,true)->index().generation==repeat.generation,"Torn transaction accepted");
    require(build_dev_catalog(project).converted==1,"Incomplete transaction was not rebuilt");
    std::fstream broken(index,std::ios::binary|std::ios::in|std::ios::out);
    broken.put('!');broken.close();
    require(build_dev_catalog(project).converted>=4,"Invalid index did not trigger a rebuild");
    const auto segment=index.parent_path()/content_volume_name(true,0);
    std::fstream damage(segment,std::ios::binary|std::ios::in|std::ios::out);
    damage.seekp(24);damage.put('!');damage.close();
    {
        auto training=AssetVfs::open(project,true);
        training->begin_startup_io(true);
        for (int pass=0;pass<2;++pass)
            for (const auto& name:{"config/data.json","scenes/editor_scene.json"})
                (void)training->read_all(*training->lookup(name),1U<<20);
        training->finish_startup_io();
        auto editor=AssetVfs::open(project,true);
        editor->begin_startup_io(true);
        auto& config=*editor->lookup("config/data.json");
        const auto bytes_before=editor->read_all(config,1024);
        editor->finish_startup_io();
        const auto io=editor->traffic();
        require(editor->read_all(config,1024)==bytes_before && editor->traffic().reads==io.reads,
                "Editor Play lost a repeatedly used input");
        const auto dir=project/".nane/cache/registry";
        fs::copy_file(dir/"startup_editor.bin",dir/"startup_game.bin",fs::copy_options::overwrite_existing);
        std::ofstream(dir/"startup_editor.bin",std::ios::binary|std::ios::trunc)<<"damaged";
        require(startup_layout(project,true).empty(),"Accepted damaged startup hints");
    }
    ship_catalog(project,game);
    {
        auto batch=AssetVfs::open(game,false);
        auto direct=AssetVfs::open(game,false);
        const auto before=batch->traffic();
        batch->begin_startup_io(false);
        for (const auto& name:{"config/data.json","scenes/editor_scene.json"})
            require(batch->read_all(*batch->lookup(name),1U<<20)==direct->read_all(*direct->lookup(name),1U<<20),
                    "Startup page returned different content");
        const auto after=batch->traffic();
        require(after.reads==before.reads+1 && after.bytes==direct->traffic().bytes && after.served_from_memory,
                "Adjacent startup entries not batched or unrelated data read");
        batch->finish_startup_io();
        (void)batch->read_all(*batch->lookup("config/data.json"),1024);
        require(batch->traffic().reads==after.reads+1,"Startup cache survived the frame boundary");
    }
    {
        const auto old=AssetVfs::open(project,true);
        const auto name="config/data.json";
        const auto original=old->read_all(*old->lookup(name),1024);
        std::ofstream(base/name)<<R"({"k":3})";
        require(build_dev_catalog(project).converted==1,"Compaction setup edit");
        const auto stats=compact_dev_catalog(project);
        const auto current=AssetVfs::open(project,true);
        require(stats.at("previous_bytes")>stats.at("new_bytes") && stats.at("retained_segments")==0 &&
            current->index().generation==stats.at("generation"),"Compaction did not retire stale bytes");
        require(old->read_all(*old->lookup(name),1024)==original &&
            current->read_all(*current->lookup(name),1024)!=original,"Compaction broke live readers");
        require(!build_dev_catalog(project).converted,"Compaction invalidated existing outputs");
        std::ofstream(base/name)<<R"({"k":1})";
        require(build_dev_catalog(project).converted==1,"Append after compaction");
        AssetVfs::open(project,true)->verify();
    }
    const auto renamed=temp.root/"moved";
    fs::rename(game,renamed);
    game=renamed;
    auto mount=AssetVfs::open(game,false);
    const auto& first_clip=*mount->lookup("audio/short.wav");
    require(first_clip.blocks.front().offset==24 &&
        mount->lookup("config/data.json")->blocks.front().offset==24+first_clip.size,"Chunk order not reflected in Ship");
    mount->verify();
    publish_assets(game/"assets",mount);
    require(!mount->lookup("saves/slot.nanesave.json"),"Save shipped");
    SceneDocument loaded;
    require(load_scene_file(game/"assets"/manifest.startup_scene,loaded,error) && loaded.size()==scene.size(),error);
    check_audio(game,*mount);
    {
        auto proof=AssetVfs::open(game,false);
        const auto& data=*proof->lookup("config/data.json");
        const auto size=data.size;
        const auto first=proof->read_all(data,1024);
        proof->confirm(data,0,size);
        proof->begin_profile_window();
        proof->confirm(data,0,size,true);
        proof->freeze_startup();
        require(!proof->startup_traffic().bytes && !proof->startup_traffic().confirmed,"Prior window leaked");
        proof->begin_profile_window();
        require(first==proof->read_all(data,1024),"Reread corrupt");
        proof->freeze_startup();
        require(first==proof->read_all(data,1024),"Late reread failed");
        proof->confirm(data,0,size);
        require(!proof->startup_traffic().confirmed,"Late use leaked");
        proof->confirm(data,0,3,true);
        proof->confirm(data,1,3,true);
        const auto window=proof->startup_traffic();
        require(window.reads==1 && window.bytes==size && window.repeated==size &&
            window.confirmed==4 && !window.index_bytes,"Incorrect delayed attribution");
        const auto stats=proof->profile_chunks();
        require(!stats.overhead && !stats.unassigned.bytes && stats.chunks.size()==3 &&
            stats.chunks[0].id=="configuration" && stats.chunks[0].bytes==size &&
            stats.chunks[0].confirmed==4 && stats.chunks[0].repeated==size &&
            !stats.chunks[1].bytes && !stats.chunks[2].bytes,"Wrong direct chunk attribution");
        proof->begin_profile_window();
        auto buffer=first;
        proof->read_for_chunk(data,0,buffer,2);
        proof->read_for_chunk(data,0,buffer,0);
        proof->confirm(data,0,size);
        proof->freeze_startup();
        const auto shared=proof->profile_chunks();
        require(shared.chunks[2].bytes==size && shared.chunks[0].bytes==size &&
            shared.chunks[2].confirmed==size && !shared.chunks[0].confirmed &&
            !shared.unassigned.bytes && !shared.overhead,"Shared extent counted twice");
    }
    const auto report_index=storage_report(mount->index());
    require(report_index.at("chunks").size()==3 && report_index.at("chunks")[1]["estimate"]["pcm"]>24576,
            "Missing chunk PCM estimate");
    const auto newer=temp.root/"update";
    fs::create_directories(newer/"assets");
    fs::rename(base/"audio/another.wav",temp.root/"omitted.wav");
    std::ofstream(base/"config/data.json")<<R"({"k":2})";
    ship_catalog(project,newer);
    fs::rename(temp.root/"omitted.wav",base/"audio/another.wav");
    std::ofstream(base/"config/data.json")<<R"({"k":1})";
    const auto current=mount->index().build;
    const auto target=AssetVfs::open(newer,false)->index().build;
    std::ofstream(game/"assets/patch_unknown.nanepak")<<"unknown";
    auto slot=save_path(game,"patch.nanesave.json",error);
    require(!slot.empty(),error);
    fs::create_directories(slot.parent_path());
    std::ofstream(slot)<<"save";
    require(fs::file_size(slot)==4,"Patch fixture save");
    bool conflict=false;
    try { apply_storage_patch(game,newer,current+1); } catch (const std::exception&) { conflict=true; }
    require(conflict && AssetVfs::open(game,false)->index().build==current,"Wrong patch base accepted");
    const auto result=apply_storage_patch(game,newer,current);
    const auto patched=AssetVfs::open(game,false);
    require(result.at("payload_written")==7 && result.at("reused")>760000 &&
            patched->index().build==target && !patched->lookup("audio/another.wav") &&
            mount->lookup("audio/another.wav"),"Patch did not preserve active reader and tombstone");
    const auto config_value=[](const std::shared_ptr<AssetVfs>& v) {
        return Json::parse(v->read_all(*v->lookup("config/data.json"),256)).at("k").get<int>();
    };
    require(config_value(mount)==1 && config_value(patched)==2,"Patch mixed generations");
    rollback_storage_patch(game,target);
    require(config_value(AssetVfs::open(game,false))==1 && config_value(patched)==2 &&
            fs::file_size(slot)==4,"Patch rollback damaged content or save");
    std::cout<<"Patch: "<<result.dump()<<'\n';
    auto archive=game/"assets"/content_volume_name(false,0);
    auto pos=mount->lookup("audio/short.wav")->blocks.front().offset;
    std::fstream file(archive,std::ios::binary|std::ios::in|std::ios::out);
    file.seekp(pos);file.put('!');file.close();
    bool detected=false;
    try { mount->verify(); } catch (const std::exception&) { detected=true; }
    require(detected,"Missing CRC failure");
    require(manage_storage(project,"--rollback",id,report),report);
    require(inspect_project_directory(project).manifest.storage==StorageMode::legacy,"Rollback failed");
}
}
int main(int argc,char** argv) {
    try {
        if (argc==3 && std::string_view(argv[1])=="--crash") {
            std::string report;
            const auto sandbox=std::filesystem::current_path();
            if (!std::filesystem::equivalent(sandbox.parent_path().parent_path(),std::filesystem::temp_directory_path()) ||
                !sandbox.parent_path().filename().string().starts_with("nane-storage-") ||
                sandbox.filename()!=argv[2]) return 3;
            manage_storage(sandbox,"--apply",{},report,[&](std::string_view stage) {
                if (stage==argv[2]) std::_Exit(91);
            });
            return 2;
        }
#ifdef _WIN32
        package_removal();
#endif
        run();
        binary_authoring();
        return 0;
    }
    catch (const std::exception& e) {std::cerr<<"Storage test failed: "<<e.what()<<'\n';return 1;}
}
