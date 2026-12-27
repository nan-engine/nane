#pragma once
#include "editor_panels.hpp"
#include "editor_bindings.hpp"
#include "light_emitter.hpp"
#include "animation_controller.hpp"
#include "scene_document.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <map>

namespace nane::editor_components {
using Json = nlohmann::json;

inline bool accepts(const NaneEditorComponentV1& type, const char* key, const SceneNode& node) {
    return !type.accepts || type.accepts(type.context,key,static_cast<uint32_t>(node.kind),node.asset_path.c_str());
}

inline Json inherited(const NaneEditorComponentV1& type, SceneNodeId id,
                      const char* group = nullptr, uint32_t item = 0) {
    if (type.values) {
        if (const auto* data = type.values(type.context,id.index,id.generation,group,item)) {
            auto result = Json::parse(data,nullptr,false);
            if (result.is_object()) return result;
        }
    }
    return Json::object();
}

inline bool reference(const SceneDocument& scene, const NaneEditorComponentV1& type,
                      const char* key, Json& value) {
    const auto& handle = value.contains("$entity") ? value.at("$entity") : value;
    const auto text = handle.is_string() ? handle.get<std::string>() : std::string{};
    const auto uuid = parse_scene_uuid(text);
    const auto target = uuid ? scene.node(scene.find_by_uuid(*uuid)) : std::nullopt;
    const auto preview = target && accepts(type,key,target->get()) ? target->get().name :
        text.empty() ? std::string("None") : "Missing " + text;
    if (!ImGui::BeginCombo("##entity",preview.c_str())) return false;
    bool changed = false;
    static ImGuiTextFilter filter;
    if (ImGui::IsWindowAppearing()) filter.Clear();
    filter.Draw("Filter",-ImGui::CalcTextSize("Filter  ").x);
    if (ImGui::Selectable("None",text.empty())) { value = {{"$entity",""}}; changed = true; }
    std::vector<SceneHierarchyRow> rows;
    scene.build_hierarchy_rows(rows,{},SceneHierarchyScope::all);
    for (const auto& row : rows) {
        const auto node = scene.node(row.id);
        if (!node || !accepts(type,key,node->get())) continue;
        const auto other = scene.uuid(row.id);
        if (!other) continue;
        const auto id = format_scene_uuid(*other);
        const auto label = node->get().name + "  (" + id.substr(0,8) + ")";
        if (!filter.PassFilter(label.c_str())) continue;
        ImGui::PushID(id.c_str());
        if (ImGui::Selectable(label.c_str(),uuid == other)) { value = {{"$entity",id}}; changed = true; }
        if (uuid == other) ImGui::SetItemDefaultFocus();
        ImGui::PopID();
    }
    ImGui::EndCombo();
    return changed;
}

inline bool control(const SceneDocument& scene, const NaneEditorComponentV1& type,
                    const NanePropertyV1& field, Json& v) {
    const char* id = "##value";
    switch (field.kind) {
    case NANE_PROPERTY_BOOL: {
        bool x = v.is_boolean() && v.get<bool>();
        if (!ImGui::Checkbox(id,&x)) return false;
        v = x;
        return true;
    }
    case NANE_PROPERTY_INT: {
        int x = v.is_number_integer() ? v.get<int>() : 0;
        if (!ImGui::DragInt(id,&x,field.step > 0 ? field.step : 1.f,int(field.minimum),int(field.maximum),
                            "%d",ImGuiSliderFlags_AlwaysClamp)) return false;
        v = x;
        return true;
    }
    case NANE_PROPERTY_FLOAT: {
        float x = v.is_number() ? v.get<float>() : 0.f;
        if (!ImGui::DragFloat(id,&x,field.step > 0 ? field.step : .01f,field.minimum,field.maximum,
                              "%.3f",ImGuiSliderFlags_AlwaysClamp)) return false;
        v = x;
        return true;
    }
    case NANE_PROPERTY_COLOR: {
        float rgb[3]{1.f,1.f,1.f};
        if (v.is_array() && v.size() == 3)
            for (int i=0;i<3;++i) if (v[i].is_number()) rgb[i] = v[i].get<float>();
        if (!ImGui::ColorEdit3(id,rgb,ImGuiColorEditFlags_NoLabel)) return false;
        v = {rgb[0],rgb[1],rgb[2]};
        return true;
    }
    case NANE_PROPERTY_TEXT: {
        auto s = v.is_string() ? v.get<std::string>() : std::string{};
        s.resize(s.size()+1024,'\0');
        if (!ImGui::InputText(id,s.data(),s.size())) return false;
        v = s.c_str();
        return true;
    }
    case NANE_PROPERTY_CHOICE: {
        int x = v.is_number_integer() ? v.get<int>() : 0;
        int n = 0;
        if (field.choices) while (field.choices[n]) ++n;
        if (!n || !ImGui::Combo(id,&x,field.choices,n)) return false;
        v = x;
        return true;
    }
    case NANE_PROPERTY_ENTITY:
        return reference(scene,type,field.key,v);
    default:
        ImGui::TextUnformatted(v.is_null() ? "-" : v.is_string() ?
            v.get_ref<const std::string&>().c_str() : v.dump().c_str());
        return false;
    }
}

inline bool fields(const SceneDocument& scene, SceneNodeId id, const NaneEditorComponentV1& type,
                   const NanePropertyV1* list, Json& data, const Json& defaults, bool nested = false) {
    bool changed = false;
    bool table = false, expanded = true;
    const auto finish = [&] { if (table) ImGui::EndTable(); table = false; };
    for (const auto* f = list; f && f->key; ++f) {
        if (f->kind == NANE_PROPERTY_SECTION || f->kind == NANE_PROPERTY_INDEXED) {
            finish();
            if (f->kind == NANE_PROPERTY_SECTION) {
                ImGui::PushID(f->key);
                expanded = editor_panels::tree(f->label,ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth);
                ImGui::PopID();
                continue;
            }
            expanded = true;
            if (nested) continue;
            ImGui::PushID(f->key);
            const auto n = defaults.find(f->key);
            int count = n != defaults.end() && n->is_number_integer() ? n->get<int>() : 0;
            if (count > 0 && editor_panels::tree(f->label)) {
                auto* state = ImGui::GetStateStorage();
                const auto selector = ImGui::GetID("selector");
                int index = std::clamp(state->GetInt(selector,1),1,count);
                ImGui::SetNextItemWidth(-1);
                ImGui::SliderInt("##index",&index,1,count,"%d",ImGuiSliderFlags_AlwaysClamp);
                state->SetInt(selector,index);
                const auto item = std::to_string(index-1);
                auto group = data.find(f->key);
                const bool has = group != data.end() && group->is_object() && group->contains(item);
                Json entry = has ? group->at(item) : Json::object();
                if (!entry.is_object()) entry = Json::object();
                ImGui::PushID(index);
                bool edited = fields(scene,id,type,f->fields,entry,inherited(type,id,f->key,index-1),true);
                if (has && ImGui::SmallButton("Reset item")) { entry.clear(); edited = true; }
                if (edited) {
                    if (entry.empty()) {
                        if (has) group->erase(item);
                        if (has && group->empty()) data.erase(f->key);
                    } else {
                        auto& items = data[f->key];
                        if (!items.is_object()) items = Json::object();
                        items[item] = std::move(entry);
                    }
                    changed = true;
                }
                ImGui::PopID();
                ImGui::TreePop();
            }
            ImGui::PopID();
            continue;
        }
        if (!expanded) continue;
        if (!table) {
            if (!ImGui::BeginTable(f->key,3,ImGuiTableFlags_SizingStretchProp)) continue;
            ImGui::TableSetupColumn("Label",ImGuiTableColumnFlags_WidthStretch,.41f);
            ImGui::TableSetupColumn("Value",ImGuiTableColumnFlags_WidthStretch,.59f);
            ImGui::TableSetupColumn("##reset",ImGuiTableColumnFlags_WidthFixed,ImGui::CalcTextSize("Reset").x+10);
            table = true;
        }
        ImGui::PushID(f->key);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(f->label);
        if (f->help && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) ImGui::SetTooltip("%s",f->help);
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(-1);
        const bool authored = f->kind != NANE_PROPERTY_READONLY && data.contains(f->key);
        Json value = authored ? data.at(f->key) : defaults.contains(f->key) ? defaults.at(f->key) : Json{};
        if (control(scene,type,*f,value)) { data[f->key] = std::move(value); changed = true; }
        ImGui::TableNextColumn();
        if (authored && ImGui::SmallButton("Reset")) { data.erase(f->key); changed = true; }
        ImGui::PopID();
    }
    finish();
    return changed;
}

inline bool draw(const SceneDocument& scene, SceneNodeId id, SceneNode& node, const BindingEditor* bindings) {
    std::map<std::string,const NaneEditorComponentV1*,std::less<>> types;
    static constexpr const char* shapes[]{"Single", "Line", "Rectangle", "Disk", "Ring", nullptr};
    static constexpr NanePropertyV1 fields_emitter[]{
        {"shape", "Shape", NANE_PROPERTY_CHOICE, 0, 0, 0, shapes},
        {"width", "Width (m)", NANE_PROPERTY_FLOAT, .001F, 1000.F, .01F},
        {"height", "Height (m)", NANE_PROPERTY_FLOAT, .001F, 1000.F, .01F},
        {"columns", "Samples across", NANE_PROPERTY_INT, 1, float(maximum_local_lights), 1},
        {"rows", "Rows / annuli", NANE_PROPERTY_INT, 1, float(maximum_local_lights), 1},
        {"shadow_near", "Point near (m)", NANE_PROPERTY_FLOAT, 0.F, 500.F, .005F, nullptr, nullptr,
         "Zero uses the automatic cube near plane. Limited to half the light range."},
        {"initial_gain", "Initial gain", NANE_PROPERTY_FLOAT, 0.F, 1.F, .01F, nullptr, nullptr,
         "Set to zero to start switched off. Play can restore full intensity without changing this value."},
        {"profile", "Shader profile", NANE_PROPERTY_INT, 0.F, float(GpuPunctualLight::max_profile), 1.F, nullptr, nullptr,
         "Project-defined ID for light shaders and shadow selection. Zero keeps the standard response."},
        {"density", "Volume density", NANE_PROPERTY_FLOAT, 0.F, .25F, .0001F, nullptr, nullptr,
         "Extra scattering in clear air, independent of precipitation and shadow casting."}, {}
    };
    static constexpr NaneEditorComponentV1 emitter{
        "Area emitter", fields_emitter, nullptr, nullptr,
        [](void*, uint32_t, uint32_t, const char*, uint32_t) {
            return R"({"shape":0,"width":1,"height":1,"columns":1,"rows":1,"shadow_near":0,"density":0,"profile":0,"initial_gain":1})";
        }
    };
    if (node.kind == SceneNodeKind::point_light || node.kind == SceneNodeKind::spot_light)
        types.emplace(light_emitter_type, &emitter);
    editor_panels::Scope::components([&](const char* key, const auto& type) {
        if (node.component(key) || accepts(type,nullptr,node)) types.try_emplace(key,&type);
    });
    if (bindings) bindings->register_types(node, types);
    const auto before = node.project_components;
    if (types.empty() && !before) return false;
    ImGui::PushID("ProjectComponents");
    ImGui::PushID(int(id.index));
    ImGui::PushID(int(id.generation));
    ImGui::SeparatorText("Components");
    Json next;
    const auto edit = [&]() -> Json& {
        if (next.is_null()) next = before ? *before : Json::object();
        return next;
    };
    if (ImGui::Button("Add Component")) ImGui::OpenPopup("##types");
    if (ImGui::BeginPopup("##types")) {
        for (const auto& [key,type] : types) {
            ImGui::PushID(key.c_str());
            if (ImGui::MenuItem(type->label,nullptr,false,!node.component(key))) edit()[key] = Json::object();
            ImGui::PopID();
        }
        if (types.empty()) ImGui::TextDisabled("No compatible types");
        ImGui::EndPopup();
    }
    if (before) {
        ImGui::SameLine();
        ImGui::TextDisabled("%zu attached",before->size());
    }
    if (before) for (const auto& [key,saved] : before->items()) {
        if (key == animation_controller_type) {
            ImGui::TextDisabled("Animation controller  /  Animation tab");
            continue;
        }
        ImGui::PushID(key.c_str());
        auto it = types.find(key);
        const auto* type = it == types.end() ? nullptr : it->second;
        if (editor_panels::section(type ? type->label : key.c_str(),ImGuiTreeNodeFlags_DefaultOpen)) {
            if (type && accepts(*type,nullptr,node)) {
                auto data = saved;
                const bool modified = fields(scene,id,*type,type->fields,data,inherited(*type,id));
                if (type == &emitter) {
                    LightEmitter previous, proposed;
                    const bool fits = read_light_emitter(saved,previous) && read_light_emitter(data,proposed) &&
                        (!modified || (scene.local_light_count() + proposed.count() <= maximum_local_lights + previous.count() &&
                         (node.kind != SceneNodeKind::point_light || !node.light.cast_shadows ||
                          scene.point_shadow_count() + proposed.count() <= max_point_shadow_cubes + previous.count())));
                    if (!fits) ImGui::TextDisabled("Too many light samples");
                    else {
                        ImGui::TextDisabled("%u samples, total intensity shared",proposed.count());
                        if (modified) edit()[key] = std::move(data);
                    }
                } else if (modified) edit()[key] = std::move(data);
                if (ImGui::SmallButton("Reset component")) edit()[key] = Json::object();
                ImGui::SameLine();
            } else ImGui::TextDisabled("Component unavailable for this object");
            if (ImGui::SmallButton("Remove component")) edit().erase(key);
        }
        ImGui::PopID();
    }
    ImGui::PopID();
    ImGui::PopID();
    ImGui::PopID();
    if (next.is_null() || (before && next == *before)) return false;
    node.project_components = next.empty() ? nullptr : std::make_shared<const Json>(std::move(next));
    return true;
}
} // namespace nane::editor_components
