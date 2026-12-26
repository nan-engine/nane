#include "animation_controller.hpp"
#include "scene_components.hpp"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>

namespace nane {
namespace {
using Json = nlohmann::json;

std::string_view text(const Json& row, std::string_view key) {
    const auto it = row.find(key);
    if (it == row.end() || !it->is_string()) return {};
    const auto& str = it->get_ref<const std::string&>();
    return str.find('\0') == str.npos && component_detail::valid_utf8_text(str) ? std::string_view(str) : std::string_view{};
}

bool number(const Json& row, const char* key, float& value, float minimum, float maximum) {
    const auto it = row.find(key);
    if (it == row.end()) return true;
    if (!it->is_number()) return false;
    value = it->get<float>();
    return std::isfinite(value) && value >= minimum && value <= maximum;
}
} // namespace

bool build_animation_controller(const Json& graph, std::span<const AnimationClip> clips,
                                AnimationStateMachine& result, std::string& error) {
    AnimationStateMachine machine;
    machine.blend_param_x_index = machine.add_param("x",AnimParamType::float_val);
    machine.blend_param_y_index = machine.add_param("y",AnimParamType::float_val);
    const auto states = graph.find("states");
    const auto rules = graph.find("transitions");
    error = "An animation controller needs states and transitions arrays within the FSM capacities.";
    if (!graph.is_object() || states == graph.end() || !states->is_array() || states->empty() ||
        states->size()>machine.states.size() || rules==graph.end() || !rules->is_array() ||
        rules->size()>machine.transitions.size()) return false;

    const auto resolve = [&](const Json& row, std::uint32_t& out) {
        const auto id = text(row,"clip");
        if (id.empty()) return false;
        bool found = false;
        for (std::size_t i=0; i<clips.size(); ++i) {
            if (clips[i].name != id) continue;
            if (found || i>UINT32_MAX) return false;
            out = static_cast<std::uint32_t>(i);
            found = true;
        }
        return found;
    };
    for (const auto& row : *states) {
        const auto name = text(row,"name");
        error = "Invalid animation state or missing/ambiguous clip in " + std::string(name);
        AnimStateDef def;
        if (name.empty() || name=="*" || name.size()>=def.name.size() ||
            machine.find_state(name)>=0 || !number(row,"speed",def.speed,.001F,100.F)) return false;
        std::ranges::copy(name,def.name.begin());
        if (row.contains("loop")) {
            if (!row.at("loop").is_boolean()) return false;
            def.looping = row.at("loop").get<bool>();
        }
        if (const auto samples = row.find("samples"); samples!=row.end()) {
            if (row.contains("clip") || !samples->is_array() || samples->empty()) return false;
            const bool two = samples->front().contains("y");
            def.kind = two ? AnimStateSourceKind::blend_space_2d : AnimStateSourceKind::blend_space_1d;
            for (const auto& sample : *samples) {
                float x = 0, y = 0, rate = 1;
                std::uint32_t index{};
                if (!resolve(sample,index) || !sample.contains("x") || sample.contains("y") != two ||
                    !number(sample,"x",x,-1.e6F,1.e6F) || !number(sample,"y",y,-1.e6F,1.e6F) ||
                    !number(sample,"rate",rate,.001F,100.F)) return false;
                if (two ? !def.blend_2d.add_sample(index,{x,y},rate) :
                          !def.blend_1d.add_sample(index,x,rate)) return false;
            }
            if (!two) def.blend_1d.sort_samples();
        } else if (!resolve(row,def.clip_index)) return false;
        if (machine.add_state(def)<0) return false;
    }
    if (graph.contains("initial")) {
        machine.default_state = machine.find_state(text(graph,"initial"));
        if (machine.default_state<0) { error="Unknown initial animation state."; return false; }
    }
    for (const auto& row : *rules) {
        const auto from = text(row,"from"), to = text(row,"to");
        error = "Invalid animation transition " + std::string(from) + " -> " + std::string(to);
        AnimTransitionDef transition;
        transition.from_state = from=="*" ? -1 : machine.find_state(from);
        transition.to_state = machine.find_state(to);
        transition.wait_for_exit_time = row.contains("exit");
        if ((from!="*" && transition.from_state<0) || transition.to_state<0 || from==to ||
            !number(row,"exit",transition.exit_normalized_time,0.F,1.F) ||
            !number(row,"fade",transition.crossfade_seconds,0.F,60.F)) return false;
        const auto axis = text(row,"axis");
        const auto op = text(row,"op");
        if (transition.wait_for_exit_time && !row.contains("axis") &&
            !row.contains("op") && !row.contains("value")) {
            transition.op = AnimConditionOp::always;
        } else {
            transition.param_index = machine.find_param(axis);
            if (transition.param_index<0 || !row.contains("value") ||
                !number(row,"value",transition.threshold,-1.e6F,1.e6F)) return false;
            if (op==">") transition.op = AnimConditionOp::greater;
            else if (op=="<") transition.op = AnimConditionOp::less;
            else if (op=="==") transition.op = AnimConditionOp::equal;
            else if (op=="!=") transition.op = AnimConditionOp::not_equal;
            else return false;
        }
        if (!machine.add_transition(transition)) return false;
    }
    result = machine;
    error.clear();
    return true;
}
} // namespace nane
