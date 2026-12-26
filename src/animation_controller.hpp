#pragma once
#include "skeletal_animation.hpp"
#include <nlohmann/json_fwd.hpp>

namespace nane {

// Stored in SceneNode::project_components so a prefab may supply the whole
// controller. Parameters come from Animator's two axes or set_param_override.
inline constexpr auto animation_controller_type = "nane.animation";

[[nodiscard]] bool build_animation_controller(
    const nlohmann::json& graph, std::span<const AnimationClip> clips,
    AnimationStateMachine& result, std::string& error);
} // namespace nane
