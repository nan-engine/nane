#include "scene_history.hpp"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace nane {
SceneHistoryDelta::SceneHistoryDelta(const SceneDocument& before, const SceneDocument& after) {
    using Doc = SceneDocument;
    const auto remember = [&](auto member) {
        changes_.emplace_back([member, previous = before.*member](Doc& doc) { doc.*member = previous; });
    };
    // Small document metadata includes the saved revisions used by dirty-state tracking.
    if (before.sublevels != after.sublevels)
        remember(&Doc::sublevels);
    remember(&Doc::startup_camera);
    if (before.diagnostic_hud != after.diagnostic_hud) remember(&Doc::diagnostic_hud);
    remember(&Doc::lighting);
    remember(&Doc::tone_mapper);
    remember(&Doc::lod_fade);
    remember(&Doc::lod_error_pixels);
    remember(&Doc::spherical_impostors);
    remember(&Doc::impostor_type);
    remember(&Doc::impostor_quality);
    if (before.model_impostors != after.model_impostors) remember(&Doc::model_impostors);
    if (before.impostor_diameter_pixels != after.impostor_diameter_pixels) remember(&Doc::impostor_diameter_pixels);
    if (before.foliage_alpha != after.foliage_alpha) remember(&Doc::foliage_alpha);
    if (before.snow_mesh_distance_m != after.snow_mesh_distance_m) remember(&Doc::snow_mesh_distance_m);
    if (before.vegetation_aa != after.vegetation_aa) remember(&Doc::vegetation_aa);
    remember(&Doc::exposure);
    remember(&Doc::subsurface);
    remember(&Doc::fog);
    if (before.snow_cover != after.snow_cover) remember(&Doc::snow_cover);
    if (before.snow_surface != after.snow_surface) remember(&Doc::snow_surface);
    if (before.weather != after.weather) remember(&Doc::weather);
    remember(&Doc::content_revision_);
    remember(&Doc::structure_revision_);
    remember(&Doc::first_root_);
    remember(&Doc::last_root_);
    remember(&Doc::live_count_);
    remember(&Doc::uuid_tombstones_);

    const auto vector_delta = [&](auto member, auto equal) {
        const auto& old = before.*member;
        const auto& now = after.*member;
        using Item = typename std::decay_t<decltype(old)>::value_type;
        std::vector<std::pair<std::size_t, Item>> edits;
        for (std::size_t i = 0; i < old.size(); ++i) {
            if (i >= now.size() || !equal(old[i], now[i]))
                edits.emplace_back(i, old[i]);
        }
        if (edits.empty() && old.size() == now.size())
            return;
        changes_.emplace_back([member, size = old.size(), edits = std::move(edits)](Doc& doc) {
            auto& target = doc.*member;
            target.resize(size);
            for (const auto& [index, value] : edits)
                target[index] = value;
        });
    };
    const auto links_and_value = [](const Doc::Slot& s) {
        return std::tie(s.uuid, s.value, s.generation, s.parent, s.first_child, s.last_child,
                        s.previous_sibling, s.next_sibling, s.alive);
    };
    vector_delta(&Doc::slots_,
                 [&](const auto& a, const auto& b) { return links_and_value(a) == links_and_value(b); });
    vector_delta(&Doc::free_indices_, std::equal_to<>{});
    vector_delta(&Doc::uuid_buckets_, std::equal_to<>{});

    const auto components = [&](auto member) {
        const auto& old = before.*member;
        const auto& now = after.*member;
        // Structural changes must restore dense iteration order as well as values.
        if (!std::ranges::equal(old.owners(), now.owners())) {
            remember(member);
            return;
        }
        using Value = typename decltype(old.values())::value_type;
        std::vector<std::pair<SceneNodeId, Value>> edits;
        for (std::size_t i = 0; i < old.size(); ++i) {
            if (old.values()[i] != now.values()[i])
                edits.emplace_back(old.owners()[i], old.values()[i]);
        }
        if (!edits.empty())
            changes_.emplace_back([member, edits = std::move(edits)](Doc& doc) {
                for (const auto& [id, value] : edits)
                    (doc.*member).get_mut(id)->get() = value;
            });
    };
    components(&Doc::colliders_);
    components(&Doc::rigid_bodies_);
    components(&Doc::prefab_instances_);
    components(&Doc::audio_sources_);
    components(&Doc::audio_listeners_);
    components(&Doc::reverb_zones_);
    components(&Doc::animators_);
    components(&Doc::gameplays_);
    components(&Doc::ui_markers_);
    components(&Doc::splines_);
    components(&Doc::nav_obstacles_);
    components(&Doc::off_mesh_links_);
    components(&Doc::npc_ais_);
}

