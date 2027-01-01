#include "provider_project.hpp"
#include "lighting.hpp"
#include "voxel_debug.hpp"
#include "shadow_coverage.hpp"
#include "shadow_source_pages.hpp"
#include "spot_depth_cache.hpp"
#include "spot_receiver.hpp"
#include "spot_shadow_atlas.hpp"
#include "snow_surface.hpp"
#include "weather_json.hpp"
#include "ocean_spectrum.hpp"
#include "thunderstorm.hpp"
#include "camera_projection.hpp"
#include "cluster_depth.hpp"
#include "volume_visibility.hpp"
#include "spom_visibility.hpp"
#include "precipitation_shaders.hpp"
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <memory>
namespace {
void expect(bool ok, const char *message) {
    if (!ok) {
        std::fprintf(stderr, "FAILED: %s\n", message);
        std::exit(1);
    }
}
void shadow_page_tests() {
    using namespace nane;
    constexpr unsigned count = 1025;
    std::vector<Bounds> boxes(2 * count + 3);
    for (unsigned i = 3; i < boxes.size(); ++i) {
        const float x = float(int((i * 17U) % 53U) - 26) * 47.F;
        const float z = float(int((i * 23U) % 59U) - 29) * 47.F;
        boxes[i] = {{x, float(i % 16U), z}, {3.F, 14.F, 4.F}};
    }
    boxes[3] = {{0.F, 150.F, -80.F}, glm::vec3(1.F)};
    ShadowSourcePages pages;
    pages.add_group(boxes, 0, 3);
    pages.add_group(boxes, 3, count);
    pages.add_group(boxes, 3 + count, count);
    expect(!pages.contains(2) && pages.contains(3) && pages.page_count() > 2,
           "small and large dynamic groups can share one shadow work list");
    std::vector<unsigned> ids;
    ids.reserve(boxes.size());
    std::vector<bool> selected(boxes.size());
    std::array<ShadowCasterVolume, 4> volumes{};
    const auto check = [&]() {
        const bool changed = pages.select(volumes);
        expect(!pages.select(volumes), "stable receiver volumes do not rewrite a frame slot");
        ids.clear();
        pages.append(ids);
        std::fill(selected.begin(), selected.end(), false);
        bool second = false;
        for (const auto id : ids) {
            expect(id >= 3 && id < boxes.size() && !selected[id], "unique original instance ID");
            selected[id] = true;
            if (id >= 3 + count) second = true;
            else expect(!second, "one contiguous run per shadow group after selection");
        }
        for (unsigned i = 3; i < boxes.size(); ++i)
            for (const auto& v : volumes)
                if (v.intersects(boxes[i].center, boxes[i].extent))
                    expect(selected[i], "no fine shadow candidate is lost by the broad phase");
        return changed;
    };
    for (unsigned k = 0; k < 48; ++k) {
        const float angle = .24F * float(k);
        const glm::vec3 eye(90.F*std::sin(angle), 2, 60.F*std::cos(angle));
        const auto view = glm::lookAt(eye, eye + glm::vec3(std::sin(angle), 0, -std::cos(angle)), glm::vec3(0,1,0));
        const auto light = glm::normalize(glm::vec3(.91F, .03F+float(k%7U)*.15F, -.4F));
        const auto matrices = shadow_cascades(view, 1.75F, light, 2048, 70.F);
        for (unsigned i = 0; i < volumes.size(); ++i)
            volumes.at(i) = shadow_caster_volume(view, matrices.at(i), i, 1.75F, 70.F, 2048, 1440, {2.F,true});
        check();
    }
    expect(!ids.empty() && ids.size() < count * 2, "reject distant pages");
    unsigned moved = 3;
    while (moved < boxes.size() && selected[moved]) ++moved;
    const auto previous = ids.size();
    pages.mark_moving(moved);
    boxes[moved] = {{0.F,0.F,0.F},glm::vec3(1.F)};
    expect(check() && selected[moved] && ids.size() <= previous + ShadowSourcePages::page_width,
           "a previously rejected source re-enters immediately without promoting other pages");
    volumes[0] = {};
    check();
    expect(ids.size() == count * 2, "disabled receivers keep all sources");
    pages.clear();
    pages.add_group(boxes, 3, count, true);
    pages.add_group(boxes, 3 + count, count, true);
    ids.clear();
    (void)pages.select(volumes);
    pages.append(ids);
    expect(ids.empty(), "a restored static group never also draws over itself");
    pages.mark_moving(3 + count);
    pages.mark_moving(4 + count);
    pages.mark_moving(4 + count);
    expect(pages.select(volumes), "first move activates a cached tree under an unchanged view");
    pages.append(ids);
    expect(ids.size() == count && std::ranges::all_of(ids, [](unsigned id) { return id >= 3 + count; }),
           "the second group enters the work list exactly once and the first stays cached");
    ids.clear();
    pages.mark_moving(3);
    expect(pages.select(volumes), "another group can leave the depth cache");
    pages.append(ids);
    expect(ids.size() == count * 2, "successive promotions retain previous casters");
    pages.clear();
    expect(!pages.page_count() && !pages.contains(moved), "a replacement scene forgets old source ownership");
    boxes[5].center.x = std::numeric_limits<float>::infinity();
    pages.add_group(boxes, 3, count);
    expect(!pages.contains(6), "a non-finite source leaves its group on the dense path");
}
} // namespace
int main(int argc, char** argv) {
    shadow_page_tests();
    const ProviderProject project(argc, argv);
    {
        constexpr std::array<std::uint32_t, nane::model_lod_count> counts{6000, 3000, 2100, 1200, 0, 300};
        constexpr std::array<std::uint32_t, nane::model_lod_count> ends{2000, 1500, 1000, 600, 0, 240};
        expect(nane::skin_shadow_levels(300, 599, counts, ends) == 0b001110U,
               "shadow indices stay inside the skin prefix and preserve LOD0");
        expect(nane::skin_shadow_levels(300, 600, counts, ends) == 0b000110U,
               "the vertex end is exclusive even when the proxy has fewer indices");
        expect(nane::skin_shadow_levels(300, 100, counts, ends) == 0b001110U &&
                   nane::skin_shadow_levels(0, 0, counts, ends) == 0U,
               "an absent or equally cheap authored LOD cannot be replaced");
    }
    {
        constexpr std::array<std::uint32_t, 13> decorations{
            0x07230203, 0x00010500, 0, 3, 0,
            (4U << 16U) | 71U, 1, 33, 22,  // Binding 22
            (4U << 16U) | 71U, 2, 1, 22};  // SpecId 22
        constexpr auto required = [](std::span<const std::uint32_t> words) {
            return nane::requires_inline_precipitation_lists(words);
        };
        static_assert(!required(std::span{decorations}.first<5>()));
        static_assert(required(std::span{decorations}.first<9>()));
        static_assert(required(std::span{decorations}.first<11>()));
        static_assert(!required(decorations));
        nane::SpotVisibility profile{};
        profile.enable(0);
        profile.enable(511);
        profile.enable(512);
        profile.enable(nane::SpotVisibility::window_size - 1);
        profile.enable(nane::SpotVisibility::window_size);
        expect(profile.mask[0] == 1U && profile.mask[15] == (1U << 31) &&
               profile.mask[16] == 1U && profile.mask.back() == (1U << 31),
               "visibility callback preserves its original page size");
        std::vector<nane::GpuPunctualLight> many(nane::maximum_local_lights);
        many[4096].position_range.w = many.back().position_range.w = 1.F;
        nane::SpotVisibilityBatch batch{};
        batch.collect({.visibility = [](std::uint64_t, bool, std::span<const nane::GpuPunctualLight> lights,
                                       nane::SpotVisibility& visibility) noexcept {
            for (std::size_t i = 0; i < lights.size(); ++i)
                if (lights[i].position_range.w > 0) visibility.enable(i);
        }}, many);
        expect(!batch.first.mask[0] && batch.words[128] == 1U &&
               batch.words.back() == (1U << 30), "mask includes lights above 4095 and a partial last page");
        batch.collect({}, {});
        expect(batch.words[128] == 0 && batch.words.back() == 0,
               "reused visibility storage clears all windows when the street is unloaded");
        auto requests = std::make_unique<nane::SpotShadowRequests>();
        for (auto& light : many) {
            light.direction_type = {0,-1,0,1};
            light.spot_scale_offset = {2,-1,0,0};
            light.color_intensity.w = 1;
        }
        many.back().spot_scale_offset.w = -2.F;
        requests->collect({}, many, {}, {}, true, nane::maximum_local_lights);
        expect(requests->selected.count == 1 &&
               requests->selected.lights[0].index == nane::maximum_local_lights - 1,
               "last source can cast a spot shadow independently of the size of the atlas");
        for (auto& light : many) light.spot_scale_offset.w = -2.F;
        requests->collect({}, many, {}, {}, true, nane::maximum_local_lights);
        expect(requests->selected.count == nane::max_spot_atlas_slots,
               "oversized caller capacity cannot overrun the bounded projection list");
    }
    {
        auto requests = std::make_unique<nane::SpotShadowRequests>();
        std::array<nane::GpuPunctualLight, 40> lights{};
        for (auto& light : lights) {
            light.direction_type = {0, -1, 0, 1};
            light.spot_scale_offset = {2, -1, 0, 0};
            light.color_intensity.w = 1;
        }
        lights[39].position_range.x = 500;
        const nane::SpotShadowSelector all{
            [](std::uint64_t, bool, const nane::SpotShadowView& view, std::span<std::uint32_t> out) noexcept {
                for (unsigned i = 0; i < out.size(); ++i)
                    out[i] = static_cast<unsigned>(view.candidates.size()) - i - 1;
                return out.size();
            }};
        requests->collect(all, lights, {}, {}, true, 40);
        expect(requests->selected.count == 40 && requests->selected.lights[0].index == 39,
               "project selects unmarked spots in its own order without a distance or mask cutoff");
        requests->collect(all, lights, {}, {}, true, 3);
        expect(requests->selected.count == 3 && requests->selected.lights[2].index == 37,
               "device layer capacity is passed to the selector");
        requests->collect({}, lights, {}, {}, true, 40);
        expect(!requests->selected.count, "no stale requests after module unload");
        lights[8].spot_scale_offset.w = lights[30].spot_scale_offset.w = -2;
        lights[8].direction_type = {1,0,0,1.75F};
        requests->collect({}, lights, {}, {}, true, 40);
        expect(requests->selected.count == 2 && requests->selected.lights[0].index == 8 &&
               requests->selected.lights[0].axis == glm::vec3(1,0,0),
               "authored spots cast shadows without a project selector");
        auto previous = std::make_unique<nane::SpotShadowSet>();
        previous->assign(requests->selected);
        std::swap(requests->selected.lights[0], requests->selected.lights[1]);
        requests->retain_layers(*previous);
        expect(requests->selected.same_layers(*previous), "priority reorder preserves allocated layers");
        requests->collect({[](std::uint64_t, bool, const nane::SpotShadowView&,
                               std::span<std::uint32_t> out) noexcept -> std::size_t {
                out[0] = out[1] = 4; out[2] = 9999; return 3;
            }}, lights, {}, {}, true, 40);
        expect(requests->selected.count == 1 && requests->selected.lights[0].index == 4,
               "discard invalid and duplicate project requests");
    }
    {
        auto history = std::make_unique<nane::SpotDepthCache>();
        auto spots = std::make_unique<nane::SpotShadowSet>();
        spots->count = 2;
        spots->lights[0] = {3,{0,10,0,20},1};
        spots->lights[1] = {5,{100,10,0,20},1};
        std::array<nane::SpotRegion,2> regions{};
        std::array<nane::SpotDepthCache::Caster,2> casters{};
        casters[0].bounds.center = {-4,0,0};
        casters[1].order = 1;
        casters[1].bounds.center = {100,1,0};
        const auto tick = [&](unsigned first=0,unsigned revision=1) {
            history->update(*spots,512,revision,std::span(casters).subspan(first),regions);
        };
        tick();
        expect(regions[0].right == 512 && regions[1].bottom == 512, "first use initializes the entire image");
        tick();
        expect(regions[0].empty() && regions[1].empty(), "no work for a static scene");
        casters[0].bounds.center.x = 4;
        tick();
        expect(regions[0].left < 154 && regions[0].right > 358 && regions[0].top > 0 && regions[1].empty(),
               "update old and new footprints without invalidating unrelated lights");
        casters[0].pose++;
        tick();
        expect(!regions[0].empty() && regions[0].left > 256 && regions[1].empty(), "pose can change inside identical bounds");
        tick(1);
        expect(!regions[0].empty() && regions[1].empty(), "clear removed silhouette");
        spots->lights[1].position_range.x += 1.F;
        tick(1);
        expect(regions[0].empty() && regions[1].right == 512, "moved light refreshes one complete layer");
        auto& rotated = spots->lights[0];
        rotated.orient({1,0,0});
        tick(1);
        expect(regions[0].right == 512 && regions[1].empty(), "rotation refreshes only its own layer");
        tick(1);
        expect(regions[0].empty(), "stationary horizontal light reuses its depth");
        const nane::Bounds front{{8,10,0},{.3F,.4F,.5F}}, behind{{-8,10,0},{.3F,.4F,.5F}};
        const auto footprint = nane::spot_region(rotated,front,512);
        expect(nane::intersects_spot(rotated,front) && !nane::intersects_spot(rotated,behind) &&
               footprint.left<256 && footprint.right>256 && footprint.top<256 && footprint.bottom>256 &&
               nane::spot_region(rotated,behind,512).empty(), "forward and rear caster culling");
        rotated.orient({0,0,-1});
        expect(nane::intersects_spot(rotated,{{0,10,-8},{1,1,1}}), "negative Z uses a nondegenerate basis");
        tick(1,2);
        expect(regions[0].right == 512 && regions[1].right == 512, "scene rebuild drops history");
        history->initialized = false;
        tick(1,2);
        expect(regions[0].right == 512 && regions[1].right == 512, "resource recreation drops history");
    }
    {
        nane::SpotDirtyRects dirty{};
        dirty.include({10, 10, 50, 50});
        dirty.include({3900, 3900, 3950, 3950});
        std::uint64_t area = 0;
        for (unsigned i = 0; i < dirty.count; ++i) area += dirty.rects[i].area();
        expect(dirty.count == 2 && area * 20ULL < 4096ULL * 4096ULL,
               "disjoint moving casters stay in separate small dirty rects");

        dirty.include({58, 20, 90, 60}); // Within 16 px coalesce_pad of {10,10,50,50}
        expect(dirty.count == 2, "adjacent dirty rects within pad coalesce into one");

        dirty.clear();
        std::array<nane::SpotRegion, 24> many{};
        for (unsigned i = 0; i < many.size(); ++i) {
            const unsigned x = (i % 6U) * 500U + 10U;
            const unsigned y = (i / 6U) * 500U + 10U;
            many[i] = {x, y, x + 40U, y + 40U};
            dirty.include(many[i]);
        }
        expect(dirty.count <= nane::SpotDirtyRects::max_rects, "dirty rect list stays bounded on overflow");
        for (const auto r : many) {
            bool covered = false;
            for (unsigned i = 0; i < dirty.count; ++i) {
                const auto d = dirty.rects[i];
                if (d.left <= r.left && d.top <= r.top && d.right >= r.right && d.bottom >= r.bottom) {
                    covered = true;
                    break;
                }
            }
            expect(covered, "overflow merge covers every submitted dirty rect");
        }

        auto history = std::make_unique<nane::SpotDepthCache>();
        auto spots = std::make_unique<nane::SpotShadowSet>();
        spots->count = 2;
        spots->lights[0] = {3, {0, 10, 0, 20}, 1};
        spots->lights[1] = {5, {100, 10, 0, 20}, 1};
        std::array<nane::SpotDirtyRects, 2> multi{};
        std::array<nane::SpotDepthCache::Caster, 3> casters{};
        casters[0].order = 0;
        casters[0].bounds = {{-8, 0, -8}, {0.5F, 1.0F, 0.5F}};
        casters[0].pose = 1;
        casters[1].order = 1;
        casters[1].bounds = {{8, 0, 8}, {0.5F, 1.0F, 0.5F}};
        casters[1].pose = 1;
        casters[2].order = 2;
        casters[2].bounds = {{100, 0, 0}, {0.5F, 1.0F, 0.5F}};
        casters[2].pose = 1;

        history->update(*spots, 4096, 1, casters, multi);
        expect(multi[0].is_full(4096) && multi[1].is_full(4096), "multi-rect first use fills all layers");

        history->update(*spots, 4096, 1, casters, multi);
        expect(multi[0].empty() && multi[1].empty(), "multi-rect static scene is clean");

        casters[0].pose = 2;
        casters[1].bounds.center.x = 8.2F;
        history->update(*spots, 4096, 1, casters, multi);
        std::uint64_t lamp0_area = 0;
        for (unsigned i = 0; i < multi[0].count; ++i) lamp0_area += multi[0].rects[i].area();
        expect(multi[0].count == 2 && lamp0_area * 20ULL < 4096ULL * 4096ULL && multi[1].empty(),
               "independent pose and distant mover keep disjoint dirty rects and clean sibling lamp");

        history->update(*spots, 4096, 1, casters, multi, true);
        expect(multi[0].is_full(4096) && multi[1].is_full(4096), "force_full_reset refreshes all layers");
    }
    {
        using namespace nane;
        const glm::vec2 scale{.91F, -1.62F}, pixel{1.F / 2560.F, 1.F / 1440.F};
        SpotShadowSet::Light lamp{4U, {0, 0, 6, 28}, .7F};
        lamp.orient({0, 0, 1});
        expect(spot_receiver(lamp, 512, glm::mat4(1.F), scale, pixel).region.empty(),
               "a beam behind the camera pointing away has no visible receivers");
        lamp.orient({0, 0, -1});
        auto incoming = spot_receiver(lamp, 512, glm::mat4(1.F), scale, pixel);
        expect(!incoming.region.empty() && incoming.accepts({{0, 0, 4}, {.3F,.3F,.3F}}, {0,0,6}),
               "an offscreen occluder between a light and a visible wall still casts a shadow");

        // Sample receiver rays at multiple depths including a translated and
        // rotated camera. All neighbouring PCF rays must survive both tests.
        unsigned checked = 0, clipped = 0;
        for (const float turn : {0.F, 1.3F, 3.F}) {
            const auto eye = glm::vec3(1750.F, 2.F, -230.F);
            const auto view = glm::lookAtRH(eye, eye + glm::vec3(std::sin(turn),0,-std::cos(turn)), {0,1,0});
            for (const auto offset : {glm::vec3(-11,2,2), glm::vec3(8,1,-6), glm::vec3(-10,1,-14)}) {
                const auto origin = eye + offset;
                lamp.position_range = {origin, 28.F};
                for (const auto axis : {glm::vec3(1,0,-1), glm::vec3(-1,-.3F,-1), glm::vec3(.6F,0,1)}) {
                    lamp.orient(glm::normalize(axis));
                    for (const unsigned edge : {128U, 1024U}) {
                        const auto result = spot_receiver(lamp, edge, view, scale, pixel);
                        const auto rect = result.region;
                        if (!rect.empty() && rect.area() < edge * edge) ++clipped;
                        for (int x = -8; x <= 8; ++x) for (int y = -8; y <= 8; ++y) {
                            if (x*x + y*y > 64) continue;
                            const glm::vec2 uv{float(x)/8.F, float(y)/8.F};
                            const auto ray = lamp.axis + lamp.slope * (uv.x * lamp.right + uv.y * lamp.up);
                            for (float z : {2.F, 10.F, 20.F, 27.F}) {
                                if (glm::length(z * ray) > lamp.position_range.w) continue;
                                const auto pos = view * glm::vec4(origin + z * ray, 1.F);
                                if (pos.z > -.1F || std::abs(pos.x * scale.x) > -pos.z ||
                                    std::abs(pos.y * scale.y) > -pos.z) continue;
                                ++checked;
                                for (float dx : {-2.F, 2.F}) for (float dy : {-2.F, 2.F}) {
                                    const auto sample = glm::clamp((uv * .5F + .5F) * float(edge) +
                                        glm::vec2(dx,dy), glm::vec2(.5F), glm::vec2(float(edge) - .5F));
                                    expect(sample.x >= float(rect.left) && sample.x < float(rect.right) &&
                                           sample.y >= float(rect.top) && sample.y < float(rect.bottom),
                                           "visible filter footprint fits the shadow scissor");
                                    const auto tap = sample * (2.F / float(edge)) - 1.F;
                                    const auto d = lamp.axis + lamp.slope * (tap.x * lamp.right + tap.y * lamp.up);
                                    for (float t : {.15F,.99F})
                                        expect(result.accepts({origin + (z*t) * d, {}}, origin),
                                               "intervening casters on filter rays survive clipping");
                                }
                            }
                        }
                    }
                }
            }
        }
        expect(checked > 1000 && clipped > 0, "receiver coverage test exercises partial tiles");
    }
    {
        // Adaptive 2D spot shadow atlas allocator & hysteresis tests.
        expect(nane::spot_atlas_edge_for_resolution(1024, 4096) == 2048, "1024 resolution maps to 2048 atlas");
        expect(nane::spot_atlas_edge_for_resolution(2048, 4096) == 4096, "2048 resolution maps to 4096 atlas");
        expect(nane::spot_atlas_edge_for_resolution(4096, 2048) == 2048, "clamps atlas to maxImageDimension2D");
        expect(nane::spot_atlas_edge_for_resolution(2048, 256) == 0, "rejects tiny device dimension");

        expect(nane::choose_spot_tile_size(800.F, 4096) == 1024, "hero tier 1024");
        expect(nane::choose_spot_tile_size(400.F, 4096) == 512, "near tier 512");
        expect(nane::choose_spot_tile_size(200.F, 4096) == 256, "mid tier 256");
        expect(nane::choose_spot_tile_size(80.F, 4096) == 128, "far tier 128");
        expect(nane::choose_spot_tile_size(800.F, 2048) == 512, "2048 atlas caps tile at 512");
        // ±20% hysteresis holds 256 across 320..384 upgrade band and 112..140 downgrade band.
        expect(nane::choose_spot_tile_size(350.F, 4096, 256) == 256, "hysteresis holds upgrade below +20%");
        expect(nane::choose_spot_tile_size(390.F, 4096, 256) == 512, "hysteresis upgrades above +20%");
        expect(nane::choose_spot_tile_size(120.F, 4096, 256) == 256, "hysteresis holds downgrade above -20%");
        expect(nane::choose_spot_tile_size(100.F, 4096, 256) == 128, "hysteresis downgrades below -20%");

        auto allocator = std::make_unique<nane::SpotAtlasAllocator>();
        auto spots = std::make_unique<nane::SpotShadowSet>();
        std::array<nane::SpotAtlasTile, nane::max_spot_atlas_slots> tiles{};
        spots->count = 3;
        spots->lights[0] = {10, {0, 5, -5, 16}, 0.7F};
        spots->lights[1] = {20, {0, 5, -35, 16}, 0.7F};
        spots->lights[2] = {30, {0, 5, -140, 16}, 0.7F};
        const unsigned count1 = allocator->allocate(*spots, 4096, {0, 2, 0}, 60.F, 1080.F, tiles);
        expect(count1 == 3 && spots->count == 3, "allocator places all 3 lamps");
        expect(tiles[0].size > tiles[2].size, "closer lamp receives larger tile than distant lamp");
        // Verify non-overlapping placement inside atlas bounds.
        for (unsigned i = 0; i < count1; ++i) {
            expect(tiles[i].x + tiles[i].size <= 4096 && tiles[i].y + tiles[i].size <= 4096,
                   "tile fits inside atlas");
            for (unsigned j = i + 1; j < count1; ++j) {
                const bool sep = tiles[i].x + tiles[i].size <= tiles[j].x ||
                                 tiles[j].x + tiles[j].size <= tiles[i].x ||
                                 tiles[i].y + tiles[i].size <= tiles[j].y ||
                                 tiles[j].y + tiles[j].size <= tiles[i].y;
                expect(sep, "allocated atlas tiles do not overlap");
            }
        }
        const auto saved0 = tiles[0];
        const auto saved1 = tiles[1];
        // Reorder spots and confirm retained rects stay put.
        std::swap(spots->lights[0], spots->lights[1]);
        const unsigned count2 = allocator->allocate(*spots, 4096, {0, 2, 0}, 60.F, 1080.F, tiles);
        expect(count2 == 3 && tiles[0].same_rect(saved1) && tiles[1].same_rect(saved0),
               "retained tiles keep exact atlas rects across reorder");

        // Moving detection: changing pose flips moving=true; 2 still frames restore moving=false.
        spots->lights[0].position_range.x += 0.5F;
        (void)allocator->allocate(*spots, 4096, {0, 2, 0}, 60.F, 1080.F, tiles);
        expect(tiles[0].moving && !tiles[1].moving, "moved lamp marks moving=true without affecting sibling");
        (void)allocator->allocate(*spots, 4096, {0, 2, 0}, 60.F, 1080.F, tiles);
        expect(tiles[0].moving, "first still frame keeps moving=true");
        (void)allocator->allocate(*spots, 4096, {0, 2, 0}, 60.F, 1080.F, tiles);
        expect(!tiles[0].moving, "second still frame promotes back to stationary");

        // Reduce tile sizes under pressure before dropping any selected light.
        allocator->reset();
        spots->count = 20;
        for (unsigned i = 0; i < 20; ++i)
            spots->lights[i] = {100 + i, {0, 5, -5, 16}, 0.7F};
        const unsigned packed = allocator->allocate(*spots, 1024, {0, 2, 0}, 60.F, 1080.F, tiles);
        expect(packed == 20 && packed == spots->count, "tight atlas preserves every selected lamp");
        for (unsigned i = 0; i < packed; ++i) {
            expect(tiles[i].x + tiles[i].size <= 1024 && tiles[i].y + tiles[i].size <= 1024,
                   "tight tile inside bounds");
            for (unsigned j = i + 1; j < packed; ++j) {
                const bool sep = tiles[i].x + tiles[i].size <= tiles[j].x ||
                                 tiles[j].x + tiles[j].size <= tiles[i].x ||
                                 tiles[i].y + tiles[i].size <= tiles[j].y ||
                                 tiles[j].y + tiles[j].size <= tiles[i].y;
                expect(sep, "tight tiles never overlap");
            }
        }

        spots->count = nane::max_spot_atlas_slots;
        for (unsigned i = 0; i < spots->count; ++i)
            spots->lights[i] = {100 + i, {0, 5, -5, 16}, 0.7F};
        expect(allocator->allocate(*spots, 4096, {0, 2, 0}, 60.F, 1080.F, tiles) == nane::max_spot_atlas_slots,
               "all atlas slots fit even when every light requests the highest tier");
        const auto dense_tiles = tiles;
        (void)allocator->allocate(*spots, 4096, {0, 2, 0}, 60.F, 1080.F, tiles);
        for (unsigned i = 0; i < spots->count; ++i)
            expect(tiles[i].same_rect(dense_tiles[i]), "stable dense layout avoids rebaking cached tiles");
        expect(allocator->allocate(*spots, 512, {0, 2, 0}, 60.F, 1080.F, tiles) == 16,
               "only drop lights beyond absolute minimum tile capacity");
        for (unsigned i = 0; i < spots->count; ++i)
            expect(tiles[i].light_index == 100 + i, "small device preserves selection order");

        // Heterogeneous SpotDepthCache::update_atlas test.
        auto atlas_cache = std::make_unique<nane::SpotDepthCache>();
        spots->count = 2;
        spots->lights[0] = {1, {0, 10, 0, 20}, 1.F};
        spots->lights[1] = {2, {100, 10, 0, 20}, 1.F};
        tiles[0] = {0, 0, 512, false, 2, 1};
        tiles[1] = {512, 0, 256, true, 0, 2};
        std::array<nane::SpotDirtyRects, 2> dirty{};
        std::array<nane::SpotDepthCache::Caster, 1> cas{};
        cas[0].bounds = {{0, 0, 0}, {1, 1, 1}};
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(dirty[0].is_full(512) && dirty[1].is_full(256), "atlas cache initializes heterogeneous rects");
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(dirty[0].empty() && dirty[1].is_full(256),
               "stationary tile stays clean while moving tile refreshes every frame");
        tiles[1].moving = false;
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(dirty[0].empty() && dirty[1].is_full(256), "stopping must replace camera-clipped depth");
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(dirty[1].empty(), "the stationary replacement is reusable");
        tiles[1].size = 128;
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(dirty[0].empty() && dirty[1].is_full(128), "resized tile invalidates only itself");

        cas[0].bounds.center.y = -50.F;
        ++cas[0].first;
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(!dirty[0].empty(), "a departing caster invalidates its old footprint");
        cas[0].bounds.center.y -= 1.F;
        ++cas[0].first;
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(dirty[0].empty(), "out-of-range motion must not dirty a stationary tile");
        std::vector<nane::SpotDepthCache::Caster> crowded(atlas_cache->casters.size() + 1U);
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, crowded, dirty);
        expect(dirty[0].is_full(512) && !atlas_cache->initialized, "excess history requests a full repaint");
        atlas_cache->update_atlas(*spots, std::span(tiles).first(2), 1, cas, dirty);
        expect(dirty[0].is_full(512) && atlas_cache->initialized, "incremental tracking recovers after overflow");

        // clustered_light_depth_range skips zero-intensity/zero-range lights.
        std::array<nane::GpuPunctualLight, 2> range_lights{};
        range_lights[0].position_range = {0, 0, -20, 5};
        range_lights[0].color_intensity = {1, 1, 1, 10};
        range_lights[1].position_range = {0, 0, -900, 50};
        range_lights[1].color_intensity = {1, 1, 1, 0};
        const auto range = nane::clustered_light_depth_range(range_lights, glm::mat4(1.F));
        expect(range.y < 100.F, "inactive zero-intensity lights do not stretch cluster depth range");
    }
    {
        nane::WeatherSystem empty;
        nane::WeatherSettings all;
        all.clouds.enabled = all.rain.enabled = all.snow.enabled = true;
        empty.reset(all);
        empty.advance(1.0);
        expect(!empty.available() && !empty.clouds().enabled && !empty.rainfall() && !empty.snowfall() &&
               empty.water_clock() == 1 && empty.advance_hour(8, 1, 24) == 8, "core without weather");
        if (project.services.find) {
            nane::WeatherSystem loaded(project.services);
            expect(loaded.available() && loaded.channels().rain && loaded.channels().snow &&
                   loaded.channels().clouds && loaded.advance_hour(23, 2, 24) == 1, "complete provider graph");
        }
    }
    using namespace nane;
    {
        const SkyOccluderFace left{7, 1, 2, {-0.5F, 0}, {0.5F, 1}};
        auto right = left;
        right.center.x = 0.5F;
        const auto horizontal_coverage = [](const auto& faces) {
            const auto groups = group_sky_occluders(faces);
            float group = 0, total = 0;
            for (std::size_t i = 0; i < faces.size(); ++i) {
                const auto& f = faces[groups.order[i]];
                const float low = std::max(-0.5F, f.center.x - f.half_extent.x);
                const float high = std::min(0.5F, f.center.x + f.half_extent.x);
                group += std::max(0.F, high - low);
                if (groups.ends & (1U << i)) { total = std::max(total, group); group = 0; }
            }
            return total;
        };
        expect(horizontal_coverage(std::array{left, right}) == 1.F, "coplanar neighbors cover their shared seam");
        expect(horizontal_coverage(std::array{left, left}) == 0.5F, "duplicate blockers do not add coverage");
        auto beyond_gap = right;
        beyond_gap.center.x += 0.25F;
        expect(horizontal_coverage(std::array{left, beyond_gap}) == 0.75F, "gap between grouped faces admits sky");
        auto stacked = left, tilted = right, other_node = right;
        stacked.plane += 1.F;
        tilted.axis = 2;
        other_node.instance += 1;
        const auto groups = group_sky_occluders(std::array{left, stacked, tilted, other_node, right, right});
        expect(groups.order[0] == 0 && groups.order[1] == 4 && groups.ends == 0b111110U,
               "direction, instance, layer and overlap with any earlier group member partition blockers");
        expect(group_sky_occluders({}).ends == 0U, "empty selection has no group ends");
    }
    {
        const GiLightBounds volume({100.F, 150.F, -500.F, 2.F});
        expect(volume.intersects({65.F, 150.F, -500.F, 4.F}) &&
               volume.intersects({100.F, 314.F, -500.F, 5.F}) &&
               volume.intersects({100.F, 150.F, -340.F, .25F}),
               "all sides of the radiance apron accept off-camera and edge lights");
        expect(!volume.intersects({62.F, 150.F, -500.F, 2.F}) &&
               !volume.intersects({100.F, 315.F, -500.F, 2.F}) &&
               !volume.intersects({100.F, 150.F, -536.F, 1.F}),
               "outside lights cannot reach a radiance cell");
        const GiLightBounds shifted({100.F, 150.F, -600.F, 2.F});
        expect(shifted.intersects({100.F, 150.F, -536.F, 1.F}), "cascade position changes the light bounds");
    }
    {
        constexpr std::uint64_t large_range = 4ULL * 1024 * 1024 * 1024 - 1;
        expect(gi_cache_capacity(gi_max_triangles, gi_max_triangles, large_range) == gi_max_triangles,
               "small scenes keep the initial GI allocation");
        expect(gi_cache_capacity(gi_max_triangles, 9'123'381, large_range) == gi_triangle_cache_limit,
               "full source forest fits the bounded GI cache");
        const auto limited_range = 2'500'000ULL * sizeof(GiTriangle) + 17;
        expect(gi_cache_capacity(2'000'000, 2'400'000, limited_range) == 2'500'000 &&
                   gi_cache_capacity(2'000'000, 2'500'001, limited_range) == 0,
               "GI growth clamps to whole triangles within the device storage range");
        expect(gi_cache_capacity(gi_max_triangles, UINT64_MAX, large_range) == 0 &&
                   gi_cache_capacity(gi_max_triangles, gi_triangle_cache_limit + 1ULL, large_range) == 0 &&
                   gi_cache_capacity(0, 1, sizeof(GiTriangle)-1) == 0,
               "GI cache rejects overflow, hard-budget exhaustion and undersized buffers");
    }
    {
        const glm::mat4 view{1.F};
        const glm::vec2 projection{1.F, -2.F};
        std::array lights{
            GpuPunctualLight{.position_range = {0, 0, -10, 1}, .color_intensity = {1, 1, 1, 0}},
            GpuPunctualLight{.position_range = {0, 0, -10, 1}, .color_intensity = {1, 1, 1, 1},
                             .spot_scale_offset = {0, 0, 1.25F, 0}}};
        const auto visible = [&](bool night = false) {
            return clustered_light_candidates(lights, view, projection, night);
        };
        expect(!visible() && visible(true), "daytime excludes night-only and disabled emitters");
        auto& light = lights.back();
        light.spot_scale_offset.z = .25F;
        expect(visible(), "fractional volume density is not a night flag");
        light.position_range = {12, 0, -10, 1};
        expect(visible(), "cluster AABB touching the horizontal edge stays lit");
        light.position_range.x += .1F;
        expect(!visible(), "a sphere beyond every horizontal tile is excluded");
        light.position_range = {0, -6.5F, -10, 1};
        expect(visible(), "signed projection scale and vertical boundary");
        light.position_range.y -= .1F;
        expect(!visible(), "outside the vertical cluster extent");
        light.position_range = {0, 0, 2, 1};
        expect(!visible(), "a light entirely behind the camera cannot enter a cluster");
        light.position_range.z = .5F;
        expect(visible(), "a light spanning the eye can enter the first slice");
        light.position_range = {0, 0, -camera_far * 2.F, 1};
        expect(visible(), "last slice is not truncated by the camera far plane");
        light.position_range = {100012, 0, -10, 1};
        expect(!visible() && clustered_light_candidates(lights, glm::translate(view, {-100000.F, 0.F, 0.F}),
                                                        projection, false),
               "current camera and rounding guard at large coordinates");
        light.position_range = {0, 0, -1, 1};
        light.direction_type.w = 1.F;
        expect(visible() && !clustered_light_candidates({}, view, projection, false),
               "conservatively include a spot and handle removal");
    }
    {
        // Reduced SPIR-V instruction stream without debug names.
        std::array code{0x07230203U, 0x10500U, 0U, 12U, 0U,
                        0x30010U, 1U, 9U, 0x50048U, 5U, 4U, 35U, 16U,
                        0x40015U, 2U, 32U, 0U, 0x40017U, 4U, 2U, 2U,
                        0xa001eU, 5U, 2U, 3U, 2U, 2U, 4U, 6U, 6U, 6U,
                        0x40020U, 7U, 9U, 5U, 0x4003bU, 7U, 8U, 9U};
        expect(has_spom_visibility_layout(code, true) && !has_spom_visibility_layout(code, false),
               "relief resolve needs early tests and no depth replacement");
        for (std::size_t i = 0; i < code.size(); ++i)
            expect(!has_spom_visibility_layout(std::span{code}.first(i), true), "incomplete relief layout");
        code[7] = 12U;
        expect(has_spom_visibility_layout(code, false) && !has_spom_visibility_layout(code, true),
               "relief writer exports depth");
        code[12] = 20U;
        expect(!has_spom_visibility_layout(code, false), "wrong relief offset");
        code[12] = 16U;
        code[27] = 6U;
        expect(!has_spom_visibility_layout(code, false), "missing relief key pair");
    }
    {
        SpomPrimitiveAllocator ids;
        const auto a = ids.reserve(7351, 3, 18);
        const auto b = ids.reserve(7351, 3, 30);
        expect(a.valid() && b.valid() && a.key(7351, 0) == 0 && a.key(7352, 0) == 6 &&
               a.key(7353, 5) == 17 && b.key(7351, 0) == 18 && b.key(7353, 9) == 47,
               "relief IDs distinguish instances, overlapping triangles and sections of the same mesh");
        expect(!ids.reserve(0, 0, 3).valid() && !ids.reserve(1, 1, 0).valid() &&
               !ids.reserve(UINT32_MAX, 2, 3).valid() && ids.next == 48,
               "invalid relief draws leave the allocator unchanged");
        SpomPrimitiveAllocator large;
        const auto many = large.reserve(0, 3, UINT32_MAX);
        expect(many.valid() && many.key(2, UINT32_MAX / 3U - 1U) == UINT32_MAX - 1U &&
               !large.reserve(3, 1, 3).valid(), "clear value never aliases a relief primitive");
        SpomPrimitiveAllocator tail{UINT32_MAX - 3U};
        expect(!tail.reserve(9, 65536, 65536 * 3).valid() &&
               tail.reserve(100, 1, 9).key(100, 2) == UINT32_MAX - 1U,
               "oversized ranges cannot wrap or disable later bounded draws");
        const auto distance = .004321F;
        const auto packed = std::bit_cast<std::uint32_t>(distance) | 0x80000000U;
        expect(std::bit_cast<float>(packed & 0x7fffffffU) == distance,
               "relief LOD role preserves full ray precision");
    }
    {
        // A stripped or partially declared override must still draw.
        constexpr auto bits = [](float v) { return std::bit_cast<unsigned>(v); };
        std::array code{0x07230203U, 0x10500U, 0U, 8U, 0U,
                        0x40047U, 2U, 1U, 501U, 0x40047U, 3U, 1U, 502U, 0x40047U, 4U, 1U, 503U,
                        0x30016U, 1U, 32U, 0x40032U, 1U, 2U, bits(.8F),
                        0x40032U, 1U, 3U, bits(1.5F), 0x40032U, 1U, 4U, bits(8.F)};
        const auto bounds = light_volume_bounds(code);
        expect(bounds.valid() && bounds.minimum_metres == .8F && bounds.range_scale == 1.5F &&
               bounds.padding_pixels == 8.F, "volume bounds survive stripped debug names");
        for (std::size_t i = 0; i < code.size(); ++i)
            expect(!light_volume_bounds(std::span{code}.first(i)).valid(), "partial volume declarations cannot cull");
        code.back() = bits(std::numeric_limits<float>::infinity());
        expect(!light_volume_bounds(code).valid(), "non-finite light volume bounds");
        code.back() = bits(0.F);
        code[18] = 5U;
        expect(!light_volume_bounds(code).valid(), "volume constants require the declared float type");

        glm::mat4 vp{1.F};
        vp[2][3] = -1.F;
        vp[3][3] = 0.F;
        std::array lights{GpuPunctualLight{.position_range = {14, 0, -10, .1F}, .color_intensity = {1, 1, 1, 1}}};
        const auto visible = [&](bool night = false) {
            return light_volume_candidates(lights, vp, {}, .001F, night, bounds);
        };
        expect(!visible() && light_volume_candidates(lights, vp, {}, .001F, false, {}),
               "offscreen lights skip only declared volume stages");
        lights[0].position_range.x = 11.6F;
        expect(visible(), "fixed-size glow at screen edge");
        lights[0].position_range = {13, 0, -10, 1.F};
        expect(visible(), "displaced cone footprint");
        lights[0].position_range = {102, 0, -100, .01F};
        expect(visible(), "distant halo padding covers more than the source sphere");
        lights[0].position_range = {0, 0, .5F, .01F};
        expect(visible(), "near-plane crossing still contributes");
        lights[0].spot_scale_offset.z = 1.F;
        expect(!visible() && visible(true), "night-only volumes follow the current light buffer");
        lights[0].position_range.z = 2.F;
        expect(!visible(true), "light volumes beyond the camera plane");
    }
    {
        // Look along +X from a translated origin. Distances are view-space
        // depths; point and spot ranges must include their whole spheres.
        const glm::vec3 eye{10, 2, -5};
        const glm::mat4 view = glm::lookAtRH(eye, eye + glm::vec3{1, 0, 0}, {0, 1, 0});
        std::array lights{
            GpuPunctualLight{.position_range = {110, 0, 0, 10}, .color_intensity = {1, 1, 1, 1}},
            GpuPunctualLight{.position_range = {2'010, 0, 0, 20}, .direction_type = {1, 0, 0, 1}, .color_intensity = {1, 1, 1, 1}},
            GpuPunctualLight{.position_range = {-200, 0, 0, 10}, .color_intensity = {1, 1, 1, 1}},
        };
        const auto range = clustered_light_depth_range(lights, view);
        expect(range.x > camera_near && range.x <= 90 && range.y >= 2'020 && range.y < camera_far,
               "cluster slices cover near and distant lights in front of a rotated camera");
        lights[0].position_range = {10, 0, 0, 5};
        lights[1].position_range = {camera_far + 10, 0, 0, 20};
        const glm::vec2 full_range{camera_near, camera_far};
        expect(clustered_light_depth_range(lights, view) == full_range,
               "lights crossing either camera plane retain their visible influence");
        expect(clustered_light_depth_range({}, view) == full_range &&
                   clustered_light_depth_range(std::span{lights}.last(1), view) == full_range,
               "empty and fully clipped light sets keep a valid logarithmic range");
        const glm::vec2 room{camera_near, 12.F};
        expect(cluster_depth_log(full_range).w > camera_near &&
               cluster_depth_log(room).w == camera_near && cluster_depth_log(range).w == range.x,
               "only long views with close lights redistribute slices");
        for (const auto bounds : {room, range, full_range, glm::vec2{camera_near, 110.F}}) {
            const auto log = cluster_depth_log(bounds);
            for (unsigned i = 0; i <= 1024; ++i) {
                const float depth = bounds.x * std::exp2(std::log2(bounds.y / bounds.x) * float(i) / 1024.F);
                const float slice = std::clamp(std::floor(std::log2(depth) * log.x + log.y),
                                               0.F, float(local_light_cluster_z - 1));
                const float low = slice == 0.F ? 0.F : log.w * std::exp2(log.z * slice);
                const float high = log.w * std::exp2(log.z * (slice + 1.F));
                expect(depth >= low * (1.F - 1.e-5F) && depth <= high * (1.F + 1.e-5F),
                       "cluster culling covers the depth selected by surface shading");
            }
        }
    }
    {
        const PunctualLight point{.color = {1.0F, 0.5F, 0.25F},
                                  .intensity_candela = 120.0F,
                                  .range = 4.0F};
        expect(valid_punctual_light(point, PunctualLightType::point),
               "finite point-light photometric contract");
        expect(std::abs(punctual_distance_attenuation(1.0F, 2.0F) - 15.0F / 16.0F) < 1e-6F &&
                   std::abs(punctual_distance_attenuation(1.0F, 4.0F) - 255.0F / 256.0F) < 1e-6F &&
                   std::abs(punctual_distance_attenuation(2.0F, 4.0F) - 15.0F / 64.0F) < 1e-6F &&
                   punctual_distance_attenuation(4.0F, 4.0F) == 0.0F,
               "punctual cutoff follows the KHR inverse-square reference");
        expect(std::abs(punctual_distance_attenuation(0.0F, 4.0F) - 100.0F) < 0.001F,
               "punctual singularity is bounded at the documented source radius");

        PunctualLight spot = point;
        spot.inner_cone_degrees = 20.0F;
        spot.outer_cone_degrees = 30.0F;
        const float inner_cosine = std::cos(glm::radians(spot.inner_cone_degrees));
        const float outer_cosine = std::cos(glm::radians(spot.outer_cone_degrees));
        expect(valid_punctual_light(spot, PunctualLightType::spot) &&
                   punctual_spot_attenuation(inner_cosine, 20.0F, 30.0F) == 1.0F &&
                   punctual_spot_attenuation(outer_cosine, 20.0F, 30.0F) == 0.0F &&
                   punctual_spot_attenuation(-1.0F, 20.0F, 30.0F) == 0.0F,
               "spot cone has finite complementary endpoints");

        glm::mat4 world(1.0F);
        world[0][0] = 2.0F;
        world[1][1] = 3.0F;
        world[2][2] = 4.0F;
        world[3] = glm::vec4(3.0F, 2.0F, -7.0F, 1.0F);
        GpuPunctualLight gpu{};
        expect(make_gpu_punctual_light(spot, PunctualLightType::spot, world, gpu) &&
                   glm::vec3(gpu.position_range) == glm::vec3(3.0F, 2.0F, -7.0F) &&
                   gpu.position_range.w == 4.0F &&
                   glm::vec3(gpu.direction_type) == glm::vec3(0.0F, 0.0F, -1.0F) &&
                   gpu.direction_type.w == 1.0F && gpu.color_intensity.w == 120.0F,
               "GPU local light ignores node scale for direction and range");

        const auto photometry = gpu.color_intensity;
        const auto cone = gpu.spot_scale_offset;
        expect(set_punctual_light_pose(gpu, {1, 3, 4}, {-2, 0, 0}) &&
               gpu.position_range == glm::vec4(1, 3, 4, 4) && gpu.direction_type == glm::vec4(-1, 0, 0, 1) &&
               gpu.color_intensity == photometry && gpu.spot_scale_offset == cone,
               "moving a gameplay light retains its authored photometry and cone");
        expect(!set_punctual_light_pose(gpu, {9, 8, 7}, {0, 0, 0}) && gpu.position_range.x == 1,
               "a degenerate light pose preserves the last valid light");
        expect(gpu.spot_scale_offset.w == 0.F, "ordinary spot does not request a shadow map");
        expect(gpu.contributes_to_voxel_gi(), "an active indirect spot changes cached radiance");
        gpu.color_intensity.w = 0.F;
        expect(!gpu.contributes_to_voxel_gi(), "an extinguished spot has no incident flux");
        spot.cast_shadows = true;
        spot.voxel_gi = false;
        spot.night_only = true;
        expect(make_gpu_punctual_light(spot,PunctualLightType::spot,world,gpu) &&
               gpu.spot_scale_offset.w == -2.F && gpu.spot_scale_offset.z == 1.F && gpu.direction_type.w == 2.F,
               "spot shadows are independent of GI and night settings");
        expect(!gpu.contributes_to_voxel_gi(), "direct-only spots do not invalidate voxel lighting");
        spot.scattering_percent = 0;
        expect(make_gpu_punctual_light(spot,PunctualLightType::spot,world,gpu) &&
               gpu.direction_type.w == 1.75F && !gpu.contributes_to_voxel_gi() &&
               gpu.color_intensity == photometry, "zero scattering preserves direct spot light");
        spot.scattering_percent = 50;
        spot.voxel_gi = true;
        expect(make_gpu_punctual_light(spot,PunctualLightType::spot,world,gpu) &&
               gpu.direction_type.w == .875F && gpu.contributes_to_voxel_gi(),
               "volume control preserves indirect lighting");
        spot.scattering_percent = 101;
        expect(!valid_punctual_light(spot,PunctualLightType::spot), "reject excessive scattering");
        spot.scattering_percent = 100;
        spot.voxel_gi = false;
        expect(make_gpu_punctual_light(spot,PunctualLightType::point,world,gpu) &&
               gpu.spot_scale_offset.w > 0.F && gpu.direction_type.w == -1.F &&
               gpu.spot_scale_offset.x > 0.F && gpu.spot_scale_offset.x < spot.range,
               "changing a shadowed spot to a point requests a cube with a valid near plane");
        spot.cast_shadows = false;
        expect(make_gpu_punctual_light(spot,PunctualLightType::point,world,gpu) &&
               gpu.spot_scale_offset.w == 0.F && gpu.direction_type.w == -1.F,
               "a shadowless direct point requests neither cube nor spot map");
        expect(!gpu.contributes_to_voxel_gi(), "direct-only points do not invalidate voxel lighting");
        spot.voxel_gi = true;
        expect(make_gpu_punctual_light(spot, PunctualLightType::point, world, gpu) &&
               gpu.contributes_to_voxel_gi(), "opting a point back into GI changes cached radiance");
        spot.outer_cone_degrees = spot.inner_cone_degrees;
        expect(!valid_punctual_light(spot, PunctualLightType::spot) &&
                   !make_gpu_punctual_light(spot, PunctualLightType::spot, world, gpu),
               "invalid spot cone is rejected before GPU packing");
    }
    expect(wrap_day_hour(-1) == 23 && wrap_day_hour(48) == 0, "day wraps both directions");
    expect(std::isfinite(wrap_day_hour(std::numeric_limits<double>::infinity())),
           "nonfinite hours stay safe");
    expect(evaluate_sun(12).direction_intensity.w > 1 && evaluate_sun(0).direction_intensity.w == 0,
           "no solar energy at midnight");
    expect(glm::length(evaluate_sun(0).sky_zenith - evaluate_sun(24).sky_zenith) < 1e-6F,
           "midnight sky is periodic");
    {
        SolarDay site{48.8, -100, -6, std::chrono::year{1996}/1/28};
        const SolarOrbit winter{site};
        const auto direction = [&](double hour) { return glm::vec3(evaluate_sun(hour, winter).direction_intensity); };
        const auto noon = direction(winter.noon_hour);
        expect(std::abs(winter.noon_hour - 12.88) < .02 && std::abs(noon.x) < 1e-5F && noon.z > 0 &&
               std::abs(glm::degrees(std::asin(noon.y)) - 23.F) < .25F, "low southern winter transit on civil time");
        const auto rise = direction(8 + 16./60), set = direction(17.5);
        const float limb = std::sin(glm::radians(-.833F));
        expect(std::abs(rise.y - limb) < .002F && std::abs(set.y - limb) < .002F &&
               rise.x > .85F && set.x < -.85F && rise.z > .44F && set.z > .44F,
               "winter sunrise in the southeast and sunset in the southwest");
        expect(direction(0) == direction(24) && direction(7).y < 0 && direction(18).y < 0,
               "short day wraps through the winter night");
        site.utc_offset_hours += 1;
        expect(std::abs(SolarOrbit{site}.noon_hour - winter.noon_hour - 1) < 1e-6, "UTC offset shifts civil time");
        site.longitude += 15;
        expect(std::abs(SolarOrbit{site}.noon_hour - winter.noon_hour) < .001, "eastward longitude advances solar time");
        MoonSettings moon;
        moon.enabled = true;
        moon.phase = .5F;
        const auto full = evaluate_moon(moon, direction(0), winter);
        const auto stars = evaluate_star_sky(direction(0), full, 0, winter);
        expect(glm::length(glm::vec3(full.direction_radius) + direction(0)) < 1e-5F &&
               glm::length(glm::cross(glm::vec3(stars.center_stars), glm::vec3(stars.longitude90_band)) -
                           glm::vec3(stars.pole_moonlight)) < 1e-5F, "moon and galaxy share the tilted sky");
        LightingUniforms sky;
        sky.options.x = 1;
        for (const double hour : {9.2, 16.56}) {
            sky.cloud_layer = {1000, 500, 0, 4};
            const auto clear = evaluate_sun(hour, winter, sky, {});
            sky.cloud_layer.z = .55F;
            const auto partial = evaluate_sun(hour, winter, sky, {});
            sky.cloud_layer.z = 1;
            const auto dense = evaluate_sun(hour, winter, sky, {});
            expect(clear.sky_horizon == evaluate_sun(hour, winter).sky_horizon &&
                   clear.sky_horizon.r > partial.sky_horizon.r && partial.sky_horizon.r > dense.sky_horizon.r &&
                   dense.sky_horizon.b > dense.sky_horizon.r && partial.sky_horizon.r > partial.sky_horizon.b &&
                   dense.direction_intensity.w < .2F * clear.direction_intensity.w &&
                   glm::vec3(dense.direction_intensity) == glm::vec3(clear.direction_intensity),
                   "clouds soften both twilights without moving the sun");
            sky.sun_direction_intensity = dense.direction_intensity;
            sky.sun_color = dense.color;
            sky.sky_zenith = dense.sky_zenith;
            sky.sky_horizon = dense.sky_horizon;
            const auto fog = fog_illumination(sky);
            expect(fog.r < fog.b && fog.r < .35F, "opaque clouds remove orange fog");
            sky.cloud_layer.w = .05F;
            expect(evaluate_sun(hour, winter, sky, {}).sky_horizon.r > partial.sky_horizon.r,
                   "a thin layer passes more sunset light");
            sky.cloud_layer.w = 0;
            expect(evaluate_sun(hour, winter, sky, {}).direction_intensity == clear.direction_intensity,
                   "zero density retains clear sunlight");
        }
        sky.cloud_layer.w = 4;
        sky.cloud_gradient = {.01F, 0, 0, 1};
        sky.cloud_wind_shadow.x = 200;
        const auto clear = evaluate_sun(9, winter);
        expect(evaluate_sun(9, winter, sky, {260,0,0}).sky_horizon == clear.sky_horizon &&
               evaluate_sun(9, winter, sky, {0,1600,0}).sky_horizon == clear.sky_horizon &&
               evaluate_sun(9, winter, sky, {140,0,0}).sky_horizon.r < clear.sky_horizon.r,
               "advected front and observer height select the cloudy side");
        expect(evaluate_sun(12, {}, sky, {}).sky_zenith == evaluate_sun(12).sky_zenith &&
               evaluate_sun(0, {}, sky, {}).sky_horizon == evaluate_sun(0).sky_horizon,
               "high sun and deep night keep their original sky");
    }
    for (int minute = 0; minute < 1440; ++minute) {
        const auto sun = evaluate_sun(minute / 60.0);
        expect(std::abs(glm::length(glm::vec3(sun.direction_intensity)) - 1) < 1e-5F,
               "normalized finite sun direction");
        expect(glm::length(sun.sky_zenith - evaluate_sun((minute + 1) / 60.0).sky_zenith) < 0.04F,
               "continuous day/night sky");
    }
    LightingSettings settings;
    expect(valid_lighting_settings(settings), "defaults valid");
    settings.sky_intensity = std::numeric_limits<float>::quiet_NaN();
    expect(!valid_lighting_settings(settings), "nonfinite sky intensity rejected");
    settings.sky_intensity = -1.0F;
    expect(!valid_lighting_settings(settings), "negative sky intensity rejected");
    settings.sky_intensity = 1.0F;
    expect(settings.shadow_resolution == 2048, "default atlas size preserves existing rendering");
    for (const auto resolution : shadow_resolutions) {
        settings.shadow_resolution = resolution;
        expect(valid_lighting_settings(settings), "all shadow presets accepted");
    }
    for (const auto invalid : {0U, 512U, 2049U, 16384U, 0xffffffffU}) {
        settings.shadow_resolution = invalid;
        expect(!valid_lighting_settings(settings), "invalid shadow sizes rejected");
    }
    settings.shadow_resolution = 2048;
    const double initial_hour = settings.hour;
    for (bool gi : {false, true}) {
        settings.voxel_gi = gi;
        settings.hour = initial_hour;
        advance_lighting_clock(settings, 10.0, true);
        expect(settings.hour == initial_hour && settings.cycle,
               "pause freezes time without disabling cycle, with GI on and off");
        advance_lighting_clock(settings, 10.0, false);
        expect(settings.hour > initial_hour, "resume advances the same lighting clock");
        settings.cycle = false;
        const auto stopped_hour = settings.hour;
        advance_lighting_clock(settings, 10.0, false);
        expect(settings.hour == stopped_hour, "Advance time off stays stopped after resume");
        settings.cycle = true;
    }
    settings.hour = initial_hour;
    settings.dynamic = false;
    expect(!valid_lighting_settings(settings), "voxel GI requires dynamic lighting");
    settings.voxel_gi = false;
    expect(valid_lighting_settings(settings), "legacy fallback valid");
    settings.gi_extent = 0;
    expect(!valid_lighting_settings(settings), "reject zero volume");
    settings.gi_extent = 54;
    {
        auto debug = cycle_voxel_debug({}, false, false);
        expect(debug.view == VoxelDebugView::grid && !debug.cascade, "F12 opens the automatic grid");
        for (unsigned level = 1; level <= gi_cascade_count; ++level) {
            debug = cycle_voxel_debug(debug, true, false);
            expect(debug.cascade == level && debug.view == VoxelDebugView::grid, "isolate each GI level");
        }
        expect(cycle_voxel_debug(debug, true, false).cascade == 0, "cascade wraps to automatic");
        debug = cycle_voxel_debug(debug, false, false);
        expect(debug.view == VoxelDebugView::cascades && debug.cascade == gi_cascade_count, "keep isolation");
        debug = cycle_voxel_debug(debug, false, false);
        expect(debug.view == VoxelDebugView::voxels, "raw occupied cells follow blend weights");
        for (bool reset : {false, true}) {
            const auto closed = cycle_voxel_debug(debug, reset, reset);
            expect(closed.view == VoxelDebugView::off && !closed.cascade, "closing clears isolation");
        }
        expect(cycle_voxel_debug({}, true, false).cascade == 1, "Shift+F12 opens C1");
    }
    expect(gi_effective_distance(settings) == 324 && gi_cascades_for_distance(54, 324) == 5,
           "Valdoro uses five cascades without reducing its near resolution");
    expect(gi_cascades_for_distance(54, 13.5F) == 1 &&
           gi_cascades_for_distance(54, 13.51F) == 2 &&
           gi_cascades_for_distance(54, 54.01F) == 4,
           "coarser levels start at the beginning of the preceding fade");
    settings.gi_distance = 80;
    expect(gi_effective_distance(settings) == 80 && settings.gi_extent == 54,
           "camera range is independent of near grid width");
    settings.gi_distance = gi_max_distance;
    expect(valid_lighting_settings(settings) && gi_effective_distance(settings) == 324,
           "range is bounded by the outer grid");
    settings.gi_distance = std::numeric_limits<float>::quiet_NaN();
    expect(!valid_lighting_settings(settings), "non-finite GI distance rejected");
    settings.gi_distance = 0;
    settings.gi_extent = 64;
    settings.gi_update_hz = std::numeric_limits<float>::quiet_NaN();
    expect(!valid_lighting_settings(settings), "reject nonfinite update rate");
    {
        VoxelGridMotion motion;
        constexpr double step = 1.0 / 60.0;
        constexpr double interval = 1.0 / 30.0;
        glm::vec3 center{};
        motion.advance({}, step, 1, interval);
        bool predicted = false;
        for (int frame = 1; frame <= 12; ++frame) {
            const auto focus = glm::vec3(frame / 3.F, 0, 0);
            motion.advance(focus, step, 1, interval);
            center = motion.target(center, 1);
            predicted |= center.x == 8 && focus.x < 5;
            expect(glm::all(glm::lessThanEqual(glm::abs(focus - center), glm::vec3(5))),
                   "prefetch keeps the trailing face available");
            expect(motion.target({}, 2) == glm::vec3(0), "coarser grids retain independent snap distances");
        }
        expect(predicted, "motion starts the incoming slab before a cold scroll");
        for (int frame = 0; frame < 60; ++frame) {
            motion.advance({4, 0, 0}, step, 1, interval);
            expect(motion.target(center, 1) == center, "stopping on a seam does not undo prefetch");
        }
        for (int frame = 1; frame <= 24; ++frame) {
            motion.advance({4 - frame / 3.F, 0, frame / 3.F}, step, 1, interval);
            center = motion.target(center, 1);
        }
        expect(center == glm::vec3(-8, 0, 8), "negative coordinates and simultaneous two-axis prefetch");
        motion.advance({100, 3, -98}, step, 1, interval);
        center = motion.target(center, 1);
        expect(center == glm::vec3(104, 0, -96), "a cut snaps to the new view without extrapolation");
        motion.advance({100.5F, 3, -98}, 0.0, 1, interval);
        expect(motion.target(center, 1) == center, "a paused clock carries no previous velocity");
    }
    {
        DirtyVoxelBricks grid;
        grid.reset({0, 0, 0}, 0.5F);
        static_cast<void>(grid.take());
        grid.mark({{10, 6, 2}, {0, 0, 0}});
        grid.scroll({4, -4, 0});
        expect(!grid.intersects_dirty({{28, 28, 28}, {1, 1, 1}}) &&
               grid.intersects_dirty({{66, 28, 28}, {1, 1, 1}}) &&
               grid.intersects_dirty({{28, -2, 28}, {1, 1, 1}}) &&
               grid.intersects_dirty({{10, 6, 2}, {0, 0, 0}}),
               "diagonal prefetch budgets only exposed slabs and actual edits");
        const auto mask = grid.take();
        for (unsigned i = 0; i < mask.size(); ++i) {
            const unsigned x = i % 16, y = (i / 16) % 16, z = i / 256;
            expect(mask[i] == (x == 15 || y == 0 || (x == 1 && y == 2 && z == 0)),
                   "scroll preserves pending edits and exposes only the incoming slabs");
        }
        expect(grid.storage_offset() == (8U | (120U << 7)), "overlap addresses wrap in both directions");
        grid.scroll({0, 0, 0});
        expect(grid.storage_offset() == 0 && grid.count() == 496, "reverse scroll restores addressing");
        grid.scroll({0, 0, 64});
        expect(grid.storage_offset() == 0 && grid.count() == gi_brick_count, "disjoint teleport rebuilds every brick");

    }
    {
        DirtyVoxelBricks child, parent;
        parent.reset({-128, -128, -128}, 2);
        child.reset({-64, -64, -64}, 1);
        static_cast<void>(parent.take());
        static_cast<void>(child.take());
        child.scroll({-56, -64, -72});
        const auto overlap = voxel_overlap(parent, {-24, -32, -40, 1}, child.storage_offset());
        expect(overlap.first == glm::uvec3(36, 32, 28) && overlap.offset == child.storage_offset(),
               "a wrapped child maps to the correct parent cells");
        expect(overlap.contains({{0, 0, 0}, {54, 54, 54}}, parent) &&
               !overlap.contains({{-56, 0, 0}, {1, 1, 1}}, parent),
               "skip only fully covered surfaces, rasterize through the seam");
        expect(!voxel_overlap(parent, {}, 0).contains({{}, {}}, parent) &&
               !voxel_overlap(parent, {200, 0, 0, 1}, 0).contains({{}, {}}, parent) &&
               !voxel_overlap(parent, {-31.5F, -32, -32, 1}, 0).contains({{}, {}}, parent),
               "missing, disjoint and misaligned child grids cannot supply geometry");
        static_cast<void>(child.take());
        child.mark({{3, 2, 4}, {1, 1, 1}});
        child.propagate_to(parent);
        expect(parent.intersects_dirty({{3, 2, 4}, {1, 1, 1}}) &&
               !parent.intersects_dirty({{100, 100, 100}, {1, 1, 1}}),
               "a changed child invalidates only the affected parent region");
    }
    std::array<DirtyVoxelBricks, 2> grids{};
    auto &dirty = grids[0];
    grids[1].reset({0, 0, 0}, 2);
    static_cast<void>(grids[1].take());
    dirty.reset({0, 0, 0}, 1);
    expect(dirty.count() == gi_brick_count, "new volume requires complete initialization");
    static_cast<void>(dirty.take());
    dirty.mark({{-20, -20, -20}, {1, 1, 1}});
    expect(dirty.count() == 0, "outside changes do not dirty volume");
    dirty.mark({{8, 4, 4}, {0, 1, 1}});
    expect(dirty.count() == 2, "conservative voxelization at brick seam clears both sides");
    static_cast<void>(dirty.take());
    VoxelSceneTracker tracker;
    tracker.reserve();
    VoxelSurface box{{3, 1}, 0, 12, {}, {{0, 0, 0}, {1, 1, 1}}, glm::vec4(1)};
    box.transform.x.w = 4;
    box.transform.y.w = 4;
    box.transform.z.w = 4;
    {
        auto detail = box;
        detail.local_bounds.extent = glm::vec3(.2F);
        tracker.begin_snapshot();
        tracker.append(detail);
        tracker.finish_snapshot(grids);
        expect(dirty.count() == 1 && grids[1].count() == 0, "subvoxel detail only enters the fine grid");
        static_cast<void>(dirty.take());
        auto shifted = detail.transform;
        shifted.x.w = 20;
        tracker.set_transform(detail.id, shifted, grids);
        expect(dirty.count() == 2 && grids[1].count() == 0, "fine grid clears both footprints on motion");
        static_cast<void>(dirty.take());
        tracker.begin_snapshot();
        tracker.finish_snapshot(grids);
        expect(dirty.count() == 1 && grids[1].count() == 0, "deletion uses the same voxel coverage rule");
        static_cast<void>(dirty.take());
    }
    tracker.begin_snapshot();
    tracker.append(box);
    tracker.finish_snapshot(grids);
    expect(dirty.count() == 1 && grids[1].count() == 1, "new surfaces dirty every cascade");
    expect(tracker.coverage_radius({4, 4, 4}) == 1, "compact geometry needs only the near grid");
    static_cast<void>(grids[1].take());
    expect(tracker.grid_center({-100, 0, 0}, 1) == glm::vec3(4) &&
           tracker.grid_center({200, 50, 0}, 1) == glm::vec3(4),
           "a compact scene keeps the same indirect light when viewed from either side");
    static_cast<void>(dirty.take());
    tracker.begin_snapshot();
    tracker.append(box);
    tracker.finish_snapshot(grids);
    expect(dirty.count() == 0, "unchanged snapshot reuses voxel geometry");
    auto moved = box.transform;
    moved.x.w = 20;
    tracker.set_transform(box.id, moved, grids);
    expect(dirty.count() == 2 && grids[1].count() == 2, "motion dirties old and new positions at both scales");
    static_cast<void>(grids[1].take());
    static_cast<void>(dirty.take());
    tracker.begin_snapshot();
    tracker.finish_snapshot(grids);
    auto mask = dirty.take();
    expect(grids[1].take()[1] == 1 && mask[2] == 1 && mask[0] == 0,
           "deletion uses latest runtime position, not authored snapshot");
    box.id.generation = 2;
    tracker.begin_snapshot();
    tracker.append(box);
    tracker.finish_snapshot(grids);
    static_cast<void>(dirty.take());
    tracker.set_transform({3, 1}, moved, grids);
    expect(dirty.count() == 0, "stale generation cannot move reused node");
    box.color.x = 0;
    tracker.begin_snapshot();
    tracker.append(box);
    tracker.finish_snapshot(grids);
    expect(dirty.count() == 1, "material change rebuilds surface albedo");
    static_cast<void>(dirty.take());
    // A submesh outside the first submesh's AABB must also be invalidated.
    auto second = box;
    second.first = 12;
    second.local_bounds.center.x = 16;
    tracker.begin_snapshot();
    tracker.append(second);
    tracker.append(box);
    tracker.finish_snapshot(grids);
    static_cast<void>(dirty.take());
    moved.x.w = 36;
    tracker.set_transform(box.id, moved, grids);
    expect(dirty.count() == 4, "all submeshes participate in runtime invalidation");
    expect(tracker.world_bounds().size() == tracker.surfaces().size(),
           "SoA candidate bounds cover all surfaces");
    for (std::size_t i = 0; i < tracker.surfaces().size(); ++i) {
        expect(tracker.world_bounds()[i].center == tracker.surfaces()[i].world_bounds().center,
               "candidate bounds follow moved submeshes");
    }
    {
        VoxelSceneTracker moving;
        moving.reserve();
        DirtyVoxelBricks grid;
        grid.reset({}, 1.F);
        auto small = box;
        small.local_bounds.extent = {1.1F, .7F, 2.7F};
        auto snapshot = [&] {
            moving.begin_snapshot();
            moving.append(small);
            moving.finish_snapshot(std::span{&grid, 1});
        };
        snapshot();
        static_cast<void>(grid.take());
        auto shift = [&](float x) {
            small.transform.x.w = x;
            moving.set_transform(small.id, small.transform, std::span{&grid, 1}, small.runtime_driven);
        };
        shift(20);
        shift(20);
        expect(grid.count() == 2 && moving.surfaces()[0].contributes(1),
               "initial placement and duplicate pose preserve thin static geometry");
        static_cast<void>(grid.take());
        small.runtime_driven = true;
        shift(20);
        shift(36);
        const auto cleared = grid.take();
        expect(cleared[2] && !cleared[4] && !moving.surfaces()[0].contributes(1) &&
               moving.surfaces()[0].contributes(.5F), "retire only the old footprint of an unresolved mover");
        snapshot();
        shift(52);
        expect(grid.count() == 0 && moving.world_bounds()[0].center.x == 52,
               "unrelated snapshot preserves motion classification and updates receiver bounds");
        auto wall = moving.surfaces()[0];
        wall.local_bounds.extent = {5, 3, .05F};
        expect(wall.contributes(1), "a moving broad sheet remains a GI occluder");
        auto rotated = moving.surfaces()[0];
        rotated.transform.x = {.70710678F, .70710678F, 0, 0};
        rotated.transform.y = {-.70710678F, .70710678F, 0, 0};
        expect(!rotated.contributes(1), "rotation cannot resurrect a thin mobile caster");
        ++small.id.generation;
        small.runtime_driven = false;
        snapshot();
        expect(moving.surfaces()[0].contributes(1), "replacement does not inherit mobile state");
    }
    {
        VoxelSceneTracker scene;
        scene.reserve();
        std::array<DirtyVoxelBricks, gi_cascade_count> levels{};
        for (unsigned i = 0; i < levels.size(); ++i) {
            levels[i].reset({}, static_cast<float>(1U << i));
            static_cast<void>(levels[i].take());
        }
        auto surface = box;
        const auto snapshot = [&] {
            scene.begin_snapshot();
            scene.append(surface);
            scene.finish_snapshot(levels);
        };
        snapshot();
        expect(!scene.inherits_geometry(0) && scene.inherits_geometry(gi_first_coarse_cascade),
               "shared geometry permits reduction through all parents");
        for (auto &level : levels) static_cast<void>(level.take());
        surface.coarse_count = 2;
        snapshot();
        expect(scene.inherits_geometry(1) && !scene.inherits_geometry(gi_first_coarse_cascade) &&
                   scene.inherits_geometry(gi_first_coarse_cascade + 1),
               "only the boundary between different silhouettes needs independent rasterization");
        auto &boundary = levels[gi_first_coarse_cascade];
        expect(boundary.count() == gi_brick_count, "introducing a proxy retires the old overlap");
        static_cast<void>(boundary.take());
        snapshot();
        expect(boundary.count() == 0, "the same proxy is stable across snapshots");
        surface.coarse_count = 0;
        snapshot();
        expect(scene.inherits_geometry(gi_first_coarse_cascade) && boundary.count() == gi_brick_count,
               "removing the last proxy safely restores child reduction");
    }
    {
        const ShadowRegion full{0, 0, 2048, 2048};
        const ShadowRegion cached{128, 32, 1280, 1024};
        expect(full.contains(cached) && cached.contains(cached) && !cached.contains(full) &&
                   !cached.contains({127, 32, 1280, 1024}) && !cached.contains({128, 32, 1280, 1025}),
               "a peer must cover every requested edge, including after camera and mode changes");
        std::array<ShadowRegion, 4> live{full, cached, cached, full};
        std::array<ShadowRegion, 4> receivers{cached, cached, cached, cached};
        // No dynamic caster in the first view. A full rigid copy only
        // certifies the cropped area for a later camera turn.
        ShadowCascadeUpdate{0b0011U, 0b0001U}.record_coverage(live, receivers, full);
        const ShadowRegion turned{256, 32, 1408, 1024};
        expect(live[0].contains(cached) && !live[0].contains(turned) && live[1].contains(full) &&
                   !live[2].contains(full) && live[3].contains(full),
               "reused coverage follows the moving caster query, untouched cascades retain history");
        receivers[0] = turned;
        ShadowCascadeUpdate{1U, 1U}.record_coverage(live, receivers, full);
        expect(live[0].contains(turned) && !live[0].contains(cached),
               "a clean rigid tile advances only the current camera footprint even without a copy");
        const auto light = glm::mat4(1.F);
        const auto cropped = shadow_caster_projection(light, 2048, cached);
        const auto point = [](float x, float y, float z) {
            return glm::vec4(x / 1024.F - 1.F, y / 1024.F - 1.F, z, 1.F);
        };
        for (float depth : {0.F, .5F, 1.F}) {
            for (float x : {126.5F, 1281.5F})
                for (float y : {30.5F, 1025.5F}) {
                    const auto p = cropped * point(x, y, depth);
                    expect(std::abs(p.x) <= 1.F && std::abs(p.y) <= 1.F &&
                               p.z == depth && p.w == 1.F,
                           "moving shadow queries cover the guarded receiver at any caster depth");
                }
        }
        expect((cropped * point(124, 512, .5F)).x < -1.F &&
                   (cropped * point(256, 1028, .5F)).y > 1.F,
               "moving shadows reject casters outside the guarded receiver");
        expect(shadow_caster_projection(light, 2048, full) == shadow_caster_projection(light, 2048) &&
                   shadow_caster_projection(light, 2048, {2, 3, 2049, 1024}) ==
                       shadow_caster_projection(light, 2048, full),
               "empty, invalid and full receivers retain the original light frustum");
        auto invalid = glm::mat4(1.F);
        invalid[3][0] = std::numeric_limits<float>::quiet_NaN();
        expect(shadow_receiver_region(invalid, 0, 1.F, 60.F, 2048, 1080).contains(full) &&
                   shadow_receiver_region(glm::mat4(1.F), 4, 1.F, 60.F, 2048, 1080).contains(full),
               "unsupported receiver projection falls back to the complete tile");
    }
    const auto check_receiver = [](const glm::mat4& matrix, unsigned c, float aspect, float fov, unsigned tile) {
        const auto rect = shadow_receiver_region(matrix, c, aspect, fov, tile, 720);
        expect(!rect.empty() && rect.right <= tile && rect.bottom <= tile, "valid half-open shadow copy");
        const float tangent = std::tan(glm::radians(fov) * .5F);
        for (float depth : {c ? .9F * shadow_split_depths.at(c) : 0.F, shadow_split_depths.at(c + 1U)})
            for (float x : {-1.F, 1.F})
                for (float y : {-1.F, 1.F}) {
                    const auto h = tangent * depth * (1.F + 2.F / 720.F);
                    const auto clip = matrix * glm::vec4(x * aspect * h, y * h, -depth, 1);
                    const auto p = glm::clamp((glm::vec2(clip) + 1.F) * (.5F * tile), glm::vec2(2.F),
                                              glm::vec2(tile - 2.F));
                    expect(rect.left <= p.x - 2.F && rect.right >= p.x + 2.F &&
                               rect.top <= p.y - 2.F && rect.bottom >= p.y + 2.F,
                           "receiver region covers jitter, split overlap and PCF");
                }
    };
    const auto view = glm::lookAt(glm::vec3(13, 7, 21), glm::vec3(3, 2, -5), glm::vec3(0, 1, 0));
    const auto inverse = glm::inverse(view);
    constexpr float depths[]{0.1F, 12, 32, 80, 192};
    {
        const auto sky = shadow_cascades(glm::mat4(1), 1.F, glm::vec3(0,1,0), 2048);
        const auto far = shadow_caster_volume(glm::mat4(1), sky[3], 3, 1.F, 65.F, 2048, 1080);
        expect(!far.intersects({0.F, 0.F, -5.F}, glm::vec3(1.F)) &&
               !far.intersects({0.F, -150.F, -80.F}, glm::vec3(1.F)),
               "light cannot carry a near or below-slice shadow into the far cascade");
        expect(far.intersects({0.F, 150.F, -80.F}, glm::vec3(1.F)) &&
               far.intersects({0.F, 0.F, -70.F}, glm::vec3(3.F)),
               "a tall offscreen caster or a box touching the blend band can shadow visible receivers");
        expect(shadow_caster_volume(view, sky[0], 4, 1.F, 65.F, 2048, 1080).intersects(
                   glm::vec3(100000.F), glm::vec3(0.F)),
               "incomplete receiver data does not cull");
    }
    for (const auto resolution : shadow_resolutions) {
        const auto tile = resolution / 2;
        for (float aspect : {0.5F, 16.0F / 9, 4.0F})
            for (auto direction : {glm::vec3(0, 1, 0), glm::vec3(0, -1, 0),
                                   glm::normalize(glm::vec3(1, .01F, -.35F))}) {
                const auto matrices = shadow_cascades(view, aspect, direction, tile);
                for (float fov : {10.F, 65.F, 140.F}) {
                    const auto maps = shadow_cascades(view, aspect, direction, tile, fov);
                    for (unsigned c = 0; c < maps.size(); ++c) {
                        check_receiver(maps.at(c) * inverse, c, aspect, fov, tile);
                        const auto& projection = maps.at(c);
                        const auto volume = shadow_caster_volume(view, projection, c, aspect, fov, tile, 720,
                                                                 {1.5F, true});
                        const auto basis = glm::transpose(glm::mat3(projection));
                        const auto dx = glm::normalize(basis[0]) * (4.F / (float(tile) * glm::length(basis[0])));
                        const auto dy = glm::normalize(basis[1]) * (4.F / (float(tile) * glm::length(basis[1])));
                        expect(volume.light.w > 0.F, "a valid slice has an active caster volume");
                        for (float z : {c ? .9F * depths[c] : 0.F, depths[c + 1]})
                            for (float x : {-1.F, 1.F})
                                for (float y : {-1.F, 1.F}) {
                                    const float h = z * (1.04F + 4.F / 720.F) * std::tan(glm::radians(fov) * .5F);
                                    const glm::vec3 p = inverse * glm::vec4(x * (h * aspect + 1.5F),
                                                                           y * (h + 1.5F), -z, 1);
                                    for (float t : {0.F, 5.F, 120.F})
                                        expect(volume.intersects(p + t * direction + dx * x + dy * y, glm::vec3(0.F)),
                                               "an offscreen caster reaching a receiver filter tap must survive");
                                }
                    }
                }
                // Card orientation and relief tracing use the cached projection
                // even when the per-frame solar direction has advanced.
                for (const auto& projection : matrices) {
                    const auto to_light = glm::normalize(-glm::transpose(glm::mat3(projection))[2]);
                    expect(glm::length(to_light - direction) < 1.e-5F,
                           "orthographic shadow depth row recovers the caster light direction");
                }
                for (int cascade = 0; cascade < 4; ++cascade)
                    for (float z :
                         {cascade == 0 ? depths[0] : depths[cascade] * 0.9F, depths[cascade + 1]})
                        for (float x : {-1.0F, 1.0F})
                            for (float y : {-1.0F, 1.0F}) {
                                const float tangent = std::tan(glm::radians(65.0F) * .5F);
                                auto clip =
                                    matrices[cascade] * inverse *
                                    glm::vec4(x * z * tangent * aspect, y * z * tangent, -z, 1);
                                clip /= clip.w;
                                expect(
                                    std::isfinite(clip.x) &&
                                        std::abs(clip.x) <= 1.0F - 4.0F / tile &&
                                        std::abs(clip.y) <= 1.0F - 4.0F / tile && clip.z >= 0 &&
                                        clip.z <= 1,
                                    "cascade covers receiver frustum even at vertical sun/extreme "
                                    "aspect");
                            }
            }
        const auto direction = glm::normalize(glm::vec3(1, 2, -1));
        const auto reference = shadow_cascades(view, 16.0F / 9, direction, tile);
        for (float yaw : {-89.F, -13.F, 2.F, 37.F, 149.F}) {
            const auto turned = glm::rotate(glm::mat4(1.F), glm::radians(yaw), glm::vec3(0, 1, 0)) * view;
            const auto maps = shadow_cascades(turned, 16.F / 9, direction, tile);
            for (unsigned c = 0; c < maps.size(); ++c) {
                const auto m = maps.at(c) * glm::inverse(turned);
                check_receiver(m, c, 16.F / 9, 65.F, tile);
                const auto padded = shadow_receiver_region(m, c, 16.F / 9, 65.F, tile, 720, {1.5F, true});
                expect(padded.contains(shadow_receiver_region(m, c, 16.F / 9, 65.F, tile, 720)),
                       "including particles only expands the shadow region");
                for (float z : {c ? .9F * depths[c] : 0.F, depths[c + 1]})
                    for (float x : {-1.F, 1.F})
                        for (float y : {-1.F, 1.F}) {
                            const float h = z * 1.04F * std::tan(glm::radians(32.5F));
                            const auto p = m * glm::vec4(x * (h * 16.F / 9 + 1.5F), y * (h + 1.5F), -z, 1);
                            const auto uv = glm::clamp((glm::vec2(p) + 1.F) * (.5F * tile),
                                                       glm::vec2(2.F), glm::vec2(tile - 2.F));
                            expect(padded.left <= uv.x - 2.F && padded.right >= uv.x + 2.F &&
                                       padded.top <= uv.y - 2.F && padded.bottom >= uv.y + 2.F,
                                   "shadow regions include offscreen particle centers");
                        }
            }
        }
        expect(shadow_receiver_region(reference.front() * inverse, 0, 16.F / 9, 65.F, tile, 1440).area() <
                   std::uint64_t(tile) * tile, "a compact receiver does not restore a whole tile");
        {
            constexpr ShadowRegion full_tile{0U, 0U, 2048U, 2048U};
            constexpr ShadowRegion narrow{64U, 32U, 1312U, 704U};
            constexpr ShadowRegion subset{96U, 96U, 1280U, 672U};
            constexpr ShadowRegion wider{96U, 96U, 1984U, 672U};
            ShadowRegion area{};
            expect(prepare_rigid_shadow_region(area, narrow, 2048, false, false) &&
                       area.contains(full_tile), "cold shadow cache covers the tile");
            expect(prepare_rigid_shadow_region(area, narrow, 2048, false, true) &&
                       area.contains(narrow) && narrow.contains(area), "clock refresh fits receiver coverage");
            expect(!prepare_rigid_shadow_region(area, subset, 2048, true, false) &&
                       narrow.contains(area) && area.contains(narrow), "turn inside cached area reuses rigid depth");
            expect(prepare_rigid_shadow_region(area, wider, 2048, true, false) &&
                       area.contains(full_tile), "leaving the known area immediately populates the entire tile");
            expect(!prepare_rigid_shadow_region(area, full_tile, 2048, true, false),
                   "continued movement cannot force another expansion");
            expect(prepare_rigid_shadow_region(area, {}, 2048, false, true) &&
                       area.contains(full_tile), "missing receiver bounds cannot crop the cache");
            expect(prepare_rigid_shadow_region(area, narrow, 1024, true, true) &&
                       area.right == 1024U && area.bottom == 1024U, "atlas shrink cannot retain out-of-range coordinates");
        }
        {
            auto target = reference;
            for (auto& matrix : target) matrix[3].x += 0.375F;
            auto first_tick = target;
            const auto first_pending = stage_shadow_clock_update(first_tick, reference, 15U, 0U, 1.0);
            expect(first_pending == 14U && first_tick[0] == target[0] && first_tick[1] == reference[1] &&
                       first_tick[2] == reference[2] && first_tick[3] == reference[3],
                   "refresh the nearest cascade first");
            for (unsigned change = 0; change < 16; ++change) {
                auto desired = reference;
                for (unsigned i = 0; i < 4; ++i)
                    if (change & (1U << i)) desired[i] = target[i];
                for (unsigned resident = 0; resident < 16; ++resident) {
                    auto previous = reference;
                    std::uint32_t pending = 0U;
                    for (unsigned step = 0U; step < 4U; ++step) {
                        auto staged = desired;
                        const auto before = step == 0U ? change & resident : pending;
                        pending = stage_shadow_clock_update(staged, previous, resident, pending, step ? 0.0 : 1.0);
                        expect(pending == (before & (before - 1U)), "the closest pending cascade advances");
                        for (unsigned i = 0; i < 4; ++i) {
                            const auto bit = 1U << i;
                            expect((pending & bit) ? (resident & bit) && staged[i] == previous[i] :
                                               staged[i] == desired[i], "only covered projections may wait");
                        }
                        previous = staged;
                        if (!pending) break;
                    }
                    expect(!pending && previous == desired, "every clock tick finishes within four frames");
                }
            }
            const auto small_move = glm::translate(view, glm::vec3(-.1F, 0, 0));
            const auto walking_coverage = covered_shadow_cascades(reference, small_move, 16.F / 9, 65.F, tile);
            auto follow = target;
            expect(walking_coverage == 15U && stage_shadow_clock_update(follow, reference, walking_coverage, 0U, 1.0),
                   "walking inside the cached maps keeps a staged tick");
            const auto jump_view = glm::translate(view, glm::vec3(-10000.F, 0, 0));
            expect(!covered_shadow_cascades(reference, jump_view, 16.F / 9, 65.F, tile),
                   "a camera cut cannot retain a stale footprint");
            for (const double elapsed : {-1.0, 0.01, 1.0, 2.0, std::numeric_limits<double>::infinity()}) {
                auto next_tick = target;
                expect(!stage_shadow_clock_update(next_tick, first_tick, 15U, first_pending, elapsed) &&
                           next_tick == target, "another clock step flushes pending cascades");
            }
            for (const double elapsed : {-1.0, 0.0, 2.0, 120.0, std::numeric_limits<double>::infinity()}) {
                auto jump = target;
                expect(!stage_shadow_clock_update(jump, reference, 15U, 0U, elapsed) && jump == target,
                       "a clock jump must update all affected projections");
            }
            for (const auto waiting : {0U, first_pending}) {
                auto moving = target;
                expect(!stage_shadow_clock_update(moving, reference, 0U, waiting, waiting ? 0.0 : 1.0) && moving == target,
                       "uncovered views and cold cache refresh atomically");
            }
            auto turn = target;
            turn[0][3].x += 1.F;
            const auto moved_near = turn[0];
            expect(stage_shadow_clock_update(turn, first_tick, 7U, first_pending, 0.0) == 4U &&
                       turn[0] == moved_near && turn[1] == target[1] &&
                       turn[2] == reference[2] && turn[3] == target[3],
                   "turning preserves progress and refreshes any newly uncovered cascade");
        }
        auto held = reference;
        for (int step = 1; step <= 200; ++step) {
            const auto shifted_view = glm::translate(view, glm::vec3(-0.1F * step, 0, 0));
            auto fresh = shadow_cascades(shifted_view, 16.0F / 9, direction, tile);
            retain_covered_shadow_cascades(fresh, held, shifted_view, 16.0F / 9, 65, tile);
            if (step == 1) expect(fresh == reference, "small camera step retains covered maps");
            for (int c = 0; c < 4; ++c) {
                const auto m = fresh[c] * glm::inverse(shifted_view);
                check_receiver(m, static_cast<unsigned>(c), 16.F / 9, 65.F, tile);
                for (float z : {c ? depths[c] * 0.9F : depths[0], depths[c + 1]})
                    for (float x : {-1.0F, 1.0F})
                        for (float y : {-1.0F, 1.0F}) {
                            const float h = z * std::tan(glm::radians(32.5F));
                            const auto p = m * glm::vec4(x * h * 16 / 9, y * h, -z, 1);
                            expect(std::abs(p.x) <= 1 - 4.0F / tile && std::abs(p.y) <= 1 - 4.0F / tile &&
                                       p.z > 0 && p.z < 1, "retained tile covers overlap and PCF");
                        }
            }
            held = fresh;
        }
        expect(held.front() != reference.front(), "crossing coverage boundary refreshes near map");
        const auto rotated = shadow_cascades(view, 16.0F / 9, -direction, tile);
        auto changed = rotated;
        retain_covered_shadow_cascades(changed, reference, view, 16.0F / 9, 65, tile);
        expect(changed == rotated, "never reuse after a light basis change");
        for (unsigned pose = 0; pose < 100; ++pose) {
            const auto position =
                glm::vec3(static_cast<float>(pose) * 2.17F, 7, -static_cast<float>(pose));
            const auto moved_view = glm::lookAt(
                position, position + glm::vec3(0.1F * pose, -1, -10), glm::vec3(0, 1, 0));
            const auto shifted = shadow_cascades(moved_view, 16.0F / 9, direction, tile);
            for (unsigned cascade = 0; cascade < 4; ++cascade) {
                for (unsigned column = 0; column < 3; ++column)
                    expect(glm::length(shifted[cascade][column] - reference[cascade][column]) < 1e-7F,
                           "camera pose cannot change shadow scale or light basis");
                for (unsigned axis = 0; axis < 2; ++axis) {
                    const float shift =
                        (shifted[cascade][3][axis] - reference[cascade][3][axis]) * (tile / 2);
                    expect(std::abs(shift - std::round(shift)) < 0.002F,
                           "camera moves shadows by integer texels only");
                }
            }
        }
    }
    if (project.services.find) {
        WeatherSystem water(project.services);
        WeatherSettings calm;
        calm.sea_state = 0;
        water.reset(calm);
        auto storm = calm;
        storm.sea_state = 1;
        storm.transition_seconds = 8;
        water.set(storm);
        water.advance(4);
        expect(water.sea_state() == 0.5F && water.water_clock() == 4, "sea state and waves share weather time");
        water.set_paused(true);
        water.advance(4);
        expect(water.sea_state() == 0.5F && water.water_clock() == 4, "paused sea holds its phase");
        water.set_paused(false);
        water.advance(4);
        const auto flat = ocean_at_sea_state({}, 0);
        const auto high = ocean_at_sea_state({}, water.sea_state());
        expect(flat.wave_height == 0 && high.wave_height > 6 && high.wave_length > 40,
               "stock sea state spans flat water to multi-metre swell");
        expect(flat.wave_variation == 0 && high.wave_variation == 1 &&
               ocean_at_sea_state({}, 0.7F).wave_variation > ocean_at_sea_state({}, 0.5F).wave_variation,
               "crossing swells develop progressively as the sea rises");
        OceanSettings manual{};
        manual.auto_wave_variation = false;
        manual.wave_variation = 0.42F;
        expect(ocean_at_sea_state(manual, 0.1F).wave_variation == 0.42F &&
               ocean_at_sea_state(manual, 1).wave_variation == 0.42F, "manual spread is independent of sea state");
        // Compare identical fetches one dominant wavelength apart. A single
        // train repeats its crests, whereas crossing swells have moving nodes.
        const auto recurrence_error = [](float variation) {
            OceanSettings settings;
            settings.auto_wave_variation = false;
            settings.wave_variation = variation;
            settings.wave_direction_degrees = 0;
            const auto sea = ocean_at_sea_state(settings, 1);
            const auto spectrum = make_ocean_spectrum(sea, 4.0, 2.5);
            float error = 0;
            for (int x = -18; x <= 18; ++x) {
                for (int z = -14; z <= 14; ++z) {
                    const glm::vec2 p{0.19F*x*sea.wave_length, 0.23F*z*sea.wave_length};
                    const float a = ocean_listener_crest(spectrum, p);
                    const float b = ocean_listener_crest(spectrum, p + glm::vec2{sea.wave_length, 0});
                    error += (a-b)*(a-b);
                }
            }
            return error;
        };
        expect(recurrence_error(1) > 2.0F * recurrence_error(0), "crossing waves break the spatial repetition of the swell");
        water.reset(calm);
        expect(water.water_clock() == 0 && water.sea_state() == 0, "Play restarts at the authored sea");
    }
    if (project.services.find) {
        WeatherSystem system(project.services);
        WeatherSettings weather;
        expect(!system.clouds().enabled, "old scenes default to clear weather");
        weather.clouds.enabled = true;
        weather.clouds.wind_direction = 350;
        weather.clouds.wind_speed = 20;
        system.reset(weather);
        system.advance(1.0);
        const double x = system.offset_x(), z = system.offset_z();
        weather.clouds.wind_direction = 10;
        weather.clouds.coverage = 1;
        weather.clouds.variation_chance = 0.80F;
        weather.clouds.variation_amount = 0.95F;
        weather.clouds.gradient_strength = 1;
        weather.clouds.gradient_heading = 350;
        weather.clouds.gradient_offset = -800;
        weather.clouds.gradient_width = 200;
        weather.clouds.gradient_blend = 0.25F;
        weather.transition_seconds = 4;
        system.set(weather);
        expect(system.offset_x() == x && system.offset_z() == z, "wind edits preserve position");
        system.advance(2);
        expect(std::abs(system.clouds().wind_direction) < 0.001F &&
               system.clouds().gradient_strength == 0.5F && system.clouds().gradient_heading == 355 &&
               system.clouds().gradient_offset == -400 && system.clouds().gradient_width == 400 &&
               system.clouds().gradient_blend == 0.5F &&
               std::abs(system.clouds().coverage - 0.775F) < 0.001F, "shortest heading and smooth cloud blend");
        expect(std::abs(system.clouds().variation_chance - 0.40F) < 1e-5F &&
               std::abs(system.clouds().variation_amount - 0.70F) < 1e-5F, "variation controls blend independently");
        const auto midway = system.clouds();
        const double paused_x = system.offset_x(), paused_z = system.offset_z();
        system.set_paused(true);
        system.set(weather);
        system.advance(10);
        expect(system.clouds() == midway && system.offset_x() == paused_x && system.offset_z() == paused_z,
               "pausing preserves visible clouds, wind and the in-progress gradient blend");
        system.set_paused(false);
        system.advance(2);
        expect(system.clouds() == weather.clouds, "resuming finishes the existing transition");
        weather.clouds.enabled = false;
        system.set(weather);
        system.advance(2);
        expect(system.clouds().enabled && system.clouds().coverage == 0.5F, "fade out before disabling");
        weather.clouds.coverage = std::numeric_limits<float>::quiet_NaN();
        expect(!valid_weather(weather), "NaN weather rejected");
        system.set(weather);
        system.advance(2);
        expect(!system.clouds().enabled, "invalid target leaves previous transition intact");
    }
    if (project.services.find) {
        WeatherSystem system(project.services);
        WeatherSettings weather;
        weather.clouds.enabled = true;
        weather.clouds.wind_direction = 0;
        weather.clouds.wind_speed = 1;
        system.reset(weather);
        system.advance(4097.0);
        expect(system.offset_x() == 4097.0, "regional field moves continuously past the old wind period");
        system.advance(1048576.0);
        expect(system.offset_x() == 4097.0, "wind wraps at the common period of all fields");
        expect(system.wrapped_travel_x() == 1048576.0, "a non-repeating front keeps moving across wind wrap");
        system.set_paused(true);
        weather.transition_seconds = 5;
        weather.clouds.gradient_blend = 0.9F;
        system.set(weather);
        system.advance(4);
        expect(system.clouds() == weather.clouds && system.offset_x() == 4097.0 &&
               system.wrapped_travel_x() == 1048576.0, "paused edits update clouds in place");
        system.set_paused(false);
        system.advance(2);
        expect(system.offset_x() == 4099.0, "clouds continue from their paused position");
        system.reset(weather);
        expect(system.offset_x() == 0 && system.wrapped_travel_x() == 0, "new runs restore the authored front");
    }
    {
        if (project.services.find) {
            WeatherSystem weather(project.services);
            WeatherSettings target;
            target.storm.rain_buildup = 1;
            target.transition_seconds = 2;
            weather.set(target);
            weather.advance(1);
            expect(std::abs(weather.storm().rain_buildup - 0.5F) < 0.001F, "rain front blends with the cloud target");
            target.storm.thunder_duration = 0;
            expect(!valid_weather(target), "zero duration rejected");
        }
        if (project.services.find) {
            Thunderstorm storm(project.services);
            StormSettings s;
            s.interval_seconds = 12;
            s.thunder_duration = 6;
            const glm::vec3 listener{0, 0, 0}, forward{0, 0, -1};
            storm.set_override(true);
            storm.advance(0.016, s, listener, forward, 500, 300);
            expect(storm.running() && storm.light() > 0 && !storm.take_sound(), "discharge precedes thunder");
            const auto origin = storm.center();
            storm.advance(glm::length(origin) / 343.0 + 0.01, s, listener, forward, 500, 300);
            const auto event = storm.take_sound();
            expect(event && event->position == origin && event->duration == 6 && event->volume == s.thunder_volume,
                   "thunder arrives from its discharge with authored duration and gain");
            storm.set_override(false);
            expect(!storm.running() && !storm.light() && storm.take_cancel() && !storm.take_sound(), "stop silences storm");
            storm.set_override(true);
            s.interval_seconds = 2;
            storm.advance(0.016, s, listener, forward, 500, 300);
            const auto first = storm.sequence();
            storm.advance(2.41, s, listener, forward, 500, 300);
            expect(storm.sequence() == first + 1, "short interval schedules the next discharge");
            storm.reset();
            expect(!storm.requested(s) && !storm.take_sound(), "reset clears audition and pending thunder");
        }
    }
    if (project.services.find) {
        nane::WeatherSystem rain(project.services);
        nane::WeatherSettings w;
        rain.reset(w);
        w.transition_seconds = 4;
        w.rain.enabled = true;
        w.rain.intensity = 1;
        rain.set(w);
        rain.advance(2);
        expect(std::abs(rain.rainfall()-.5F) < 1e-5F && rain.rain_fall() != 0 && rain.wetness() > 0,
               "rain ramps up and wets surfaces without storm or clouds");
        w.rain.enabled = false;
        rain.set(w);
        rain.advance(2);
        expect(std::abs(rain.rainfall()-.25F) < 1e-5F, "rain reversal starts from current intensity");
        rain.advance(2);
        expect(rain.rainfall() == 0 && rain.wetness() > 0, "surfaces remain wet after drops stop");
        rain.advance(400);
        expect(rain.wetness() == 0, "dry surfaces eventually leave the weather shader path");
    }
    {
        WeatherSettings settings;
        expect(read_weather({{"snow", {{"enabled",true}, {"blizzard",1}, {"intensity",1}}}}, settings),
               "snow is independently authorable");
        expect(settings.snow == SnowSettings{true,1.F,1.F} && settings.snow.flake_size_percent == 100 &&
               settings.snow.size_spread_percent == 100 && settings.snow.turbulence_percent == 100 &&
               settings.rain.snow_fall_speed_percent == 100,
               "legacy scenes use original flakes");
        expect(read_weather({{"snow", {{"flake_size_percent",160}, {"size_spread_percent",0},
                                      {"turbulence_percent",220}}}}, settings), "edit individual flake controls");
        expect(read_weather({{"snow", {{"fall_speed_percent",50}}}}, settings) &&
               settings.snow.turbulence_percent == 220 && settings.rain.snow_fall_speed_percent == 50,
               "fall speed preserves turbulence");
        const auto saved_flakes = settings;
        for (const auto& bad : nlohmann::json::array({-1, 251, 2.5})) {
            expect(!read_weather({{"snow", {{"fall_speed_percent",bad}}}}, settings) &&
                   settings == saved_flakes, "invalid fall speed is atomic");
        }
        for (const auto& f : snow_flake_fields) {
            for (const auto bad : {f.minimum-1, f.maximum+1}) {
                expect(!read_weather({{"snow", {{"enabled",false}, {f.key,bad}}}}, settings) &&
                       settings == saved_flakes, "invalid flake percentage is atomic");
            }
        }
        expect(!read_weather({{"snow", {{"size_spread_percent",1.7}}}}, settings) && settings == saved_flakes,
               "reject fractional percentage");
        expect(read_weather({{"snow", {{"intensity",1}}}}, settings) && settings == saved_flakes,
               "partial weather update preserves flake controls");
        WeatherSettings copy;
        expect(read_weather(weather_json(settings), copy) && copy == settings, "snow settings round trip");
        SnowCoverSettings cover{.enabled=true, .automatic=false, .depth=.22F, .amount=.35F, .limit=.8F,
                                .accumulation=2.F, .thaw=0.F, .pressure=.7F};
        SnowCoverSettings read_back;
        expect(read_weather({{"snow_cover",snow_cover_json(cover)}},copy,&read_back) && read_back==cover,
               "settled snow round trip");
        expect(!read_weather({{"snow",{{"enabled",false}}},{"snow_cover",{{"depth_m",.1},{"max_cover",1.01}}}},
                             copy,&read_back) && copy==settings && read_back==cover,
               "invalid cover rejects the entire weather edit");
        expect(!read_weather({{"snow_cover",{{"automatic",1}}}},copy,&read_back) && read_back==cover,
               "reject invalid snow mode");
        constexpr std::array controls{SnowControl{"scale","Scale",1,0,2}};
        expect(valid_snow_controls(controls) && cover.set("scale",.35F) && cover.value(controls[0])==.35F,
               "project snow control");
        expect(!cover.set("depth_m",.1F) && !cover.set("bad key",.1F), "reserved or invalid names");
        expect(read_weather({{"snow_cover",snow_cover_json(cover)}},copy,&read_back) && read_back==cover,
               "preserve project controls across scene edits");
        read_back = {};
        SnowCoverSettings extended;
        static_assert(SnowCoverSettings::max_parameters >= 18);
        for (std::size_t i = 0; i < SnowCoverSettings::max_parameters; ++i)
            expect(extended.set("extra_" + std::to_string(i), float(i) + .25F), "store extended override");
        expect(!extended.set("overflow", 0.F) && extended.set("extra_17", -1.F) &&
               read_weather({{"snow_cover", snow_cover_json(extended)}},copy,&read_back) && read_back == extended,
               "round-trip all extended parameters, including edits at capacity");
        expect(!read_weather({{"snow", {{"enabled",false}, {"blizzard",2}}}}, copy) && copy == settings,
               "invalid snow patch is atomic");
        if (project.services.find) {
            WeatherSystem weather(project.services);
            settings.transition_seconds = 2;
            weather.set(settings);
            weather.advance(1);
            expect(std::abs(weather.snowfall()-0.5F) < 1e-5F && weather.rainfall() == 0, "independent snow transition");
            expect(weather.snow().flake_size_percent == 130 && weather.snow().size_spread_percent == 50 &&
                   weather.rain().snow_fall_speed_percent == 75 && weather.snow().turbulence_percent == 160, "flake settings blend at mid-transition");
            const auto offset = weather.snow_offset();
            weather.set_paused(true);
            weather.advance(1);
            expect(weather.snow_offset() == offset && weather.snowfall() > 0, "paused snow stays visible and stationary");
            WeatherSystem sample(project.services);
            for (int speed : {0, 50, 100, 250}) {
                settings.rain.snow_fall_speed_percent = static_cast<std::uint8_t>(speed);
                settings.snow.turbulence_percent = 0;
                sample.reset(settings);
                sample.advance(1);
                const auto drift = sample.snow_offset();
                const double phase = sample.snow_phase();
                expect(std::abs(drift[1] + 2.5 * speed / 100.) < 1e-6 && phase > 0 && drift[0] != 0,
                       "fall speed scales vertical drift only");
                settings.snow.turbulence_percent = 250;
                sample.reset(settings);
                sample.advance(1);
                expect(sample.snow_offset() == drift && sample.snow_phase() == phase &&
                       sample.snow().turbulence_percent == 250, "turbulence preserves drift and phase");
            }
        }
    }
    {
        MoonSettings moon;
        moon.enabled = true;
        moon.phase = 0;
        const auto stars = [&](double hour, float precipitation = 0.0F) {
            const glm::vec3 sun(evaluate_sun(hour).direction_intensity);
            return evaluate_star_sky(sun, evaluate_moon(moon, sun), precipitation);
        };
        const auto midnight = stars(0);
        const glm::vec3 center(midnight.center_stars);
        const glm::vec3 pole(midnight.pole_moonlight);
        const glm::vec3 longitude90(midnight.longitude90_band);
        expect(std::abs(glm::length(center)-1.0F) < 1e-5F &&
               glm::length(glm::cross(center, longitude90)-pole) < 1e-5F,
               "galactic basis is orthonormal and right handed");
        expect(glm::length(glm::vec3(stars(24).center_stars)-center) < 1e-5F &&
               glm::length(glm::vec3(stars(23.999).center_stars)-center) < 0.001F,
               "star field follows the repeating day continuously through midnight");
        const auto transit = stars(2.17);
        expect(stars(20).center_stars.y < 0 && stars(22).center_stars.x > 0 &&
               std::abs(transit.center_stars.x) < 0.002F && transit.center_stars.z > 0 &&
               std::abs(glm::degrees(std::asin(transit.center_stars.y))-61.06F) < 0.02F &&
               stars(4).center_stars.x < 0, "galactic center rises southeast, transits south and moves west");
        expect(stars(12).center_stars.w == 0 && stars(18.4).center_stars.w > 0 &&
               stars(18.4).longitude90_band.w == 0 && midnight.longitude90_band.w == 1 &&
               stars(0, 1).longitude90_band.w == 0, "twilight and precipitation reduce faint sky visibility");
        moon.phase = 0.5F;
        expect(stars(0).longitude90_band.w == 0 && stars(0).center_stars.w > 0,
               "a high full moon washes out the band but leaves bright stars");
        moon.phase = 0.25F;
        expect(stars(20).longitude90_band.w > 0 && stars(20).longitude90_band.w < 1 &&
               stars(3).longitude90_band.w == 1, "moonset restores dark sky");
        moon.phase = 0.5F;
        moon.intensity = 0;
        expect(stars(0).center_stars == midnight.center_stars && stars(0).longitude90_band.w == 1,
               "moon settings affect contrast without rotating the galaxy");
    }
    {
        MoonSettings moon;
        moon.enabled = true;
        moon.phase = 0;
        const auto night = evaluate_sun(0);
        const auto noon = evaluate_sun(12);
        const glm::vec3 sun(night.direction_intensity);
        const auto stars = evaluate_star_sky(sun, evaluate_moon(moon, sun), 0);
        const float gain = starlight_gain(night, stars, {});
        const auto late = evaluate_sun(3);
        const auto rotated = evaluate_star_sky(glm::vec3(late.direction_intensity), {}, 0);
        expect(starlight_gain(late, rotated, {}) == gain, "star rotation alone keeps cached indirect light valid");
        const float partial = starlight_gain(night, stars, {0,0,0.5F,1});
        expect(gain > partial && partial > 1 && starlight_gain(night, stars, {0,0,1,1}) == 1 &&
               starlight_gain(night, stars, {0,0,1,0}) == gain, "a thick cloud layer blocks stellar fill");
        expect(starlight_gain(noon, {}, {}) == 1 &&
               starlight_gain(night, evaluate_star_sky(sun, {}, 1), {}) == 1, "no stellar fill by day or in heavy rain");
        LightingUniforms light;
        light.options.x = 1;
        light.sky_zenith = night.sky_zenith;
        light.sky_horizon = night.sky_horizon;
        const auto base = fog_illumination(light);
        light.sky_zenith.w = gain;
        const auto dark = fog_illumination(light);
        expect(dark.g > base.g && dark.b < 0.04F && dark.b > dark.r, "starlit fog stays faint and cool");
        moon.phase = 0.5F;
        const auto full = evaluate_moon(moon, sun);
        light.sun_color = glm::vec4(glm::vec3(full.radiance_sun_height), 1);
        light.sun_direction_intensity.w = 0.045F * full.night_weight();
        light.sky_zenith.w = starlight_gain(night, evaluate_star_sky(sun, full, 0), {});
        const auto lit = fog_illumination(light);
        expect(lit.g > dark.g && lit.b < 0.1F, "moonlight lifts the fog without turning it white");
        light.sky_zenith.w = 0;
        light.sun_direction_intensity.w = 0;
        expect(fog_illumination(light) == glm::vec3(0), "unlit fog has no emission");
        light.sky_zenith = noon.sky_zenith;
        light.sky_horizon = noon.sky_horizon;
        light.sun_color = noon.color;
        light.sun_direction_intensity = noon.direction_intensity;
        expect(fog_illumination(light) == glm::vec3(1), "noon preserves the authored fog color");
        light.options.x = 0;
        light.sun_direction_intensity.w = 1;
        expect(fog_illumination(light) == glm::vec3(1), "static daylight preserves the authored tint");
    }
    {
        WeatherSettings city;
        expect(read_weather({{"starlight", true}}, city) && city.stars == StarLevels{100, 100, 100},
               "legacy skies retain full starlight, stars and galactic band");
        expect(read_weather({{"starlight_percent", 65}, {"star_brightness_percent", 15},
                             {"milky_way_percent", 0}}, city) && city.stars == StarLevels{65, 15, 0},
               "city lighting, stars and Milky Way are independent");
        WeatherSettings copy;
        expect(read_weather(weather_json(city), copy) && copy == city, "stellar controls round trip");
        for (const auto& patch : std::array<nlohmann::json, 4>{{
            {{"milky_way_percent", -1}}, {{"star_brightness_percent", 0.5}},
            {{"starlight_percent", 101}}, {{"starlight", false}, {"starlight_percent", true}}}}) {
            expect(!read_weather(patch, copy) && copy == city, "invalid stellar settings rejected atomically");
        }
    }
    if (project.services.find) {
        WeatherSettings settings;
        expect(settings.starlight && !read_weather({{"starlight", 0}}, settings) && settings.starlight,
               "starlight defaults on and requires a boolean");
        WeatherSystem weather(project.services);
        settings.transition_seconds = 2;
        settings.moon.enabled = true;
        weather.set(settings);
        weather.advance(1);
        settings.stars = {40, 15, 0};
        weather.set(settings);
        expect(weather.target_.stars == settings.stars, "stellar controls apply mid-transition");
        expect(read_weather({{"starlight",false}}, settings) && settings.moon.enabled,
               "starlight patch leaves the moon intact");
        weather.set(settings);
        expect(!weather.starlight(), "starlight turns off immediately");
        weather.advance(1);
        expect(weather.moon() == settings.moon, "starlight toggle preserves moon transition timing");
        weather.set_paused(true);
        settings.starlight = true;
        weather.set(settings);
        expect(weather.starlight(), "starlight also toggles in paused Edit preview");
    }
    {
        WeatherSettings lunar;
        expect(!lunar.moon.enabled && read_weather({{"moon", {{"enabled",true}, {"phase",0.25},
            {"diameter_degrees",0.1}, {"intensity",2},
            {"color",{1,0.5,0.25}}}}}, lunar), "legacy scenes opt in to the moon independently");
        const auto solar = [](double hour) { return glm::vec3(evaluate_sun(hour).direction_intensity); };
        const auto quarter = evaluate_moon(lunar.moon, solar(20));
        expect(std::abs(quarter.direction_radius.w-std::sin(glm::radians(0.05F))) < 1e-6F &&
               glm::vec3(quarter.radiance_sun_height) == glm::vec3(2,1,0.5F) &&
               std::abs(quarter.night_weight()-0.5F) < 1e-5F, "waxing moon size, color and fraction");
        const auto day = evaluate_moon(lunar.moon, solar(15));
        expect(day.direction_radius.y > 0 && day.night_weight() == 0 && day.direction_radius.x > 0 &&
               quarter.direction_radius.x < 0, "first quarter crosses the sky without replacing daylight");
        auto copy = lunar;
        expect(read_weather({{"moon", {{"phase",0.75}}}}, copy) && copy.moon.color == lunar.moon.color &&
               evaluate_moon(copy.moon,solar(6)).direction_radius.y > 0.9F &&
               evaluate_moon(copy.moon,solar(18)).direction_radius.y < -0.9F, "last quarter is a morning moon");
        for (const auto& patch : std::array<nlohmann::json, 8>{{
            {{"phase",1.1}}, {{"diameter_degrees",0}}, {{"intensity",-1}}, {{"color",{1,2,0}}},
            {{"color",{1,1}}}, {{"azimuth",270}}, {{"elevation",20}}, {{"unknown",0}}}}) {
            copy = lunar;
            expect(!read_weather({{"clouds",{{"enabled",true}}},{"moon",patch}}, copy) && copy == lunar,
                   "bad moon patch rejected atomically");
        }
        // The projected light in the disc's rotating frame must reconstruct
        // the actual solar direction, including across midnight and at syzygy.
        for (int step = 0; step <= 32; ++step) {
            auto moon = lunar.moon;
            moon.phase = static_cast<float>(step)/32.0F;
            const float separation = std::cos(glm::radians(360.0F * moon.phase));
            auto previous = glm::vec3(evaluate_moon(moon, solar(-0.25)).direction_radius);
            for (int tick = 0; tick <= 96; ++tick) {
                const auto sun = solar(tick * 0.25);
                const auto m = evaluate_moon(moon, sun);
                const auto axis = glm::vec3(m.direction_radius);
                const auto right = glm::vec3(m.disc_right);
                const auto up = glm::vec3(m.disc_up);
                expect(std::abs(glm::dot(axis,sun)-separation) < 1e-5F &&
                       std::abs(m.illuminated_fraction()-0.5F*(1-separation)) < 1e-5F,
                       "phase fixes elongation for the entire day");
                expect(glm::length(right*m.disc_right.w-axis*m.disc_up.w-sun) < 1e-5F &&
                       glm::length(glm::cross(right,axis)-up) < 1e-5F, "lit side points toward the sun");
                const float motion = glm::length(previous-axis);
                expect(motion > 0.05F && motion < 0.067F, "smooth diurnal motion through midnight");
                previous = axis;
            }
        }
        lunar.moon.phase = 0.5F;
        expect(evaluate_moon(lunar.moon,solar(0)).night_weight() > 0.999F &&
               evaluate_moon(lunar.moon,solar(12)).direction_radius.w == 0,
               "full moon lights the scene at midnight and sets by midday");
        for (float phase : {0.0F,1.0F}) {
            lunar.moon.phase = phase;
            expect(evaluate_moon(lunar.moon,solar(12)).direction_radius.w == 0, "no disc at new moon");
        }
        lunar.moon.phase = 0.9F;
        expect(evaluate_moon(lunar.moon,solar(0)).night_weight() == 0, "moon below horizon emits no light");
        if (project.services.find) {
            WeatherSystem weather(project.services);
            weather.reset(lunar);
            lunar.transition_seconds = 2;
            lunar.moon.phase = 0.1F;
            lunar.moon.color[1] = 1;
            weather.set(lunar);
            weather.advance(1);
            expect(std::abs(std::remainder(weather.moon().phase,1.0F)) < 1e-5F &&
                   weather.moon().color[1] == 0.75F, "shortest path through new moon");
            weather.advance(1);
            expect(weather.moon() == lunar.moon, "moon reaches exact target");
            lunar.moon.enabled = false;
            weather.set(lunar);
            weather.advance(1);
            expect(weather.moon().enabled && weather.moon().intensity == 1, "moon fades out");
            weather.set_paused(true);
            lunar.moon.enabled = true;
            lunar.moon.intensity = 4;
            weather.set(lunar);
            expect(weather.moon() == lunar.moon, "moon edits apply while preview is paused");
        }
    }
    {
        SnowSurface snow;
        expect(!snow.height({0,0}), "legacy scene has no deformable surface");
        snow.configure({.enabled = true});
        const float rest = *snow.height({0,0});
        const auto revision = snow.revision();
        expect(!snow.press({0,rest+1,0}, {0,1}, 1), "airborne contact leaves no print");
        expect(snow.press({0,rest,0}, {0,1}, 1), "grounded sole compacts loose snow");
        const float floor = *snow.height({0,0});
        expect(floor < rest-0.10F && !snow.press({0,floor,0},{0,1},1), "imprint saturates at the packed bed");
        expect(*snow.height({0,0.12F}) < *snow.height({0.12F,0}), "boot orientation shapes the depression");
        std::size_t first = 0;
        const auto changed = snow.changed_vertices(revision, first);
        expect(first > 0 && !changed.empty() && changed.size() < SnowSurface::count/4, "foot uploads only dirty rows");
        expect(!snow.height({100,0}) && !snow.press({0,0,0},{0,0},1), "outside surface and invalid heading rejected");
        snow.refill(0.025F);
        expect(*snow.height({0,0}) > floor && *snow.height({0,0}) < rest, "falling powder gradually fills the footprint");
        snow.refill(1);
        expect(*snow.height({0,0}) == rest, "refill restores height");
        snow.configure({});
        expect(!snow.height({0,0}), "disabling the field releases contacts");
        snow.configure({},true);
        std::array<std::byte, 8> data{};
        expect(SurfaceData{data}.valid() && !SurfaceData{{},data}.valid(), "surface data needs a header");
        expect(!SurfaceData{std::span(data).first(3)}.valid(), "unaligned surface header");
        std::vector<SnowTile::Sample> tile(SnowTile::count, {.17F,64,160});
        SnowTile bed{{-12,12},.09375F,0,tile};
        expect(snow.set_tile(bed) && snow.height({0,0})==.17F,"project snow height");
        const auto before = snow.revision();
        auto row = std::span{tile}.subspan(128*257,257);
        row[128].height = .09F;
        bed.first_row=128;
        bed.samples=row;
        expect(snow.set_tile(bed) && snow.height({0,0})==.09F,"pressed project tile");
        const auto patch=snow.changed_vertices(before,first);
        expect(first==127*257 && patch.size()==3*257 && (patch[128].normal_x&63)==41,
               "road normal halo keeps material bits");
        bed.corner.x+=1.F;
        expect(!snow.set_tile(bed),"reject partial tile at new origin");
        bed.first_row=257;
        expect(!bed.valid(),"reject project row overflow");
        expect(snow.set_tile({}) && !snow.enabled(),"remove project tile");
        constexpr int wide = WideSnowGrid::width;
        std::vector<SnowTile::Sample> extended(WideSnowGrid::count);
        for (int x=0;x<wide;++x) {
            const int dx=WideSnowGrid::offset(x);
            expect(WideSnowGrid::coordinate(float(dx))==x,"wide snow grid round trip");
            for (int z=0;z<wide;++z) extended[z*wide+x].height=float(dx)/1024.F;
        }
        SnowTile large{{-36,36},.09375F,0,extended,true};
        expect(snow.set_tile(large) && snow.first_index()==SnowSurface::indices+SnowSurface::tile_indices &&
               snow.draw_count()==SnowSurface::wide_indices,"wide road strip range");
        for (float x : {-35.5F,-18.F,-9.01F,0.F,9.F,18.1F,35.F}) {
            const auto y=snow.height({x,0});
            expect(y && std::abs(*y-(x+36.F)/96.F)<.00001F,"wide bed interpolation in metres");
        }
        const auto saved=snow.revision();
        large.first_row=wide/2;
        large.samples=std::span{extended}.subspan(large.first_row*wide,wide);
        expect(snow.set_tile(large),"wide project row update");
        const auto halo=snow.changed_vertices(saved,first);
        expect(first==(wide/2-1)*wide && halo.size()==3*wide,"wide tile dirty halo");
        for (int x=1;x<wide-1;++x)
            expect(halo[x].normal_x==halo[1].normal_x,"wide grid normals follow world slope");
        bed.first_row=0;
        expect(!snow.set_tile(bed),"reject partial upload changing grid layout");
        for (int x=0;x<wide;++x) {
            const int dx=ContactSnowGrid::offset(x);
            expect(ContactSnowGrid::coordinate(float(dx))==x,"contact grid round trip");
            for (int z=0;z<wide;++z) extended[z*wide+x].height=float(dx)/2048.F;
        }
        large.first_row=0;
        large.samples=extended;
        large.fine_center=true;
        large.spacing=.046875F;
        expect(snow.set_tile(large),"fine contact grid");
        for (float x : {-35.5F,-18.F,-12.1F,-9.01F,-4.5F,0.F,4.49F,9.F,18.1F,35.F}) {
            const auto y=snow.height({x,0});
            expect(y && std::abs(*y-(x+36.F)/96.F)<.00001F,"contact band interpolation in metres");
        }
        std::array<SnowTopology::Vertex,1> extra{{{{0,.3F,0},{.1F,.2F},128,48}}};
        std::array<std::uint32_t,7> strip{0,1,WideSnowGrid::count,UINT32_MAX,1,2,WideSnowGrid::count};
        SnowTopology topo{extra,strip};
        SnowLayers custom{.bed=large,.update_bed=true,.topology=&topo};
        expect(snow.set_tile(custom.submission()) && snow.triangle_count()==2 &&
               snow.detail().points.size()==1 && (snow.detail().points.front().normal_z&31)==16,
               "adaptive snow strip with packed extra samples");
        const auto revision_before=snow.revision();
        strip[1]=WideSnowGrid::count+1;
        expect(!snow.set_tile(custom.submission()) && snow.revision()==revision_before &&
               snow.detail().order[1]==1,"invalid adaptive index does not replace the previous bed");
        strip[1]=1;
        extra[0].position.y=std::numeric_limits<float>::infinity();
        expect(!snow.set_tile(custom.submission()),"nonfinite adaptive sample");
        expect(snow.set_tile(large) && snow.detail().order.empty(),"regular update restores grid topology");
        SnowLayers generated{.bed=large,.update_bed=true};
        expect(snow.set_tile(generated.computed_submission()) && snow.computed() &&
               snow.changed_samples(0,first).size()==extended.size() && first==0 &&
               snow.changed_vertices(0,first).empty(),"compute tile keeps a compact height field");
        const auto prior_grid=snow.revision();
        generated.bed.first_row=wide/2;
        generated.bed.samples=std::span{extended}.subspan(wide*(wide/2),wide);
        const auto middle=std::size_t(wide)*wide/2;
        const auto saved_sample=extended[middle];
        extended[middle]={.48F,27,41,1};
        expect(snow.set_tile(generated.computed_submission()) &&
               snow.changed_samples(prior_grid,first).size()==wide && first==wide*(wide/2) &&
               snow.height({0,0})==.48F,"partial compute upload and synchronous height query");
        expect(!snow.set_tile(generated.submission()),"changing mesh source requires a complete grid");
        extended[middle].height=std::numeric_limits<float>::infinity();
        expect(!snow.set_tile(generated.computed_submission()) && snow.height({0,0})==.48F,
               "invalid compute height preserves the previous field");
        extended[middle]=saved_sample;
        SnowWork work;
        std::array<std::byte,16> arguments{};
        work.packets={arguments,arguments,arguments};
        work.fixed=3;
        work.moving=1;
        SnowLayers procedural{.bed=large,.update_bed=true,.update_fixed=true,.update_moving=true,.work=&work};
        expect(!snow.set_tile(procedural.work_submission()),"surface programs require opt-in");
        snow.configure({},true,true);
        expect(snow.set_tile(procedural.work_submission()) && snow.programmed() && snow.patch_count()==4,
               "project shader receives a complete source and two patch batches");
        const auto pending=snow.packets()[1].revision;
        const auto grid_generation=snow.revision();
        procedural.update_bed=procedural.update_fixed=false;
        work.moving=SnowPatch::moving_limit+1;
        expect(!snow.set_tile(procedural.work_submission()) && snow.patch_count()==4,"reject oversized output");
        work.moving=2;
        arguments[0]=std::byte{17};
        expect(snow.set_tile(procedural.work_submission()) && snow.patch_count()==5 &&
               snow.revision()==grid_generation && snow.packets()[1].revision==pending &&
               snow.packets()[1].data[0]==std::byte{} && snow.packets()[2].data[0]==arguments[0],
               "patch-only dispatch neither rebuilds the grid nor mutates the stationary packet");
        work.update_contacts=true;
        procedural.update_moving=false;
        expect(snow.set_tile(procedural.work_submission()) && snow.packets()[0].data[0]==arguments[0] &&
               snow.revision()==grid_generation,"update contacts without uploading the bed");
        expect(snow.set_tile(large) && !snow.computed(),"return from compute grid to CPU vertices");
        expect(!snow.programmed() && !snow.patch_count(),"legacy upload resets all procedural patches");
        SnowPatch cap{};
        for (auto& v : cap.vertices) v={{2.F,8.F,3.F},{0.F,0.F}};
        cap.vertices.back().downward=true;
        SnowLayers layers{};
        layers.update_fixed=true;
        layers.fixed=std::span{&cap,1U};
        expect(snow.set_tile(layers.submission()) && snow.batches()[0].size()==1 &&
               snow.batches()[0].vertices.front().position[1]==8.F && snow.height({0,0}).value_or(20.F)<1.F,
               "elevated snow is independent of ground contacts");
        expect((snow.batches()[0].vertices.back().normal_x & 3)==2,
               "closed snow patch retains the lower hemisphere");
        const auto fixed_revision=snow.batches()[0].revision;
        layers.update_fixed=false;
        layers.update_moving=true;
        layers.moving=layers.fixed;
        expect(snow.set_tile(layers.submission()) && snow.batches()[1].size()==1 &&
               snow.batches()[0].revision==fixed_revision,"moving patch preserves static geometry");
        cap.vertices.front().position.y=std::numeric_limits<float>::quiet_NaN();
        expect(!snow.set_tile(layers.submission()) && snow.batches()[1].vertices.front().position[1]==8.F,
               "reject non-finite snow patch before updating buffers");
        expect(snow.set_tile({}) && !snow.enabled() && !snow.drawable(),"remove wide tile and patches");
        snow.configure({.enabled=true});
        expect(snow.height({0,0})==rest,"authored snow survives tile mode change");
        snow.configure({.size={-1.F,1.F}},true);
        expect(snow.height({0,0})==rest,"invalid bed preserves authored surface");
    }
    {
        SnowSurface surface;
        surface.configure({},true,true);
        constexpr int n=70;
        std::vector<SnowPrint> data(n*n,{.1F});
        SnowRect full{0,0,n,n,data};
        UniformSnowGrid grid{{-4,5},.125F,n,{&full,1}};
        expect(grid.submission().valid() && surface.set_tile(grid.submission()) && surface.streamed() &&
               surface.grid_triangles()==2*(n-1)*(n-1),"uniform grid with partial edge sections");
        const auto& stream=surface.stream();
        const auto initial=stream.revision(),topology=stream.topology();
        unsigned faces=0;
        for (const auto& section:stream.sections()) {
            unsigned run=0;
            for (auto v:stream.indices().subspan(section.first,section.count)) {
                if (v==UINT32_MAX) { run=0; continue; }
                expect(v+section.base<data.size(),"section addresses an existing vertex");
                if (++run>=3) ++faces;
            }
        }
        expect(faces==surface.grid_triangles() && stream.sections().size()==4,"strip coverage including tail");
        std::array<SnowPrint,1> high{{{2.F,240,96}}};
        std::array<SnowRect,2> rects{{{0,0,1,1,high},{64,64,1,1,high}}};
        grid.rects=rects;
        expect(surface.set_tile(grid.submission()) && surface.height({-4,5})==2.F &&
               surface.height({4,-3})==2.F && surface.height({4.125F,-3})==.1F,
               "disjoint rectangle edits and immediate height queries");
        const auto changed=stream.changed_since(initial);
        expect(changed.count==2 && changed.regions[0].x==63 && changed.regions[0].end_x==66 &&
               changed.regions[1].x==0 && changed.regions[1].end_z==2,"clipped normal halo");
        for (const auto& section:stream.sections())
            expect(section.bounds.center.y+section.bounds.extent.y>=2.F,"shared corner updates all section bounds");
        const auto first=stream.revision();
        rects[0].x=65;
        rects[0].z=64;
        grid.rects=std::span{rects}.first(1);
        expect(surface.set_tile(grid.submission()) && stream.changed_since(initial).count==2 &&
               stream.changed_since(first).count==1 && stream.changed_since(stream.revision()).count==0 &&
               stream.topology()==topology,"overlapping halos coalesce for each consumer without changing topology");
        high[0].height=7.F;
        rects[1].width=std::numeric_limits<int>::max();
        grid.rects=rects;
        const auto stable=stream.revision();
        expect(!surface.set_tile(grid.submission()) && stream.revision()==stable &&
               surface.height({4.125F,-3})==2.F,"late invalid rectangle rejects entire submission");
        grid.rects=std::span{rects}.first(1);
        high[0].height=std::numeric_limits<float>::quiet_NaN();
        expect(!surface.set_tile(grid.submission()),"nonfinite uniform height rejected");
        high[0].height=.2F;
        grid.corner.x+=1;
        expect(!surface.set_tile(grid.submission()),"partial update cannot move the window");
        std::array<std::byte,16> bytes{};
        SnowWork work{.packets={{ {},bytes,bytes }},.fixed=1,.moving=2};
        grid.work=&work;
        grid.update_fixed=grid.update_moving=true;
        grid.rects={&full,1};
        expect(surface.set_tile(grid.submission()) && stream.topology()==topology &&
               surface.patch_count()==3 && surface.packets()[0].data.empty(),"window move retains topology and skips contacts");
        const auto unmoved=stream.revision(),fixed=surface.packets()[1].revision;
        work.moving=0;
        grid.update_fixed=false;
        grid.rects={};
        expect(surface.set_tile(grid.submission()) && surface.patch_count()==1 && stream.revision()==unmoved &&
               surface.packets()[1].revision==fixed,"patch clear leaves grid and stationary packet untouched");
        grid.rects=std::span{rects}.first(1);
        work.moving=SnowPatch::moving_limit+1;
        expect(!surface.set_tile(grid.submission()) && stream.revision()==unmoved,"bad packet blocks grid mutation");
        grid.update_moving=false;
        for (unsigned i=0;i<SurfaceStream::history_limit+2;++i)
            expect(surface.set_tile(grid.submission()),"bounded edit history");
        expect(stream.changed_since(unmoved).regions[0].end_x==n &&
               stream.changed_since(stream.revision()-1).regions[0].x==64 && stream.topology()==topology,
               "expired consumer recovers from mirror, recent consumer remains incremental");
        expect(surface.set_tile({}) && !surface.set_tile(grid.submission()),"clear invalidates window layout");
        std::array<SurfaceVertex,4> points{{{{0,0,0},0,0},{{0,0,1},0,0},{{1,0,0},0,0},{{1,0,1},0,0}}};
        std::array<unsigned,7> strip{0,1,2,UINT32_MAX,2,1,3};
        SurfaceMesh mesh{points,strip};
        expect(surface.set_tile(mesh.submission()) && surface.triangle_count()==2 && !surface.height({0,0}),
               "project topology is independent of a height field");
        const auto custom=stream.topology();
        points[0].position[1]=5.F;
        SurfaceVertexRange update{2,{points.data(),1}};
        SurfaceMesh delta{.updates={&update,1}};
        expect(surface.set_tile(delta.submission()) && stream.topology()==custom &&
               stream.vertices()[2].position[1]==5.F && stream.vertices()[0].position[1]==0.F,
               "custom vertex range preserves unrelated vertices and indices");
        update.first=UINT32_MAX;
        strip[6]=4;
        expect(!surface.set_tile(delta.submission()) && !surface.set_tile(mesh.submission()) &&
               stream.topology()==custom,"invalid project geometry preserves committed buffer");
        grid.width=UniformSnowGrid::max_width+1;
        expect(!surface.set_tile(grid.submission()),"reject oversize grid");
        grid.width=UniformSnowGrid::max_width;
        data.resize(grid.width*grid.width);
        full={0,0,grid.width,grid.width,data};
        grid.rects={&full,1};
        expect(surface.set_tile(grid.submission()) && stream.sections().size()==SurfaceStream::section_limit &&
               stream.indices().size() < 10000 && !surface.patch_count(),"maximum grid reuses one strip pattern");
    }
    {
        using namespace nane;
        SnowSurface snow;
        snow.configure({},true,true);
        constexpr int n=70;
        std::vector<SnowPrint> samples(n*n);
        const SnowRect all{0,0,n,n,samples};
        SurfaceCompute job{.grid={{-4,4},.125F,n,{&all,1}},.block=32,.halo=1,.vertices=36,.indices=54};
        expect(!snow.set_tile(job.submission()),"missing topology shader rejects the new mode");
        snow.configure({},true,true,true);
        const std::array<SurfaceAllocation,9> invalid_layout{};
        job.allocations=invalid_layout;
        expect(!snow.set_tile(job.submission()),"an all-zero explicit allocation table is invalid");
        job.allocations={};
        const auto& stream=snow.stream();
        const auto& gen=stream.generator();
        expect(snow.set_tile(job.submission()) && gen.count()==9 &&
               gen.ranges().back()==SurfaceAllocation{32,48,4,6},"equal shares including a short last block");
        const auto layout=stream.topology(),before=stream.revision();
        std::array<unsigned,9> dirty{};
        expect(gen.jobs_since(0,dirty)==9 && dirty[8]==8,"all blocks on first dispatch");
        const std::array<SnowPrint,1> high{{{3.F,1,0,1}}};
        const SnowRect edge{33,33,1,1,high};
        job.grid.rects={&edge,1};
        expect(snow.set_tile(job.submission()) && gen.jobs_since(before,dirty)==4 && dirty[0]==0 &&
               dirty[1]==1 && dirty[2]==3 && dirty[3]==4 && snow.height({.125F,-.125F})==3.F &&
               gen.boxes()[4].center.y==1.5F,"one sample halo crosses two block boundaries");
        const auto stable=stream.revision();
        job.grid.rects={};
        expect(snow.set_tile(job.submission()) && stream.revision()==stable,"no work for idle projects");
        auto ranges=std::vector<SurfaceAllocation>(gen.ranges().begin(),gen.ranges().end());
        job.allocations=ranges;
        ranges.back().first_index=1;
        expect(!snow.set_tile(job.submission()) && stream.revision()==stable &&
               gen.ranges().back().first_index==48,"overlapping index pool rejected atomically");
        ranges.back().first_index=48;
        ranges.back().first_vertex=UINT32_MAX;
        expect(!snow.set_tile(job.submission()) && stream.revision()==stable,"overflowing pool offset");
        ranges.back().first_vertex=32;
        std::swap(ranges[8],ranges[0]);
        expect(snow.set_tile(job.submission()) && gen.jobs_since(stable,dirty)==2 && dirty[0]==0 && dirty[1]==8 &&
               stream.topology()==layout,"swapping two allocations touches just their owners");
        const auto shared=stream.revision();
        job.allocations={};
        job.parameters[15]=1;
        expect(snow.set_tile(job.submission()) && gen.jobs_since(shared,dirty)==9 && gen.ranges()[0]==ranges[0],
               "opaque uniform change invalidates all jobs while retaining sparse ranges");
        snow.completed_surface(layout,shared,7);
        snow.completed_surface(layout,before,99);
        expect(snow.grid_triangles()==7,"older asynchronous statistic cannot replace a newer one");
        job.vertices=SurfaceCompute::vertex_limit+1;
        job.grid.rects={&all,1};
        expect(!snow.set_tile(job.submission()) && snow.grid_triangles()==7,"reject oversized output");
        job.vertices=36;
        job.halo=0;
        expect(snow.set_tile(job.submission()),"zero halo");
        const auto zero=stream.revision();
        const SnowRect shared_vertex{32,32,1,1,high};
        job.grid.rects={&shared_vertex,1};
        expect(snow.set_tile(job.submission()) && gen.jobs_since(zero,dirty)==4,
               "shared edge has two owners even at zero halo");
        job.grid.rects={&all,1};
        expect(snow.set_tile(job.grid.submission()) && !gen,"standard grid can replace GPU-generated topology");
        snow.completed_surface(layout,zero,88);
        expect(snow.grid_triangles()==2*(n-1)*(n-1),"stale result cannot corrupt a later mode");
    }
    {
        SnowSurface snow;
        snow.configure({},true,true);
        constexpr int n=137;
        std::vector<SnowPrint> samples(n*n);
        SnowRect all{0,0,n,n,samples};
        UniformSnowGrid grid{{-4,4},.0625F,n,{&all,1}};
        const auto& stream=snow.stream();
        const auto& fine=stream.clusters();
        const auto verify=[&] {
            std::vector<SurfaceClusters::Job> jobs(fine.capacity());
            const auto count=fine.jobs_since(0,jobs);
            expect(count==fine.active_count(),"every active cell has one job");
            const int factor=static_cast<int>(fine.factor());
            const unsigned side=fine.factor()*fine.stride()+1;
            std::vector<std::array<int,2>> coords(samples.size()+fine.vertex_capacity());
            for (unsigned i=0;i<samples.size();++i)
                coords[i]={int(i%n)*factor,int(i/n)*factor};
            for (auto job:std::span{jobs}.first(count)) {
                expect(job.destination>=samples.size() && job.destination+side*side<=coords.size(),
                       "refined vertices stay inside pool");
                for (unsigned k=0;k<side*side;++k)
                    coords[job.destination+k]={int(job.source%n)*factor+int(k%side),int(job.source/n)*factor+int(k/side)};
            }
            unsigned triangles=0,area=0,draws=0;
            for (unsigned b=0;b<stream.sections().size();++b) {
                const auto& section=stream.sections()[b];
                const auto before_section=triangles;
                fine.draws(b,section.first,section.count,section.base,[&](unsigned first,unsigned size,unsigned base) {
                    ++draws;
                    expect(first+size<=stream.indices().size(),"cluster draw within strip table");
                    unsigned run=0,a=0,prev=0;
                    for (unsigned i:stream.indices().subspan(first,size)) {
                        if (i==UINT32_MAX) {run=0;continue;}
                        i+=base;
                        expect(i<coords.size(),"valid cluster vertex");
                        if (++run>=3) {
                            const auto p=coords[a],q=coords[prev],r=coords[i];
                            const auto signed_area=((q[0]-p[0])*(r[1]-p[1])-(q[1]-p[1])*(r[0]-p[0]))*(run%2?1:-1);
                            expect(signed_area>0,"consistent winding at transitions");
                            area+=signed_area;
                            ++triangles;
                        }
                        a=prev;prev=i;
                    }
                });
                expect(triangles-before_section==stream.section_faces(b),"per-section visibility count");
            }
            expect(area==2*fine.factor()*fine.factor()*(n-1)*(n-1) && triangles==snow.grid_triangles() &&
                   draws<=stream.sections().size()+2*count,"exact coverage, face count and indirect draw budget");
        };
        expect(!snow.set_tile(grid.clustered_submission(3,1)) && !snow.set_tile(grid.clustered_submission(4,0)) &&
               !snow.set_tile(grid.clustered_submission(1,32,1)) && !snow.set_tile(grid.clustered_submission(4,32,0)) &&
               !snow.set_tile(grid.clustered_submission(8,32,UINT32_MAX)),
               "unsupported spacing and missing capacity fail");
        for (const auto [step,factor]:std::array<std::array<unsigned,2>,5>{{{1,5},{2,1},{4,2},{4,6},{8,1}}}) {
            grid.rects={&all,1};
            samples[64*n+64].detail=1;
            expect(snow.set_tile(grid.clustered_submission(step,32,factor)) && fine.factor()==factor &&
                   fine.active_count()==(step==1?16U:4U),"project-selected refinement is independent of base sampling");
            verify();
            samples[64*n+64].detail=0;
        }
        for (const unsigned step:{2U,4U,8U}) {
            const unsigned clean=2*((n-1)/step)*((n-1)/step);
            grid.rects={&all,1};
            expect(snow.set_tile(grid.clustered_submission(step,16)) && snow.grid_triangles()==clean,
                   "undisturbed clusters use a fixed source stride");
            verify();
            const auto topology=stream.topology();
            const std::array<SnowPrint,1> mark{{{-.05F,190,0,1}}},zero{};
            SnowRect edits[]={{64,64,1,1,mark},{0,0,1,1,mark},{n-1,n-1,1,1,mark}};
            grid.rects=edits;
            expect(snow.set_tile(grid.clustered_submission(step,16)) && fine.active_count()==6 &&
                   snow.grid_triangles()>clean && stream.topology()==topology,"independent corner marks and shared rim");
            verify();
            const auto revision=stream.revision();
            const auto previous=snow.grid_triangles();
            const std::vector<SnowPrint> dense(n*n,mark[0]);
            SnowRect large{0,0,n,n,dense};
            grid.rects={&large,1};
            expect(!snow.set_tile(grid.clustered_submission(step,16)) && snow.grid_triangles()==previous &&
                   revision==stream.revision() && fine.active_count()==6 && !stream.samples()[12].detail,
                   "budget failure keeps prior surface and live pool");
            verify();
            edits[0].samples=zero;
            grid.rects={edits,1};
            expect(snow.set_tile(grid.clustered_submission(step,16)) && fine.active_count()==2,
                   "clearing a mark returns slots without touching remote edits");
            verify();
            grid.rects={&all,1};
            expect(snow.set_tile(grid.clustered_submission(step,16)) && snow.grid_triangles()==clean,
                   "fully refilled terrain has only its base mesh");
        }
    }
    {
        SnowSurface snow;
        snow.configure({},true,true);
        const auto& stream=snow.stream();
        std::array<SurfaceVertex,4> points{{{{0,0,0},0,0},{{0,0,1},0,0},{{1,0,0},0,0},{{1,0,1},0,0}}};
        std::array<unsigned,4> strip{0,1,2,3};
        const std::array<SurfaceReservation,2> sizes{{{3,3},{6,9,.5F}}};
        SurfaceChange changes[]={{1,{points,strip}},{0,{std::span{points}.first(3),std::span{strip}.first(3)}}};
        SurfaceGeometry g{.changes=changes};
        expect(!snow.set_tile(g.submission()),"local edits require a layout");
        g.layout=sizes;
        expect(snow.set_tile(g.submission()) && stream.partitioned() && !snow.height({0,0}) &&
               stream.sections()[1].base==3 && stream.sections()[1].first==3 && stream.triangles()==3,
               "independent local indices, project-defined slot order and sizes");
        const auto first=stream.revision(),layout=stream.topology();
        g.layout={};
        changes[0].mesh={.indices=std::span{strip}.first(3)};
        changes[1].mesh={points,strip};
        expect(!snow.set_tile(g.submission()) && stream.revision()==first && stream.triangles()==3,
               "late oversized slot rejects the complete transaction");
        changes[1]=changes[0];
        expect(!snow.set_tile(g.submission()),"repeated slot is ambiguous");
        g.changes={changes,1};
        strip[2]=4;
        expect(!snow.set_tile(g.submission()) && stream.revision()==first,"indices cannot access reserved slack");
        strip[2]=2;
        expect(snow.set_tile(g.submission()) && stream.triangles()==2 && stream.slots()[1].index_revision>first &&
               stream.slots()[1].vertex_revision==first,"index-only edit");
        const auto order=stream.revision();
        const SurfaceVertexRange range{2,{points.data(),1}};
        changes[0].mesh={.updates={&range,1}};
        points[0].position[1]=std::numeric_limits<float>::infinity();
        expect(!snow.set_tile(g.submission()) && stream.revision()==order,"nonfinite vertex rejected");
        points[0].position[1]=6;
        expect(snow.set_tile(g.submission()) && stream.vertices()[5].position[1]==6 &&
               stream.sections()[1].bounds.extent.y>=3.5F && stream.slots()[1].index_revision==order &&
               stream.slots()[0].vertex_revision==first && stream.topology()==layout,
               "vertex edits preserve neighbours and pad culling bounds");
        const SurfaceReservation invalid{UINT32_MAX,3};
        g.layout={&invalid,1};
        expect(!snow.set_tile(g.submission()) && stream.topology()==layout,"reject overflowing reservation");
        g.layout={};
        std::array<std::byte,16> bytes{};
        SnowWork work{.packets={{ {},bytes,bytes }},.fixed=1,.moving=1};
        g.work=&work;
        g.update_fixed=g.update_moving=true;
        changes[0].mesh={};
        expect(snow.set_tile(g.submission()) && stream.triangles()==1 && !stream.sections()[1].count &&
               snow.patch_count()==2,"removing one slot preserves the others and accepts independent work");
        changes[0].mesh={.indices=strip};
        expect(!snow.set_tile(g.submission()),"deleted vertices cannot be reactivated by index only");
        changes[0].mesh={points,strip};
        expect(snow.set_tile(g.submission()) && stream.triangles()==3 && stream.topology()==layout,
               "reuse slot with new topology without replacing the buffer layout");
        const SurfaceMesh legacy{points,strip};
        expect(snow.set_tile(legacy.submission()) && !stream.partitioned() && !snow.patch_count() &&
               !snow.set_tile(g.submission()),"stream mode change invalidates reservations");
    }
    {
        LightingUniforms overcast{};
        overcast.cloud_layer = {3930.0F, 1100.0F, 1.0F, 4.0F};
        overcast.cloud_wind_shadow = {0.0F, 0.0F, 1.0F, 1.0F};
        overcast.cloud_gradient = {0.0F, 0.0F, 0.0F, 0.0F};
        overcast.sun_direction_intensity = {0.0F, 0.35F, 0.9367F, 0.045F};
        expect(cloud_deck_blocks_range(overcast, -200.0F, 200.0F),
               "opaque continuous overcast blocks direct light below the deck");
        // Independence from variation_chance / variation margin.
        overcast.cloud_variation = {0.75F, 0.5F, 3380.0F, 5580.0F};
        expect(cloud_deck_blocks_range(overcast, -200.0F, 200.0F),
               "overcast deck lower bound is independent of variation margin");
        overcast.cloud_variation = {};
        auto case_u = overcast;
        case_u.cloud_wind_shadow.w = 0.0F;
        expect(!cloud_deck_blocks_range(case_u, -200.0F, 200.0F), "disabled clouds never block");
        case_u = overcast;
        case_u.cloud_layer.z = 0.92F;
        expect(!cloud_deck_blocks_range(case_u, -200.0F, 200.0F), "coverage <= 0.92 never blocks");
        case_u = overcast;
        case_u.cloud_gradient.w = 0.5F;
        expect(!cloud_deck_blocks_range(case_u, -200.0F, 200.0F), "cloud front gradient disables early-out");
        case_u = overcast;
        case_u.cloud_layer.w = 0.3F; // 5.4 * 0.3 = 1.62 <= 6.22 * 0.35 = 2.177
        expect(!cloud_deck_blocks_range(case_u, -200.0F, 200.0F), "thin overcast still transmits direct light");
        case_u = overcast;
        case_u.sun_direction_intensity.y = 0.0F;
        expect(!cloud_deck_blocks_range(case_u, -200.0F, 200.0F), "sun/moon at horizon does not trigger block");
        case_u = overcast;
        expect(!cloud_deck_blocks_range(case_u, -200.0F, 4300.0F), "receiver inside or above deck bottom not blocked");
        case_u = overcast;
        case_u.sun_direction_intensity.y = 0.02F; // -200 + 150000*0.02 = 2800 < deck_top (4920)
        expect(!cloud_deck_blocks_range(case_u, -200.0F, 200.0F), "grazing ray below deck top not blocked");
        expect(!cloud_deck_blocks_range(overcast, 300.0F, 100.0F), "inverted range rejected");
    }
    {
        expect(default_snow_mesh_distance_m == 72.0F && valid_snow_mesh_distance(default_snow_mesh_distance_m),
               "default snow mesh distance is 72 m");
        expect(valid_snow_mesh_distance(36.0) && valid_snow_mesh_distance(200.0) &&
                   valid_snow_mesh_distance(300.0) && valid_snow_mesh_distance(600.0),
               "snow mesh distance accepts valid range endpoints");
        for (const double invalid : {35.9, 600.1, -1.0,
                 std::numeric_limits<double>::quiet_NaN(),
                 std::numeric_limits<double>::infinity()}) {
            expect(!valid_snow_mesh_distance(invalid), "invalid snow mesh distance rejected");
        }
        SnowTile scaled{{-100.0F, 100.0F}, 200.0F / float(2 * ContactSnowGrid::extent), 0, {}, true, true};
        expect(scaled.valid(), "empty scaled tile valid");
        std::array<SnowTile::Sample, 1> one{};
        SnowTile wide_spacing{{-300.0F, 300.0F}, 0.50F, 0, one, true, true};
        expect(!wide_spacing.valid(), "partial row count rejected");
        std::vector<SnowTile::Sample> full(ContactSnowGrid::count);
        wide_spacing.samples = full;
        expect(wide_spacing.valid(), "SnowTile accepts spacing up to 0.50 m");
        wide_spacing.spacing = 0.51F;
        expect(!wide_spacing.valid(), "SnowTile rejects spacing above 0.50 m");
    }
    std::puts("Lighting invariants passed");
}
