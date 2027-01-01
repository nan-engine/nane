#version 450
#extension GL_GOOGLE_include_directive : require
#ifdef NANE_HLOD
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
#define NANE_HLOD_DEPTH
#include "hlod_vertex.glsl"
#endif
#include "visibility_layout.glsl"
#include "lod_fade.glsl"

// The input stream already contains final local positions, including any
// completed skinning. No vertex deformation or fragment coverage in this pass.
layout(set = 0, binding = 0, std140) uniform FrameUniforms {
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
} frame;
struct Instance {
    vec4 row0, row1, row2;
    vec4 color, parameters, surface;
    vec4 previous0, previous1, previous2;
};
layout(set = 0, binding = 1, std430) readonly buffer Instances { Instance instances[]; };
layout(set = 0, binding = 5, std430) readonly buffer Visibility {
    uint counters[kVisibilityCounters];
    uint indices[];
};
#ifndef NANE_HLOD
layout(location = 0) in vec3 position;
#endif
#if defined(NANE_SUN_DEPTH) || defined(NANE_POINT_DEPTH)
layout(push_constant) uniform ShadowPush { layout(offset = 16) mat4 light; } shadowPush;
#else
invariant gl_Position;
#endif

void main() {
#ifdef NANE_HLOD
    vec3 position,normal;
    vec2 uv;
    vec4 tangent;
    uint material;
    const uint id=hlodVertex(position,normal,uv,tangent,material);
#elif defined(NANE_POINT_DEPTH)
    const uint id = uint(gl_InstanceIndex);
#elif defined(NANE_SUN_DEPTH)
    const uint id = frame.globalRotation.y > 0.5 ? indices[gl_InstanceIndex] : uint(gl_InstanceIndex);
#else
    const uint token = frame.globalRotation.x > 0.5 ? indices[gl_InstanceIndex] : uint(gl_InstanceIndex);
    const uint id = lodSource(token);
#endif
    const vec4 localPosition = vec4(position, 1.0);
    const vec3 worldPosition = vec3(dot(instances[id].row0, localPosition),
                                    dot(instances[id].row1, localPosition),
                                    dot(instances[id].row2, localPosition));
#if defined(NANE_SUN_DEPTH) || defined(NANE_POINT_DEPTH)
    gl_Position = shadowPush.light * vec4(worldPosition, 1.0);
#else
    gl_Position = frame.viewProjection * vec4(worldPosition, 1.0);
#endif
}
