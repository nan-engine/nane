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
uvec3 maskRows(vec2 low,vec2 high) {
    uvec2 a=uvec2(clamp(floor(low*32.),vec2(0),vec2(31)));
    uvec2 b=uvec2(clamp(floor(high*32.),vec2(0),vec2(31)));
    return uvec3(a.y,b.y,(~0u<<a.x)&(~0u>>(31u-b.x)));
}
