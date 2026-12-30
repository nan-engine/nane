#version 460
#extension GL_GOOGLE_include_directive : require
#include "voxel_debug.glsl"
#include "voxel_ring.glsl"

layout(set=0, binding=22, std430) readonly buffer Geometry { uint voxels[]; };

int smallest(vec3 v) {
    return v.x <= v.y && v.x <= v.z ? 0 : (v.y <= v.z ? 1 : 2);
}

vec3 faceColor(int level, uint surface, int axis, vec3 position, vec3 ray, float travel) {
    vec3 albedo = vec3(surface & 31u, (surface >> 5) & 31u, (surface >> 10) & 31u) / 31.0;
    float coverage = float(surface >> 27) / 31.0;
    float shade = axis == 1 ? (ray.y < 0.0 ? 1.0 : 0.36) : (axis == 0 ? 0.78 : 0.55);
    vec3 rgb = mix(palette[level], sqrt(albedo), 0.32) * shade * (0.55 + 0.45 * coverage);
    vec3 edge = abs(fract(position + 0.5) - 0.5);
    edge[axis] = 1.0;
    float pixel = travel / (max(abs(ray[axis]), 0.01) * float(debugView.display.y));
    float width = clamp(pixel, 0.012, 0.075);
    float border = smoothstep(width * 0.25, width, min(edge.x, min(edge.y, edge.z)));
    return rgb * mix(0.17, 1.0, max(border, smoothstep(0.08, 0.28, pixel)));
}

// A ray crosses at most 3*128 faces. Test logical bounds before wrapping
// into the committed bank, even when the camera is outside the grid.
bool traceLevel(int level, vec3 ray, inout float resume, out vec3 rgb) {
    vec4 grid = lighting.giGrids[level];
    vec3 origin = (frame.cameraPosition.xyz - grid.xyz) / grid.w + 32.0;
    vec3 lo = vec3(0), hi = vec3(128);
    bool automatic = debugView.display.w == 0u;
    if (automatic) {
        // Cubes cannot blend. Cut at the midpoint of the 12..24 cell fade.
        vec3 focus = (lighting.giFocus.xyz - grid.xyz) / grid.w + 32.0;
        float extent = level + 1 < int(lighting.giFocus.w) ? 18.0 : 24.0;
        lo = max(lo, focus - extent);
        hi = min(hi, focus + extent);
        if (any(greaterThanEqual(lo, hi))) return false;
    }
    vec3 a = (lo - origin) / ray, b = (hi - origin) / ray;
    vec3 front = min(a, b), back = max(a, b);
    int axis = smallest(-front);
    float start = max(resume / grid.w, front[axis]);
    float end = back[smallest(back)];
    if (automatic) end = min(end, lighting.volumeParameters.w / grid.w);
    if (end <= start) return false;
    resume = end * grid.w;
    vec3 stepDir = sign(ray);
    vec3 stride = abs(1.0 / ray);
    ivec3 cell = ivec3(floor(origin + ray * (start + 0.0001)));
    vec3 next = (vec3(cell) + max(stepDir, vec3(0)) - origin) / ray;
    uint offset = debugView.ring[level / 4][level % 4];
    // Let the viewer see out of a solid containing the camera (common at C4/C5).
    bool inside = start == 0.0;
    float travel = start;
    for (int i = 0; i < 385 && travel < end; ++i) {
        if (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, ivec3(128)))) break;
        uint surface = voxels[residentBase(uint(level)) + ringIndex(cell, offset)];
        if (surface == 0u) inside = false;
        else if (!inside) {
            rgb = faceColor(level, surface, axis, origin + travel * ray, ray, travel);
            return true;
        }
        axis = smallest(next);
        travel = next[axis];
        next[axis] += stride[axis];
        cell[axis] += int(stepDir[axis]);
    }
    return false;
}

void main() {
    if (drawScale()) return;
    vec4 farPoint = frame.inverseViewProjection * vec4(screenUv * 2.0 - 1.0, 0.0, 1.0);
    vec3 ray = normalize(farPoint.xyz - frame.cameraPosition.xyz * farPoint.w);
    ray = mix(vec3(-1), vec3(1), greaterThanEqual(ray, vec3(0))) * max(abs(ray), vec3(1e-7));
    float resume = 0.0;
    for (int i = 0; i < int(lighting.giFocus.w); ++i) {
        if (!selected(i) || lighting.giGrids[i].w <= 0.0) continue;
        vec3 rgb;
        if (traceLevel(i, ray, resume, rgb)) {
            outColor = vec4(rgb, 1.0);
            return;
        }
    }
    outColor = vec4(0.016, 0.024, 0.045, 1.0);
}
