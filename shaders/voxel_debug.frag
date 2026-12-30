#version 460
#extension GL_GOOGLE_include_directive : require
#include "voxel_debug.glsl"
#include "voxel_cascades.glsl"

layout(set=0, binding=18) uniform sampler2D sceneDepth;

float gridLines(vec3 local, vec3 pixel, vec3 axes) {
    vec3 dist = abs(fract(local + 0.5) - 0.5);
    vec3 width = max(pixel, vec3(1e-5));
    vec3 line = (1.0 - smoothstep(0.25 * width, 1.25 * width, dist)) * axes;
    line *= 1.0 - smoothstep(0.12, 0.45, width);
    return max(line.x, max(line.y, line.z));
}

void main() {
    ivec2 size = ivec2(debugView.render.xy);
    ivec2 p = clamp(ivec2(screenUv * vec2(size)), ivec2(0), size - 1);
    float depth = texelFetch(sceneDepth, p, 0).x;
    vec2 ndc = (vec2(p) + 0.5) * 2.0 / vec2(size) - 1.0;
    vec4 h = frame.inverseViewProjection * vec4(ndc, depth, 1.0);
    vec3 world = h.xyz / max(h.w, 1e-8);
    vec3 dx = dFdx(world), dy = dFdy(world);
    if (drawScale()) return;
    if (depth <= 0.0) { outColor = vec4(0.0); return; }

    // Suppress the perpendicular plane on e.g. a floor exactly at y=0.
    vec3 axes = 1.0 - smoothstep(0.78, 0.99, normalize(abs(cross(dx, dy)) + 1e-9));
    vec3 delta = abs(world - lighting.giFocus.xyz);
    float radius = max(delta.x, max(delta.y, delta.z));
    float cutoff = lighting.volumeParameters.w;
    float distanceToEye = distance(world, lighting.volumeParameters.xyz);
    float remaining = distanceToEye < cutoff ? 1.0 - smoothstep(0.8 * cutoff, cutoff, distanceToEye) : 0.0;
    vec3 tint = vec3(0.0);
    float cells = 0.0, bricks = 0.0, coverage = 0.0;
    bool grid = debugView.display.z == 1u;
    for (int i = 0; i < int(lighting.giFocus.w); ++i) {
        vec4 level = lighting.giGrids[i];
        if (level.w <= 0.0) continue;
        vec3 uv;
        float weight = voxelCascadeWeight(world, radius, i, uv);
        float amount = remaining * weight;
        remaining *= 1.0 - weight;
        if (!selected(i)) continue;
        vec3 local = (world - level.xyz) / level.w;
        if (grid && debugView.display.w != 0u)
            amount = all(greaterThanEqual(local, vec3(0.0))) && all(lessThan(local, vec3(64))) ? 1.0 : 0.0;
        if (amount <= 0.0) continue;
        tint += palette[i] * amount;
        coverage += amount;
        if (grid) {
            vec3 pixel = (abs(dx) + abs(dy)) / level.w;
            cells += gridLines(local, pixel, axes) * amount;
            bricks += gridLines(local / 8.0, pixel / 8.0, axes) * amount;
        }
    }
    if (grid) {
        float line = max(cells, bricks);
        float alpha = mix(0.16, 0.86, line);
        outColor = vec4(mix(tint, vec3(1.0), bricks), alpha);
    } else {
        outColor = vec4(tint + (1.0 - coverage) * vec3(0.018, 0.022, 0.028), 0.76);
    }
}
