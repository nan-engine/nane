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
layout(set=0,binding=18) uniform sampler2D sceneDepth;
layout(location=0) in vec2 uv;
layout(location=1) flat in float opacity;
layout(location=2) flat in int veil;
layout(location=0) out vec4 outColor;
void main() {
    float depth = texelFetch(sceneDepth,ivec2(gl_FragCoord.xy),0).r;
    vec3 sky = max(vec3(0.016,0.023,0.034), lighting.skyHorizon.rgb);
    vec3 sun = lighting.sunColor.rgb * lighting.sunDirectionIntensity.w;
    if (veil == 0) {
        if (depth > gl_FragCoord.z) discard;
        float shape = 1.0-smoothstep(0.23,1.0,dot(uv,uv));
        outColor = vec4(sky*0.83 + sun*0.32, opacity*shape);
        return;
    }
    vec2 ndc = gl_FragCoord.xy*lighting.clusterViewport.zw*2.0-1.0;
    vec4 w = frame.inverseVP*vec4(ndc,depth,1);
    vec3 ray = w.xyz - frame.camera.xyz*w.w;
    float dist = depth <= 0.0 ? 180.0 : min(180.0,length(ray)/max(w.w,1e-8));
    vec3 dir = normalize(ray);
    float storm = lighting.snowfall.y;
    vec3 probe = frame.camera.xyz + dir*min(12.0,dist);
    float band = 0.5+0.5*sin(dot(probe.xz,lighting.snowfall.zw)*0.56 + probe.y*1.3 - lighting.snowMotion.w*2.0);
    float extinction = lighting.snowfall.x*(0.0013 + storm*(0.045 + 0.020*band));
    float haze = (1.0-exp(-dist*extinction))*(1.0-0.23*smoothstep(0.15,0.8,dir.y));
    if (!rainExposed(probe)) haze = 0.0;
    outColor = vec4(sky*0.83 + sun*0.15, haze);
}
