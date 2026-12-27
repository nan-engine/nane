#version 460
#extension GL_GOOGLE_include_directive : require
#define NANE_VOXEL_SAMPLING
#define LIGHTING_SET 1
#include "lighting_common.glsl"

layout(set=0, binding=0) uniform sampler2D sceneColor;
layout(set=0, binding=18) uniform sampler2D sceneDepth;
layout(set=0, binding=13, std140) uniform Frame {
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
} frame;
layout(set=1, binding=16) uniform sampler3D voxelProbes;
layout(location=0) out vec4 outCorrection;

vec3 unproject(ivec2 p, float z) {
    vec2 ndc = (vec2(p) + 0.5) * (2.0 * lighting.clusterViewport.zw) - 1.0;
    vec4 world = frame.inverseViewProjection * vec4(ndc, z, 1.0);
    return world.xyz / max(world.w, 1e-8);
}

// One-sided derivatives avoid crossing depth edges at object silhouettes.
vec3 derivativeAt(ivec2 p, ivec2 axis, ivec2 end, vec3 center) {
    ivec2 lo = max(p - axis, ivec2(0)), hi = min(p + axis, end);
    vec3 a = center - unproject(lo, texelFetch(sceneDepth, lo, 0).x);
    vec3 b = unproject(hi, texelFetch(sceneDepth, hi, 0).x) - center;
    return (all(equal(p, hi)) || (any(notEqual(lo, p)) && dot(a,a) < dot(b,b))) ? a : b;
}

// The six hemispheres overlap. Project the solid angle removed by the screen
// separately onto the signed world axes, then evaluate at one common origin.
// Use the same cascade fade, normal offset and atlas gutters as the forward pass.
vec3 blockedLight(vec3 pos, vec3 n, vec3 positive, vec3 negative, float distanceToEye) {
    vec3 delta = abs(pos - lighting.giFocus.xyz);
    float radius = max(delta.x, max(delta.y, delta.z));
    float halfTexel = 0.5 / float(textureSize(voxelProbes, 0).y);
    float remaining = 1.0;
    vec4 sum = vec4(0);
    for (int i = 0; i < int(lighting.giFocus.w); ++i) {
        vec4 grid = lighting.giGrids[i];
        if (grid.w <= 0.0 || radius >= 24.0 * grid.w) continue;
        vec3 uv = (pos - grid.xyz) / (64.0 * grid.w);
        vec3 edge = min(uv, 1.0 - uv);
        float inset = min(edge.x, min(edge.y, edge.z));
        if (inset <= 0.0) continue;
        float weight = (1.0 - smoothstep(16.0, 24.0, radius / grid.w))
                     * smoothstep(0.0, 2.0 / 64.0, inset);
        uv = clamp(uv + n / 64.0, halfTexel, 1.0 - halfTexel);
        uv.x /= 7.0;
        uv.z = (uv.z + float(i)) / float(lighting.giGrids.length());
        vec4 incident =
              positive.x * textureLod(voxelProbes, uv, 0)
            + negative.x * textureLod(voxelProbes, uv + vec3(1.0/7.0,0,0), 0)
            + positive.y * textureLod(voxelProbes, uv + vec3(2.0/7.0,0,0), 0)
            + negative.y * textureLod(voxelProbes, uv + vec3(3.0/7.0,0,0), 0)
            + positive.z * textureLod(voxelProbes, uv + vec3(4.0/7.0,0,0), 0)
            + negative.z * textureLod(voxelProbes, uv + vec3(5.0/7.0,0,0), 0);
        sum += remaining * weight * incident;
        remaining *= 1.0 - weight;
        if (remaining <= 0.0) break;
    }
    float cutoff = lighting.volumeParameters.w;
    float fade = smoothstep(0.8 * cutoff, cutoff, distanceToEye);
    float blocked = dot(positive + negative, vec3(1));
    float sky = mix(sum.a + remaining * blocked, blocked, fade);
    return (sum.rgb * (1.0 - fade) + dynamicSkyHemisphereAmbient(n) * sky) * lighting.options.z;
}

