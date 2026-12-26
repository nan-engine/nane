#pragma once
#include "frame_plugin.hpp"
#include "game_module_api.hpp"
#include "project_bindings.hpp"
#include "scene_document.hpp"

#include <cstdint>
#include <span>
#include <string_view>

#define NANE_RUNTIME_COMPONENT_PREFIX "nane.runtime.component."

namespace nane {

// Borrowed for one callback on the host thread. Recheck handles via scene.node()
// if another callback may have removed an entity. Never retain views or pointers.
struct RuntimeComponentFrame {
    FramePluginServices& host;
    const ProjectBindings& bindings;
    std::string_view type;
    std::span<const SceneNodeId> nodes;
    float seconds;
    ComponentPhase phase;
    bool editor;
    bool changed;
};

// Publish a v2 service named NANE_RUNTIME_COMPONENT_PREFIX "<type>", version 1.
// This optional C++ extension requires a matching native SDK and CRT.
struct RuntimeComponentV1 {
    std::uint32_t abi_stamp = nane_current_module_abi_stamp();
    void* context = nullptr; // plugin-owned until stop()
    void (*update)(void*, const RuntimeComponentFrame&) noexcept = nullptr;
};
} // namespace nane
