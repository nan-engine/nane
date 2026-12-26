#pragma once

#include "scene_document.hpp"
#include <glm/vec3.hpp>
#include <cstdint>
#include <span>

namespace nane {
// Multipliers apply to this entity's model materials, leaving shared assets
// intact. Project surface shaders can also read a variable number of scalars.
struct EntityMaterialParameters {
    SceneNodeId entity{};
    glm::vec3 base_color{1.F};
    float roughness = 1.F;
    glm::vec3 emission{1.F};
    float metallic = 1.F;
    std::span<const float> values{};
};

// One replacement snapshot. The renderer copies borrowed spans on submission.
// A nonzero revision can be reused while the complete snapshot is unchanged.
struct EntityMaterialBatch {
    std::span<const EntityMaterialParameters> entries{};
    std::uint64_t revision{};
};
} // namespace nane
