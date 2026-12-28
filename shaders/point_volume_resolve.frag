#version 450
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#include "lighting_common.glsl"

layout(set = 0, binding = 5) uniform sampler2D volumeHalf;
layout(set = 0, binding = 13, std140) uniform VolumeCamera {
    mat4 vp;
    mat4 inverseVP;
    vec4 rotation;
    vec4 eye;
} frame;
layout(set = 0, binding = 18) uniform sampler2D sceneDepth;

layout(location = 0) out vec4 outColor;

float linearViewDepth(float d) {
    if (d <= 0.0) return 10000.0;
    vec4 p = frame.inverseVP * vec4(0.0, 0.0, d, 1.0);
    vec3 rel = p.xyz / max(p.w, 1e-7) - frame.eye.xyz;
    return length(rel);
}

void main() {
    ivec2 fullExtent = ivec2(lighting.clusterViewport.xy);
    ivec2 halfExtent = (fullExtent + ivec2(1)) / 2;
    ivec2 pixel = min(ivec2(gl_FragCoord.xy), fullExtent - ivec2(1));
    float dCenter = texelFetch(sceneDepth, pixel, 0).r;
    bool centerSky = (dCenter <= 0.0);
    float zCenter = linearViewDepth(dCenter);

    vec2 halfPos = vec2(pixel) * 0.5;
    ivec2 base = ivec2(floor(halfPos));
    vec2 f = clamp(halfPos - vec2(base), vec2(0.0), vec2(1.0));

    ivec2 coords[4] = ivec2[4](
        clamp(base, ivec2(0), halfExtent - ivec2(1)),
        clamp(base + ivec2(1, 0), ivec2(0), halfExtent - ivec2(1)),
        clamp(base + ivec2(0, 1), ivec2(0), halfExtent - ivec2(1)),
        clamp(base + ivec2(1, 1), ivec2(0), halfExtent - ivec2(1))
    );
    float bilinear[4] = float[4](
        (1.0 - f.x) * (1.0 - f.y),
        f.x * (1.0 - f.y),
        (1.0 - f.x) * f.y,
        f.x * f.y
    );

    float invSigma = 1.0 / max(0.12 * zCenter, 0.25);
    vec3 accum = vec3(0.0);
    float weightSum = 0.0;
    float bestDiff = 1e30;
    vec3 bestColor = vec3(0.0);

    for (int i = 0; i < 4; ++i) {
        vec3 tapColor = texelFetch(volumeHalf, coords[i], 0).rgb;
        float dTap = texelFetch(sceneDepth, min(coords[i] * 2, fullExtent - ivec2(1)), 0).r;
        float zTap = linearViewDepth(dTap);
        float diff = abs(zTap - zCenter);
        if (diff < bestDiff) {
            bestDiff = diff;
            bestColor = tapColor;
        }
        float depthWeight;
        if (centerSky) {
            depthWeight = (dTap <= 0.0) ? 1.0 : 0.001;
        } else {
            depthWeight = (dTap <= 0.0) ? 0.001 : exp(-diff * invSigma);
        }
        float w = bilinear[i] * depthWeight;
        accum += tapColor * w;
        weightSum += w;
    }

    vec3 result = weightSum > 1e-4 ? accum / weightSum : bestColor;
    outColor = vec4(result, 0.0);
}
