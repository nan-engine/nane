struct Box { vec4 center; vec4 extent; };
layout(set=0,binding=6,std430) readonly buffer Visibility {
    vec4 planes[30];
    mat4 previousView;
    vec4 hizParams;
    vec4 guard;
    Box bounds[];
};
layout(set=0,binding=7,std430) buffer Commands { uint words[]; };
// Three triangle counters, five indirect counts, then a 32x32 bitmap.
const uint maskStart=8u, commandStart=maskStart+32u;
#include "hiz_mask.glsl"
