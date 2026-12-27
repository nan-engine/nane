#version 460
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#include "lighting_common.glsl"
layout(set=0, binding=5) uniform sampler2D corrections;
layout(set=0, binding=18) uniform sampler2D sceneDepth;
layout(location=0) out vec4 outCorrection;

void main() {
    ivec2 p = ivec2(gl_FragCoord.xy);
    float z = texelFetch(sceneDepth, p, 0).x;
    outCorrection = vec4(0);
    if (z <= 0.0) return;
    ivec2 end = (ivec2(lighting.clusterViewport.xy) - 1) / 2;
    vec2 center = (gl_FragCoord.xy - 1.5) * 0.5;
    ivec2 base = ivec2(round(center));
    vec3 sum = vec3(0);
    float weights = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            ivec2 q = base + ivec2(x,y);
            vec4 sampleValue = texelFetch(corrections, clamp(q, ivec2(0), end), 0);
            vec2 offset = vec2(q) - center;
            float error = (sampleValue.a - z) / max(z * 0.012, 1e-7);
            float weight = exp2(-1.35 * dot(offset,offset)) / (1.0 + error * error);
            sum += weight * sampleValue.rgb;
            weights += weight;
        }
    }
    outCorrection.rgb = sum / max(weights, 0.40);
}