void main() {
    ivec2 end = ivec2(lighting.clusterViewport.xy) - 1;
    ivec2 p = min(ivec2(gl_FragCoord.xy) * 2 + 1, end);
    float z = texelFetch(sceneDepth, p, 0).x;
    outCorrection = vec4(0, 0, 0, z);
    if (z <= 0.0) return;
    vec3 pos = unproject(p,z);
    vec3 toEye = frame.cameraPosition.xyz - pos;
    float distanceToEye = length(toEye);
    if (distanceToEye >= lighting.volumeParameters.w || distanceToEye < 1e-4) return;
    vec3 V = toEye / distanceToEye;
    vec3 N = cross(derivativeAt(p, ivec2(3,0), end, pos),
                   derivativeAt(p, ivec2(0,3), end, pos));
    if (dot(N,N) < 1e-20) return;
    N = normalize(N);
    if (dot(N,V) < 0.0) N = -N;

    const float radius = 2.5;
    const int slices = 2;
    const int steps = 6;
    float radiusPx = clamp(0.5 * abs(lighting.clusterProjection.y) * lighting.clusterViewport.y
                           * radius / distanceToEye, 0.0, 256.0);
    if (radiusPx < 3.0) return;
    // Reject near-coplanar hits within a fraction of a pixel of the receiver
    // plane. Relief and depth quantization otherwise darken even flat surfaces.
    float pixelWidth = 2.0 * distanceToEye * lighting.clusterViewport.w / abs(lighting.clusterProjection.y);
    float bias = 0.012 + 0.90 * pixelWidth;
    float phase = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    vec3 positive = vec3(0), negative = vec3(0), bounce = vec3(0);
    for (int slice = 0; slice < slices; ++slice) {
        float angle = (float(slice) + phase) * (3.14159265 / float(slices));
        vec2 axis = vec2(cos(angle), sin(angle));
        vec3 ray = frame.inverseViewProjection[0].xyz * (axis.x * lighting.clusterViewport.z)
                 + frame.inverseViewProjection[1].xyz * (axis.y * lighting.clusterViewport.w);
        vec3 binormal = normalize(cross(ray, V));
        vec3 tangent = cross(binormal, N);
        float projected = length(tangent);
        if (projected < 0.001) continue;
        tangent /= projected;
        uint occupied = 0u;
        for (int stepIndex = 0; stepIndex < steps; ++stepIndex) {
            float t = (float(stepIndex) + 0.55 + 0.4 * fract(phase * 7.0)) / float(steps);
            vec2 offset = axis * (2.0 + t*t*t * radiusPx);
            for (int side = -1; side <= 1; side += 2) {
                ivec2 q = p + ivec2(round(offset * float(side)));
                if (any(lessThan(q, ivec2(0))) || any(greaterThan(q, end))) continue;
                float sampleZ = texelFetch(sceneDepth, q, 0).x;
                if (sampleZ <= 0.0) continue;
                vec3 d = unproject(q, sampleZ) - pos;
                float d2 = dot(d,d);
                if (d2 > radius*radius || d2 < 1e-7) continue;
                vec3 direction = d * inversesqrt(d2);
                float cosine = dot(direction, N) - bias * inversesqrt(d2);
                if (cosine < 0.055) continue;

                // Equal intervals of sin(theta) integrate cosine over a slice.
                // A depth sample covers only a finite segment along its view ray.
                vec3 segment = d - V * 0.30;
                vec3 back = segment * inversesqrt(max(dot(segment,segment), 1e-10));
                float a = dot(tangent, direction);
                float b = dot(N,back) > 0.0 ? dot(tangent, back) : sign(dot(tangent, back));
                uvec2 span = uvec2(clamp(round(vec2(min(a,b),max(a,b)) * 16.0 + 16.0), 0.0, 32.0));
                if (span.y <= span.x) continue;
                uint mask = (0xffffffffu << span.x) & (0xffffffffu >> (32u - span.y));
                uint visible = mask & ~occupied;
                occupied |= mask;
                if (visible == 0u) continue;
                float weight = float(bitCount(visible)) * (1.0 / (32.0 * float(slices))) *
                    projected * (1.0 - smoothstep(0.1, radius*radius, d2)) * smoothstep(0.055,0.24,cosine);
                vec3 lobe = direction * direction * weight;
                vec3 posWeight = mix(vec3(0), lobe, greaterThan(direction, vec3(0)));
                positive += posWeight;
                negative += lobe - posWeight;
                bounce += weight * max(texelFetch(sceneColor, q, 0).rgb, vec3(0));
            }
        }
    }
    if (dot(positive + negative, vec3(1)) < 1e-5) return;
    vec3 removed = blockedLight(pos, N, positive, negative, distanceToEye);
    vec3 center = max(texelFetch(sceneColor, p, 0).rgb, vec3(0));
    // Forward HDR has no separate albedo. Estimate a bounded relative change,
    // attenuating the correction on bright/directly illuminated receivers.
    float blocked = dot(positive + negative, vec3(1));
    vec3 incident = removed / blocked;
    float energy = dot(incident, vec3(0.2126,0.7152,0.0722));
    vec3 scale = max(max(mix(incident,vec3(energy),0.35), center * 1.7), vec3(0.025));
    vec3 replacement = min(bounce, 2.5 * blocked * scale);
    vec3 delta = (replacement - removed) / scale;
    // Give local chroma more weight than the uncertain low frequency luminance.
    float mean = dot(delta, vec3(0.2126,0.7152,0.0722));
    vec3 correction = (delta - mean) * 1.35 + mean * mix(0.40, 0.92, smoothstep(0.06,0.32,blocked));
    float confidence = smoothstep(0.04, 0.35, dot(N,V)) * smoothstep(3.0, 12.0, radiusPx);
    outCorrection.rgb = confidence * clamp(correction, -0.55, 0.4);
}
