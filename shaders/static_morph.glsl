// Shares the frame UBO suffix across color, depth, velocity and shadow draws.
#define NANE_MORPH_FRAME layout(offset = 16000) vec4 morphWeights; vec4 previousMorphWeights;

#ifndef NANE_MORPH_BINDING
#define NANE_MORPH_BINDING 11
#endif
layout(set = 0, binding = NANE_MORPH_BINDING, std430) readonly buffer StaticMorphFactors {
    vec2 factors[];
} staticMorphData;

// Profile byte, five morph bits, then a one-based slot shared by every pass.
// A hidden submesh emits only zero-area primitives in every raster pass.
vec3 staticMorph(vec3 position, float distanceToBase, vec3 tangent, uint profile, vec4 weights, bool previous)
{
    uint flags = (profile >> 8u) & 31u;
    if (flags == 0u) return position;
    float weight = weights[(flags & 7u) - 1u];
    uint slot = profile >> 13u;
    if (slot != 0u) {
        vec2 pair = staticMorphData.factors[slot - 1u];
        weight = clamp(weight * (previous ? pair.y : pair.x), 0.0, 1.0);
    }
    if (weight == 0.0 && (flags & 16u) != 0u) return vec3(0.0);
    vec3 axis = (flags & 8u) != 0u ? tangent : vec3(0.0, 1.0, 0.0);
    precise vec3 result = position - axis * (distanceToBase * (1.0 - weight));
    return result;
}
