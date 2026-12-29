// Inclusive cells. Keep shifts within [0,31], including full-width boxes.
uvec3 maskRows(vec2 low,vec2 high) {
    uvec2 a=uvec2(clamp(floor(low*32.),vec2(0),vec2(31)));
    uvec2 b=uvec2(clamp(floor(high*32.),vec2(0),vec2(31)));
    return uvec3(a.y,b.y,(~0u<<a.x)&(~0u>>(31u-b.x)));
}
