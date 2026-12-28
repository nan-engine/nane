#include "cluster_list.glsl"
#include "froxel_list.glsl"
layout(set=0, binding=22, std430) readonly buffer Clusters { uint cells[]; };

// The froxel controls candidate selection only. Integrate with the same
// project scattering code, depth sample and half-resolution ray as the
// individual point draws. Small highlights never get averaged over a cell.
void main() {
    ivec2 pixel = min(ivec2(gl_FragCoord.xy)*2, ivec2(lighting.clusterViewport.xy)-1);
    vec2 uv = (vec2(pixel)+.5) * lighting.clusterViewport.zw;
    float depth = texelFetch(sceneDepth, pixel, 0).r;
    vec4 endpoint = frame.inverseVP * vec4(2.*uv-1., depth, 1.);
    vec3 ray = endpoint.xyz - frame.eye.xyz * endpoint.w;
    float len = max(length(ray), 1.e-6);
    ray /= len;
    float distanceT = len / max(endpoint.w, 1.e-7);
    uvec4 grid = lighting.clusterDimensions;
    uvec2 tile = min(uvec2(uv * vec2(grid.xy)), grid.xy - 1u);
    uint base = volumeListBase(grid, tile.x + grid.x * tile.y, uint(cells.length()));
    float viewZ = -(lighting.cameraView * vec4(ray, 0.)).z * distanceT;
    uint slice = depth <= 0. ? grid.z-1u : clusterDepthSlice(viewZ * (1.+1.e-5));
    uint count = cells[base + slice];
    if (count == 0u) discard;
    bool full = count > volumeListCapacity;
    if (full) count = eligible.end - eligible.first;
    vec3 sum = vec3(0.);
    for (uint i=0u; i<count; ++i) {
        uint index = full ? eligible.end-1u-i : cells[base+grid.z+i];
        Emitter light = lights[index];
        vec3 delta = light.sphere.xyz - frame.eye.xyz;
        float center = dot(delta, ray);
        float r = light.sphere.w;
        if (center - r >= distanceT || center + r <= 0.) continue;
        vec3 lateral = ray * center - delta;
        float d2 = dot(lateral, lateral);
        if (d2 >= r*r) continue;
        float value = scattering(light, ray, lateral, center, d2, r, distanceT-center, false, false);
        sum += light.energy.rgb * (light.energy.w * value);
    }
    outColor = vec4(sum,0.);
}
