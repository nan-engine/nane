#version 460

layout(location = 0) in vec2 inUv;
layout(set = 0, binding = 0) uniform sampler2D staticDepth;

void main() {
    gl_FragDepth = texelFetch(staticDepth, ivec2(gl_FragCoord.xy), 0).r;
}
