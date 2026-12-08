#version 450
#extension GL_GOOGLE_include_directive : require
#define LIGHTING_SET 0
#define LIGHTING_BINDING 19
#define NANE_SNOWFALL 1
#include "lighting_common.glsl"
#include "rain_common.glsl"
layout(set=0,binding=13,std140) uniform Frame {
    mat4 vp; mat4 inverseVP; vec4 rotation; vec4 camera;
} frame;
layout(location=0) out vec2 uv;
layout(location=1) flat out float opacity;
layout(location=2) flat out int veil;

void main() {
    veil = gl_InstanceIndex == 0 ? 1 : 0;
    uv = vec2(0); opacity = 0.0;
    if (veil != 0) {
        int v = min(gl_VertexIndex, 2);
        gl_Position = vec4(vec2((v<<1)&2,v&2)*2.0-1.0, 0, 1);
        return;
    }
    vec3 seed = rainHash(vec2(gl_InstanceIndex % 113, gl_InstanceIndex / 113));
    vec3 size = vec3(32,16,32);
    float phase = lighting.snowMotion.w + 6.2831853 * seed.z;
    vec3 flutter = vec3(sin(phase), 0.32*sin(2.0*phase), cos(phase+seed.x)) * mix(0.18,0.64,seed.y);
    vec3 offset = mod(seed*size + lighting.snowMotion.xyz + flutter - frame.camera.xyz + 0.5*size, size)-0.5*size;
    vec3 p = frame.camera.xyz + offset;
    float edge = max(abs(offset.y)/8.0, max(abs(offset.x),abs(offset.z))/16.0);
    if (edge >= 0.995 || !rainExposed(p)) { gl_Position = vec4(2,2,2,1); return; }

    const vec2 corners[6] = vec2[6](vec2(-1,-1),vec2(1,-1),vec2(1,1),vec2(-1,-1),vec2(1,1),vec2(-1,1));
    uv = corners[gl_VertexIndex];
    float storm = lighting.snowfall.y;
    vec3 travel = normalize(vec3(lighting.snowfall.z * storm * 3.5 + 0.25*cos(phase), -1,
                                 lighting.snowfall.w * storm * 3.5 - 0.25*sin(phase)));
    vec3 ray = normalize(offset + vec3(0,0,0.00001));
    vec3 side = cross(travel, ray);
    side = dot(side,side) > 0.0001 ? normalize(side) : normalize(cross(ray,abs(ray.x)<0.8 ? vec3(1,0,0) : vec3(0,1,0)));
    vec3 along = cross(ray, side);
    float width = mix(0.009,0.026,seed.x*seed.x);
    vec4 clip = frame.vp * vec4(p,1);
    float pixel = abs(clip.w)*2.0*lighting.clusterViewport.w/max(0.1,abs(lighting.clusterProjection.y));
    float radius = max(width,0.7*pixel);
    p += radius*(side*uv.x + along*uv.y*(1.0+storm*1.7));
    gl_Position = frame.vp*vec4(p,1);
    opacity = smoothstep(0.25,0.85,length(offset))*(1.0-smoothstep(0.76,1.0,edge))
            * min(1.0,width/radius) * mix(0.46,0.89,seed.y);
}
