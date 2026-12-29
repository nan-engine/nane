#include "renderer.hpp"
#include "scene_document.hpp"
#include <SDL3/SDL.h>
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using namespace nane;
constexpr int width = 1440, height = 900;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
struct Video {
    Video() { check(SDL_Init(SDL_INIT_VIDEO), SDL_GetError()); }
    ~Video() { SDL_Quit(); }
};

SceneGpuInstance box(glm::vec3 p, glm::vec3 e, glm::vec3 color = glm::vec3(.4F)) {
    SceneGpuInstance b;
    b.model_row_0 = {e.x, 0, 0, p.x};
    b.model_row_1 = {0, e.y, 0, p.y};
    b.model_row_2 = {0, 0, e.z, p.z};
    b.material.base_color = glm::vec4(color, 1);
    return b;
}

void run(bool profile, bool foliage, bool open, bool mesh, bool clusters) {
    Video video;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
        SDL_CreateWindow("Hi-Z regression", width, height, Renderer::window_flags() | SDL_WINDOW_HIDDEN),
        SDL_DestroyWindow);
    check(window != nullptr, SDL_GetError());
    Renderer renderer;
    renderer.initialize(window.get(), default_validation_enabled, PresentPreference::immediate,
        RunMode::scene, 64, 64, AntiAliasingSettings{.method=AntiAliasingMethod::off}, true, false, true,
        LightingSettings{.dynamic=true, .voxel_gi=false, .cycle=false, .hour=14.0},
        RenderFixture::none, ModelVertexFormat::automatic, {}, clusters, default_scene_draw_capacity,
        mesh ? MeshShaderMode::on : MeshShaderMode::off);
    renderer.set_lighting_paused(true);
    const auto device = renderer.device_info();
    std::cout << device.name << " driver " << device.driver_version << " validation " << device.validation
              << " present " << renderer.present_mode_name() << std::endl;

    constexpr SceneNodeId remote{0, 1}, wall{1, 1}, right{2, 1}, leaf{3, 1};
    const std::array ids{remote, wall, right};
    const auto left = box({-6, 4, 0}, {5, 5, .3F}, {.1F, .2F, .7F});
    std::vector<SceneGpuInstance> objects{
        box({0, 4, -60}, {.4F, .4F, .4F}), left, box({6, 4, 0}, {5, 5, .3F})};
    // Keep both walls out of the CPU occluder shortlist to isolate GPU Hi-Z.
    for (int i = 0; i < 64; ++i) objects.push_back(box({800.F+i, 0, 0}, {12, 12, 12}));
    if (open) objects[1].model_row_0.w = objects[2].model_row_0.w = 200.F;
    std::vector<SceneModelInstance> leaves;
    for (int k = 0; k < 2; ++k)
        for (int y = 0; y < 80; ++y)
            for (int x = 0; x < 150; ++x) {
                auto b = box({(x-74.5F)*.24F, (y-39.5F)*.19F+4, -12.F-k*2},
                             {.075F, .085F, .05F}, {.8F, .6F, .04F});
                if (foliage)
                    leaves.push_back({b.model_row_0, b.model_row_1, b.model_row_2, "leaf.naneasset.json"});
                else objects.push_back(b);
            }
    if (!profile && foliage) leaves.front().id = leaf;
    SceneRenderView scene{.cubes=objects, .models=leaves, .revision=2, .sky_visible=true, .sun_visible=true,
                          .diagnostic_hud=false, .cube_ids=ids};
    const auto load = [&] {
        std::string error;
        if (!renderer.update_editor_scene(scene, std::filesystem::current_path(), error))
            throw std::runtime_error(error);
    };
    load();
    auto settings = renderer.visibility_settings();
    settings.backend = VisibilitySettings::Backend::gpu;
    settings.occlusion = true;
    const auto enable = [&](bool active) {
        settings.occlusion_threshold = active ? 1U : max_scene_draw_capacity;
        renderer.set_visibility_settings(settings);
    };
    enable(true);
    const auto camera = [](float x) {
        return glm::lookAt(glm::vec3{x, 4, 18}, glm::vec3{x, 4, 0}, glm::vec3{0, 1, 0});
    };
    auto view = camera(0);
    const auto render = [&] {
        for (unsigned i = 0; i < 8; ++i) {
            SDL_PumpEvents();
            FrameTimings timing{};
            if (renderer.draw_frame(timing, view, nullptr)) return timing;
        }
        throw std::runtime_error("draw_frame timed out");
    };
    const auto move = [&](SceneNodeId id, const SceneGpuInstance& value) {
        check(renderer.set_runtime_transform(id, {value.model_row_0, value.model_row_1, value.model_row_2}),
              "runtime transform failed");
    };
    for (int i = 0; i < 8; ++i) render();
    check(renderer.gpu_visibility_active(), "GPU visibility inactive");
    const auto reference = renderer.visibility_statistics().occlusion_rejected;
    const auto path = renderer.mesh_shader_stats();
    std::cout << "mesh draws " << path.draw_commands << " tasks " << path.tasks
              << " cluster groups " << renderer.visibility_statistics().cluster_groups << std::endl;
    std::cout << "stationary rejected " << reference << std::endl;
    check(open || reference > 10000, "expected occluders in the depth pyramid");

    for (const auto step : {0.F, .02F, .2F, 2.F, 200.F}) {
        if (open && step != 2.F) continue;
        PerformanceMetrics metrics;
        double total = 0, triangles = 0;
        unsigned low = UINT32_MAX, high = 0;
        const int frames = profile ? 360 : 24;
        for (int i = profile ? -96 : -8; i < frames; ++i) {
            const auto start = std::chrono::steady_clock::now();
            auto object = objects[0];
            object.model_row_0.w = (step > 10.F ? 300.F : 0.F) + (i%2 == 0 ? step : 0.F);
            move(remote, object);
            auto t = render();
            t.cpu_frame_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now()-start).count();
            if (i < 0) continue;
            metrics.record_frame(t);
            const auto& stats = renderer.visibility_statistics();
            total += stats.occlusion_rejected;
            low = std::min(low, stats.occlusion_rejected);
            high = std::max(high, stats.occlusion_rejected);
            triangles += stats.triangles;
        }
        const auto result = metrics.snapshot();
        const auto& t = result.average;
        std::cout << std::setprecision(5) << "step " << step << " rejected " << total/frames << " min " << low << " max " << high
                  << " triangles " << triangles/frames << " fps " << result.average_fps
                  << " low " << result.one_percent_low_fps << " cpu " << t.cpu_frame_ms
                  << " prepare " << t.scene_prepare_ms << " fence " << t.fence_wait_ms << " acquire " << t.acquire_ms << " record " << t.command_record_ms
                  << " submit " << t.queue_submit_ms << " present " << t.present_ms << " gpu " << t.gpu_frame_ms
                  << " visibility " << t.gpu_visibility_ms << " geometry " << t.gpu_geometry_ms
                  << " shadow " << t.gpu_shadow_ms << " post " << t.gpu_postprocess_ms << std::endl;
        if (!open) check(low >= reference * 9 / 10, "remote motion invalidated unrelated depth");
    }

    if (!profile && !open) {
        const auto capture = [&] {
            check(renderer.request_screenshot(), "capture request failed");
            for (int i = 0; i < 8; ++i) {
                render();
                if (auto image = renderer.take_completed_screenshot()) {
                    check(bool(*image), "capture failed");
                    return std::move(image->rgba);
                }
            }
            throw std::runtime_error("capture timed out");
        };
        const auto compare = [](const char* label, const auto& a, const auto& b) {
            check(a.size() == b.size() && !a.empty(), "capture sizes");
            unsigned different = 0;
            int peak = 0;
            for (std::size_t i = 0; i < a.size(); i += 4) {
                if (a[i] == b[i] && a[i+1] == b[i+1] && a[i+2] == b[i+2]) continue;
                if (!different)
                    std::cout << "pixel " << (i/4)%width << ',' << (i/4)/width << " RGB "
                              << int(a[i]) << ' ' << int(a[i+1]) << ' ' << int(a[i+2]) << " vs "
                              << int(b[i]) << ' ' << int(b[i+1]) << ' ' << int(b[i+2]) << '\n';
                for (unsigned j = 0; j < 3; ++j)
                    peak = std::max(peak, std::abs(int(a[i+j]) - int(b[i+j])));
                ++different;
            }
            std::cout << label << " changed pixels " << different << " peak " << peak << std::endl;
            check(different == 0, "rendering differs from the frustum-only reference");
        };
        auto away = left;
        away.model_row_0.w = -100;
        auto thin = left;
        thin.model_row_0.x = .2F;
        auto rotated = left;
        rotated.model_row_0 = {0, 0, .3F, -6};
        rotated.model_row_2 = {-5, 0, 0, 0};
        auto crossing = left;
        crossing.model_row_0.w = 0.F;
        crossing.model_row_2.w = 18.F;
        for (bool binned : {false, true}) {
            settings.coarse_front_to_back = binned;
            const auto reveal = [&](SceneNodeId id, const char* label, const SceneGpuInstance& start,
                                    const SceneGpuInstance& end, float offset = 0, bool snap = false) {
                const auto first = [&](bool active) {
                    enable(active);
                    view = camera(0);
                    move(id, start);
                    for (int j = 0; j < 5; ++j) render();
                    view = camera(offset);
                    move(id, end);
                    if (snap) renderer.snap_runtime_transforms();
                    // Request before submitting the first changed frame. A later
                    // screenshot would let the new pyramid conceal a one-frame hole.
                    return capture();
                };
                const auto expected = first(false);
                compare("repeat frustum", expected, first(false));
                compare(label, expected, first(true));
                for (int j = 0; j < 4; ++j) render();
                compare("settled", expected, capture());
            };
            reveal(wall, "teleport", left, away);
            reveal(wall, "return", away, left);
            reveal(wall, "shrink", left, thin);
            reveal(wall, "rotate", left, rotated);
            reveal(wall, "camera and object", left, away, .03F);
            reveal(wall, "eye plane", crossing, away);
            reveal(wall, "snap", left, away, 0, true);
            if (foliage) {
                // Cover many smaller leaves with a single alpha-tested model.
                // The wall is still away after the preceding reveal.
                const auto near_leaf = box({-4, 4, 6}, {2, 3, .1F});
                const auto gone_leaf = box({-100, 4, 6}, {2, 3, .1F});
                reveal(leaf, "foliage exit", near_leaf, gone_leaf);
                const auto exposed_leaves = capture();
                reveal(leaf, "foliage entry", gone_leaf, near_leaf);
                check(exposed_leaves != capture(), "the foreground leaf must affect the image");
                const auto& original = leaves.front();
                move(leaf, {.model_row_0=original.model_row_0, .model_row_1=original.model_row_1,
                            .model_row_2=original.model_row_2});
            }
            const auto both = [&](bool active) {
                enable(active);
                move(wall, left);
                move(right, objects[2]);
                for (int j = 0; j < 5; ++j) render();
                move(wall, thin);
                move(wall, away);
                move(right, away);
                return capture();
            };
            const auto exposed = both(false);
            compare("both walls", exposed, both(true));
            move(right, objects[2]);
        }
        // Replacing the document retires both the old node and its mask.
        const auto snapshot = [&](bool removed) {
            ++scene.revision;
            scene.cubes = std::span{objects}.subspan(removed ? 2 : 0);
            scene.cube_ids = std::span{ids}.subspan(removed ? 2 : 0);
            load();
        };
        for (bool remove : {true, false}) {
            enable(false);
            snapshot(remove);
            const auto expected = capture();
            enable(true);
            snapshot(!remove);
            for (int j = 0; j < 5; ++j) render();
            snapshot(remove);
            compare(remove ? "remove" : "add", expected, capture());
        }
    }
    check(renderer.wait_idle(), "GPU completion");
}
} // namespace

int main(int argc, char** argv) {
    try {
        const auto has = [&](std::string_view flag) { return std::find(argv + 1, argv + argc, flag) != argv + argc; };
        run(has("--profile"), has("--foliage"), has("--open"), has("--mesh"), has("--clusters"));
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
