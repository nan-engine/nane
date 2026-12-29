#include "renderer.hpp"
#include "renderer_gameplay_bridge.hpp"
#include "png_encoder.hpp"
#include "scene_document.hpp"
#include <SDL3/SDL.h>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace {
using namespace nane;
void check(bool ok,const char* what) {
    if (!ok) throw std::runtime_error(what);
}
struct Video {
    Video() { check(SDL_Init(SDL_INIT_VIDEO),SDL_GetError()); }
    ~Video() { SDL_Quit(); }
};
void run(const char* family,bool benchmark,bool compare,bool profile_topology,bool profile_hiz,
         const std::filesystem::path& control) {
    Video video;
    std::unique_ptr<SDL_Window,decltype(&SDL_DestroyWindow)> window(
        SDL_CreateWindow("Surface regression",compare||profile_hiz?1280:320,compare||profile_hiz?720:240,
                         Renderer::window_flags()|SDL_WINDOW_HIDDEN),SDL_DestroyWindow);
    check(window!=nullptr,SDL_GetError());
    const bool stock=family && std::string_view(family)=="--stock";
    const auto dir=stock?std::filesystem::path{}:family?std::filesystem::absolute(family):
                   std::filesystem::path(SDL_GetBasePath())/"shaders";
    Renderer renderer;
    renderer.initialize(window.get(),default_validation_enabled,PresentPreference::immediate,RunMode::scene,
        64,64,AntiAliasingSettings{.method=AntiAliasingMethod::off},true,false,true,
        LightingSettings{.dynamic=true,.voxel_gi=false,.cycle=false,.hour=14.0},
        RenderFixture::none,ModelVertexFormat::automatic,{},false,default_scene_draw_capacity,MeshShaderMode::off,
        dir,{},control);
    const auto device=renderer.device_info();
    std::cout<<device.name<<" driver "<<device.driver_version<<" validation "<<device.validation
             <<" present "<<renderer.present_mode_name()<<"\n";
    std::string error;
    const SceneRenderView scene{.revision=2,.sky_visible=true,.sun_visible=true,.diagnostic_hud=false};
    if (!renderer.update_editor_scene(scene,std::filesystem::current_path(),error)) throw std::runtime_error(error);
    renderer.set_lighting_paused(true);
    auto view=glm::lookAt(glm::vec3{0,3,3},glm::vec3{0,0,0},glm::vec3{0,1,0});
    auto render=[&] {
        for (unsigned attempt=0;attempt<8;++attempt) {
            SDL_PumpEvents();
            FrameTimings timing{};
            if (renderer.draw_frame(timing,view,nullptr)) return timing;
        }
        throw std::runtime_error("draw_frame timed out");
    };
    auto next_capture=[&] {
        check(renderer.request_screenshot(),"capture request");
        for (unsigned i=0;i<8;++i) {
            render();
            if (auto image=renderer.take_completed_screenshot()) {
                check(bool(*image),"capture failed");
                return std::move(image->rgba);
            }
        }
        throw std::runtime_error("capture timed out");
    };
    auto capture=[&] {
        render();
        render();
        return next_capture();
    };
    const auto different=[](const auto& a,const auto& b) {
        check(a.size()==b.size(),"capture dimensions");
        unsigned changed=0;
        for (std::size_t i=0;i<a.size();i+=4)
            if (std::abs(int(a[i])-int(b[i]))>4 || std::abs(int(a[i+1])-int(b[i+1]))>4 ||
                std::abs(int(a[i+2])-int(b[i+2]))>4) ++changed;
        return changed;
    };
    const auto empty=capture();
    if (stock) {
        const auto bridge=make_gameplay_renderer_bridge(renderer);
        const SceneDocument document;
        const GameplayUpdateContext ctx{.scene=document,.renderer_bridge=&bridge};
        constexpr std::array<SurfaceVertex,4> plane{{{{-2,0,-2},0,0},{{-2,0,2},0,0},{{2,0,-2},0,0},{{2,0,2},0,0}}};
        constexpr std::array<unsigned,4> indices{0,1,2,3};
        constexpr SurfaceReservation reservation{4,4};
        const SurfaceChange insert{0,{plane,indices}},remove{0,{}};
        check(ctx.set_surface_geometry({{&reservation,1},{&insert,1}}) &&
              different(empty,capture())>1000,"direct project geometry with stock stages");
        check(ctx.set_surface_geometry({.changes={&remove,1}}) && different(empty,capture())<10,
              "stock surface removal");
        check(renderer.wait_idle(),"stock surface completion");
        std::cout<<"Stock surface GPU checks passed\n";
        return;
    }
    constexpr int n=1537;
    std::vector<SnowPrint> field(n*n);
    SnowRect all{0,0,n,n,field};
    UniformSnowGrid grid{{-36,36},.046875F,n,{&all,1}};
    const auto test_hiz=[&] {
        constexpr unsigned blocks=48*48;
        std::fill(field.begin(),field.end(),SnowPrint{});
        const UniformSnowGrid bed{{-36,36},.046875F,n,{&all,1}};
        SurfaceCompute dense{.grid=bed,.block=32,.vertices=289*blocks,.indices=560*blocks};
        dense.parameters[1]=16;
        auto visibility=renderer.visibility_settings();
        visibility.backend=VisibilitySettings::Backend::gpu;
        visibility.occlusion=true;
        visibility.frustum=true;
        const auto enable=[&](bool active) {
            // Keep the same backend, frustum, scene objects and shading.
            visibility.occlusion_threshold=active?1U:max_scene_draw_capacity;
            renderer.set_visibility_settings(visibility);
        };
        const auto camera=[](float x) {
            return glm::lookAt(glm::vec3{x,4,16},glm::vec3{x,0,-1},glm::vec3{0,1,0});
        };
        const auto counts=[&](bool active,bool wall) {
            const auto s=renderer.surface_visibility();
            std::cout<<"surface "<<(wall?"wall":"open")<<" active "<<s.hiz_active
                     <<" generated "<<s.generated<<" frustum "<<s.frustum_rejected
                     <<" occluded "<<s.occlusion_rejected<<" submitted "<<s.submitted<<std::endl;
            check(s.valid && s.hiz_active==active,"unexpected surface Hi-Z state");
            check(s.generated==s.submitted+s.frustum_rejected+s.occlusion_rejected,"camera counter balance");
            check((s.occlusion_rejected!=0)==(active && wall && control.empty()),"unexpected hidden geometry");
            return s;
        };
        for (const bool wall:{false,true}) {
            SceneGpuInstance occluder;
            occluder.model_row_0={5.F,0,0,wall?0.F:200.F};
            occluder.model_row_1={0,5.F,0,4.F};
            occluder.model_row_2={0,0,1.F,5.F};
            auto fixture=scene;
            fixture.revision=wall?4:3;
            // This point lies on the ray from the camera through the centre
            // of the moving auxiliary patch used below, behind the patch.
            SceneGpuInstance probe;
            probe.model_row_0={.09F,0,0,7.2F};
            probe.model_row_1={0,.09F,0,1.6F};
            probe.model_row_2={0,0,.09F,5.2F};
            probe.material.base_color={1,0,0,1};
            const std::array cubes{occluder,probe};
            fixture.cubes=std::span{cubes}.first(wall?2:1);
            const SceneNodeId wall_id{0,1};
            fixture.cube_ids={&wall_id,1};
            if (!renderer.update_editor_scene(fixture,std::filesystem::current_path(),error)) throw std::runtime_error(error);
            view=camera(0);
            enable(false);
            check(renderer.set_snow_tile(dense.submission()),"visibility fixture");
            const auto baseline=capture();
            const auto before=counts(false,wall);
            check(before.generated==512*blocks && before.frustum_rejected && before.submitted,"dense camera count");
            enable(true);
            const auto occluded=capture();
            const auto after=counts(true,wall);
            check(after.frustum_rejected==before.frustum_rejected && after.generated==before.generated,
                  "Hi-Z must preserve frustum and topology");
            std::cout<<"Hi-Z changed pixels "<<different(baseline,occluded)<<" exact "<<(baseline==occluded)<<std::endl;
            check(different(baseline,occluded)<10,"occlusion must preserve visible pixels");
            if (profile_hiz) {
                using Clock=std::chrono::steady_clock;
                for (bool moving:{false,true}) for (unsigned pair=0;pair<3;++pair) for (unsigned trial=0;trial<2;++trial) {
                    const bool active=(trial+pair)%2!=0;
                    if (!active && !control.empty()) continue;
                    enable(active);
                    PerformanceMetrics metrics;
                    double submitted=0;
                    constexpr int frames=480;
                    for (int i=-64;i<frames;++i) {
                        view=camera(moving?2.F*std::sin(.04F*float(i)):0.F);
                        const auto start=Clock::now();
                        auto t=render();
                        t.cpu_frame_ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
                        if (i>=0) {
                            metrics.record_frame(t);
                            const auto s=renderer.surface_visibility();
                            check(s.hiz_active==active && s.generated==s.submitted+s.frustum_rejected+s.occlusion_rejected,
                                  "visibility data tracks the moving camera");
                            submitted+=s.submitted;
                        }
                    }
                    const auto result=metrics.snapshot();
                    const auto& t=result.average;
                    counts(active,wall);
                    std::cout<<std::setprecision(5)<<"hiz "<<(wall?"wall":"open")<<" "<<(control.empty()?unsigned(active):2U)
                             <<" moving "<<moving<<" submitted "<<submitted/frames
                             <<" fps "<<result.average_fps<<" low "<<result.one_percent_low_fps<<" cpu "<<t.cpu_frame_ms
                             <<" fence "<<t.fence_wait_ms<<" acquire "<<t.acquire_ms<<" record "<<t.command_record_ms
                             <<" submit "<<t.queue_submit_ms<<" present "<<t.present_ms<<" gpu "<<t.gpu_frame_ms
                             <<" shadow "<<t.gpu_shadow_ms<<" geometry "<<t.gpu_geometry_ms
                             <<" post "<<t.gpu_postprocess_ms<<std::endl;
                }
                view=camera(0);
            }
            if (!wall || !control.empty()) continue;
            const auto move_wall=[&](float x) {
                auto row=occluder.model_row_0;
                row.w=x;
                check(renderer.set_runtime_transform(wall_id,{row,occluder.model_row_1,occluder.model_row_2}),
                      "move surface occluder");
            };
            enable(false);
            move_wall(200.F);
            const auto exposed=capture();
            check(different(exposed,baseline)>1000,"wall covers the test surface");
            enable(true);
            move_wall(0.F);
            capture();
            move_wall(200.F);
            check(different(next_capture(),exposed)<10,"scene movement must reveal the surface immediately");
            move_wall(0.F);
            // Compare the very first frame after disocclusion, before a new
            // pyramid can correct a bad result. Also cross the edge slowly.
            for (float x:{18.F,5.25F}) {
                view=camera(x);
                enable(false);
                const auto reference=capture();
                view=camera(x>10?0.F:5.F);
                enable(true);
                capture();
                view=camera(x);
                const auto revealed=next_capture();
                std::cout<<"camera "<<x<<" changed pixels "<<different(reference,revealed)<<std::endl;
                check(different(reference,revealed)<10,"newly exposed surface must not disappear");
            }
            view=camera(0);
            // Keep changing a small part of the bed and both patch streams
            // every frame. Distant blocks behind the wall should still cull.
            std::array<SnowPrint,31*31> elevation{};
            const SnowRect bump{897,609,31,31,elevation};
            const std::array<float,4> fixed{-6.F,1.5F,6.F,.55F},moving{6.F,2.F,7.F,.65F};
            SnowWork work{.packets={{ {},std::as_bytes(std::span{fixed}),std::as_bytes(std::span{moving}) }}};
            dense.grid.rects={&bump,1};
            dense.grid.work=&work;
            dense.grid.update_fixed=dense.grid.update_moving=true;
            const auto edit=[&](bool raised) {
                elevation.fill({raised?2.5F:0.F});
                work.fixed=work.moving=raised?1U:0U;
                check(renderer.set_snow_tile(dense.submission()),"dynamic occluder submission");
            };
            enable(false);
            edit(true);
            const auto raised=capture();
            check(different(raised,baseline)>100,"dynamic occluders are visible");
            enable(true);
            capture();
            check(renderer.visibility_statistics().occlusion_rejected==1,"surface patch hides the scene probe");
            for (unsigned i=0;i<8;++i) {
                edit(i%2!=0);
                render();
            }
            counts(true,true);
            edit(false);
            check(different(next_capture(),baseline)<10,"removed occluders expose the bed immediately");
            edit(true);
            check(different(next_capture(),raised)<10,"new geometry survives the previous depth test");
            edit(false);
            render();
            for (unsigned kind=0;kind<4;++kind) {
                enable(false);
                constexpr std::array<SurfaceVertex,4> quad{{{{-1,0,-1},0,0},{{-1,0,1},0,0},
                                                            {{1,0,-1},0,0},{{1,0,1},0,0}}};
                constexpr std::array<unsigned,4> order{0,1,2,3};
                const SurfaceMesh flat{quad,order};
                const SurfaceReservation slot{4,4};
                const SurfaceChange part{0,flat};
                if (kind==0) check(renderer.set_snow_tile(bed.submission()),"uniform Hi-Z");
                if (kind==1) {
                    field[768*n+768].detail=1;
                    check(renderer.set_snow_tile(bed.clustered_submission(4,256)),"clustered Hi-Z");
                }
                if (kind==2) check(renderer.set_surface_geometry({{&slot,1},{&part,1}}),"section Hi-Z");
                if (kind==3) check(renderer.set_snow_tile(flat.submission()),"mesh Hi-Z");
                const auto reference=capture();
                const auto total=renderer.snow_grid_triangles();
                enable(true);
                const auto result=capture();
                const auto s=counts(true,true);
                check(total==s.generated && different(reference,result)<10,"section visibility must preserve pixels");
            }
        }
        std::cout<<"Surface Hi-Z checks passed\n";
    };
    if (profile_hiz) {
        test_hiz();
        check(renderer.wait_idle(),"Hi-Z completion");
        return;
    }
    if (compare) {
        const float span=renderer.visibility_settings().snow_mesh_distance_m;
        grid.corner={-span*.5F,span*.5F};
        grid.spacing=span/(n-1);
        const auto sample=[](float x,float z) {
            // A smooth drift, narrow ridge, alternating impressions and a long furrow.
            const float ridge=x+.94F-.23F*std::sin(1.5F*z);
            const float h=.11F*std::sin(x*1.9F+z*.56F)+.05F*std::cos(z*3.1F)+
                          .24F*std::exp(-ridge*ridge*22.F)+.012F*std::sin(7.F*x+11.F*z);
            const float k=std::round(z/.53F);
            const float a=(x-.105F*std::cos(k*3.14159265F))/.083F, b=(z-.53F*k)/.158F;
            const float path=std::min(a*a+b*b,std::pow((x-.86F-.14F*std::sin(z*1.2F))/.132F,2.F));
            const float weight=(1.F-glm::smoothstep(.38F,1.6F,path))*(1.F-glm::smoothstep(6.F,6.35F,std::abs(z)));
            return SnowPrint{h-.095F*weight,static_cast<std::uint8_t>(230.F*weight),0,
                             static_cast<std::uint8_t>(weight>.001F)};
        };
        for (int z=0;z<n;++z) for (int x=0;x<n;++x)
            field[z*n+x]=sample(grid.corner.x+x*grid.spacing,grid.corner.y-z*grid.spacing);
        std::vector<SnowPrint> old(ContactSnowGrid::count);
        for (int z=0;z<ContactSnowGrid::width;++z) for (int x=0;x<ContactSnowGrid::width;++x)
            old[z*ContactSnowGrid::width+x]=field[ContactSnowGrid::offset(z)*n+ContactSnowGrid::offset(x)];
        SnowLayers legacy{.bed={grid.corner,grid.spacing,0,old,true,true},.update_bed=true};
        const auto save=[&](const std::string& file,const std::vector<std::uint8_t>& data) {
            const auto png=encode_png_rgba(data,1280,720);
            check(bool(png),"encode comparison");
            const auto path=file+".png";
            check(!std::filesystem::exists(path),"use an empty comparison directory");
            std::ofstream out(path,std::ios::binary);
            out.write(reinterpret_cast<const char*>(png.bytes.data()),static_cast<std::streamsize>(png.bytes.size()));
            out.close();
            check(bool(out),"write comparison");
        };
        const auto camera=[](float offset) {
            return glm::lookAt(glm::vec3{.37F,1.07F,1.24F-offset},glm::vec3{.1F,-.07F,-.85F-offset},glm::vec3{0,1,0});
        };
        std::vector<std::uint8_t> reference;
        using Clock=std::chrono::steady_clock;
        std::cout<<"span "<<span<<" resolution 1280x720\n";
        for (unsigned pair=0;pair<3;++pair) for (unsigned m=0;m<6;++m) {
            const unsigned mode=(m+2*pair)%6;
            const std::string label=std::array{"legacy","dense","stride2","stride4","stride8","stride4_all"}[mode];
            const auto stride=std::array{0U,0U,2U,4U,8U,4U}[mode];
            auto visibility=renderer.visibility_settings();
            visibility.frustum=mode!=5;
            renderer.set_visibility_settings(visibility);
            const auto tile=mode==0?legacy.computed_submission():mode==1?grid.submission():
                grid.clustered_submission(stride,SnowGridClusters::capacity_limit(stride));
            check(renderer.set_snow_tile(tile),"comparison grid");
            view=camera(0);
            if (!pair) {
                const auto color=capture();
                if (mode==0) reference=color;
                std::cout<<label<<" pixels changed vs old "<<different(reference,color)<<"\n";
                save(label,color);
                if (renderer.set_wireframe(true)) {
                    save(label+"_wire",capture());
                    check(renderer.set_wireframe(false),"wire off");
                }
                view=camera(3.8F);
                save(label+"_ahead",capture());
            }
            PerformanceMetrics metrics;
            constexpr int warm=24,frames=96;
            for (int i=-warm;i<frames;++i) {
                const auto begin=Clock::now();
                view=camera(std::max(i,0)*.043F);
                auto timing=render();
                timing.cpu_frame_ms=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
                if (i>=0) metrics.record_frame(timing);
            }
            const auto result=metrics.snapshot();
            const auto& t=result.average;
            std::cout<<label<<" triangles "<<renderer.snow_grid_triangles()<<" fps "<<result.average_fps
                     <<" low "<<result.one_percent_low_fps<<" cpu "<<t.cpu_frame_ms<<" fence "<<t.fence_wait_ms
                     <<" acquire "<<t.acquire_ms<<" record "<<t.command_record_ms<<" submit "<<t.queue_submit_ms
                     <<" present "<<t.present_ms<<" gpu "<<t.gpu_frame_ms<<" shadow "<<t.gpu_shadow_ms
                     <<" geometry "<<t.gpu_geometry_ms<<" post "<<t.gpu_postprocess_ms<<std::endl;
        }
        check(renderer.wait_idle(),"comparison completion");
        return;
    }
    check(renderer.set_snow_tile(grid.submission()),"full grid");
    check(renderer.snow_grid_triangles()==2*(n-1)*(n-1),"fixed topology count");
    const auto flat=capture();
    check(different(flat,empty)>1000,"grid visible");
    std::array<SnowPrint,33*33> edit{};
    edit.fill({.4F,255,128});
    const SnowRect local{n/2-16,n/2-16,33,33,edit};
    grid.rects={&local,1};
    check(renderer.set_snow_tile(grid.submission()),"rectangle");
    const auto partial=capture();
    check(different(flat,partial)>200,"visible partial update");
    for (int z=0;z<local.height;++z)
        std::copy_n(edit.data()+z*local.width,local.width,field.data()+(local.z+z)*n+local.x);
    grid.rects={&all,1};
    check(renderer.set_snow_tile(grid.submission()),"full reference");
    const auto reference=capture();
    std::cout<<"partial vs full changed pixels "<<different(partial,reference)
             <<" exact RGBA match "<<(partial==reference)<<"\n";
    check(different(partial,reference)<10,"partial result must match full including border normals");
    auto vis=renderer.visibility_settings();
    vis.frustum=false;
    renderer.set_visibility_settings(vis);
    check(different(reference,capture())<10,"section culling must preserve pixels");
    vis.frustum=true;
    renderer.set_visibility_settings(vis);
    if (benchmark) {
        using Clock=std::chrono::steady_clock;
        for (unsigned run=0;run<6;++run) {
            const bool regional=(run%2)==1;
            PerformanceMetrics metrics;
            double submission=0;
            grid.rects=regional?std::span{&local,1}:std::span<const SnowRect>{&all,1};
            constexpr unsigned warm=20, frames=120;
            for (unsigned i=0;i<warm+frames;++i) {
                // Identical input and rendered geometry, including the shadow passes.
                const float height=i%2?.4F:.3F;
                edit[0].height=height;
                field[local.z*n+local.x].height=height;
                const auto begin=Clock::now();
                check(renderer.set_snow_tile(grid.submission()),"benchmark submission");
                const auto submitted=Clock::now();
                auto t=render();
                t.cpu_frame_ms=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
                if (i<warm) continue;
                submission+=std::chrono::duration<double,std::milli>(submitted-begin).count();
                metrics.record_frame(t);
            }
            const auto s=metrics.snapshot();
            const auto& t=s.average;
            std::cout<<(regional?"rect":"full")<<" fps "<<s.average_fps<<" low "<<s.one_percent_low_fps
                     <<" update "<<submission/frames<<" frame "<<t.cpu_frame_ms<<" fence "<<t.fence_wait_ms
                     <<" acquire "<<t.acquire_ms<<" record "<<t.command_record_ms<<" submit "<<t.queue_submit_ms
                     <<" present "<<t.present_ms<<" gpu "<<t.gpu_frame_ms<<" shadow "<<t.gpu_shadow_ms
                     <<" geometry "<<t.gpu_geometry_ms<<" post "<<t.gpu_postprocess_ms<<"\n";
        }
    }
    // A persistent mark crosses a four-cluster corner. Rebase the window
    // by whole coarse cells while keeping the mark at the same world point.
    std::fill(field.begin(),field.end(),SnowPrint{});
    grid.rects={&all,1};
    check(renderer.set_snow_tile(grid.clustered_submission(4,256)),"cluster baseline");
    const auto clean=capture();
    constexpr unsigned base=2*((n-1)/4)*((n-1)/4);
    check(renderer.snow_grid_triangles()==base,"coarse baseline");
    edit.fill({.4F,255,128,1});
    grid.rects={&local,1};
    check(renderer.set_snow_tile(grid.clustered_submission(4,256)),"cluster edit");
    const auto clustered=capture();
    const auto faces=renderer.snow_grid_triangles();
    check(faces>base && different(clean,clustered)>200,"visible subdivision");
    const auto stamp=[&](int shift) {
        std::fill(field.begin(),field.end(),SnowPrint{});
        for (int z=0;z<local.height;++z)
            std::copy_n(edit.data()+z*local.width,local.width,field.data()+(local.z+z)*n+local.x-shift);
        grid.corner.x=-36.F+shift*grid.spacing;
        grid.rects={&all,1};
        check(renderer.set_snow_tile(grid.clustered_submission(4,256)),"rebase");
        check(renderer.snow_grid_triangles()==faces,"detail independent of window centre");
        const auto pixels=capture();
        std::cout<<"cluster shift "<<shift<<" changed pixels "<<different(pixels,clustered)<<"\n";
        check(different(pixels,clustered)<10,"no pop after rebase or full resubmission");
    };
    stamp(0);
    stamp(384);
    stamp(-384);
    stamp(0);
    vis.frustum=false;
    renderer.set_visibility_settings(vis);
    check(different(clustered,capture())<10,"cluster culling preserves results");
    vis.frustum=true;
    renderer.set_visibility_settings(vis);
    check(renderer.set_snow_tile(grid.clustered_submission(4,256,2)) &&
          renderer.snow_grid_triangles()<faces && different(clean,capture())>200,
          "custom subdivision factor produces visible local geometry");
    check(renderer.set_snow_tile(grid.clustered_submission(4,256)) &&
          different(clustered,capture())<10,"restoring refinement restores the image");
    if (family) {
        // The optional fixture places two visible 7x7 squares above the grid.
        const std::array<float,4> fixed{-1.F,.7F,0.F,.16F}, moving{1.F,.7F,0.F,.16F};
        SnowWork work{};
        work.packets[1]=std::as_bytes(std::span{fixed});
        work.packets[2]=std::as_bytes(std::span{moving});
        work.fixed=work.moving=1;
        grid.rects={};
        grid.work=&work;
        grid.update_fixed=grid.update_moving=true;
        check(renderer.set_snow_tile(grid.clustered_submission(4,256)),"stage 4/5");
        const auto both=capture();
        grid.update_fixed=false;
        work.moving=0;
        check(renderer.set_snow_tile(grid.clustered_submission(4,256)),"remove moving");
        const auto one=capture();
        check(different(both,one)>50 && different(one,clustered)>50,"independent patch streams");
        grid.update_fixed=true;
        work.fixed=0;
        check(renderer.set_snow_tile(grid.clustered_submission(4,256)),"remove fixed");
        check(different(clustered,capture())<10,"patch removal restores surface");
        grid.update_fixed=grid.update_moving=false;
        grid.work=nullptr;
    }
    grid.rects={&local,1};
    edit.fill({});
    check(renderer.set_snow_tile(grid.clustered_submission(4,256)) &&
          renderer.snow_grid_triangles()==base && different(capture(),clean)<10,"refill releases detail");
    std::array<SurfaceVertex,4> quad{{{{-2,0,-2},1,0},{{-2,0,2},1,0},{{2,0,-2},1,0},{{2,0,2},1,0}}};
    constexpr std::array<unsigned,4> strip{0,1,2,3};
    SurfaceMesh mesh{quad,strip};
    check(renderer.set_snow_tile(mesh.submission()),"arbitrary mesh");
    const auto original=capture();
    check(different(original,empty)>1000,"custom strip visible");
    quad[0].position[1]=1.F;
    const SurfaceVertexRange range{0,{quad.data(),1}};
    SurfaceMesh patch{.updates={&range,1}};
    check(renderer.set_snow_tile(patch.submission()),"vertex range");
    check(different(original,capture())>50,"changed strip visible");
    quad[0].position[1]=0.F;
    // Two separate triangle strips, different reservation sizes and local indices.
    const std::array<SurfaceReservation,2> layout{{{4,6},{7,7}}};
    constexpr std::array<unsigned,3> second{2,1,3};
    const SurfaceChange parts[]={{0,{quad,std::span{strip}.first(3)}},{1,{quad,second}}};
    check(renderer.set_surface_geometry({layout,parts}) && different(original,capture())<10,
          "project geometry reproduces single strip across independent slots");
    const auto change=[&](SurfaceMesh next) {
        const SurfaceChange part{1,next};
        return renderer.set_surface_geometry({.changes={&part,1}});
    };
    check(change({}) && renderer.snow_grid_triangles()==1,"drop one surface");
    const auto half=capture();
    check(different(original,half)>100 && different(empty,half)>100,"other slot remains visible");
    check(change({quad,second}),"reuse reservation");
    render();
    check(change({.indices=std::span{strip}.first(3)}) && different(half,capture())<10,
          "index-only edit after skipped revision");
    quad[3].position[1]=1.F;
    const SurfaceVertexRange tip{3,std::span{quad}.last(1)};
    check(change({.indices=second,.updates={&tip,1}}) && different(original,capture())>50,
          "local vertex and index edit");
    quad[3].position[1]=0.F;
    check(change({.updates={&tip,1}}) && different(original,capture())<10,"local vertex restoration");
    check(renderer.set_surface_geometry({layout}) && !renderer.snow_grid_triangles() &&
          different(empty,capture())<10,"empty layout clears all draws");
    {
        constexpr unsigned size=129,blocks=16;
        std::vector<SnowPrint> heights(size*size);
        const SnowRect full{0,0,size,size,heights};
        SurfaceCompute g{.grid={{-4,4},.0625F,size,{&full,1}},.block=32,.halo=2,
                         .vertices=5*blocks,.indices=16*blocks};
        g.parameters[15]=17;
        if (family && std::filesystem::exists(dir/"surface_topology.comp.spv")) {
            const auto submit=[&] {check(renderer.set_snow_tile(g.submission()),"project topology submission");};
            submit();
            const auto plane=capture();
            check(different(empty,plane)>1000 && renderer.snow_grid_triangles()==32,
                  "GPU-generated strips with completed statistics");
            const SnowPrint marker{1.F,0,0,1};
            const SnowRect single{48,48,1,1,{&marker,1}};
            g.grid.rects={&single,1};
            submit();
            const auto fan=capture();
            check(different(fan,plane)>50 && renderer.snow_grid_triangles()==34,
                  "one dirty block changes both visible topology and triangle count");
            heights[48*size+48]=marker;
            g.grid.rects={&full,1};
            submit();
            check(different(fan,capture())<10,"local compute and full compute agree");
            g.grid.rects={};
            std::array<SurfaceAllocation,blocks> allocations{};
            for (unsigned i=0;i<blocks;++i) allocations[i]={5*i,16*i,5,16};
            std::swap(allocations[5],allocations[15]);
            g.allocations=allocations;
            submit();
            check(different(fan,capture())<10 && renderer.snow_grid_triangles()==34,
                  "project can move an edited block within the output pool");
            g.allocations={};
            vis.frustum=false;
            renderer.set_visibility_settings(vis);
            check(different(fan,capture())<10,"GPU view and shadow culling preserve pixels");
            vis.frustum=true;
            renderer.set_visibility_settings(vis);
            for (unsigned flag:{1U,2U,0U}) {
                g.parameters[0]=flag;
                submit();
                const auto pixels=capture();
                check(different(pixels,flag?empty:fan)<10 && renderer.snow_grid_triangles()==(flag?0U:34U),
                      "empty or oversized GPU counts cannot issue a draw");
            }
            const std::array<float,4> fixed{-1.F,1.5F,0.F,.16F},moving{1.F,1.5F,0.F,.16F};
            SnowWork work{.packets={{ {},std::as_bytes(std::span{fixed}),std::as_bytes(std::span{moving}) }},
                          .fixed=1,.moving=1};
            g.grid.work=&work;
            g.grid.update_fixed=g.grid.update_moving=true;
            submit();
            const auto two=capture();
            g.grid.update_fixed=false;
            work.moving=0;
            submit();
            const auto one=capture();
            check(different(one,two)>50 && different(fan,one)>50,"GPU topology and stages 4/5 coexist");
            g.grid.update_fixed=true;
            work.fixed=0;
            submit();
            check(different(fan,capture())<10,"independent stage retirement");
            g.grid.update_fixed=g.grid.update_moving=false;
            g.grid.work=nullptr;
            // Reallocate with work still in flight, then reuse smaller pools.
            for (unsigned step:{8U,16U,32U,4U,32U}) {
                g.block=step;
                const auto count=((size-1)/step)*((size-1)/step);
                g.vertices=count*5;
                g.indices=count*16;
                g.grid.rects={&full,1};
                submit();
                render();
            }
            for (unsigned i=0;i<12;++i) {
                g.parameters[0]=1U-i%2;
                g.grid.rects={};
                submit();
                render();
            }
            check(different(fan,capture())<10 && renderer.snow_grid_triangles()==34,
                  "graphics-queue reuse after alternating edits and live resizes");
            // Exercise the full input field with a shared device pool, one
            // changed workgroup and a nontrivial halo. Both paths produce
            // the very same indices, positions and counts for every frame.
            std::fill(field.begin(),field.end(),SnowPrint{});
            g.grid=UniformSnowGrid{{-36,36},.046875F,n,{&all,1}};
            g.vertices=4'000'000;
            g.indices=12'000'000;
            g.halo=5;
            submit();
            capture();
            constexpr unsigned across=(n-1)/32,point=n/2+16;
            check(renderer.snow_grid_triangles()==2*across*across,"large sparse pool, short draws");
            auto& tip_sample=field[point*n+point];
            tip_sample=marker;
            const SnowRect vertex{point,point,1,1,{&tip_sample,1}};
            g.grid.rects={&vertex,1};
            submit();
            const auto local_image=capture();
            check(renderer.snow_grid_triangles()==2*across*across+2,"large sparse output delta");
            g.grid.rects={&all,1};
            submit();
            check(capture()==local_image,"identical sparse and full GPU output");
            if (profile_topology) {
                using Clock=std::chrono::steady_clock;
                for (unsigned rep=0;rep<6;++rep) {
                    const bool incremental=rep%2!=0;
                    g.grid.rects=incremental?std::span{&vertex,1}:std::span<const SnowRect>{&all,1};
                    PerformanceMetrics metrics;
                    double update_ms=0;
                    constexpr unsigned warm=24,frames=96;
                    for (unsigned i=0;i<warm+frames;++i) {
                        tip_sample.height=i%2?1.F:.5F;
                        const auto start=Clock::now();
                        submit();
                        const auto uploaded=Clock::now();
                        auto timing=render();
                        timing.cpu_frame_ms=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
                        if (i<warm) continue;
                        update_ms+=std::chrono::duration<double,std::milli>(uploaded-start).count();
                        metrics.record_frame(timing);
                    }
                    const auto result=metrics.snapshot();
                    const auto& t=result.average;
                    std::cout<<(incremental?"block":"all")<<" triangles "<<renderer.snow_grid_triangles()
                        <<" update "<<update_ms/frames<<" fps "<<result.average_fps<<" low "<<result.one_percent_low_fps
                        <<" cpu "<<t.cpu_frame_ms<<" fence "<<t.fence_wait_ms<<" acquire "<<t.acquire_ms
                        <<" record "<<t.command_record_ms<<" submit "<<t.queue_submit_ms<<" present "<<t.present_ms
                        <<" gpu "<<t.gpu_frame_ms<<" shadow "<<t.gpu_shadow_ms<<" geometry "<<t.gpu_geometry_ms
                        <<" post "<<t.gpu_postprocess_ms<<std::endl;
                }
            }
            std::cout<<"Project topology GPU checks passed\n";
        } else check(!renderer.set_snow_tile(g.submission()),"topology shader is optional");
    }
    for (int side:{129,70,129}) {
        const SnowRect rect{0,0,side,side,std::span{field}.first(side*side)};
        const UniformSnowGrid resized{{-3,3},.08F,side,{&rect,1}};
        check(renderer.set_snow_tile(resized.submission()),"resize");
        render();
    }
    std::vector<SnowPrint> adaptive(WideSnowGrid::count);
    SnowLayers legacy{.bed={{-36,36},.046875F,0,adaptive,true,true},.update_bed=true};
    check(renderer.set_snow_tile(legacy.computed_submission()),"adaptive mode");
    render();
    render();
    grid.rects={&all,1};
    grid.update_fixed=grid.update_moving=false;
    grid.work=nullptr;
    check(renderer.set_snow_tile(grid.submission()),"restore after adaptive");
    render();
    check(renderer.set_surface_data({}) && !renderer.snow_grid_triangles() && !renderer.snow_height({0,0}),"clear");
    render();
    if (family && std::filesystem::exists(dir/"surface_topology.comp.spv")) test_hiz();
    check(renderer.wait_idle(),"completion");
    std::cout<<"Surface GPU checks passed\n";
}
}
int main(int argc,char** argv) {
    const bool benchmark=argc>1 && std::string_view(argv[1])=="--benchmark";
    const bool compare=argc>1 && std::string_view(argv[1])=="--compare";
    const bool topology=argc>2 && std::string_view(argv[2])=="--profile-topology";
    const bool control=argc==4 && std::string_view(argv[2])=="--profile-scene-only";
    const bool hiz=control || (argc>2 && std::string_view(argv[2])=="--profile-hiz");
    try { run(argc>1 && !benchmark && !compare?argv[1]:nullptr,benchmark,compare,topology,hiz,control?argv[3]:""); return 0; }
    catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