SceneDocument SceneHistoryDelta::restore(const SceneDocument& current) const {
    SceneDocument restored(current);
    for (const auto& change : changes_)
        change(restored);
    for (auto& slot : restored.slots_)
        slot.world_revision = 0;
    return restored;
}
std::size_t SceneDocument::apply_external_scene(SceneDocument&& incoming) {
    // Resolve all links against the final layout before mutating live slots. The
    // source order can differ from both allocation order and hierarchy order.
    std::vector<SceneNodeId> ids(incoming.slots_.size());
    auto available = free_indices_;
    std::vector<std::uint32_t> removed;
    for (std::uint32_t i=0;i<slots_.size();++i) {
        if (!slots_[i].alive || incoming.find_by_uuid(slots_[i].uuid)) continue;
        removed.push_back(i);
        if (slots_[i].generation!=UINT32_MAX) available.push_back(i);
    }
    auto size=static_cast<std::uint32_t>(slots_.size());
    bool structural=!removed.empty();
    for (std::uint32_t i=0;i<ids.size();++i) {
        const auto& src=incoming.slots_[i];
        if (!src.alive) continue;
        ids[i]=find_by_uuid(src.uuid);
        if (ids[i]) continue;
        structural=true;
        if (available.empty()) {
            if (size>=max_scene_nodes) throw std::runtime_error("No unretired scene slots available");
            ids[i]={size++,1U};
        } else {
            const auto index=available.back();
            available.pop_back();
            ids[i]={index,slots_[index].generation+unsigned(slots_[index].alive)};
        }
    }
    const auto remap=[&](std::uint32_t i) {
        return i==invalid_scene_node_index ? i : ids.at(i).index;
    };
    // Prepare sparse tables first. Keep unchanged tables and their iteration order.
    const auto prepare=[&](const auto& current,const auto& source) {
        using Pool=std::decay_t<decltype(current)>;
        std::optional<Pool> result;
        bool same=current.size()==source.size();
        for (std::size_t i=0;same && i<source.size();++i) {
            const auto existing=current.get(ids.at(source.owners()[i].index));
            same=existing && existing->get()==source.values()[i];
        }
        if (!same) {
            result.emplace();
            for (std::size_t i=0;i<source.size();++i)
                if (!result->upsert(ids.at(source.owners()[i].index),source.values()[i]))
                    throw std::runtime_error("Invalid component slot in publication");
        }
        return result;
    };
    // Stage every potentially allocating operation before touching the live document.
    const auto stage=[&](auto member) {
        auto& current=(*this).*member;
        return [&current,next=prepare(current,incoming.*member)]() mutable {
            if (next) current=std::move(*next);
        };
    };
    using Doc=SceneDocument;
    auto pending=std::tuple{
        stage(&Doc::colliders_),stage(&Doc::rigid_bodies_),stage(&Doc::prefab_instances_),
        stage(&Doc::audio_sources_),stage(&Doc::audio_listeners_),stage(&Doc::reverb_zones_),
        stage(&Doc::animators_),stage(&Doc::gameplays_),stage(&Doc::ui_markers_),
        stage(&Doc::splines_),stage(&Doc::nav_obstacles_),stage(&Doc::off_mesh_links_),stage(&Doc::npc_ais_)
    };

    const auto capacity=std::max(uuid_buckets_.size(),incoming.uuid_buckets_.size());
    uuid_buckets_.reserve(capacity);
    slots_.resize(size);
    for (const auto i:removed) {
        const auto generation=slots_[i].generation;
        slots_[i]={};
        slots_[i].generation=generation==UINT32_MAX ? generation : generation+1U;
    }
    std::size_t changed=removed.size();
    for (std::uint32_t i=0;i<ids.size();++i) {
        if (!ids[i]) continue;
        auto& dest=slots_[ids[i].index];
        auto& src=incoming.slots_[i];
        src.generation=ids[i].generation;
        src.parent=remap(src.parent);
        src.first_child=remap(src.first_child);
        src.last_child=remap(src.last_child);
        src.previous_sibling=remap(src.previous_sibling);
        src.next_sibling=remap(src.next_sibling);
        const bool links=dest.uuid!=src.uuid || dest.parent!=src.parent || dest.first_child!=src.first_child ||
            dest.last_child!=src.last_child || dest.previous_sibling!=src.previous_sibling ||
            dest.next_sibling!=src.next_sibling;
        structural|=links || dest.value.name!=src.value.name || dest.value.kind!=src.value.kind;
        // A fresh decode allocates new wrappers even for unchanged component data.
        if (dest.uuid==src.uuid) {
            const auto reuse=[](const auto& old,auto& next) {
                if (old && next && *old==*next) next=old;
            };
            reuse(dest.value.placement_lods,src.value.placement_lods);
            reuse(dest.value.project_components,src.value.project_components);
        }
        if (!links && dest.value==src.value) continue;
        dest=std::move(src);
        dest.world_revision=0;
        ++changed;
    }
    free_indices_=std::move(available);
    first_root_=remap(incoming.first_root_);
    last_root_=remap(incoming.last_root_);
    live_count_=incoming.live_count_;
    if (structural) {
        rehash_uuid_table(capacity);
        ++structure_revision_;
    }
    std::apply([](auto&... install) { (install(),...); },pending);
    startup_camera=incoming.startup_camera ? ids[incoming.startup_camera.index] : SceneNodeId{};
    sublevels=std::move(incoming.sublevels);
    diagnostic_hud=incoming.diagnostic_hud;
    lighting=incoming.lighting;
    baked_probe_volume=std::move(incoming.baked_probe_volume);
    tone_mapper=incoming.tone_mapper;
    lod_fade=incoming.lod_fade;
    lod_error_pixels=incoming.lod_error_pixels;
    spherical_impostors=incoming.spherical_impostors;
    impostor_type=incoming.impostor_type;
    impostor_quality=incoming.impostor_quality;
    model_impostors=std::move(incoming.model_impostors);
    impostor_diameter_pixels=incoming.impostor_diameter_pixels;
    foliage_alpha=incoming.foliage_alpha;
    snow_mesh_distance_m=incoming.snow_mesh_distance_m;
    vegetation_aa=incoming.vegetation_aa;
    exposure=incoming.exposure;
    subsurface=incoming.subsurface;
    fog=incoming.fog;
    weather=incoming.weather;
    snow_cover=incoming.snow_cover;
    snow_surface=incoming.snow_surface;
    ocean_bathymetry=std::move(incoming.ocean_bathymetry);
    mark_content_changed();
    return changed;
}
} // namespace nane
