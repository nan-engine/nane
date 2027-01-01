#version 460
#extension GL_GOOGLE_include_directive : require
#include "spot_depth.glsl"
#ifndef NANE_COMPACT_DEPTH
#define NANE_MORPH_BINDING 2
#include "static_morph.glsl"
layout(location=2) in vec2 inUv;
layout(location=3) in vec4 inTangent;
#endif

struct Instance {
    vec4 row0, row1, row2, color, material;
    float indexOfRefraction; uint shadingModel; uint subsurfaceProfile; float subsurfaceStrength;
    vec4 previous0, previous1, previous2;
};

layout(set = 0, binding = 0, std430) readonly buffer Instances { Instance instances[]; };
layout(set = 0, binding = 1, std430) readonly buffer SpotVisible { uint cursor; uint visibleIndices[]; };

layout(location = 0) in vec3 position;
// lampAxis.w > 0.5 selects GPU-culled indirect indices; 0 uses gl_InstanceIndex directly.
layout(push_constant) uniform SpotCaster { vec4 lampInvSlope; vec4 lampAxis; vec4 morphWeights; };

void main() {
    uint src = lampAxis.w > 0.5 ? visibleIndices[gl_InstanceIndex] : uint(gl_InstanceIndex);
    Instance inst = instances[src];
#ifdef NANE_COMPACT_DEPTH
    vec4 p = vec4(position, 1.0);
#else
    vec4 p = vec4(staticMorph(position, inUv.x, inTangent.xyz, inst.subsurfaceProfile, morphWeights, false), 1.0);
#endif
    vec3 d = vec3(dot(inst.row0, p), dot(inst.row1, p), dot(inst.row2, p)) - lampInvSlope.xyz;
    vec3 local = spotCoordinates(d, lampAxis.xyz);
    gl_Position = vec4(local.xy * lampInvSlope.w, spotNear, local.z);
}
