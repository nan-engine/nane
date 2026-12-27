#pragma once

#include "editor_panels.hpp"
#include "animation_controller.hpp"
#include "scene_document.hpp"
#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstring>

namespace nane::editor_animation {

using Json = nlohmann::json;

inline bool choose(const char* label, Json& value, const auto& choices) {
    bool changed = false;
    if (ImGui::BeginCombo(label,value.get_ref<const std::string&>().c_str())) {
        for (const auto& option : choices) {
            if (ImGui::Selectable(option.c_str(),value==option)) { value=option; changed=true; }
        }
        ImGui::EndCombo();
    }
    return changed;
}

inline bool edit_number(const char* label, Json& data, const char* key,
                        float fallback, float minimum, float maximum) {
    auto value = data.value(key,fallback);
    if (!ImGui::DragFloat(label,&value,.01F,minimum,maximum,"%.3f",ImGuiSliderFlags_AlwaysClamp)) return false;
    data[key]=value;
    return true;
}

inline bool edit_source(Json& state, const std::vector<std::string>& clips) {
    bool changed = false;
    if (state.contains("clip")) {
        changed |= choose("Clip",state.at("clip"),clips);
        const bool one = ImGui::SmallButton("Blend 1D");
        ImGui::SameLine();
        const bool two = ImGui::SmallButton("Blend 2D");
        if (!one && !two) return changed;
        Json sample{{"clip",state.at("clip")},{"x",0.F}};
        if (two) sample["y"] = 0.F;
        state.erase("clip");
        state["samples"] = Json::array({sample});
        changed = true;
    }
    auto& samples = state.at("samples");
    const bool two = samples.front().contains("y");
    ImGui::SeparatorText(two ? "Blend 2D" : "Blend 1D");
    auto remove = samples.size();
    for (std::size_t i=0; i<samples.size(); ++i) {
        auto& sample = samples.at(i);
        ImGui::PushID(static_cast<int>(i));
        changed |= choose("Sample",sample.at("clip"),clips);
        changed |= edit_number("X",sample,"x",0,-1.e6F,1.e6F);
        if (two) changed |= edit_number("Y",sample,"y",0,-1.e6F,1.e6F);
        changed |= edit_number("Rate",sample,"rate",1,.001F,100.F);
        if (samples.size()>1 && ImGui::SmallButton("Remove sample")) remove=i;
        ImGui::PopID();
    }
    if (remove<samples.size()) { samples.erase(remove); changed=true; }
    const auto limit = two ? max_blend_space_2d_samples : max_blend_space_1d_samples;
    if (samples.size()<limit && ImGui::SmallButton("Add sample")) {
        // Start at an unused coordinate even when the authored range is negative.
        float x=0;
        while (std::ranges::any_of(samples,[&](const auto& entry){ return entry.at("x")==x; })) x+=1.F;
        Json sample{{"clip",clips[samples.size()%clips.size()]},{"x",x}};
        if (two) sample["y"]=0.F;
        samples.push_back(std::move(sample));
        changed = true;
    }
    if (!two && ImGui::SmallButton("Add Y axis")) {
        for (auto& sample : samples) sample["y"]=0.F;
        changed = true;
    }
    if (two && samples.size()<=max_blend_space_1d_samples && ImGui::SmallButton("Remove Y axis")) {
        for (auto& sample : samples) sample.erase("y");
        changed = true;
    }
    if (samples.size()==1 && ImGui::SmallButton("Use single clip")) {
        state["clip"] = samples.front().at("clip");
        state.erase("samples");
        changed = true;
    }
    return changed;
}

// Commit the whole graph through the inspector's normal scene undo transaction.
// Clips stay external. Only state and transition data is stored on the entity.
inline bool draw(SceneNode& node, const std::vector<AnimationClip>* clips) {
    if (!editor_panels::section("States and transitions")) return false;
    const auto* saved = node.component(animation_controller_type);
    if (saved && ImGui::SmallButton("Remove controller")) {
        auto data = *node.project_components;
        data.erase(animation_controller_type);
        node.project_components = data.empty() ? nullptr : std::make_shared<const Json>(std::move(data));
        return true;
    }
    if (!clips || clips->empty()) { ImGui::TextWrapped("Load a model with clips first."); return false; }
    AnimationStateMachine test;
    std::string error;
    if (saved && !build_animation_controller(*saved,*clips,test,error)) {
        ImGui::TextWrapped("%s",error.c_str());
        return false;
    }
    if (!saved && !ImGui::Button("Create controller")) {
        ImGui::TextWrapped("With no controller, Animator plays the primary clip.");
        return false;
    }
    std::vector<std::string> names;
    std::vector<std::string> options;
    for (const auto& clip : *clips) if (!clip.name.empty()) options.push_back(clip.name);
    if (options.empty()) return false;
    auto graph = saved ? *saved : Json{{"states",Json::array({{{"name","State 1"},{"clip",options.front()}}})},
                                       {"transitions",Json::array()}};
    auto& states = graph.at("states");
    auto& rules = graph.at("transitions");
    bool changed = !saved;
    for (const auto& state : states) names.push_back(state.at("name").get<std::string>());
    if (!graph.contains("initial")) graph["initial"]=names.front();
    changed |= choose("Initial state",graph.at("initial"),names);
    std::string remove;
    for (std::size_t i=0;i<states.size();++i) {
        auto& state = states[i];
        ImGui::PushID(int(i));
        if (editor_panels::tree("##State",ImGuiTreeNodeFlags_SpanAvailWidth,"%s",names[i].c_str())) {
            std::array<char,32> name{};
            std::memcpy(name.data(),names[i].data(),names[i].size());
            if (ImGui::InputText("Name",name.data(),name.size(),ImGuiInputTextFlags_EnterReturnsTrue) &&
                name[0] && std::strcmp(name.data(),"*") && std::ranges::find(names,name.data())==names.end()) {
                for (auto& rule : rules) for (const char* key : {"from","to"})
                    if (rule.at(key)==names[i]) rule[key]=name.data();
                if (graph.at("initial")==names[i]) graph["initial"]=name.data();
                names[i]=name.data();
                state["name"]=names[i];
                changed=true;
            }
            changed |= edit_source(state,options);
            auto loop = state.value("loop",true);
            if (ImGui::Checkbox("Loop",&loop)) {state["loop"]=loop; changed=true;}
            changed |= edit_number("Speed",state,"speed",1,.001F,100.F);
            if (states.size()>1 && ImGui::SmallButton("Remove state and its links")) remove=names[i];
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (!remove.empty()) {
        const auto it = std::ranges::find(names,remove);
        states.erase(static_cast<Json::size_type>(it-names.begin()));
        names.erase(it);
        if (graph.at("initial")==remove) graph["initial"]=names.front();
        for (auto r=rules.begin();r!=rules.end();)
            if (r->at("from")==remove || r->at("to")==remove) r=rules.erase(r); else ++r;
        changed=true;
    }
    if (states.size()<max_anim_state_machine_states && ImGui::SmallButton("Add state")) {
        std::string name;
        unsigned i=1;
        do { name="State "+std::to_string(i++); } while (std::ranges::find(names,name)!=names.end());
        states.push_back({{"name",name},{"clip",options.front()}});
        names.push_back(name);
        changed=true;
    }
    ImGui::SeparatorText("Transitions in priority order");
    auto from = names;
    from.emplace_back("*");
    std::size_t erase = rules.size();
    std::size_t swap_with_next = rules.size();
    for (std::size_t i=0;i<rules.size();++i) {
        auto& rule = rules[i];
        ImGui::PushID(int(i+max_anim_state_machine_states));
        if (editor_panels::tree("##Transition",ImGuiTreeNodeFlags_SpanAvailWidth,"%s -> %s",
            rule.at("from").get_ref<const std::string&>().c_str(),rule.at("to").get_ref<const std::string&>().c_str())) {
            const auto old_source=rule.at("from");
            if (choose("From",rule.at("from"),from)) {
                if (rule.at("from")==rule.at("to")) {
                    if (old_source!="*") rule.at("to")=old_source;
                    else if (names.size()>1) rule.at("to")=rule.at("from")==names[0]?names[1]:names[0];
                    else rule["from"]="*";
                }
                changed=true;
            }
            if (choose("To",rule.at("to"),names)) {
                if (rule.at("from")==rule.at("to")) rule["from"]="*";
                changed=true;
            }
            bool condition=rule.contains("axis");
            if (ImGui::Checkbox("Parameter condition",&condition)) {
                if (condition) {rule["axis"]="x"; rule["op"]=">"; rule["value"]=0.F;}
                else {rule.erase("axis"); rule.erase("op"); rule.erase("value"); rule["exit"]=.9F;}
                changed=true;
            }
            if (condition) {
                static const std::array<std::string,2> inputs{"x","y"};
                static const std::array<std::string,4> ops{">","<","==","!="};
                changed |= choose("Axis",rule.at("axis"),inputs);
                changed |= choose("Operator",rule.at("op"),ops);
                changed |= edit_number("Threshold",rule,"value",0,-1.e6F,1.e6F);
            }
            bool wait=rule.contains("exit");
            if (condition && ImGui::Checkbox("Wait for phase",&wait)) {
                if (wait) rule["exit"]=.9F; else rule.erase("exit");
                changed=true;
            }
            if (wait) changed |= edit_number("Phase",rule,"exit",.9F,0,1);
            changed |= edit_number("Fade (s)",rule,"fade",.2F,0,60);
            if (i>0 && ImGui::SmallButton("Higher priority")) swap_with_next=i-1;
            if (i+1<rules.size() && ImGui::SmallButton("Lower priority")) swap_with_next=i;
            if (ImGui::SmallButton("Remove link")) erase=i;
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (erase<rules.size()) { rules.erase(erase); changed=true; }
    else if (swap_with_next+1<rules.size()) {
        rules.at(swap_with_next).swap(rules.at(swap_with_next+1));
        changed=true;
    }
    if (names.size()>=2 && rules.size()<max_anim_state_machine_transitions && ImGui::SmallButton("Add transition")) {
        rules.push_back({{"from",names[0]},{"to",names[1]},{"axis","x"},{"op",">"},{"value",0.F}});
        changed=true;
    }
    if (!changed) return false;
    if (!build_animation_controller(graph,*clips,test,error)) { ImGui::TextWrapped("%s",error.c_str()); return false; }
    auto next = node.project_components ? *node.project_components : Json::object();
    next[animation_controller_type] = std::move(graph);
    node.project_components = std::make_shared<const Json>(std::move(next));
    return true;
}
} // namespace nane::editor_animation
