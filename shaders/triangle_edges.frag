#version 450
#extension GL_GOOGLE_include_directive : require
#ifndef NANE_EDGE_PLAIN
#include "lod_fade.glsl"
layout(location=13) flat in uint lodTokenValue;
#endif
layout(location=0) out vec4 color;
void main() {
#ifndef NANE_EDGE_PLAIN
    if (!lodKeep(lodTokenValue, uvec2(gl_FragCoord.xy))) discard;
#endif
    color = vec4(1.0, 0.23, 0.025, 1.0);
}
